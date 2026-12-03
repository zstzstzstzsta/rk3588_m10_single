#pragma once

#include "af_types.hpp"
#include "caf_service.hpp"
#include "hill_climbing_af.hpp"
#include "m10_af_core_adapters.hpp"
#include "m10_af_stats_provider.hpp"
#include "m10_config_loader.hpp"
#include "mpp_rtsp_packetizer.hpp"

#include <rkdv_m10_lens/m10_lens_motor.hpp>
#include <rkdv_m10_lens/m10_zoom_tracking.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rkdv {
namespace media {
class MppRtspEncoder;
} // namespace media
} // namespace rkdv

namespace rkdv {
namespace af {

enum class HomeState {
    IDLE = 0,
    HOMING = 1,
    READY = 2,
    FAILED = 3
};

class SingleCamPipelineManager {
public:
    using MjpegCallback = std::function<void(const std::vector<uint8_t> &)>;

    SingleCamPipelineManager();
    ~SingleCamPipelineManager();

    SingleCamPipelineManager(const SingleCamPipelineManager &) = delete;
    SingleCamPipelineManager &operator=(const SingleCamPipelineManager &) = delete;

    bool init(const M10ServerConfig &srv_cfg,
              const HillClimbingConfig &af_cfg,
              M10LensMotor *motor,
              M10AfStatsProvider *stats_provider);

    bool start();
    void stop();

    bool isRunning() const { return running_.load(); }

    // Optical zoom [min_zoom_mag, max_zoom_mag] (pure optical, zero digital zoom)
    bool setTargetZoom(float mag);
    float getCurrentZoom() const { return current_zoom_mag_.load(); }
    float getTargetZoom() const { return target_zoom_mag_.load(); }
    bool isZooming() const { return zooming_.load(); }

    // 4000x3000 1:1 hardware ROI
    bool setRoi(int cx, int cy, int size);
    void getRoi(int &cx, int &cy, int &size) const;

    // Autofocus & CAF
    bool triggerAf(bool force_global = false);
    void abortAf();
    AfState getAfState() const;
    bool isAfBusy() const { return af_busy_.load(); }
    float getLastBestFv() const { return last_best_fv_.load(); }
    bool isPostZoomAfPending() const { return post_zoom_af_pending_.load(); }

    CafService &cafService() { return caf_service_; }
    const CafService &cafService() const { return caf_service_; }

    // Homing status
    HomeState getHomeState() const { return static_cast<HomeState>(home_state_.load()); }
    std::string getHomeStateName() const;
    bool triggerHome(bool restore_saved = false);

    // Preview MJPEG & Snapshot
    void registerMjpegCallback(MjpegCallback cb);
    void setMjpegClientCount(int count);
    bool captureJpegSnapshot(std::vector<uint8_t> &out_jpeg, bool fullres = false);

    // Config updates
    void updateAfConfig(const HillClimbingConfig &af_cfg);
    void updateServerConfig(const M10ServerConfig &srv_cfg);
    HillClimbingConfig getAfConfig() const;
    M10ServerConfig getServerConfig() const;

    // RTSP hot-reload & status
    bool reconfigureRtsp(const media::MppRtspConfig &new_cfg, std::string &err_msg);
    int getRtspClientCount() const;
    bool isRtspRunning() const;

    // ROI <-> AE sync
    void setRoiAeSync(bool enabled);
    bool isRoiAeSyncEnabled() const;

    void setParfocalTrackEnabled(bool enabled);
    bool isParfocalTrackEnabled() const { return parfocal_track_enabled_.load(); }
    void persistFocusAndZoomState(float zoom_mag, int focus_step);

    // AE / manual exposure control (RKAIQ ExpSwAttr, fixed frame rate)
    ExposureConfig getExposureConfig() const;
    bool setExposureConfig(const ExposureConfig &cfg, std::string &err_msg);
    bool resetExposureConfig(std::string &err_msg);
    ExposureHwLimits getExposureHwLimits() const;
    ExposureLiveStatus getExposureLiveStatus() const;

    uint64_t getFrameCount() const { return frame_count_.load(); }
    double getCaptureFps() const { return capture_fps_.load(); }

private:
    void captureLoop();
    void jpegWorkerLoop();
    void motorWorkerLoop();
    void runHomeSequence(bool restore_saved);
    void spawnAfThreadLocked(bool force_global, bool post_zoom_fast);
    void runAfTask(bool force_global, bool post_zoom_fast);

