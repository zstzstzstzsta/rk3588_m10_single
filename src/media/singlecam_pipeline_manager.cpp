#include "singlecam_pipeline_manager.hpp"

#include "af_server_types.hpp"
#include "m10_log.hpp"
#include "mpp_rtsp_encoder.hpp"
#include "mpp_rtsp_packetizer.hpp"
#include "rkaiq_af_adapter.hpp"
#include "rockit_jpeg_venc.hpp"
#include "stream_video_out.h"
#include "three_point_apex_af.hpp"

#include <rk_aiq_user_api2_ae.h>
#include <rk_aiq_user_api2_sysctl.h>
#include <im2d.h>
#include <rga.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <unistd.h>

namespace rkdv {
namespace af {

namespace {

int clampEven(int v, int lo, int hi) {
    return std::clamp(v, lo, hi) & ~1;
}

std::string resolveIqDir(const std::string &configured) {
    if (!configured.empty() && ::access(configured.c_str(), F_OK) == 0) {
        return configured;
    }
    if (::access("/etc/iqfiles", F_OK) == 0) {
        return "/etc/iqfiles";
    }
    if (::access("/oem/usr/share/iqfiles", F_OK) == 0) {
        return "/oem/usr/share/iqfiles";
    }
    return "/etc/iqfiles";
}

VI_buffer_t *drainLatestV4l2Buf(VI_stream_context_t *vi) {
    VI_buffer_t *latest = VI_streama_dequeue_buf(vi);
    if (!latest) return nullptr;

    const int fd = VI_stream_get_fd(vi);
    if (fd < 0) return latest;

    for (int i = 0; i < 8; ++i) {
        struct pollfd pfd {};
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 0) <= 0 || !(pfd.revents & POLLIN)) {
            break;
        }
        VI_buffer_t *newer = VI_streama_dequeue_buf(vi);
        if (!newer) break;
        VI_streama_queue_buf(vi, latest);
        latest = newer;
    }
    return latest;
}

} // namespace

struct SingleCamPipelineManager::ExposureIqBaseline {
    Uapi_ExpSwAttrV2_t attr{};
    bool valid{false};
};

struct SingleCamPipelineManager::JpegHwState {
    media::RockitJpegVenc venc;
    int preview_fd{-1};
    int preview_w{0};
    int preview_h{0};
    int preview_hs{0};
    int preview_vs{0};
    int fullres_fd{-1};
    int fullres_w{0};
    int fullres_h{0};
    int fullres_hs{0};
    int fullres_vs{0};
};

SingleCamPipelineManager::SingleCamPipelineManager() = default;

SingleCamPipelineManager::~SingleCamPipelineManager() {
    stop();
}

bool SingleCamPipelineManager::init(const M10ServerConfig &srv_cfg,
                                    const HillClimbingConfig &af_cfg,
                                    M10LensMotor *motor,
                                    M10AfStatsProvider *stats_provider) {
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_ = srv_cfg;
        af_cfg_ = af_cfg;
    }
    motor_ = motor;
    stats_provider_ = stats_provider;

    roi_cx_ = std::clamp(srv_cfg.roi_cx, 0, srv_cfg.camera_width);
    roi_cy_ = std::clamp(srv_cfg.roi_cy, 0, srv_cfg.camera_height);
    roi_size_ = std::clamp(srv_cfg.roi_size, 32, std::min(srv_cfg.camera_width, srv_cfg.camera_height));

    parfocal_track_enabled_.store(srv_cfg.parfocal_track);
    current_zoom_mag_.store(srv_cfg.last_zoom_mag);
    target_zoom_mag_.store(srv_cfg.last_zoom_mag);

    if (stats_provider_) {
        stats_provider_->setRoi(roi_cx_, roi_cy_, roi_size_);
    }

    actuator_adapter_.attachMotor(motor_);
    stats_adapter_ = M10FocusStatsProviderAdapter(
        [this]() { return stats_provider_ ? stats_provider_->sample() : AfFrameStats{}; },
        [this](int cx, int cy, int sz) { setRoi(cx, cy, sz); });

    af_engine_ = std::make_unique<HillClimbingAf>();
    af_engine_->setConfig(toAfAlgoConfig(af_cfg));
    af_engine_->attachActuator(&actuator_adapter_);
    af_engine_->setStatsProvider(&stats_adapter_);
    af_engine_->setLogCallback([](const std::string &type, int step, float fv,
                                  const std::string &note) {
        if (note.empty()) {
            Log::get("AF")->info("[{}] step={} fv={:.2f}", type, step, fv);
        } else {
            Log::get("AF")->info("[{}] step={} fv={:.2f} {}", type, step, fv, note);
        }
        TelemetryLogger::getInstance().log(type, step, step, 0, 0, 0, fv, "", note);
    });

    caf_service_.configure(
        [this]() -> CafLiveSample {
            CafLiveSample s;
            if (!stats_provider_) return s;
            LiveStatsSnapshot snap = stats_provider_->getLiveSnapshot();
            s.fv = snap.fv;
            s.motion = snap.motion_energy;
            s.texture_std = snap.texture_std;
            s.luma = snap.mean_luma;
            s.frame_id = snap.frame_id;
            s.valid = snap.valid;
            s.stale = snap.stale;
            return s;
        },
        [this]() { return getAfConfig(); },
        [this]() {
            const bool force_global = needs_global_sweep_.exchange(false, std::memory_order_acq_rel);
            return triggerAf(force_global);
        },
        [this]() {
            if (af_engine_) af_engine_->invalidateCoarsePrior();
        },
        [this]() {
            return af_busy_.load() || zooming_.load() || post_zoom_af_pending_.load() ||
                   home_state_.load() != static_cast<int>(HomeState::READY);
        },
        [this]() { return getAfState(); },
        [this]() { return af_engine_ ? af_engine_->isLastSearchGlobal() : false; },
        [this]() { return af_engine_ ? af_engine_->isLastSearchLowConfidence() : false; },
        [this]() { return motor_ && motor_->isPositionValid(); });

    caf_service_.setTeleActiveCheck([]() { return true; });
    caf_service_.setZoomAnimatingCheck([this]() { return zooming_.load() || post_zoom_af_pending_.load(); });
    caf_service_.setZoomMagGetter([this]() { return current_zoom_mag_.load(); });
    caf_service_.setBestFvGetter([this]() { return last_best_fv_.load(); });
    caf_service_.setForceGlobalSweep([this]() { needs_global_sweep_.store(true, std::memory_order_release); });
    caf_service_.setEnabled(af_cfg.caf_enabled);

    return true;
}

