#include "caf_service.hpp"

#include <algorithm>
#include <cstdio>

namespace rkdv {
namespace af {

CafService::CafService() {
    CafConfig init_cfg = toCafConfig(HillClimbingConfig{});
    controller_.setConfig(init_cfg);
}

CafService::~CafService() {
    stop();
}

void CafService::configure(SampleFn sample,
                           ConfigFn config,
                           DispatchFn dispatch_auto,
                           InvalidateFn invalidate_prior,
                           BusyFn busy,
                           EngineStateFn engine_state,
                           BoolFn last_search_global,
                           BoolFn last_search_low_confidence,
                           BoolFn motor_online) {
    sample_ = std::move(sample);
    config_ = std::move(config);
    dispatch_auto_ = std::move(dispatch_auto);
    invalidate_prior_ = std::move(invalidate_prior);
    busy_ = std::move(busy);
    engine_state_ = std::move(engine_state);
    last_search_global_ = std::move(last_search_global);
    last_search_low_confidence_ = std::move(last_search_low_confidence);
    motor_online_ = std::move(motor_online);

    if (config_) {
        CafConfig c = toCafConfig(config_());
        c.zoom_cooldown_sec = std::min(c.zoom_cooldown_sec, c.min_cooldown_sec);
        controller_.setConfig(c);
    }
}

void CafService::start() {
    std::lock_guard<std::mutex> lock(runner_mutex_);
    if (runner_ && runner_->isRunning()) return;

    CafRunnerHooks hooks;
    hooks.sample_input = [this]() { return sampleTickInput(); };
    hooks.dispatch_af = [this](const CafAction &action) {
        (void)action;
        if (!dispatch_auto_) return false;
        return dispatch_auto_();
    };
    hooks.invalidate_coarse_prior = [this]() {
        if (invalidate_prior_) invalidate_prior_();
    };

    runner_ = std::make_unique<CafRunner>(controller_, std::move(hooks));
    runner_->start();
}

void CafService::stop() {
    std::lock_guard<std::mutex> lock(runner_mutex_);
    if (runner_) {
        runner_->stop();
        runner_.reset();
    }
}

void CafService::setEnabled(bool enable) {
    if (config_) {
        CafConfig c = toCafConfig(config_());
        c.zoom_cooldown_sec = std::min(c.zoom_cooldown_sec, c.min_cooldown_sec);
        controller_.setConfig(c);
    }
    controller_.setEnabled(enable);
    if (enable) {
        controller_.resetCooldown(0.0f, sleeper_.nowMs());
    }
}

bool CafService::toggle() {
    const bool next = !controller_.isEnabled();
    setEnabled(next);
    return next;
}

void CafService::notifyManualFocus(float cooldown_sec) {
    controller_.resetBaseline();
    controller_.resetCooldown(cooldown_sec, sleeper_.nowMs());
}

CafTickInput CafService::sampleTickInput() {
    CafTickInput in;
    const int64_t now_ms = sleeper_.nowMs();

    if (config_) {
        CafConfig c = toCafConfig(config_());
        c.zoom_cooldown_sec = std::min(c.zoom_cooldown_sec, c.min_cooldown_sec);
        controller_.setConfig(c);
    }

    in.motor_connected = motor_online_ ? motor_online_() : true;
    in.af_busy = busy_ ? busy_() : false;
    in.tele_active = tele_active_ ? tele_active_() : true;
    in.zoom_animating = zoom_animating_ ? zoom_animating_() : false;
    in.zoom_mag = zoom_mag_ ? zoom_mag_() : 1.0f;

    const bool prev_zoom = zoom_was_animating_.exchange(in.zoom_animating);
    if (in.zoom_animating != prev_zoom) {
        controller_.notifyZoomActivity(now_ms);
    }
    const bool prev_tele = last_tele_active_.exchange(in.tele_active);
    if (in.tele_active != prev_tele) {
        controller_.notifyZoomActivity(now_ms);
    }

    CafLiveSample s;
    if (sample_) {
        s = sample_();
    }

    in.frame_id = static_cast<uint32_t>(s.frame_id);
    in.fv = s.fv;
    in.motion = s.motion;
    in.texture_std = s.texture_std;
    in.luma = s.luma;
    in.sample_valid = s.valid;
    in.sample_stale = s.stale;

    // Forward AF engine state transitions to CafController
    if (engine_state_) {
        const AfState cur_state = engine_state_();
        const AfState prev_state = last_engine_state_.exchange(cur_state);
        if (cur_state != prev_state) {
            const float engine_best_fv = best_fv_ ? best_fv_() : 0.0f;
            float lock_fv = s.valid ? s.fv : engine_best_fv;
            if (cur_state == AfState::FOCUSED) {
                if (s.valid && s.fv > 0.0f && engine_best_fv > 0.0f) {
                    lock_fv = std::min(engine_best_fv, s.fv);
                } else if (engine_best_fv > 0.0f) {
                    lock_fv = engine_best_fv;
                }
            }
            AfStateContext ctx;
            ctx.live_fv = s.valid ? s.fv : lock_fv;
            ctx.live_texture_std = s.texture_std;
            ctx.live_luma = s.luma;
            ctx.total_zoom_mag = in.zoom_mag;
            ctx.optical_zoom_mag = in.zoom_mag;
            ctx.was_global = last_search_global_ ? last_search_global_() : false;
            ctx.engine_low_confidence = last_search_low_confidence_ ? last_search_low_confidence_() : false;

            const AfStateOutcome outcome = controller_.onAfStateChanged(cur_state, 0, lock_fv, ctx, now_ms);
            if (outcome.should_invalidate_coarse_prior && invalidate_prior_) {
                invalidate_prior_();
            }
            if (outcome.should_force_global_sweep && force_global_) {
                force_global_();
            }
        }
    }

    return in;
}

} // namespace af
} // namespace rkdv