    bool applyExposureConfigLocked(const ExposureConfig &cfg, std::string &err_msg);
    bool resetExposureConfigLocked(std::string &err_msg);
    bool queryExposureHwLimitsLocked() const;
    void persistExposureConfigLocked(const ExposureConfig &cfg);
    bool isExposureRangeDefaultLocked() const;

    bool initPersistentJpegEncoder();
    void deinitPersistentJpegEncoder();
    bool encodeJpegSlot(void *mpp_buf, int w, int h, int hs, int vs,
                        int quality, std::vector<uint8_t> &out_jpeg);

    M10ServerConfig srv_cfg_;
    HillClimbingConfig af_cfg_;
    mutable std::mutex cfg_mutex_;

    M10LensMotor *motor_{nullptr};
    M10AfStatsProvider *stats_provider_{nullptr};
    CafService caf_service_;

#ifdef M10_SINGLE_HAVE_HW_MEDIA
    std::unique_ptr<media::MppRtspEncoder> rtsp_encoder_;
    struct JpegHwState;
    std::unique_ptr<JpegHwState> jpeg_hw_;
#endif
    mutable std::mutex rtsp_enc_mutex_;
    std::unique_ptr<HillClimbingAf> af_engine_;
    M10FocusActuatorAdapter actuator_adapter_;
    M10FocusStatsProviderAdapter stats_adapter_;

    struct rk_aiq_sys_ctx_s *aiq_ctx_{nullptr};
    void *vi_ctx_{nullptr};

    // Exposure control state. All AIQ AE attribute writes are serialized by
    // exposure_mutex_; the IQ baseline is the untouched ExpSwAttr captured right
    // after sysctl_start() and is used by "restore defaults".
    mutable std::mutex exposure_mutex_;
    mutable ExposureHwLimits hw_limits_{};
    mutable float iq_isp_dgain_min_{kExposureUnityIspDgain};
    mutable float iq_isp_dgain_max_{kExposureUnityIspDgain};
#ifdef M10_SINGLE_HAVE_HW_MEDIA
    struct ExposureIqBaseline;
    std::unique_ptr<ExposureIqBaseline> iq_baseline_;
#endif

    std::thread capture_thread_;
    std::thread jpeg_thread_;
    std::thread motor_thread_;
    std::thread home_thread_;
    std::thread af_thread_;

    std::atomic<bool> running_{false};
    std::atomic<int> home_state_{static_cast<int>(HomeState::IDLE)};

    std::atomic<float> current_zoom_mag_{1.00f};
    std::atomic<float> target_zoom_mag_{1.00f};
    std::atomic<bool> zooming_{false};
    std::atomic<bool> parfocal_track_enabled_{true};
    std::atomic<bool> post_zoom_af_pending_{false};
    std::atomic<bool> af_busy_{false};
    std::atomic<bool> af_abort_req_{false};
    std::atomic<bool> needs_global_sweep_{false};
    std::atomic<float> last_best_fv_{0.0f};

    std::mutex zoom_mutex_;
    std::condition_variable zoom_cv_;
    std::atomic<uint64_t> zoom_req_seq_{0};

    mutable std::mutex roi_mutex_;
    int roi_cx_{2000};
    int roi_cy_{1500};
    int roi_size_{512};

    std::mutex mjpeg_cb_mutex_;
    MjpegCallback mjpeg_cb_;
    std::atomic<int> mjpeg_client_count_{0};

    std::mutex jpeg_mailbox_mutex_;
    std::condition_variable jpeg_mailbox_cv_;
    bool jpeg_mailbox_ready_{false};
    bool jpeg_mailbox_fullres_{false};

    std::mutex snap_mutex_;
    std::condition_variable snap_cv_;
    bool snap_requested_{false};
    bool snap_fullres_{false};
    bool snap_ready_{false};
    std::vector<uint8_t> snap_buffer_;

    std::mutex af_mutex_;
    std::atomic<uint64_t> frame_count_{0};
    std::atomic<double> capture_fps_{0.0};
};

} // namespace af
} // namespace rkdv
