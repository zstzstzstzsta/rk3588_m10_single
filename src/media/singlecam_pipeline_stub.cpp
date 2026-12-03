#include "singlecam_pipeline_manager.hpp"

#include "mpp_rtsp_packetizer.hpp"
#include "rkaiq_af_adapter.hpp"

#include <algorithm>
#include <cmath>

namespace rkdv {
namespace af {

namespace {
int clampEven(int v, int lo, int hi) {
    return std::clamp(v, lo, hi) & ~1;
}
} // namespace

SingleCamPipelineManager::SingleCamPipelineManager() = default;
SingleCamPipelineManager::~SingleCamPipelineManager() { stop(); }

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
    return true;
}

bool SingleCamPipelineManager::start() {
    running_.store(true);
    home_state_.store(static_cast<int>(HomeState::READY));
    return true;
}

void SingleCamPipelineManager::stop() {
    running_.store(false);
}

bool SingleCamPipelineManager::triggerHome(bool restore_saved) {
    home_state_.store(static_cast<int>(HomeState::READY));
    if (restore_saved) {
        const M10ServerConfig cfg = getServerConfig();
        current_zoom_mag_.store(cfg.last_zoom_mag);
        target_zoom_mag_.store(cfg.last_zoom_mag);
    } else {
        current_zoom_mag_.store(1.00f);
        target_zoom_mag_.store(1.00f);
        persistFocusAndZoomState(1.00f, kDefaultHomeFocusStep);
    }
    return true;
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
    target_zoom_mag_.store(mag);
    current_zoom_mag_.store(mag);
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

    const uint16_t win_x = static_cast<uint16_t>(clampEven(clamped_cx - half, 0, w - clamped_size));
    const uint16_t win_y = static_cast<uint16_t>(clampEven(clamped_cy - half, 0, h - clamped_size));
    const uint16_t win_w = static_cast<uint16_t>(clamped_size);
    const uint16_t win_h = static_cast<uint16_t>(clamped_size);
    RkaiqAfAdapter::updateRoiWindow(nullptr, win_x, win_y, win_w, win_h);
    if (cfg.roi_ae_sync) {
        RkaiqAfAdapter::updateAeWindow(nullptr, win_x, win_y, win_w, win_h);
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
    (void)force_global;
    return true;
}

void SingleCamPipelineManager::abortAf() {}

AfState SingleCamPipelineManager::getAfState() const {
    return AfState::IDLE;
}

void SingleCamPipelineManager::registerMjpegCallback(MjpegCallback cb) {
    std::lock_guard<std::mutex> lock(mjpeg_cb_mutex_);
    mjpeg_cb_ = std::move(cb);
}

void SingleCamPipelineManager::setMjpegClientCount(int count) {
    mjpeg_client_count_.store(std::max(0, count));
}

bool SingleCamPipelineManager::captureJpegSnapshot(std::vector<uint8_t> &out_jpeg, bool fullres) {
    (void)out_jpeg;
    (void)fullres;
    return false;
}

void SingleCamPipelineManager::updateAfConfig(const HillClimbingConfig &af_cfg) {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    af_cfg_ = af_cfg;
}

void SingleCamPipelineManager::updateServerConfig(const M10ServerConfig &srv_cfg) {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    srv_cfg_ = srv_cfg;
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
    (void)err_msg;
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
        M10ConfigLoader::saveToFile(srv_snapshot.config_file_path, af_snapshot, srv_snapshot);
    }
    return true;
}

int SingleCamPipelineManager::getRtspClientCount() const {
    return 0;
}

bool SingleCamPipelineManager::isRtspRunning() const {
    return running_.load();
}

void SingleCamPipelineManager::setRoiAeSync(bool enabled) {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    srv_cfg_.roi_ae_sync = enabled;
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
    return hw_limits_;
}

ExposureLiveStatus SingleCamPipelineManager::getExposureLiveStatus() const {
    ExposureLiveStatus live;
    std::lock_guard<std::mutex> lock(exposure_mutex_);
    const M10ServerConfig cfg = getServerConfig();
    live.valid = true;
    live.fps = static_cast<float>((cfg.rtsp_fps > 0) ? cfg.rtsp_fps : 30);
    if (cfg.exposure.mode == "manual") {
        live.exp_time_ms = cfg.exposure.manual_time_ms;
        live.analog_gain = cfg.exposure.manual_gain;
    } else {
        live.exp_time_ms = cfg.exposure.ae_max_time_ms;
        live.analog_gain = cfg.exposure.ae_min_gain;
    }
    live.digital_gain = 1.0f;
    live.isp_dgain = kExposureUnityIspDgain;
    live.total_gain = live.analog_gain * live.digital_gain * live.isp_dgain;
    live.mean_luma = 60.0f;
    live.converged = true;
    return live;
}

bool SingleCamPipelineManager::applyExposureConfigLocked(const ExposureConfig &cfg, std::string &err_msg) {
    const M10ServerConfig cur = getServerConfig();
    const int fps = (cur.rtsp_fps > 0) ? cur.rtsp_fps : 30;
    if (!validateExposureConfig(cfg, hw_limits_, fps, err_msg)) {
        return false;
    }
    M10ServerConfig srv_snap;
    HillClimbingConfig af_snap;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        srv_cfg_.exposure = cfg;
        srv_snap = srv_cfg_;
        af_snap = af_cfg_;
    }
    if (!srv_snap.config_file_path.empty()) {
        M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
    }
    return true;
}

bool SingleCamPipelineManager::resetExposureConfigLocked(std::string &err_msg) {
    return applyExposureConfigLocked(ExposureConfig{}, err_msg);
}

bool SingleCamPipelineManager::queryExposureHwLimitsLocked() const {
    return false;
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
    if (!srv_snap.config_file_path.empty()) {
        M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
    }
}

} // namespace af
} // namespace rkdv
