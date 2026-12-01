#include "singlecam_pipeline_manager.hpp"

#include "mpp_rtsp_encoder.hpp"
#include "mpp_rtsp_packetizer.hpp"
#include "rkaiq_af_adapter.hpp"
#include "stream_video_out.h"
#include "three_point_apex_af.hpp"

#include <rk_aiq_user_api2_sysctl.h>
#include <im2d.h>
#include <rga.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_venc_cmd.h>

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

struct SingleCamPipelineManager::JpegHwState {
    MppCtx ctx{nullptr};
    MppApi *mpi{nullptr};
    MppBufferGroup grp{nullptr};

    MppBuffer preview_buf{nullptr};
    int preview_fd{-1};
    int preview_w{0};
    int preview_h{0};
    int preview_hs{0};
    int preview_vs{0};

    MppBuffer fullres_buf{nullptr};
    int fullres_fd{-1};
    int fullres_w{0};
    int fullres_h{0};
    int fullres_hs{0};
    int fullres_vs{0};

    int configured_w{0};
    int configured_h{0};
    int configured_quality{75};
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

    current_zoom_mag_.store(srv_cfg.min_zoom_mag);
    target_zoom_mag_.store(srv_cfg.min_zoom_mag);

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
        [this]() { return triggerAf(false); },
        []() {},
        [this]() { return af_busy_.load() || zooming_.load() || post_zoom_af_pending_.load(); },
        [this]() { return getAfState(); },
        [this]() { return af_engine_ ? af_engine_->isLastSearchGlobal() : false; },
        [this]() { return af_engine_ ? af_engine_->isLastSearchLowConfidence() : false; },
        [this]() { return motor_ && motor_->isPositionValid(); });

    caf_service_.setTeleActiveCheck([]() { return true; });
    caf_service_.setZoomAnimatingCheck([this]() { return zooming_.load() || post_zoom_af_pending_.load(); });
    caf_service_.setZoomMagGetter([this]() { return current_zoom_mag_.load(); });
    caf_service_.setBestFvGetter([this]() { return last_best_fv_.load(); });

    return true;
}