bool SingleCamPipelineManager::initPersistentJpegEncoder() {
    jpeg_hw_ = std::make_unique<JpegHwState>();
    const M10ServerConfig cfg = getServerConfig();
    if (!jpeg_hw_->venc.init(cfg.preview_width, cfg.preview_height,
                             cfg.camera_width, cfg.camera_height, cfg.jpeg_quality)) {
        jpeg_hw_.reset();
        return false;
    }
    jpeg_hw_->preview_fd = jpeg_hw_->venc.previewFd();
    jpeg_hw_->preview_w = cfg.preview_width;
    jpeg_hw_->preview_h = cfg.preview_height;
    jpeg_hw_->preview_hs = jpeg_hw_->venc.previewHs();
    jpeg_hw_->preview_vs = jpeg_hw_->venc.previewVs();
    jpeg_hw_->fullres_fd = jpeg_hw_->venc.fullresFd();
    jpeg_hw_->fullres_w = cfg.camera_width;
    jpeg_hw_->fullres_h = cfg.camera_height;
    jpeg_hw_->fullres_hs = jpeg_hw_->venc.fullresHs();
    jpeg_hw_->fullres_vs = jpeg_hw_->venc.fullresVs();
    return true;
}

void SingleCamPipelineManager::deinitPersistentJpegEncoder() {
    if (!jpeg_hw_) return;
    jpeg_hw_->venc.deinit();
    jpeg_hw_.reset();
}

bool SingleCamPipelineManager::encodeJpegSlot(void *mb_blk_ptr, int w, int h, int hs, int vs,
                                              int quality, std::vector<uint8_t> &out_jpeg) {
    (void)mb_blk_ptr;
    (void)hs;
    (void)vs;
    (void)quality;
    if (!jpeg_hw_) return false;
    const bool fullres = (w == jpeg_hw_->fullres_w && h == jpeg_hw_->fullres_h);
    return jpeg_hw_->venc.encode(fullres, out_jpeg);
}

bool SingleCamPipelineManager::start() {
    if (running_.load()) return true;

    M10ZoomTrackingModel::getInstance().load();
    const M10ServerConfig cfg = getServerConfig();
    const std::string iq_dir = resolveIqDir(cfg.iq_dir);
    std::cout << "[SingleCam] RKAIQ sensor='" << cfg.sensor_name << "', iq_dir='" << iq_dir << "'\n";

    // Single-camera RKAIQ initialization (NO setMulCamConc, NO /dev/video31)
    aiq_ctx_ = rk_aiq_uapi2_sysctl_init(cfg.sensor_name.c_str(), iq_dir.c_str(), nullptr, nullptr);
    if (!aiq_ctx_) {
        std::cerr << "[SingleCam] rk_aiq_uapi2_sysctl_init failed for " << cfg.sensor_name << "\n";
        return false;
    }
    if (rk_aiq_uapi2_sysctl_prepare(aiq_ctx_, cfg.camera_width, cfg.camera_height,
                                    RK_AIQ_WORKING_MODE_NORMAL) != 0) {
        std::cerr << "[SingleCam] rk_aiq_uapi2_sysctl_prepare failed\n";
        rk_aiq_uapi2_sysctl_deinit(aiq_ctx_);
        aiq_ctx_ = nullptr;
        return false;
    }
    if (rk_aiq_uapi2_sysctl_start(aiq_ctx_) != 0) {
        std::cerr << "[SingleCam] rk_aiq_uapi2_sysctl_start failed\n";
        rk_aiq_uapi2_sysctl_deinit(aiq_ctx_);
        aiq_ctx_ = nullptr;
        return false;
    }

    // V4L2 4000x3000 NV12 stream
    VI_stream_context_t *vi = VI_stream_init(
        cfg.camera_device.c_str(), cfg.camera_width, cfg.camera_height, V4L2_PIX_FMT_NV12, true);
    if (!vi) {
        std::cerr << "[SingleCam] VI_stream_init failed on " << cfg.camera_device << "\n";
        rk_aiq_uapi2_sysctl_stop(aiq_ctx_, false);
        rk_aiq_uapi2_sysctl_deinit(aiq_ctx_);
        aiq_ctx_ = nullptr;
        return false;
    }
    if (VI_stream_start(vi) != 0) {
        std::cerr << "[SingleCam] VI_stream_start failed\n";
        VI_stream_deinit(vi);
        rk_aiq_uapi2_sysctl_stop(aiq_ctx_, false);
        rk_aiq_uapi2_sysctl_deinit(aiq_ctx_);
        aiq_ctx_ = nullptr;
        return false;
    }
    vi_ctx_ = vi;

    // Cache the untouched IQ exposure baseline and probe the real sensor limits
    // only after V4L2 has started streaming: before that AE has no frame and
    // would report an empty LinAeRange. The persisted exposure configuration is
    // applied afterwards so a boot-time manual mode or custom range wins.
    {
        std::lock_guard<std::mutex> lock(exposure_mutex_);
        iq_baseline_ = std::make_unique<ExposureIqBaseline>();
        if (rk_aiq_user_api2_ae_getExpSwAttr(aiq_ctx_, &iq_baseline_->attr) == XCAM_RETURN_NO_ERROR) {
            iq_baseline_->valid = true;
        } else {
            Log::get("Exposure")->warn("Failed to read the IQ default ExpSwAttr, restore-defaults will re-apply software defaults");
            iq_baseline_.reset();
        }
        queryExposureHwLimitsLocked();
        const ExposureConfig boot_cfg = getServerConfig().exposure;
        if (boot_cfg.mode == "manual" || boot_cfg.ae_range_custom) {
            std::string err;
            if (!applyExposureConfigLocked(boot_cfg, err)) {
                Log::get("Exposure")->warn("Failed to apply persisted exposure config at boot: {}", err);
            }
        }
    }

    RkaiqAfAdapter::configureHardwareAfStats(aiq_ctx_,
                                            static_cast<uint16_t>(cfg.camera_width),
                                            static_cast<uint16_t>(cfg.camera_height));
    if (stats_provider_) {
        stats_provider_->attachAiqContext(aiq_ctx_);
    }
    setRoi(roi_cx_, roi_cy_, roi_size_);

    media::MppRtspConfig rtsp_cfg;
    rtsp_cfg.width = (cfg.rtsp_width > 0) ? cfg.rtsp_width : cfg.camera_width;
    rtsp_cfg.height = (cfg.rtsp_height > 0) ? cfg.rtsp_height : cfg.camera_height;
    rtsp_cfg.fps = cfg.rtsp_fps;
    rtsp_cfg.gop = cfg.rtsp_gop;
    rtsp_cfg.port = cfg.rtsp_port;
    rtsp_cfg.mount_path = cfg.rtsp_path;
    rtsp_cfg.codec = cfg.rtsp_codec;
    rtsp_cfg.rc_mode = cfg.rtsp_rc_mode;
    rtsp_cfg.bitrate_kbps = cfg.rtsp_bitrate_kbps;
    rtsp_cfg.slice_split = cfg.rtsp_slice_split;
    rtsp_cfg.slice_size_kb = cfg.rtsp_slice_size_kb;

    {
        std::lock_guard<std::mutex> lock(rtsp_enc_mutex_);
        rtsp_encoder_ = std::make_unique<media::MppRtspEncoder>(rtsp_cfg);
        if (!rtsp_encoder_->start()) {
            std::cerr << "[SingleCam] Warning: MppRtspEncoder failed to start\n";
            Log::get("RTSP")->warn("MppRtspEncoder failed to start ({}x{} {})",
                                   rtsp_cfg.width, rtsp_cfg.height, rtsp_cfg.codec);
        }
    }

    initPersistentJpegEncoder();

    running_.store(true);
    capture_thread_ = std::thread(&SingleCamPipelineManager::captureLoop, this);
    jpeg_thread_ = std::thread(&SingleCamPipelineManager::jpegWorkerLoop, this);
    motor_thread_ = std::thread(&SingleCamPipelineManager::motorWorkerLoop, this);

    triggerHome(true);
    caf_service_.start();
    Log::get("Pipeline")->info("SingleCam pipeline started: cam={}x{} rtsp={}x{} ({} {}kbps)",
                               cfg.camera_width, cfg.camera_height, rtsp_cfg.width, rtsp_cfg.height,
                               rtsp_cfg.codec, rtsp_cfg.bitrate_kbps);
    return true;
}

