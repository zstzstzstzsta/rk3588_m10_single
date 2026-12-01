#include "m10_af_stats_provider.hpp"

#include "m10_isp_stats_client.hpp"
#include "software_evaluator.hpp"
#include "rkaiq_af_adapter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>

namespace rkdv {
namespace af {

namespace {


int64_t steadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

float sanitizeFv(float fv) {
    return std::isfinite(fv) ? fv : 0.0f;
}

} // namespace

M10AfStatsProvider::M10AfStatsProvider() = default;

M10AfStatsProvider::~M10AfStatsProvider() {
    stop();
}

void M10AfStatsProvider::init(const HillClimbingConfig &af_cfg,
                              const M10ServerConfig &server_cfg,
                              M10IspStatsClient *isp) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    isp_ = isp;
    cfg_.eval_source = server_cfg.eval_source;
    cfg_.skip_frames = std::max(0, std::min(5, af_cfg.skip_frames));
    cfg_.settle_ms = std::max(0, af_cfg.motor_settle_time_ms);
    cfg_.isp_fallback_cpu = server_cfg.isp_fallback_cpu;
    cfg_.roi_cx = server_cfg.roi_cx;
    cfg_.roi_cy = server_cfg.roi_cy;
    cfg_.roi_size = server_cfg.roi_size;
    cfg_.frame_w = server_cfg.camera_width;
    cfg_.frame_h = server_cfg.camera_height;
    cfg_.isp_timeout_ms = server_cfg.isp_timeout_ms;
    cfg_.live_poll_ms = server_cfg.live_poll_ms;
    has_last_sampled_step_.store(false, std::memory_order_release);
    last_sampled_step_.store(-1, std::memory_order_release);

    EffectiveRoi roi = effectiveRoi(cfg_, cfg_.frame_w, cfg_.frame_h);
    std::lock_guard<std::mutex> snap_lock(snapshot_mutex_);
    snapshot_ = LiveStatsSnapshot{};
    snapshot_.configured_source = cfg_.eval_source;
    snapshot_.active_source = cfg_.eval_source;
    snapshot_.roi_applied = (cfg_.eval_source != AfEvalSource::ISP_HARDWARE) || (aiq_ctx_.load() != nullptr);
    snapshot_.frame_w = cfg_.frame_w;
    snapshot_.frame_h = cfg_.frame_h;
    snapshot_.roi_cx = roi.cx;
    snapshot_.roi_cy = roi.cy;
    snapshot_.roi_size = roi.size;
}

void M10AfStatsProvider::start() {
    if (running_.exchange(true)) return;
    live_thread_ = std::thread(&M10AfStatsProvider::liveLoop, this);
}

void M10AfStatsProvider::stop() {
    if (!running_.exchange(false)) return;
    live_wait_cv_.notify_all();
    if (live_thread_.joinable()) {
        live_thread_.join();
    }
}

M10AfStatsProvider::Config M10AfStatsProvider::snapshotConfig() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return cfg_;
}

M10AfStatsProvider::EffectiveRoi M10AfStatsProvider::effectiveRoi(const Config &cfg,
                                                                  int width,
                                                                  int height) const {
    EffectiveRoi roi;
    if (width <= 0) width = std::max(1, cfg.frame_w);
    if (height <= 0) height = std::max(1, cfg.frame_h);

    int size = std::max(32, cfg.roi_size);
    const int max_size = std::min(width, height);
    if (size > max_size) size = max_size;
    size &= ~1;
    if (size < 2) size = 2;

    const int half = size / 2;
    int cx = (cfg.roi_cx < 0) ? (width / 2) : cfg.roi_cx;
    int cy = (cfg.roi_cy < 0) ? (height / 2) : cfg.roi_cy;
    cx = std::max(half, std::min(width - half, cx));
    cy = std::max(half, std::min(height - half, cy));

    roi.cx = cx;
    roi.cy = cy;
    roi.size = size;
    return roi;
}

void M10AfStatsProvider::evaluateCpu(const Config &cfg, bool /*af_mode*/, Acquired &out) {
    out.frame_w = cfg.frame_w;
    out.frame_h = cfg.frame_h;
    out.roi = effectiveRoi(cfg, cfg.frame_w, cfg.frame_h);
    out.error = "CPU fallback unavailable (GStreamer service retired)";
    out.stale = true;
}