bool SingleCamPipelineManager::initPersistentJpegEncoder() {
    jpeg_hw_ = std::make_unique<JpegHwState>();
    const M10ServerConfig cfg = getServerConfig();

    jpeg_hw_->preview_w = cfg.preview_width;
    jpeg_hw_->preview_h = cfg.preview_height;
    jpeg_hw_->preview_hs = media::align16(cfg.preview_width);
    jpeg_hw_->preview_vs = media::align16(cfg.preview_height);

    jpeg_hw_->fullres_w = cfg.camera_width;
    jpeg_hw_->fullres_h = cfg.camera_height;
    jpeg_hw_->fullres_hs = media::align16(cfg.camera_width);
    jpeg_hw_->fullres_vs = media::align16(cfg.camera_height);
    jpeg_hw_->configured_w = jpeg_hw_->preview_w;
    jpeg_hw_->configured_h = jpeg_hw_->preview_h;
    jpeg_hw_->configured_quality = std::clamp(cfg.jpeg_quality, 10, 99);

    if (mpp_buffer_group_get_internal(&jpeg_hw_->grp, MPP_BUFFER_TYPE_DRM) != MPP_OK || !jpeg_hw_->grp) {
        std::cerr << "[SingleCam] Persistent JPEG buffer group init failed\n";
        deinitPersistentJpegEncoder();
        return false;
    }

    const size_t prev_bytes = media::nv12AlignedBufferSize(jpeg_hw_->preview_w, jpeg_hw_->preview_h);
    if (mpp_buffer_get(jpeg_hw_->grp, &jpeg_hw_->preview_buf, prev_bytes) != MPP_OK || !jpeg_hw_->preview_buf) {
        std::cerr << "[SingleCam] Persistent preview JPEG buffer alloc failed\n";
        deinitPersistentJpegEncoder();
        return false;
    }
    jpeg_hw_->preview_fd = mpp_buffer_get_fd(jpeg_hw_->preview_buf);

    const size_t full_bytes = media::nv12AlignedBufferSize(jpeg_hw_->fullres_w, jpeg_hw_->fullres_h);
    if (mpp_buffer_get(jpeg_hw_->grp, &jpeg_hw_->fullres_buf, full_bytes) != MPP_OK || !jpeg_hw_->fullres_buf) {
        std::cerr << "[SingleCam] Persistent fullres JPEG buffer alloc failed\n";
        deinitPersistentJpegEncoder();
        return false;
    }
    jpeg_hw_->fullres_fd = mpp_buffer_get_fd(jpeg_hw_->fullres_buf);

    if (mpp_create(&jpeg_hw_->ctx, &jpeg_hw_->mpi) != MPP_OK || !jpeg_hw_->ctx || !jpeg_hw_->mpi) {
        std::cerr << "[SingleCam] Persistent JPEG mpp_create failed\n";
        deinitPersistentJpegEncoder();
        return false;
    }
    if (mpp_init(jpeg_hw_->ctx, MPP_CTX_ENC, MPP_VIDEO_CodingMJPEG) != MPP_OK) {
        std::cerr << "[SingleCam] Persistent JPEG mpp_init failed\n";
        deinitPersistentJpegEncoder();
        return false;
    }

    MppEncCfg enc_cfg = nullptr;
    mpp_enc_cfg_init(&enc_cfg);
    mpp_enc_cfg_set_s32(enc_cfg, "prep:width", jpeg_hw_->preview_w);
    mpp_enc_cfg_set_s32(enc_cfg, "prep:height", jpeg_hw_->preview_h);
    mpp_enc_cfg_set_s32(enc_cfg, "prep:hor_stride", jpeg_hw_->preview_hs);
    mpp_enc_cfg_set_s32(enc_cfg, "prep:ver_stride", jpeg_hw_->preview_vs);
    mpp_enc_cfg_set_s32(enc_cfg, "prep:format", MPP_FMT_YUV420SP);
    mpp_enc_cfg_set_s32(enc_cfg, "jpeg:q_factor", jpeg_hw_->configured_quality);
    MPP_RET ret = jpeg_hw_->mpi->control(jpeg_hw_->ctx, MPP_ENC_SET_CFG, enc_cfg);
    mpp_enc_cfg_deinit(enc_cfg);
    if (ret != MPP_OK) {
        std::cerr << "[SingleCam] Persistent JPEG MPP_ENC_SET_CFG failed: " << ret << "\n";
        deinitPersistentJpegEncoder();
        return false;
    }
    return true;
}

void SingleCamPipelineManager::deinitPersistentJpegEncoder() {
    if (!jpeg_hw_) return;
    if (jpeg_hw_->ctx) {
        if (jpeg_hw_->mpi) {
            jpeg_hw_->mpi->reset(jpeg_hw_->ctx);
        }
        mpp_destroy(jpeg_hw_->ctx);
        jpeg_hw_->ctx = nullptr;
        jpeg_hw_->mpi = nullptr;
    }
    if (jpeg_hw_->preview_buf) {
        mpp_buffer_put(jpeg_hw_->preview_buf);
        jpeg_hw_->preview_buf = nullptr;
    }
    if (jpeg_hw_->fullres_buf) {
        mpp_buffer_put(jpeg_hw_->fullres_buf);
        jpeg_hw_->fullres_buf = nullptr;
    }
    if (jpeg_hw_->grp) {
        mpp_buffer_group_put(jpeg_hw_->grp);
        jpeg_hw_->grp = nullptr;
    }
    jpeg_hw_.reset();
}