void SingleCamPipelineManager::stop() {
    if (!running_.exchange(false)) {
        return;
    }

    af_abort_req_.store(true);
    if (af_engine_) af_engine_->abort();
    caf_service_.stop();
    zoom_cv_.notify_all();
    jpeg_mailbox_cv_.notify_all();
    snap_cv_.notify_all();

    if (capture_thread_.joinable()) capture_thread_.join();
    if (jpeg_thread_.joinable()) jpeg_thread_.join();
    if (motor_thread_.joinable()) motor_thread_.join();
    if (home_thread_.joinable()) home_thread_.join();
    {
        std::lock_guard<std::mutex> lock(af_mutex_);
        if (af_thread_.joinable()) af_thread_.join();
    }

    deinitPersistentJpegEncoder();

    {
        std::lock_guard<std::mutex> lock(rtsp_enc_mutex_);
        if (rtsp_encoder_) {
            rtsp_encoder_->stop();
            rtsp_encoder_.reset();
        }
    }

    if (vi_ctx_) {
        VI_stream_context_t *vi = static_cast<VI_stream_context_t *>(vi_ctx_);
        VI_stream_stop(vi);
        VI_stream_deinit(vi);
        vi_ctx_ = nullptr;
    }

    if (aiq_ctx_) {
        if (stats_provider_) stats_provider_->attachAiqContext(nullptr);
        rk_aiq_uapi2_sysctl_stop(aiq_ctx_, false);
        rk_aiq_uapi2_sysctl_deinit(aiq_ctx_);
        aiq_ctx_ = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(exposure_mutex_);
        iq_baseline_.reset();
        hw_limits_ = ExposureHwLimits{};
        iq_isp_dgain_min_ = kExposureUnityIspDgain;
        iq_isp_dgain_max_ = kExposureUnityIspDgain;
    }
}

bool SingleCamPipelineManager::triggerHome(bool restore_saved) {
    if (home_state_.load() == static_cast<int>(HomeState::HOMING)) {
        return false;
    }
    if (home_thread_.joinable()) {
        home_thread_.join();
    }
    home_state_.store(static_cast<int>(HomeState::HOMING));
    home_thread_ = std::thread(&SingleCamPipelineManager::runHomeSequence, this, restore_saved);
    return true;
}

void SingleCamPipelineManager::runHomeSequence(bool restore_saved) {
    if (!motor_) {
        home_state_.store(static_cast<int>(HomeState::FAILED));
        return;
    }
    abortAf();
    {
        std::lock_guard<std::mutex> lock(af_mutex_);
        if (af_thread_.joinable()) {
            af_thread_.join();
        }
    }

    MotionLeaseGuard lease(*motor_, "home_task", 500);
    if (!lease.acquired()) {
        home_state_.store(static_cast<int>(HomeState::FAILED));
        return;
    }

    bool ok = motor_->isPositionValid();
    if (!ok) {
        ok = motor_->init(true);
    } else {
        ok = motor_->home();
    }
    float restored_mag = 1.00f;
    int restored_z = -399;
    int restored_f = kDefaultHomeFocusStep;
    if (ok) {
        const M10ServerConfig cfg = getServerConfig();
        motor_->setPsumMax(cfg.zoom_psum_max);
        motor_->setDistanceCurve(cfg.distance_curve, "home_task");
        if (restore_saved) {
            restored_mag = std::clamp(cfg.last_zoom_mag, cfg.min_zoom_mag, cfg.max_zoom_mag);
            restored_z = static_cast<int>(std::lround(M10ZoomTrackingModel::getInstance().zoomStepForMag(restored_mag)));
            restored_f = std::clamp(cfg.last_focus_step, cfg.min_focus_step, cfg.max_focus_step);
        }
        ok = motor_->setZoomFocusPosition(restored_z, restored_f, "home_task");
    }
    if (ok) {
        M10ZoomTrackingModel::getInstance().resetPersistentChannel();
        current_zoom_mag_.store(restored_mag);
        target_zoom_mag_.store(restored_mag);
        home_state_.store(static_cast<int>(HomeState::READY));
        std::cout << "[SingleCam] Async homing completed: zoom=" << restored_z
                  << ", focus=" << restored_f << " (" << restored_mag << "X)\n";
        Log::get("Motor")->info("Async homing completed: zoom={}, focus={} ({:.2f}X)",
                                restored_z, restored_f, restored_mag);
        if (!restore_saved) {
            persistFocusAndZoomState(restored_mag, restored_f);
        }
    } else {
        home_state_.store(static_cast<int>(HomeState::FAILED));
        std::cerr << "[SingleCam] Async homing FAILED\n";
        Log::get("Motor")->warn("Async homing FAILED");
    }
}

std::string SingleCamPipelineManager::getHomeStateName() const {
    switch (getHomeState()) {
        case HomeState::IDLE: return "idle";
        case HomeState::HOMING: return "homing";
        case HomeState::READY: return "ready";
        case HomeState::FAILED: return "failed";
    }
    return "idle";
}

bool SingleCamPipelineManager::setTargetZoom(float mag) {
    const M10ServerConfig cfg = getServerConfig();
    if (!std::isfinite(mag) || mag < cfg.min_zoom_mag || mag > cfg.max_zoom_mag) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(zoom_mutex_);
        target_zoom_mag_.store(mag);
        zoom_req_seq_.fetch_add(1, std::memory_order_release);
    }
    Log::get("Zoom")->info("Target optical zoom set to {:.2f}X", mag);
    zoom_cv_.notify_one();
    return true;
}