bool M10AfStatsProvider::evaluateIsp(const Config &cfg,
                                     bool af_mode,
                                     AfFrameStats &out_stats,
                                     std::string &error) {
    rk_aiq_sys_ctx_t *aiq_ctx = aiq_ctx_getter_ ? aiq_ctx_getter_() : aiq_ctx_.load();
    if (aiq_ctx) {
        // In-process ISP owner mode (M14 alignment)
        const int max_attempts = af_mode ? 4 : 1;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(std::max(1, cfg.isp_timeout_ms));
        for (int attempt = 0; attempt < max_attempts; ++attempt) {
            const auto now = std::chrono::steady_clock::now();
            const int remaining_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            if (attempt > 0 && remaining_ms <= 0) {
                break;
            }
            const int skip = (af_mode && attempt == 0) ? std::max(0, cfg.skip_frames) : 0;
            const int wait_ms = (attempt == 0) ? cfg.isp_timeout_ms : remaining_ms;
            out_stats = RkaiqAfAdapter::getSyncedIspStats(aiq_ctx, 0, wait_ms, skip);
            if (out_stats.valid) {
                return true;
            }
        }
        error = "In-process RKAIQ getSyncedIspStats timeout or invalid stats";
        return false;
    }

    if (!isp_) {
        error = "ISP client not bound";
        return false;
    }
    if (!M10IspStatsClient::isCompiledWithRkaiq()) {
        error = "built without rkaiq headers";
        return false;
    }

    const int attempts = af_mode ? (std::max(0, cfg.skip_frames) + 1) : 1;
    bool have_sample = false;
    // 单次采样约 1.1s 上限（单次 connect/recv/send 受预算约束）
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::min(1000, attempts * 250 + 200));
    for (int i = 0; i < attempts; ++i) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining_ms <= 0) {
            break;
        }
        const int call_timeout_ms = static_cast<int>(std::min<int64_t>(cfg.isp_timeout_ms, remaining_ms));
        AfFrameStats stats;
        std::string fetch_error;
        if (!isp_->fetch(stats, fetch_error, call_timeout_ms)) {
            error = fetch_error;
            break;
        }
        out_stats = stats;
        have_sample = true;
    }

    if (!have_sample) {
        if (error.empty()) error = "ISP stats unavailable";
        return false;
    }
    if (!out_stats.valid || !std::isfinite(out_stats.normalized_fv) || out_stats.normalized_fv <= 0.0f) {
        error = "ISP normalized FV is zero";
        out_stats.valid = false;
        return false;
    }
    return true;
}

M10AfStatsProvider::Acquired M10AfStatsProvider::acquire(const Config &cfg, bool af_mode) {
    Acquired res;
    res.active = cfg.eval_source;
    res.frame_w = cfg.frame_w;
    res.frame_h = cfg.frame_h;
    res.roi = effectiveRoi(cfg, cfg.frame_w, cfg.frame_h);

    if (cfg.eval_source == AfEvalSource::ISP_HARDWARE) {
        AfFrameStats isp_stats;
        std::string isp_error;
        if (evaluateIsp(cfg, af_mode, isp_stats, isp_error)) {
            res.stats = isp_stats;
            res.active = AfEvalSource::ISP_HARDWARE;
            if (!af_mode) {
                if (has_consumed_isp_frame_.load() && isp_stats.frame_id == last_consumed_isp_frame_.load()) {
                    res.stale = true;
                } else {
                    has_consumed_isp_frame_.store(true);
                    last_consumed_isp_frame_.store(isp_stats.frame_id);
                    res.stale = false;
                }
            }
            return res;
        }

        res.isp_error = isp_error;
        res.error = isp_error;

        // In AF sweep mode, never fallback to CPU with an incompatible FV scale
        // to prevent false peaks or curve distortion.
        if (af_mode || !cfg.isp_fallback_cpu) {
            res.stats.valid = false;
            res.stale = true;
            if (af_mode && cfg.isp_fallback_cpu) {
                res.error = isp_error + " (AF sweep fallback inhibited to prevent curve scale contamination)";
            }
            return res;
        }

        res.fallback = true;
        res.active = AfEvalSource::CPU_TENENGRAD;
        evaluateCpu(cfg, af_mode, res);
        if (res.stats.valid) {
            res.error.clear();
        } else {
            if (!res.error.empty()) res.error += "; ";
            res.error += "CPU fallback unavailable";
        }
        return res;
    }

    evaluateCpu(cfg, af_mode, res);
    return res;
}