bool SingleCamPipelineManager::encodeJpegSlot(void *mpp_buf_ptr, int w, int h, int hs, int vs,
                                              int quality, std::vector<uint8_t> &out_jpeg) {
    if (!jpeg_hw_ || !jpeg_hw_->ctx || !jpeg_hw_->mpi || !mpp_buf_ptr) {
        return false;
    }
    MppBuffer mpp_buf = static_cast<MppBuffer>(mpp_buf_ptr);
    const int clean_q = std::clamp(quality, 10, 99);

    if (jpeg_hw_->configured_w != w || jpeg_hw_->configured_h != h || jpeg_hw_->configured_quality != clean_q) {
        MppEncCfg enc_cfg = nullptr;
        mpp_enc_cfg_init(&enc_cfg);
        mpp_enc_cfg_set_s32(enc_cfg, "prep:width", w);
        mpp_enc_cfg_set_s32(enc_cfg, "prep:height", h);
        mpp_enc_cfg_set_s32(enc_cfg, "prep:hor_stride", hs);
        mpp_enc_cfg_set_s32(enc_cfg, "prep:ver_stride", vs);
        mpp_enc_cfg_set_s32(enc_cfg, "prep:format", MPP_FMT_YUV420SP);
        mpp_enc_cfg_set_s32(enc_cfg, "jpeg:q_factor", clean_q);
        MPP_RET cfg_ret = jpeg_hw_->mpi->control(jpeg_hw_->ctx, MPP_ENC_SET_CFG, enc_cfg);
        mpp_enc_cfg_deinit(enc_cfg);
        if (cfg_ret != MPP_OK) return false;
        jpeg_hw_->configured_w = w;
        jpeg_hw_->configured_h = h;
        jpeg_hw_->configured_quality = clean_q;
    }

    MppFrame frame = nullptr;
    mpp_frame_init(&frame);
    mpp_frame_set_buffer(frame, mpp_buf);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(frame, w);
    mpp_frame_set_height(frame, h);
    mpp_frame_set_hor_stride(frame, hs);
    mpp_frame_set_ver_stride(frame, vs);
    mpp_frame_set_eos(frame, 0);

    bool ok = false;
    if (jpeg_hw_->mpi->encode_put_frame(jpeg_hw_->ctx, frame) == MPP_OK) {
        MppPacket pkt = nullptr;
        if (jpeg_hw_->mpi->encode_get_packet(jpeg_hw_->ctx, &pkt) == MPP_OK && pkt) {
            const uint8_t *ptr = static_cast<const uint8_t *>(mpp_packet_get_pos(pkt));
            const size_t len = mpp_packet_get_length(pkt);
            if (ptr && len > 0) {
                out_jpeg.assign(ptr, ptr + len);
                ok = true;
            }
            mpp_packet_deinit(&pkt);
        }
    }
    mpp_frame_deinit(&frame);
    return ok;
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

    RkaiqAfAdapter::configureHardwareAfStats(aiq_ctx_,
                                            static_cast<uint16_t>(cfg.camera_width),
                                            static_cast<uint16_t>(cfg.camera_height));
    if (stats_provider_) {
        stats_provider_->attachAiqContext(aiq_ctx_);
    }
    setRoi(roi_cx_, roi_cy_, roi_size_);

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

    media::MppRtspConfig rtsp_cfg;
    rtsp_cfg.width = cfg.camera_width;
    rtsp_cfg.height = cfg.camera_height;
    rtsp_cfg.fps = cfg.rtsp_fps;
    rtsp_cfg.gop = cfg.rtsp_gop;
    rtsp_cfg.port = cfg.rtsp_port;
    rtsp_cfg.mount_path = cfg.rtsp_path;
    rtsp_cfg.codec = cfg.rtsp_codec;
    rtsp_cfg.rc_mode = cfg.rtsp_rc_mode;
    rtsp_cfg.bitrate_kbps = cfg.rtsp_bitrate_kbps;
    rtsp_cfg.slice_split = cfg.rtsp_slice_split;
    rtsp_cfg.slice_size_kb = cfg.rtsp_slice_size_kb;

    rtsp_encoder_ = std::make_unique<media::MppRtspEncoder>(rtsp_cfg);
    if (!rtsp_encoder_->start()) {
        std::cerr << "[SingleCam] Warning: MppRtspEncoder failed to start\n";
    }

    initPersistentJpegEncoder();

    running_.store(true);
    capture_thread_ = std::thread(&SingleCamPipelineManager::captureLoop, this);
    jpeg_thread_ = std::thread(&SingleCamPipelineManager::jpegWorkerLoop, this);
    motor_thread_ = std::thread(&SingleCamPipelineManager::motorWorkerLoop, this);

    triggerHome();
    caf_service_.start();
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

    if (rtsp_encoder_) {
        rtsp_encoder_->stop();
        rtsp_encoder_.reset();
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
}

bool SingleCamPipelineManager::triggerHome() {
    if (home_state_.load() == static_cast<int>(HomeState::HOMING)) {
        return false;
    }
    if (home_thread_.joinable()) {
        home_thread_.join();
    }
    home_state_.store(static_cast<int>(HomeState::HOMING));
    home_thread_ = std::thread(&SingleCamPipelineManager::runHomeSequence, this);
    return true;
}

void SingleCamPipelineManager::runHomeSequence() {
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
    if (ok) {
        const M10ServerConfig cfg = getServerConfig();
        motor_->setPsumMax(cfg.zoom_psum_max);
        motor_->setDistanceCurve(cfg.distance_curve, "home_task");
        ok = motor_->setZoomFocusPosition(-399, -715, "home_task");
    }
    if (ok) {
        M10ZoomTrackingModel::getInstance().resetPersistentChannel();
        current_zoom_mag_.store(1.00f);
        target_zoom_mag_.store(1.00f);
        home_state_.store(static_cast<int>(HomeState::READY));
        std::cout << "[SingleCam] Async homing completed: zoom=-399, focus=-715 (1.00X)\n";
    } else {
        home_state_.store(static_cast<int>(HomeState::FAILED));
        std::cerr << "[SingleCam] Async homing FAILED\n";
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
        RkaiqAfAdapter::updateAeWindow(aiq_ctx_, win_x, win_y, win_w, win_h);
    }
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
        tpa_cfg.backlash_steps = cfg.backlash_steps;
        tpa_cfg.delta_steps = std::max(8, cfg.two_stage_fine_step * 4);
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
            model.updateValidChannel(motor_->readZoomPosition(), motor_->getCurrentStep(), 30, 1.30f);
            finish();
            return;
        }
    }

    if (af_engine_) {
        actuator_adapter_.setLeaseOwner(lease_owner);
        af_engine_->setConfig(toAfAlgoConfig(cfg));
        AfResult res = force_global ? af_engine_->runGlobalSweep() : af_engine_->runOneShot();
        last_best_fv_.store(af_engine_->getBestFv());
        if (res.success) {
            model.updateValidChannel(motor_->readZoomPosition(), motor_->getCurrentStep(), 30, 1.30f);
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
        current_zoom_mag_.store(model.magForZoomStep(motor_->readZoomPosition()));
        zooming_.store(false);
        lease.release();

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

    while (running_.load()) {
        VI_buffer_t *buf = drainLatestV4l2Buf(vi);
        if (!buf) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        frame_count_.fetch_add(1);
        fps_frames++;

        const M10ServerConfig cfg = getServerConfig();
        if (rtsp_encoder_) {
            rtsp_encoder_->pushV4l2DmaBuf(buf->export_fd, cfg.camera_width, cfg.camera_height);
        }

        bool need_snap = false;
        bool want_fullres = false;
        {
            std::lock_guard<std::mutex> lock(snap_mutex_);
            need_snap = snap_requested_;
            want_fullres = snap_fullres_;
        }

        const bool need_mjpeg = (mjpeg_client_count_.load() > 0);
        if ((need_mjpeg || need_snap) && jpeg_hw_) {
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
                MppBuffer buf = fullres ? jpeg_hw_->fullres_buf : jpeg_hw_->preview_buf;
                const int w = fullres ? jpeg_hw_->fullres_w : jpeg_hw_->preview_w;
                const int h = fullres ? jpeg_hw_->fullres_h : jpeg_hw_->preview_h;
                const int hs = fullres ? jpeg_hw_->fullres_hs : jpeg_hw_->preview_hs;
                const int vs = fullres ? jpeg_hw_->fullres_vs : jpeg_hw_->preview_vs;
                encodeJpegSlot(buf, w, h, hs, vs, cfg.jpeg_quality, jpeg);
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

} // namespace af
} // namespace rkdv