bool SingleCamPipelineManager::setRoi(int cx, int cy, int size) {
    const M10ServerConfig cfg = getServerConfig();
    const int w = cfg.camera_width;
    const int h = cfg.camera_height;
    const int clamped_size = clampEven(size, 32, std::min(w, h));
    const int half = clamped_size / 2;
    const int clamped_cx = std::clamp(cx, half, w - half);
    const int clamped_cy = std::clamp(cy, half, h - half);

    {
        std::lock_guard<std::mutex> lock(roi_mutex_);
        roi_cx_ = clamped_cx;
        roi_cy_ = clamped_cy;
        roi_size_ = clamped_size;
    }

    if (stats_provider_) {
        stats_provider_->setRoi(clamped_cx, clamped_cy, clamped_size);
    }

    if (aiq_ctx_) {
        const uint16_t win_x = static_cast<uint16_t>(clampEven(clamped_cx - half, 0, w - clamped_size));
        const uint16_t win_y = static_cast<uint16_t>(clampEven(clamped_cy - half, 0, h - clamped_size));
        const uint16_t win_w = static_cast<uint16_t>(clamped_size);
        const uint16_t win_h = static_cast<uint16_t>(clamped_size);
        RkaiqAfAdapter::updateRoiWindow(aiq_ctx_, win_x, win_y, win_w, win_h);
        if (cfg.roi_ae_sync) {
            RkaiqAfAdapter::updateAeWindow(aiq_ctx_, win_x, win_y, win_w, win_h);
        }
    }
    Log::get("ROI")->info("ROI updated: center=({}, {}), size={}, ae_sync={}",
                          clamped_cx, clamped_cy, clamped_size, cfg.roi_ae_sync ? "on" : "off");
    return true;
}

void SingleCamPipelineManager::getRoi(int &cx, int &cy, int &size) const {
    std::lock_guard<std::mutex> lock(roi_mutex_);
    cx = roi_cx_;
    cy = roi_cy_;
    size = roi_size_;
}

void SingleCamPipelineManager::spawnAfThreadLocked(bool force_global, bool post_zoom_fast) {
    if (af_thread_.joinable()) {
        af_thread_.join();
    }
    af_abort_req_.store(false);
    af_thread_ = std::thread(&SingleCamPipelineManager::runAfTask, this, force_global, post_zoom_fast);
}

bool SingleCamPipelineManager::triggerAf(bool force_global) {
    std::lock_guard<std::mutex> lock(af_mutex_);
    if (af_busy_.exchange(true)) {
        return false;
    }
    spawnAfThreadLocked(force_global, false);
    return true;
}

void SingleCamPipelineManager::abortAf() {
    af_abort_req_.store(true);
    if (af_engine_) {
        af_engine_->abort();
    }
}

AfState SingleCamPipelineManager::getAfState() const {
    if (af_busy_.load()) return AfState::PROBING;
    return af_engine_ ? af_engine_->getState() : AfState::IDLE;
}

void SingleCamPipelineManager::runAfTask(bool force_global, bool post_zoom_fast) {
    const std::string lease_owner = post_zoom_fast ? "post_zoom_af" : "af_task";
    auto finish = [this]() {
        actuator_adapter_.setLeaseOwner("");
        post_zoom_af_pending_.store(false);
        af_busy_.store(false);
    };

    if (!motor_ || !motor_->isPositionValid() || !stats_provider_) {
        finish();
        return;
    }

    MotionLeaseGuard lease(*motor_, lease_owner, 500);
    if (!lease.acquired()) {
        finish();
        return;
    }

    HillClimbingConfig cfg = getAfConfig();
    auto &model = M10ZoomTrackingModel::getInstance();

    if (post_zoom_fast && cfg.post_zoom_af_mode == "fast") {
        ThreePointApexConfig tpa_cfg;
        tpa_cfg.soft_min = cfg.min_step;
        tpa_cfg.soft_max = cfg.max_step;
        tpa_cfg.backlash_steps = 0;
        tpa_cfg.delta_steps = 14;
        tpa_cfg.max_extensions = 3;
        tpa_cfg.settle_ms = 50;
        tpa_cfg.min_contrast_ratio = 1.15f;
        tpa_cfg.min_fv_span = 20.0f;
        const int cur_f = motor_->getCurrentStep();
        ThreePointApexAf tpa;
        ThreePointApexResult res = tpa.run(
            cur_f,
            [this, &lease_owner](int step) { return motor_->moveTo(step, false, lease_owner); },
            [this]() { return stats_provider_->sample().normalized_fv; },
            [this]() { return af_abort_req_.load(); },
            tpa_cfg);
        if (threePointLockSucceeded(res)) {
            const float best = std::max({res.fv0, res.fv_plus, res.fv_minus});
            last_best_fv_.store(best);
            const int cur_step = motor_->getCurrentStep();
            model.updateValidChannel(motor_->readZoomPosition(), cur_step, 30, 1.30f);
            Log::get("AF")->info("3-point fast sweep succeeded: step={}, fv={:.2f}", cur_step, best);
            persistFocusAndZoomState(current_zoom_mag_.load(), cur_step);
            finish();
            return;
        }
        Log::get("AF")->info("3-point fast sweep fell back to HillClimbingAf");
    }

    if (af_engine_) {
        actuator_adapter_.setLeaseOwner(lease_owner);
        af_engine_->setConfig(toAfAlgoConfig(cfg));
        if (post_zoom_fast) {
            af_engine_->setPostZoomTargetHint(motor_->getCurrentStep(), 120);
        } else {
            af_engine_->clearPostZoomTargetHint();
        }
        AfResult res = force_global ? af_engine_->runGlobalSweep() : af_engine_->runOneShot();
        last_best_fv_.store(af_engine_->getBestFv());
        const int cur_step = motor_->getCurrentStep();
        if (res.success) {
            model.updateValidChannel(motor_->readZoomPosition(), cur_step, 30, 1.30f);
            if (!af_abort_req_.load()) {
                persistFocusAndZoomState(current_zoom_mag_.load(), cur_step);
            }
        }
    }
    finish();
}