void M10AfStatsProvider::publish(const Acquired &res, const Config &cfg) {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    snapshot_.configured_source = cfg.eval_source;
    snapshot_.active_source = res.active;
    snapshot_.fallback_used = res.fallback;
    snapshot_.isp_error = res.isp_error;
    snapshot_.error = res.error;
    snapshot_.stale = res.stale;
    snapshot_.roi_applied = (res.active != AfEvalSource::ISP_HARDWARE) || (aiq_ctx_.load() != nullptr);
    snapshot_.frame_w = res.frame_w;
    snapshot_.frame_h = res.frame_h;
    snapshot_.roi_cx = res.roi.cx;
    snapshot_.roi_cy = res.roi.cy;
    snapshot_.roi_size = res.roi.size;

    if (!res.stale) {
        snapshot_.frame_id = res.stats.frame_id;
        snapshot_.valid = res.stats.valid;
        if (snapshot_.valid) {
            snapshot_.fv = sanitizeFv(res.stats.normalized_fv);
            snapshot_.texture_std = std::isfinite(res.stats.texture_std) ? res.stats.texture_std : 0.0f;
            snapshot_.mean_luma = std::isfinite(res.stats.mean_luma) ? res.stats.mean_luma : 0.0f;
            snapshot_.motion_energy = std::isfinite(res.stats.motion_energy) ? res.stats.motion_energy : 0.0f;
            last_valid_us_ = steadyNowUs();
            if (live_fv_cb_) {
                live_fv_cb_(snapshot_.fv);
            }
        } else {
            snapshot_.fv = 0.0f;
            snapshot_.texture_std = 0.0f;
            snapshot_.mean_luma = 0.0f;
            snapshot_.motion_energy = 0.0f;
        }
    } else {
        if (!snapshot_.valid) {
            snapshot_.valid = false;
            snapshot_.fv = 0.0f;
            snapshot_.texture_std = 0.0f;
            snapshot_.mean_luma = 0.0f;
            snapshot_.motion_energy = 0.0f;
        }
    }
}

AfFrameStats M10AfStatsProvider::sample() {
    std::unique_lock<std::mutex> sample_lock(sample_mutex_);
    Config cfg = snapshotConfig();

    // Step-delta adaptive settle/frame-skip (M14 "Optimization 3"). A 1-step trim does
    // not need the full sensor readout wait; a >60-step jump does. This is the vintage
    // anti-vibration policy that keeps the sampling instant off the motor ringing tail.
    int settle_ms = cfg.settle_ms;
    int skip_frames = cfg.skip_frames;
    const bool has_cb = static_cast<bool>(current_step_cb_);
    const int cur_step = has_cb ? current_step_cb_() : -1;
    const bool had_prev = has_cb ? has_last_sampled_step_.exchange(true) : false;
    const int prev_step = last_sampled_step_.exchange(cur_step);
    const int step_diff = (has_cb && had_prev) ? std::abs(cur_step - prev_step) : 999;
    const int last_physical_delta = last_move_delta_cb_ ? last_move_delta_cb_() : 0;
    const int delta = std::max(step_diff, last_physical_delta);

    if (delta == 0) {
        settle_ms = 0;
        skip_frames = 0;
    } else if (delta <= 15) {
        settle_ms = std::min(cfg.settle_ms, 25);
        skip_frames = 1;
    } else if (delta <= 30) {
        settle_ms = std::min(cfg.settle_ms, 40);
        skip_frames = 1;
    } else if (delta <= 60) {
        settle_ms = std::min(cfg.settle_ms, 55);
        skip_frames = std::max(1, cfg.skip_frames);
    } else {
        skip_frames = std::max(2, cfg.skip_frames);
    }
    cfg.settle_ms = settle_ms;
    cfg.skip_frames = skip_frames;

    if (cfg.settle_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(cfg.settle_ms));
    }

    Acquired res = acquire(cfg, true);
    publish(res, cfg);
    return res.stats;
}

LiveStatsSnapshot M10AfStatsProvider::getLiveSnapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    LiveStatsSnapshot snap = snapshot_;
    if (snap.valid && last_valid_us_ > 0) {
        snap.fv_age_ms = std::max<int64_t>(0, (steadyNowUs() - last_valid_us_) / 1000);
    }
    return snap;
}

