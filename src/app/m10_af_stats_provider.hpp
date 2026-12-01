#pragma once

#include "af_eval_source.hpp"
#include "af_types.hpp"
#include "m10_config_loader.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#ifndef RK_AIQ_SYS_CTX_T
#define RK_AIQ_SYS_CTX_T
typedef struct rk_aiq_sys_ctx_s rk_aiq_sys_ctx_t;
#endif

namespace rkdv {
namespace af {

class M10IspStatsClient;

struct LiveStatsSnapshot {
    float fv{0.0f};
    AfEvalSource configured_source{AfEvalSource::CPU_TENENGRAD};
    AfEvalSource active_source{AfEvalSource::CPU_TENENGRAD};
    bool fallback_used{false};
    bool valid{false};
    bool stale{false};
    bool roi_applied{true};
    std::string isp_error;
    std::string error;
    /**
     * frame_id semantics depend on the active eval source:
     * - CPU sources (CPU_TENENGRAD / CPU_COC_BOX7): GStreamer Nv12Frame sequence number (cpu_seq).
     * - ISP_HARDWARE: rk_aiq_isp_stats_t frame_id from 3A stats (isp_iq).
     * The values are not directly comparable across sources. Check fv_age_ms or stale for freshness.
     */
    uint64_t frame_id{0};
    int frame_w{0};
    int frame_h{0};
    int roi_cx{-1};
    int roi_cy{-1};
    int roi_size{512};
    int64_t fv_age_ms{-1};
    float texture_std{0.0f};
    float mean_luma{0.0f};
    float motion_energy{0.0f};
};

class M10AfStatsProvider {
public:
    M10AfStatsProvider();
    ~M10AfStatsProvider();

    M10AfStatsProvider(const M10AfStatsProvider &) = delete;
    M10AfStatsProvider &operator=(const M10AfStatsProvider &) = delete;

    void init(const HillClimbingConfig &af_cfg,
              const M10ServerConfig &server_cfg,
              M10IspStatsClient *isp);
    void start();
    void stop();

    /**
     * @brief Blocking acquisition used by the AF engine. Applies the configured
     *        motor settle delay and frame-skip policy before evaluating a frame.
     */
    AfFrameStats sample();

    LiveStatsSnapshot getLiveSnapshot() const;

    AfEvalSource getEvalSource() const;

    void setRoi(int cx, int cy, int size);
    void getRoi(int &cx, int &cy, int &size) const;

    void attachAiqContext(rk_aiq_sys_ctx_t *aiq_ctx) {
        aiq_ctx_.store(aiq_ctx);
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        snapshot_.roi_applied = (snapshot_.active_source != AfEvalSource::ISP_HARDWARE) ||
                                (aiq_ctx != nullptr);
    }

    void setAiqContextGetter(std::function<rk_aiq_sys_ctx_t*()> getter) {
        aiq_ctx_getter_ = std::move(getter);
    }

    /**
     * @brief Bind motor position sources used by the step-delta adaptive settle policy.
     *
     * The settle/frame-skip pair is scaled by the physical focus travel since the last
     * sample (M14 "Optimization 3"): tiny trims return immediately, long jumps wait for
     * the lens to actually stop ringing. Without these callbacks the provider keeps the
     * legacy fixed settle/skip behaviour.
     */
    void setStepCallbacks(std::function<int()> current_step,
                          std::function<int()> last_move_delta);

    void setLiveFvCallback(std::function<void(float)> cb) {
        live_fv_cb_ = std::move(cb);
    }

    void updateConfig(const HillClimbingConfig &af_cfg, const M10ServerConfig &server_cfg);

    // Force the next sample() call to skip frames after a hardware ROI update,
    // preventing stale pre-ROI RAWAF readings when the focus motor has not moved (delta == 0).
    void invalidateStepCache() {
        has_last_sampled_step_.store(false, std::memory_order_release);
        last_sampled_step_.store(-1, std::memory_order_release);
    }

private:
    struct Config {
        AfEvalSource eval_source{AfEvalSource::CPU_TENENGRAD};
        int skip_frames{1};
        int settle_ms{80};
        bool isp_fallback_cpu{true};
        int roi_cx{-1};
        int roi_cy{-1};
        int roi_size{512};
        int frame_w{1280};
        int frame_h{720};
        int isp_timeout_ms{400};
        int live_poll_ms{200};
    };

    struct EffectiveRoi {
        int cx{-1};
        int cy{-1};
        int size{512};
    };

    struct Acquired {
        AfFrameStats stats;
        AfEvalSource active{AfEvalSource::CPU_TENENGRAD};
        bool fallback{false};
        bool stale{false};
        std::string isp_error;
        std::string error;
        int frame_w{0};
        int frame_h{0};
        EffectiveRoi roi;
    };

    void liveLoop();
    Config snapshotConfig() const;
    EffectiveRoi effectiveRoi(const Config &cfg, int width, int height) const;
    Acquired acquire(const Config &cfg, bool af_mode);
    void evaluateCpu(const Config &cfg, bool af_mode, Acquired &out);
    bool evaluateIsp(const Config &cfg, bool af_mode, AfFrameStats &out_stats, std::string &error);
    void publish(const Acquired &res, const Config &cfg);

    mutable std::mutex config_mutex_;
    Config cfg_;
    M10IspStatsClient *isp_{nullptr};
    std::atomic<rk_aiq_sys_ctx_t *> aiq_ctx_{nullptr};
    std::function<rk_aiq_sys_ctx_t*()> aiq_ctx_getter_;

    std::mutex sample_mutex_;
    std::atomic<bool> running_{false};
    std::thread live_thread_;
    std::mutex live_wait_mutex_;
    std::condition_variable live_wait_cv_;

    mutable std::mutex snapshot_mutex_;
    LiveStatsSnapshot snapshot_;
    int64_t last_valid_us_{0};

    std::atomic<uint64_t> last_consumed_seq_{0};
    std::atomic<bool> has_consumed_seq_{false};
    std::atomic<uint32_t> last_consumed_isp_frame_{0};
    std::atomic<bool> has_consumed_isp_frame_{false};

    std::function<int()> current_step_cb_;
    std::function<int()> last_move_delta_cb_;
    std::atomic<bool> has_last_sampled_step_{false};
    std::atomic<int> last_sampled_step_{-1};

    std::function<void(float)> live_fv_cb_;
};

} // namespace af
} // namespace rkdv