void SingleCamPipelineManager::motorWorkerLoop() {
    auto &model = M10ZoomTrackingModel::getInstance();
    uint64_t handled_seq = zoom_req_seq_.load(std::memory_order_acquire);

    while (running_.load()) {
        float target = 1.00f;
        uint64_t my_seq = handled_seq;
        {
            std::unique_lock<std::mutex> lock(zoom_mutex_);
            zoom_cv_.wait(lock, [this, &handled_seq]() {
                return !running_.load() || zoom_req_seq_.load(std::memory_order_acquire) != handled_seq;
            });
            if (!running_.load()) break;
            my_seq = zoom_req_seq_.load(std::memory_order_acquire);
            handled_seq = my_seq;
            target = target_zoom_mag_.load();
        }

        if (!motor_ || !motor_->isPositionValid()) {
            continue;
        }

        // Abort any running AF and wait for its thread before acquiring the motion lease
        abortAf();
        {
            std::lock_guard<std::mutex> lock(af_mutex_);
            if (af_thread_.joinable()) {
                af_thread_.join();
            }
        }

        MotionLeaseGuard lease(*motor_, "zoom_worker", 500);
        if (!lease.acquired()) {
            continue;
        }

        zooming_.store(true);
        const M10ServerConfig cfg = getServerConfig();
        motor_->setPsumMax(cfg.zoom_psum_max);

        const int cur_z_init = motor_->readZoomPosition();
        const int cur_f_init = motor_->getCurrentStep();
        const float active_alpha = model.lockDistanceChannel(cur_z_init, cur_f_init, 30, 1.30f);
        const int target_z = static_cast<int>(std::lround(model.zoomStepForMag(target)));

        while (running_.load()) {
            if (zoom_req_seq_.load(std::memory_order_acquire) != my_seq) {
                break;
            }
            const int cur_z = motor_->readZoomPosition();
            const int dz = target_z - cur_z;
            if (dz == 0) {
                break;
            }
            const int step_z = cur_z + std::clamp(dz, -16, 16);
            const int step_f = parfocal_track_enabled_.load()
                                   ? model.focusForZoomStep(step_z, active_alpha)
                                   : motor_->getCurrentStep();

            bool step_done = false;
            if (!motor_->streamStep(step_z, step_f, &step_done, "zoom_worker")) {
                break;
            }
            current_zoom_mag_.store(model.magForZoomStep(motor_->readZoomPosition()));
        }
        motor_->streamStop("zoom_worker");
        const float final_mag = model.magForZoomStep(motor_->readZoomPosition());
        const int final_focus = motor_->getCurrentStep();
        current_zoom_mag_.store(final_mag);
        zooming_.store(false);
        lease.release();
        Log::get("Zoom")->info("Optical zoom reached {:.2f}X (zoom_step={}, focus_step={})",
                               final_mag, motor_->readZoomPosition(), final_focus);
        persistFocusAndZoomState(final_mag, final_focus);

        if (zoom_req_seq_.load(std::memory_order_acquire) == my_seq && running_.load()) {
            const HillClimbingConfig af_cfg = getAfConfig();
            if (af_cfg.post_zoom_af_mode != "none") {
                std::lock_guard<std::mutex> lock(af_mutex_);
                if (!af_busy_.exchange(true)) {
                    post_zoom_af_pending_.store(true);
                    spawnAfThreadLocked(false, true);
                }
            }
        }
    }
}

void SingleCamPipelineManager::captureLoop() {
    VI_stream_context_t *vi = static_cast<VI_stream_context_t *>(vi_ctx_);
    uint64_t fps_frames = 0;
    auto fps_t0 = std::chrono::steady_clock::now();
    auto last_mjpeg_push = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);

    while (running_.load()) {
        VI_buffer_t *buf = drainLatestV4l2Buf(vi);
        if (!buf) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        frame_count_.fetch_add(1);
        fps_frames++;

        const M10ServerConfig cfg = getServerConfig();
        {
            std::lock_guard<std::mutex> lock(rtsp_enc_mutex_);
            if (rtsp_encoder_) {
                rtsp_encoder_->pushV4l2DmaBuf(buf->export_fd, cfg.camera_width, cfg.camera_height);
            }
        }

        bool need_snap = false;
        bool want_fullres = false;
        {
            std::lock_guard<std::mutex> lock(snap_mutex_);
            need_snap = snap_requested_;
            want_fullres = snap_fullres_;
        }

        const auto now_cap = std::chrono::steady_clock::now();
        const bool mjpeg_due = (mjpeg_client_count_.load() > 0) &&
                               (std::chrono::duration_cast<std::chrono::milliseconds>(now_cap - last_mjpeg_push).count() >= 66);
        if ((mjpeg_due || need_snap) && jpeg_hw_) {
            std::unique_lock<std::mutex> mlock(jpeg_mailbox_mutex_, std::try_to_lock);
            if (mlock.owns_lock()) {
                const bool use_fullres = need_snap && want_fullres;
                const int dst_w = use_fullres ? jpeg_hw_->fullres_w : jpeg_hw_->preview_w;
                const int dst_h = use_fullres ? jpeg_hw_->fullres_h : jpeg_hw_->preview_h;
                const int dst_hs = use_fullres ? jpeg_hw_->fullres_hs : jpeg_hw_->preview_hs;
                const int dst_vs = use_fullres ? jpeg_hw_->fullres_vs : jpeg_hw_->preview_vs;
                const int dst_fd = use_fullres ? jpeg_hw_->fullres_fd : jpeg_hw_->preview_fd;

                rga_buffer_t src = wrapbuffer_fd(buf->export_fd, cfg.camera_width, cfg.camera_height,
                                                 RK_FORMAT_YCbCr_420_SP, cfg.camera_width, cfg.camera_height);
                rga_buffer_t dst = wrapbuffer_fd(dst_fd, dst_w, dst_h,
                                                 RK_FORMAT_YCbCr_420_SP, dst_hs, dst_vs);
                IM_STATUS st = (cfg.camera_width == dst_w && cfg.camera_height == dst_h)
                                   ? imcopy(src, dst)
                                   : imresize(src, dst);
                if (st == IM_STATUS_SUCCESS) {
                    if (!use_fullres && mjpeg_due) {
                        last_mjpeg_push = now_cap;
                    }
                    jpeg_mailbox_fullres_ = use_fullres;
                    jpeg_mailbox_ready_ = true;
                    mlock.unlock();
                    jpeg_mailbox_cv_.notify_one();
                }
            }
        }

        VI_streama_queue_buf(vi, buf);

        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - fps_t0).count();
        if (dt >= 2.0) {
            capture_fps_.store(static_cast<double>(fps_frames) / dt);
            fps_frames = 0;
            fps_t0 = now;
        }
    }
}

void SingleCamPipelineManager::jpegWorkerLoop() {
    while (running_.load()) {
        bool fullres = false;
        std::vector<uint8_t> jpeg;
        {
            std::unique_lock<std::mutex> lock(jpeg_mailbox_mutex_);
            jpeg_mailbox_cv_.wait(lock, [this]() { return !running_.load() || jpeg_mailbox_ready_; });
            if (!running_.load()) break;
            fullres = jpeg_mailbox_fullres_;
            jpeg_mailbox_ready_ = false;

            if (jpeg_hw_) {
                const M10ServerConfig cfg = getServerConfig();
                const int w = fullres ? jpeg_hw_->fullres_w : jpeg_hw_->preview_w;
                const int h = fullres ? jpeg_hw_->fullres_h : jpeg_hw_->preview_h;
                const int hs = fullres ? jpeg_hw_->fullres_hs : jpeg_hw_->preview_hs;
                const int vs = fullres ? jpeg_hw_->fullres_vs : jpeg_hw_->preview_vs;
                encodeJpegSlot(nullptr, w, h, hs, vs, cfg.jpeg_quality, jpeg);
            }
        }

        if (jpeg.empty()) continue;

        {
            std::lock_guard<std::mutex> lock(snap_mutex_);
            if (snap_requested_ && (!snap_fullres_ || fullres)) {
                snap_buffer_ = jpeg;
                snap_ready_ = true;
                snap_requested_ = false;
                snap_cv_.notify_all();
            }
        }

        if (!fullres && mjpeg_client_count_.load() > 0) {
            std::lock_guard<std::mutex> lock(mjpeg_cb_mutex_);
            if (mjpeg_cb_) {
                mjpeg_cb_(jpeg);
            }
        }
    }
}

