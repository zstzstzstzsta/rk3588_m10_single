#include "singlecam_pipeline_manager.hpp"

#include "m10_af_core_adapters.hpp"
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

namespace rkdv {
namespace af {

namespace {

int clampEven(int v, int lo, int hi) {
    return std::clamp(v, lo, hi) & ~1;
}

} // namespace

SingleCamPipelineManager::SingleCamPipelineManager() = default;

SingleCamPipelineManager::~SingleCamPipelineManager() {
    stop();
}

bool SingleCamPipelineManager::init(const M10ServerConfig &srv_cfg,
                                    const HillClimbingConfig &af_cfg,
                                    M10LensMotor *motor,
                                    M10AfStatsProvider *stats_provider) {
    srv_cfg_ = srv_cfg;
    af_cfg_ = af_cfg;
    motor_ = motor;
    stats_provider_ = stats_provider;

    roi_cx_ = std::clamp(srv_cfg_.roi_cx, 0, srv_cfg_.camera_width);
    roi_cy_ = std::clamp(srv_cfg_.roi_cy, 0, srv_cfg_.camera_height);
    roi_size_ = std::clamp(srv_cfg_.roi_size, 32, std::min(srv_cfg_.camera_width, srv_cfg_.camera_height));

    current_zoom_mag_.store(srv_cfg_.min_zoom_mag);
    target_zoom_mag_.store(srv_cfg_.min_zoom_mag);

    if (stats_provider_) {
        stats_provider_->setRoi(roi_cx_, roi_cy_, roi_size_);
    }

    af_engine_ = std::make_unique<HillClimbingAf>();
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

bool SingleCamPipelineManager::start() {
    if (running_.load()) return true;

    M10ZoomTrackingModel::getInstance().load();

    // Single-camera RKAIQ initialization (NO setMulCamConc, NO /dev/video31)
    aiq_ctx_ = rk_aiq_uapi2_sysctl_init(srv_cfg_.sensor_name.c_str(), "/etc/iqfiles", nullptr, nullptr);
    if (!aiq_ctx_) {
        std::cerr << "[SingleCam] rk_aiq_uapi2_sysctl_init failed for " << srv_cfg_.sensor_name << "\n";
        return false;
    }
    if (rk_aiq_uapi2_sysctl_prepare(aiq_ctx_, srv_cfg_.camera_width, srv_cfg_.camera_height,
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
                                            static_cast<uint16_t>(srv_cfg_.camera_width),
                                            static_cast<uint16_t>(srv_cfg_.camera_height));
    if (stats_provider_) {
        stats_provider_->attachAiqContext(aiq_ctx_);
    }
    setRoi(roi_cx_, roi_cy_, roi_size_);

    // V4L2 4000x3000 NV12 stream
    VI_stream_context_t *vi = VI_stream_init(
        srv_cfg_.camera_device.c_str(), srv_cfg_.camera_width, srv_cfg_.camera_height, V4L2_PIX_FMT_NV12, true);
    if (!vi) {
        std::cerr << "[SingleCam] VI_stream_init failed on " << srv_cfg_.camera_device << "\n";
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
    rtsp_cfg.width = srv_cfg_.camera_width;
    rtsp_cfg.height = srv_cfg_.camera_height;
    rtsp_cfg.fps = srv_cfg_.rtsp_fps;
    rtsp_cfg.gop = srv_cfg_.rtsp_gop;
    rtsp_cfg.port = srv_cfg_.rtsp_port;
    rtsp_cfg.mount_path = srv_cfg_.rtsp_path;
    rtsp_cfg.codec = srv_cfg_.rtsp_codec;
    rtsp_cfg.rc_mode = srv_cfg_.rtsp_rc_mode;
    rtsp_cfg.bitrate_kbps = srv_cfg_.rtsp_bitrate_kbps;
    rtsp_cfg.slice_split = srv_cfg_.rtsp_slice_split;
    rtsp_cfg.slice_size_kb = srv_cfg_.rtsp_slice_size_kb;

    rtsp_encoder_ = std::make_unique<media::MppRtspEncoder>(rtsp_cfg);
    if (!rtsp_encoder_->start()) {
        std::cerr << "[SingleCam] Warning: MppRtspEncoder failed to start\n";
    }

    running_.store(true);
    capture_thread_ = std::thread(&SingleCamPipelineManager::captureLoop, this);
    motor_thread_ = std::thread(&SingleCamPipelineManager::motorWorkerLoop, this);

    // Async startup homing to wide optical origin (zoom=-399, focus=-715)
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
    snap_cv_.notify_all();

    if (capture_thread_.joinable()) capture_thread_.join();
    if (motor_thread_.joinable()) motor_thread_.join();
    if (home_thread_.joinable()) home_thread_.join();
    if (af_thread_.joinable()) af_thread_.join();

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
    bool ok = motor_->isPositionValid();
    if (!ok) {
        ok = motor_->init(true);
    } else {
        ok = motor_->home();
    }
    if (ok) {
        motor_->setPsumMax(srv_cfg_.zoom_psum_max);
        ok = motor_->setZoomFocusPosition(-399, -715);
    }
    if (ok) {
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
    if (!std::isfinite(mag) || mag < srv_cfg_.min_zoom_mag || mag > srv_cfg_.max_zoom_mag) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(zoom_mutex_);
        target_zoom_mag_.store(mag);
        zoom_req_pending_ = true;
    }
    zoom_cv_.notify_one();
    return true;
}

bool SingleCamPipelineManager::setRoi(int cx, int cy, int size) {
    const int w = srv_cfg_.camera_width;
    const int h = srv_cfg_.camera_height;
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

bool SingleCamPipelineManager::triggerAf(bool force_global) {
    if (af_busy_.exchange(true)) {
        return false;
    }
    if (af_thread_.joinable()) {
        af_thread_.join();
    }
    af_abort_req_.store(false);
    af_thread_ = std::thread(&SingleCamPipelineManager::runAfTask, this, force_global, false);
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
    auto finish = [this]() {
        post_zoom_af_pending_.store(false);
        af_busy_.store(false);
    };

    if (!motor_ || !motor_->isPositionValid() || !stats_provider_) {
        finish();
        return;
    }

    MotionLeaseGuard lease(*motor_, post_zoom_fast ? "post_zoom_af" : "af_task", 500);
    if (!lease.acquired()) {
        finish();
        return;
    }

    HillClimbingConfig cfg = getAfConfig();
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
            [this](int step) { return motor_->moveTo(step, false); },
            [this]() { return stats_provider_->sample().normalized_fv; },
            [this]() { return af_abort_req_.load(); },
            tpa_cfg);
        if (threePointLockSucceeded(res)) {
            const float best = std::max({res.fv0, res.fv_plus, res.fv_minus});
            last_best_fv_.store(best);
            finish();
            return;
        }
    }

    if (af_engine_) {
        M10FocusActuatorAdapter actuator(motor_);
        M10FocusStatsProviderAdapter stats_adapter([this]() { return stats_provider_->sample(); });
        af_engine_->setConfig(toAfAlgoConfig(cfg));
        af_engine_->attachActuator(&actuator);
        af_engine_->setStatsProvider(&stats_adapter);
        if (force_global) {
            af_engine_->runGlobalSweep();
        } else {
            af_engine_->runOneShot();
        }
        last_best_fv_.store(af_engine_->getBestFv());
    }
    finish();
}

void SingleCamPipelineManager::motorWorkerLoop() {
    auto &model = M10ZoomTrackingModel::getInstance();

    while (running_.load()) {
        float target = 1.00f;
        {
            std::unique_lock<std::mutex> lock(zoom_mutex_);
            zoom_cv_.wait(lock, [this]() { return !running_.load() || zoom_req_pending_; });
            if (!running_.load()) break;
            zoom_req_pending_ = false;
            target = target_zoom_mag_.load();
        }

        if (!motor_ || !motor_->isPositionValid()) {
            continue;
        }

        zooming_.store(true);
        motor_->setPsumMax(srv_cfg_.zoom_psum_max);

        const int target_z = static_cast<int>(std::lround(model.zoomStepForMag(target)));
        const int target_f = parfocal_track_enabled_.load()
                                 ? model.focusForZoomStep(target_z, 0.0f)
                                 : motor_->getCurrentStep();

        bool reached = false;
        while (running_.load() && !reached) {
            if (zoom_req_pending_) {
                break;
            }
            if (!motor_->streamStep(target_z, target_f, &reached)) {
                break;
            }
            const int cur_z = motor_->readZoomPosition();
            current_zoom_mag_.store(model.magForZoomStep(cur_z));
        }
        motor_->streamStop();
        current_zoom_mag_.store(model.magForZoomStep(motor_->readZoomPosition()));
        zooming_.store(false);

        if (!zoom_req_pending_ && running_.load()) {
            const HillClimbingConfig cfg = getAfConfig();
            if (cfg.post_zoom_af_mode != "none" && !af_busy_.exchange(true)) {
                post_zoom_af_pending_.store(true);
                if (af_thread_.joinable()) af_thread_.join();
                af_thread_ = std::thread(&SingleCamPipelineManager::runAfTask, this, false, true);
            }
        }
    }
}

void SingleCamPipelineManager::captureLoop() {
    VI_stream_context_t *vi = static_cast<VI_stream_context_t *>(vi_ctx_);
    uint64_t fps_frames = 0;
    auto fps_t0 = std::chrono::steady_clock::now();

    while (running_.load()) {
        VI_buffer_t *buf = VI_streama_dequeue_buf(vi);
        if (!buf) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }

        frame_count_.fetch_add(1);
        fps_frames++;

        if (rtsp_encoder_) {
            rtsp_encoder_->pushV4l2DmaBuf(buf->export_fd, srv_cfg_.camera_width, srv_cfg_.camera_height);
        }

        bool need_snap = false;
        bool fullres = false;
        {
            std::lock_guard<std::mutex> lock(snap_mutex_);
            need_snap = snap_requested_;
            fullres = snap_fullres_;
        }

        const bool need_mjpeg = (mjpeg_client_count_.load() > 0);
        if (need_mjpeg || need_snap) {
            const int dst_w = fullres ? srv_cfg_.camera_width : srv_cfg_.preview_width;
            const int dst_h = fullres ? srv_cfg_.camera_height : srv_cfg_.preview_height;
            std::vector<uint8_t> jpeg;
            if (encodeJpegFromFd(buf->export_fd, srv_cfg_.camera_width, srv_cfg_.camera_height,
                                 dst_w, dst_h, srv_cfg_.jpeg_quality, jpeg)) {
                if (need_snap) {
                    std::lock_guard<std::mutex> lock(snap_mutex_);
                    snap_buffer_ = jpeg;
                    snap_ready_ = true;
                    snap_requested_ = false;
                    snap_cv_.notify_all();
                }
                if (need_mjpeg && !fullres) {
                    std::lock_guard<std::mutex> lock(mjpeg_cb_mutex_);
                    if (mjpeg_cb_) {
                        mjpeg_cb_(jpeg);
                    }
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

bool SingleCamPipelineManager::encodeJpegFromFd(int src_fd, int src_w, int src_h,
                                                int dst_w, int dst_h, int quality,
                                                std::vector<uint8_t> &out_jpeg) {
    const int hs = media::align16(dst_w);
    const int vs = media::align16(dst_h);
    const size_t buf_bytes = media::nv12AlignedBufferSize(dst_w, dst_h);

    MppBufferGroup grp = nullptr;
    MppBuffer dst_buf = nullptr;
    MppCtx ctx = nullptr;
    MppApi *mpi = nullptr;
    bool ok = false;

    do {
        if (mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM) != MPP_OK || !grp) break;
        if (mpp_buffer_get(grp, &dst_buf, buf_bytes) != MPP_OK || !dst_buf) break;
        const int dst_fd = mpp_buffer_get_fd(dst_buf);
        if (dst_fd < 0) break;

        rga_buffer_t src = wrapbuffer_fd(src_fd, src_w, src_h, RK_FORMAT_YCbCr_420_SP, src_w, src_h);
        rga_buffer_t dst = wrapbuffer_fd(dst_fd, dst_w, dst_h, RK_FORMAT_YCbCr_420_SP, hs, vs);
        IM_STATUS st = (src_w == dst_w && src_h == dst_h)
                           ? imcopy(src, dst)
                           : imresize(src, dst);
        if (st != IM_STATUS_SUCCESS) break;

        if (mpp_create(&ctx, &mpi) != MPP_OK || !ctx || !mpi) break;
        if (mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingMJPEG) != MPP_OK) break;

        MppEncCfg cfg = nullptr;
        mpp_enc_cfg_init(&cfg);
        mpp_enc_cfg_set_s32(cfg, "prep:width", dst_w);
        mpp_enc_cfg_set_s32(cfg, "prep:height", dst_h);
        mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", hs);
        mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", vs);
        mpp_enc_cfg_set_s32(cfg, "prep:format", MPP_FMT_YUV420SP);
        mpp_enc_cfg_set_s32(cfg, "jpeg:q_factor", std::clamp(quality, 10, 99));
        MPP_RET ret = mpi->control(ctx, MPP_ENC_SET_CFG, cfg);
        mpp_enc_cfg_deinit(cfg);
        if (ret != MPP_OK) break;

        MppFrame frame = nullptr;
        mpp_frame_init(&frame);
        mpp_frame_set_buffer(frame, dst_buf);
        mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
        mpp_frame_set_width(frame, dst_w);
        mpp_frame_set_height(frame, dst_h);
        mpp_frame_set_hor_stride(frame, hs);
        mpp_frame_set_ver_stride(frame, vs);
        mpp_frame_set_eos(frame, 1);

        if (mpi->encode_put_frame(ctx, frame) == MPP_OK) {
            MppPacket pkt = nullptr;
            if (mpi->encode_get_packet(ctx, &pkt) == MPP_OK && pkt) {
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
    } while (false);

    if (ctx) mpp_destroy(ctx);
    if (dst_buf) mpp_buffer_put(dst_buf);
    if (grp) mpp_buffer_group_put(grp);
    return ok;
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
    if (!snap_cv_.wait_for(lock, std::chrono::milliseconds(1500), [this]() { return snap_ready_ || !running_.load(); })) {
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

HillClimbingConfig SingleCamPipelineManager::getAfConfig() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return af_cfg_;
}

} // namespace af
} // namespace rkdv