AfEvalSource M10AfStatsProvider::getEvalSource() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return cfg_.eval_source;
}

void M10AfStatsProvider::setRoi(int cx, int cy, int size) {
    int width = 0;
    int height = 0;
    EffectiveRoi roi;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        cfg_.roi_cx = cx;
        cfg_.roi_cy = cy;
        cfg_.roi_size = size;
        width = cfg_.frame_w;
        height = cfg_.frame_h;
        roi = effectiveRoi(cfg_, width, height);
    }
    std::lock_guard<std::mutex> snap_lock(snapshot_mutex_);
    snapshot_.frame_w = width;
    snapshot_.frame_h = height;
    snapshot_.roi_cx = roi.cx;
    snapshot_.roi_cy = roi.cy;
    snapshot_.roi_size = roi.size;
}

void M10AfStatsProvider::getRoi(int &cx, int &cy, int &size) const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    cx = snapshot_.roi_cx;
    cy = snapshot_.roi_cy;
    size = snapshot_.roi_size;
}

void M10AfStatsProvider::setStepCallbacks(std::function<int()> current_step,
                                          std::function<int()> last_move_delta) {
    current_step_cb_ = std::move(current_step);
    last_move_delta_cb_ = std::move(last_move_delta);
}

void M10AfStatsProvider::updateConfig(const HillClimbingConfig &af_cfg,
                                      const M10ServerConfig &server_cfg) {
    const AfEvalSource old_source = getEvalSource();
    EffectiveRoi roi;
    int width = 0;
    int height = 0;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        cfg_.eval_source = server_cfg.eval_source;
        cfg_.skip_frames = std::max(0, std::min(5, af_cfg.skip_frames));
        cfg_.settle_ms = std::max(0, af_cfg.motor_settle_time_ms);
        cfg_.isp_fallback_cpu = server_cfg.isp_fallback_cpu;
        cfg_.roi_cx = server_cfg.roi_cx;
        cfg_.roi_cy = server_cfg.roi_cy;
        cfg_.roi_size = server_cfg.roi_size;
        cfg_.frame_w = server_cfg.camera_width;
        cfg_.frame_h = server_cfg.camera_height;
        cfg_.isp_timeout_ms = server_cfg.isp_timeout_ms;
        cfg_.live_poll_ms = server_cfg.live_poll_ms;
        width = cfg_.frame_w;
        height = cfg_.frame_h;
        roi = effectiveRoi(cfg_, width, height);
    }

    std::lock_guard<std::mutex> snap_lock(snapshot_mutex_);
    snapshot_.configured_source = server_cfg.eval_source;
    snapshot_.frame_w = width;
    snapshot_.frame_h = height;
    snapshot_.roi_cx = roi.cx;
    snapshot_.roi_cy = roi.cy;
    snapshot_.roi_size = roi.size;
    if (old_source != server_cfg.eval_source) {
        snapshot_.active_source = server_cfg.eval_source;
        snapshot_.fallback_used = false;
        snapshot_.isp_error.clear();
        snapshot_.error.clear();
        snapshot_.valid = false;
        snapshot_.stale = false;
        snapshot_.roi_applied = (server_cfg.eval_source != AfEvalSource::ISP_HARDWARE) || (aiq_ctx_.load() != nullptr);
        snapshot_.fv = 0.0f;
        last_valid_us_ = 0;
        has_consumed_seq_.store(false);
        last_consumed_seq_.store(0);
        has_consumed_isp_frame_.store(false);
        last_consumed_isp_frame_.store(0);
    }
}

void M10AfStatsProvider::liveLoop() {
    while (running_.load()) {
        int poll_ms = 200;
        {
            std::unique_lock<std::mutex> sample_lock(sample_mutex_, std::try_to_lock);
            if (sample_lock.owns_lock()) {
                const Config cfg = snapshotConfig();
                poll_ms = cfg.live_poll_ms;
                Acquired res = acquire(cfg, false);
                publish(res, cfg);
            }
        }

        std::unique_lock<std::mutex> wait_lock(live_wait_mutex_);
        live_wait_cv_.wait_for(wait_lock, std::chrono::milliseconds(poll_ms > 0 ? poll_ms : 200),
                               [this] { return !running_.load(); });
    }
}

} // namespace af
} // namespace rkdv