void SingleCamPipelineManager::registerMjpegCallback(MjpegCallback cb) {
    std::lock_guard<std::mutex> lock(mjpeg_cb_mutex_);
    mjpeg_cb_ = std::move(cb);
}

void SingleCamPipelineManager::setMjpegClientCount(int count) {
    mjpeg_client_count_.store(std::max(0, count));
}

bool SingleCamPipelineManager::captureJpegSnapshot(std::vector<uint8_t> &out_jpeg, bool fullres) {
    std::unique_lock<std::mutex> lock(snap_mutex_);
    snap_ready_ = false;
    snap_fullres_ = fullres;
    snap_requested_ = true;
    if (!snap_cv_.wait_for(lock, std::chrono::milliseconds(2000), [this]() { return snap_ready_ || !running_.load(); })) {
        snap_requested_ = false;
        return false;
    }
    if (!snap_ready_) return false;
    out_jpeg = std::move(snap_buffer_);
    snap_ready_ = false;
    return !out_jpeg.empty();
}

void SingleCamPipelineManager::updateAfConfig(const HillClimbingConfig &af_cfg) {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    af_cfg_ = af_cfg;
}

void SingleCamPipelineManager::updateServerConfig(const M10ServerConfig &srv_cfg) {
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_ = srv_cfg;
    }
    if (motor_ && motor_->isPositionValid()) {
        motor_->setPsumMax(srv_cfg.zoom_psum_max);
    }
}

HillClimbingConfig SingleCamPipelineManager::getAfConfig() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return af_cfg_;
}

M10ServerConfig SingleCamPipelineManager::getServerConfig() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return srv_cfg_;
}

bool SingleCamPipelineManager::reconfigureRtsp(const media::MppRtspConfig &new_cfg, std::string &err_msg) {
    M10ServerConfig cur_srv = getServerConfig();
    media::MppRtspConfig old_cfg;
    old_cfg.width = (cur_srv.rtsp_width > 0) ? cur_srv.rtsp_width : cur_srv.camera_width;
    old_cfg.height = (cur_srv.rtsp_height > 0) ? cur_srv.rtsp_height : cur_srv.camera_height;
    old_cfg.fps = cur_srv.rtsp_fps;
    old_cfg.gop = cur_srv.rtsp_gop;
    old_cfg.port = cur_srv.rtsp_port;
    old_cfg.mount_path = cur_srv.rtsp_path;
    old_cfg.codec = cur_srv.rtsp_codec;
    old_cfg.rc_mode = cur_srv.rtsp_rc_mode;
    old_cfg.bitrate_kbps = cur_srv.rtsp_bitrate_kbps;
    old_cfg.slice_split = cur_srv.rtsp_slice_split;
    old_cfg.slice_size_kb = cur_srv.rtsp_slice_size_kb;

    {
        std::lock_guard<std::mutex> lock(rtsp_enc_mutex_);
        if (rtsp_encoder_) {
            rtsp_encoder_->stop();
            rtsp_encoder_.reset();
        }

        auto next_enc = std::make_unique<media::MppRtspEncoder>(new_cfg);
        if (!next_enc->start()) {
            err_msg = "Failed to start MppRtspEncoder with new configuration";
            Log::get("RTSP")->warn("RTSP reconfigure failed ({}x{} {} {}kbps), rolling back to {}x{} {}",
                                   new_cfg.width, new_cfg.height, new_cfg.codec, new_cfg.bitrate_kbps,
                                   old_cfg.width, old_cfg.height, old_cfg.codec);
            auto rollback_enc = std::make_unique<media::MppRtspEncoder>(old_cfg);
            if (rollback_enc->start()) {
                rtsp_encoder_ = std::move(rollback_enc);
            } else {
                Log::get("RTSP")->warn("RTSP rollback also failed to start");
            }
            return false;
        }
        rtsp_encoder_ = std::move(next_enc);
    }

    HillClimbingConfig af_snapshot;
    M10ServerConfig srv_snapshot;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_.rtsp_width = new_cfg.width;
        srv_cfg_.rtsp_height = new_cfg.height;
        srv_cfg_.rtsp_port = new_cfg.port;
        srv_cfg_.rtsp_path = new_cfg.mount_path;
        srv_cfg_.rtsp_codec = new_cfg.codec;
        srv_cfg_.rtsp_rc_mode = new_cfg.rc_mode;
        srv_cfg_.rtsp_fps = new_cfg.fps;
        srv_cfg_.rtsp_gop = new_cfg.gop;
        srv_cfg_.rtsp_bitrate_kbps = new_cfg.bitrate_kbps;
        srv_cfg_.rtsp_slice_split = new_cfg.slice_split;
        srv_cfg_.rtsp_slice_size_kb = new_cfg.slice_size_kb;
        srv_snapshot = srv_cfg_;
        af_snapshot = af_cfg_;
    }

    if (!srv_snapshot.config_file_path.empty()) {
        if (!M10ConfigLoader::saveToFile(srv_snapshot.config_file_path, af_snapshot, srv_snapshot)) {
            Log::get("RTSP")->warn("RTSP reconfigured in memory, but failed to save {}", srv_snapshot.config_file_path);
        }
    }

    Log::get("RTSP")->info("RTSP reconfigured: {}x{} {} {} {}kbps {}fps gop={} port={} path={}",
                           new_cfg.width, new_cfg.height, new_cfg.codec, new_cfg.rc_mode,
                           new_cfg.bitrate_kbps, new_cfg.fps, new_cfg.gop, new_cfg.port, new_cfg.mount_path);
    return true;
}

int SingleCamPipelineManager::getRtspClientCount() const {
    std::lock_guard<std::mutex> lock(rtsp_enc_mutex_);
    return rtsp_encoder_ ? rtsp_encoder_->getClientCount() : 0;
}

bool SingleCamPipelineManager::isRtspRunning() const {
    std::lock_guard<std::mutex> lock(rtsp_enc_mutex_);
    return rtsp_encoder_ ? rtsp_encoder_->isRunning() : false;
}

void SingleCamPipelineManager::setRoiAeSync(bool enabled) {
    M10ServerConfig cfg;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_.roi_ae_sync = enabled;
        cfg = srv_cfg_;
    }
    if (aiq_ctx_) {
        if (enabled) {
            int cx = 0, cy = 0, sz = 0;
            getRoi(cx, cy, sz);
            const int half = sz / 2;
            const uint16_t win_x = static_cast<uint16_t>(clampEven(cx - half, 0, cfg.camera_width - sz));
            const uint16_t win_y = static_cast<uint16_t>(clampEven(cy - half, 0, cfg.camera_height - sz));
            RkaiqAfAdapter::updateAeWindow(aiq_ctx_, win_x, win_y, static_cast<uint16_t>(sz), static_cast<uint16_t>(sz));
        } else {
            RkaiqAfAdapter::updateAeWindow(aiq_ctx_, 0, 0,
                                           static_cast<uint16_t>(cfg.camera_width),
                                           static_cast<uint16_t>(cfg.camera_height));
        }
    }
    Log::get("ROI")->info("ROI AE sync {}", enabled ? "enabled (follow AF ROI)" : "disabled (full-frame AE)");
}

bool SingleCamPipelineManager::isRoiAeSyncEnabled() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return srv_cfg_.roi_ae_sync;
}

void SingleCamPipelineManager::setParfocalTrackEnabled(bool enabled) {
    parfocal_track_enabled_.store(enabled);
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    srv_cfg_.parfocal_track = enabled;
}

void SingleCamPipelineManager::persistFocusAndZoomState(float zoom_mag, int focus_step) {
    M10ServerConfig srv_snap;
    HillClimbingConfig af_snap;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_.last_zoom_mag = std::clamp(zoom_mag, srv_cfg_.min_zoom_mag, srv_cfg_.max_zoom_mag);
        srv_cfg_.last_focus_step = std::clamp(focus_step, srv_cfg_.min_focus_step, srv_cfg_.max_focus_step);
        srv_snap = srv_cfg_;
        af_snap = af_cfg_;
    }
    if (!srv_snap.config_file_path.empty()) {
        M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
    }
}

ExposureConfig SingleCamPipelineManager::getExposureConfig() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return srv_cfg_.exposure;
}

bool SingleCamPipelineManager::setExposureConfig(const ExposureConfig &cfg, std::string &err_msg) {
    std::lock_guard<std::mutex> lock(exposure_mutex_);
    return applyExposureConfigLocked(cfg, err_msg);
}

bool SingleCamPipelineManager::resetExposureConfig(std::string &err_msg) {
    std::lock_guard<std::mutex> lock(exposure_mutex_);
    return resetExposureConfigLocked(err_msg);
}

ExposureHwLimits SingleCamPipelineManager::getExposureHwLimits() const {
    std::lock_guard<std::mutex> lock(exposure_mutex_);
    if (!hw_limits_.from_hardware && isExposureRangeDefaultLocked()) {
        queryExposureHwLimitsLocked();
    }
    return hw_limits_;
}

ExposureLiveStatus SingleCamPipelineManager::getExposureLiveStatus() const {
    ExposureLiveStatus live;
    std::lock_guard<std::mutex> lock(exposure_mutex_);
    if (!aiq_ctx_) {
        return live;
    }
    Uapi_ExpQueryInfo_t info{};
    if (rk_aiq_user_api2_ae_queryExpResInfo(aiq_ctx_, &info) != XCAM_RETURN_NO_ERROR) {
        return live;
    }
    const RkAiqExpRealParam_t &p = info.LinAeInfo.LinearExp;
    live.valid = p.integration_time > 0.0f;
    live.exp_time_ms = p.integration_time * 1000.0f;
    live.analog_gain = (p.analog_gain > 0.0f) ? p.analog_gain : 1.0f;
    live.digital_gain = (p.digital_gain > 0.0f) ? p.digital_gain : 1.0f;
    live.isp_dgain = (p.isp_dgain > 0.0f) ? p.isp_dgain : 1.0f;
    live.total_gain = live.analog_gain * live.digital_gain * live.isp_dgain;
    live.mean_luma = info.LinAeInfo.MeanLuma;
    live.fps = info.Fps;
    live.converged = info.IsConverged;

    // Only refresh the hardware limits while the operator still uses the IQ
    // default range, otherwise LinAeRange already reports the narrowed values.
    if (!hw_limits_.from_hardware && isExposureRangeDefaultLocked()) {
        queryExposureHwLimitsLocked();
    }
    return live;
}

bool SingleCamPipelineManager::isExposureRangeDefaultLocked() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return srv_cfg_.exposure.mode == "auto" && !srv_cfg_.exposure.ae_range_custom;
}

bool SingleCamPipelineManager::queryExposureHwLimitsLocked() const {
    if (!aiq_ctx_) {
        return false;
    }
    const Aec_LinAeRange_t *range = nullptr;
    bool from_probe = true;
    Uapi_ExpQueryInfo_t info{};
    if (rk_aiq_user_api2_ae_queryExpResInfo(aiq_ctx_, &info) == XCAM_RETURN_NO_ERROR) {
        range = &info.LinAeInfo.LinAeRange;
    }
    if (!range || !(range->stExpTimeRange.Max > 0.0f) || !(range->stGainRange.Max > 0.0f)) {
        // AE has not produced a frame yet. Fall back to the result range carried
        // by the IQ default ExpSwAttr so boot-time checks still get sane limits;
        // from_hardware stays false so a later query can refresh them.
        if (!iq_baseline_ || !iq_baseline_->valid) {
            return false;
        }
        range = &iq_baseline_->attr.stAuto.LinAeRange;
        from_probe = false;
        if (!(range->stExpTimeRange.Max > 0.0f) || !(range->stGainRange.Max > 0.0f)) {
            return false;
        }
    }

    hw_limits_.min_time_ms = std::max(kExposureMinTimeMs, range->stExpTimeRange.Min * 1000.0f);
    hw_limits_.max_time_ms = std::min(kExposureMaxTimeMs, range->stExpTimeRange.Max * 1000.0f);
    if (hw_limits_.max_time_ms < hw_limits_.min_time_ms) {
        hw_limits_.max_time_ms = hw_limits_.min_time_ms;
    }
    hw_limits_.min_gain = std::max(kExposureMinGain, range->stGainRange.Min);
    hw_limits_.max_gain = std::max(hw_limits_.min_gain, range->stGainRange.Max);
    hw_limits_.from_hardware = from_probe;

    const Aec_AeRange_t &isp = range->stIspDGainRange;
    if (isp.Min > 0.0f && isp.Max >= isp.Min) {
        iq_isp_dgain_min_ = isp.Min;
        iq_isp_dgain_max_ = isp.Max;
    }
    Log::get("Exposure")->info("AE hardware limits: time=[{:.2f}, {:.2f}]ms gain=[{:.2f}, {:.2f}]x isp_dgain=[{:.2f}, {:.2f}] (probed={})",
                               hw_limits_.min_time_ms, hw_limits_.max_time_ms,
                               hw_limits_.min_gain, hw_limits_.max_gain,
                               iq_isp_dgain_min_, iq_isp_dgain_max_,
                               hw_limits_.from_hardware ? "yes" : "fallback");
    return true;
}

bool SingleCamPipelineManager::applyExposureConfigLocked(const ExposureConfig &cfg, std::string &err_msg) {
    if (!aiq_ctx_) {
        err_msg = "camera pipeline is not running";
        return false;
    }
    if (!hw_limits_.from_hardware && isExposureRangeDefaultLocked()) {
        queryExposureHwLimitsLocked();
    }

    const M10ServerConfig cur = getServerConfig();
    const int fps = (cur.rtsp_fps > 0) ? cur.rtsp_fps : 30;
    if (!validateExposureConfig(cfg, hw_limits_, fps, err_msg)) {
        return false;
    }

    // Read-Modify-Write: the IQ attributes (GridWeights, RawStatsMode, AE
    // speed, delays, iris ...) must survive untouched.
    Uapi_ExpSwAttrV2_t attr{};
    XCamReturn ret = rk_aiq_user_api2_ae_getExpSwAttr(aiq_ctx_, &attr);
    if (ret != XCAM_RETURN_NO_ERROR) {
        err_msg = "rk_aiq_user_api2_ae_getExpSwAttr failed";
        return false;
    }
    attr.sync.sync_mode = RK_AIQ_UAPI_MODE_SYNC;
    attr.Enable = 1;

    // Fixed frame rate: AE may never extend the exposure beyond one frame
    // period, otherwise the RTSP output would have to drop frames.
    attr.stAuto.stFrmRate.isFpsFix = true;
    if (!(attr.stAuto.stFrmRate.FpsValue > 0.0f)) {
        attr.stAuto.stFrmRate.FpsValue = static_cast<float>(fps);
    }

    if (cfg.mode == "auto") {
        attr.AecOpType = RK_AIQ_OP_MODE_AUTO;
        if (cfg.ae_range_custom) {
            attr.stAdvanced.SetAeRangeEn = true;
            Aec_LinAeRange_t &range = attr.stAdvanced.SetLinAeRange;
            range.stExpTimeRange.Min = cfg.ae_min_time_ms / 1000.0f;
            range.stExpTimeRange.Max = cfg.ae_max_time_ms / 1000.0f;
            range.stGainRange.Min = cfg.ae_min_gain;
            range.stGainRange.Max = cfg.ae_max_gain;
            if (!(range.stIspDGainRange.Min > 0.0f) ||
                range.stIspDGainRange.Max < range.stIspDGainRange.Min) {
                range.stIspDGainRange.Min = iq_isp_dgain_min_;
                range.stIspDGainRange.Max = iq_isp_dgain_max_;
            }
            if (iq_baseline_ && iq_baseline_->valid) {
                range.stPIrisRange = iq_baseline_->attr.stAdvanced.SetLinAeRange.stPIrisRange;
            }
            if (cfg.ae_max_time_ms < kExposureAntiFlickerTimeMs) {
                // 50 Hz anti-flicker would snap the shutter back to 10 ms
                // multiples and defeat the short-shutter upper bound.
                attr.stAuto.stAntiFlicker.enable = false;
            } else if (iq_baseline_ && iq_baseline_->valid) {
                attr.stAuto.stAntiFlicker = iq_baseline_->attr.stAuto.stAntiFlicker;
            }
        } else {
            attr.stAdvanced.SetAeRangeEn = false;
            if (iq_baseline_ && iq_baseline_->valid) {
                attr.stAuto.stAntiFlicker = iq_baseline_->attr.stAuto.stAntiFlicker;
                attr.stAdvanced.SetLinAeRange = iq_baseline_->attr.stAdvanced.SetLinAeRange;
            }
        }
    } else {
        attr.AecOpType = RK_AIQ_OP_MODE_MANUAL;
        attr.stManual.LinearAE.ManualTimeEn = true;
        attr.stManual.LinearAE.TimeValue = cfg.manual_time_ms / 1000.0f;
        attr.stManual.LinearAE.ManualGainEn = true;
        attr.stManual.LinearAE.GainValue = cfg.manual_gain;
        attr.stManual.LinearAE.ManualIspDgainEn = true;
        attr.stManual.LinearAE.IspDGainValue = kExposureUnityIspDgain;
    }

    ret = rk_aiq_user_api2_ae_setExpSwAttr(aiq_ctx_, attr);
    if (ret != XCAM_RETURN_NO_ERROR) {
        err_msg = "rk_aiq_user_api2_ae_setExpSwAttr failed";
        Log::get("Exposure")->warn("setExpSwAttr failed (ret={}) for mode={} range_custom={}",
                                   static_cast<int>(ret), cfg.mode, cfg.ae_range_custom);
        return false;
    }

    persistExposureConfigLocked(cfg);
    Log::get("Exposure")->info("Exposure applied: mode={} range_custom={} ae_time=[{:.2f}, {:.2f}]ms ae_gain=[{:.2f}, {:.2f}]x manual={:.2f}ms/{:.2f}x anti_flicker={}",
                               cfg.mode, cfg.ae_range_custom, cfg.ae_min_time_ms, cfg.ae_max_time_ms,
                               cfg.ae_min_gain, cfg.ae_max_gain, cfg.manual_time_ms, cfg.manual_gain,
                               attr.stAuto.stAntiFlicker.enable ? "on" : "off");
    return true;
}

bool SingleCamPipelineManager::resetExposureConfigLocked(std::string &err_msg) {
    if (!aiq_ctx_) {
        err_msg = "camera pipeline is not running";
        return false;
    }

    if (iq_baseline_ && iq_baseline_->valid) {
        Uapi_ExpSwAttrV2_t attr = iq_baseline_->attr;
        attr.sync.sync_mode = RK_AIQ_UAPI_MODE_SYNC;
        attr.Enable = 1;
        if (rk_aiq_user_api2_ae_setExpSwAttr(aiq_ctx_, attr) != XCAM_RETURN_NO_ERROR) {
            err_msg = "rk_aiq_user_api2_ae_setExpSwAttr failed";
            return false;
        }
        persistExposureConfigLocked(ExposureConfig{});
    } else {
        if (!applyExposureConfigLocked(ExposureConfig{}, err_msg)) {
            return false;
        }
    }
    Log::get("Exposure")->info("Exposure configuration restored to IQ defaults");
    return true;
}

void SingleCamPipelineManager::persistExposureConfigLocked(const ExposureConfig &cfg) {
    M10ServerConfig srv_snap;
    HillClimbingConfig af_snap;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_.exposure = cfg;
        srv_snap = srv_cfg_;
        af_snap = af_cfg_;
    }
    if (srv_snap.config_file_path.empty()) {
        return;
    }
    if (!M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap)) {
        Log::get("Exposure")->warn("Exposure applied in memory, but failed to save {}",
                                   srv_snap.config_file_path);
    }
}

} // namespace af
} // namespace rkdv
