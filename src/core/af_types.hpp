#pragma once

#include <rkdv_af_core/af_types.hpp>
#include "af_timing_constants.hpp"
#include "af_algorithm_constants.hpp"
#include "af_caf_constants.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace rkdv {
namespace af {

/**
 * @brief Electronic zoom-tracking (parfocal) configuration.
 */
struct ZoomTrackingConfig {
    bool enabled = true;              ///< Allow /api/af/track and tracking=true on /api/af/zoom
    int waypoint_step = 56;           ///< Zoom curve steps between synchronized waypoints (one vendor row)
    int min_span_steps = 30;          ///< Minimum focus span across the 7 columns required to lock a channel
    float min_lock_mag = 1.30f;       ///< Below this magnification, reuse the persistent distance channel
    bool trigger_af = false;          ///< Default trigger_af behavior when the request omits it
};

/**
 * @brief Product-level AF/CAF/Zoom configuration for M10 (loaded from af_config.ini).
 *
 * Bridges into rkdv_af_core's AfAlgoConfig and CafConfig via toAfAlgoConfig() / toCafConfig().
 */
struct HillClimbingConfig {
    int min_step = 0;
    int max_step = 0;

    // AUTO Probing & Gradient Climb
    float deep_blur_fv = algorithm::kDefaultDeepBlurFv;
    float contrast_ratio_min = algorithm::kDefaultContrastRatioMin;

    // Two-Stage Full Range Sweep
    int two_stage_coarse_start = 0;
    int two_stage_coarse_end = 0;
    int two_stage_coarse_step = algorithm::kDefaultCoarseStep;
    int two_stage_coarse_drop_limit = 2;
    float two_stage_coarse_drop_ratio = 0.35f;
    int two_stage_fine_radius = algorithm::kDefaultFineRadius;
    int two_stage_fine_step = algorithm::kDefaultFineStep;
    int two_stage_drop_limit = algorithm::kDefaultFineDropLimit;
    bool skip_coarse_sweep = true;
    std::string post_zoom_af_mode = "fast";

    // Direct Local Fine Sweep
    int direct_fine_radius = algorithm::kDefaultDirectFineRadius;
    int direct_fine_step = algorithm::kDefaultDirectFineStep;
    int direct_fine_drop_limit = algorithm::kDefaultDirectFineDropLimit;
    std::string fine_strategy = "climb";

    // Continuous AutoFocus (CAF / AF-C) & Motion Inhibit
    bool caf_enabled = false;
    float caf_drop_ratio = 0.30f;
    float caf_drop_min_diff = 0.0f;
    int caf_confirm_cycles = 3;
    float caf_cooldown_sec = 2.0f;
    float caf_min_texture_std = 6.0f;
    float motion_threshold = 6.5f;

    // Zoom-to-Focus Adaptive Search Range Configuration
    bool zoom_focus_map_enabled = false;
    bool zoom_focus_formula_enabled = false;
    int zoom_focus_formula_margin = 30;
    bool zoom_step_ratio_enabled = false;
    float zoom_step_ratio = 0.10f;
    std::vector<ZoomFocusRange> zoom_focus_ranges;
    FocusEnvelopeFn focus_envelope_fn;

    void applyLensProfile(const LensProfile &profile) {
        min_step = profile.min_step;
        max_step = profile.max_step;
        two_stage_coarse_start = profile.min_step;
        two_stage_coarse_end = profile.max_step;
        backlash_steps = profile.backlash_steps;
        zoom_focus_ranges = profile.zoom_focus_ranges;
        focus_envelope_fn = profile.focus_envelope_fn;
    }

    ZoomTrackingConfig zoom_tracking;

    float getZoomStepForMag(float cur_mag, float dir = 1.0f) const {
        if (zoom_step_ratio_enabled) {
            const float ratio = (zoom_step_ratio >= 0.01f && zoom_step_ratio <= 0.50f) ? zoom_step_ratio : 0.10f;
            return std::max(0.001f, cur_mag * ratio);
        }
        float ref_mag = (dir >= 0.0f) ? cur_mag : std::max(1.0f, cur_mag - 0.5f);
        if (zoom_focus_map_enabled && !zoom_focus_ranges.empty()) {
            for (size_t i = 0; i < zoom_focus_ranges.size(); ++i) {
                const auto &r = zoom_focus_ranges[i];
                bool in_range = (i + 1 == zoom_focus_ranges.size())
                    ? (ref_mag >= (r.min_zoom - 0.05f) && ref_mag <= (r.max_zoom + 0.1f))
                    : (ref_mag >= (r.min_zoom - 0.05f) && ref_mag < (r.max_zoom - 0.001f));
                if (in_range) {
                    return r.effectiveZoomStep();
                }
            }
            if (ref_mag >= zoom_focus_ranges.back().min_zoom - 0.05f) {
                return zoom_focus_ranges.back().effectiveZoomStep();
            }
            if (ref_mag <= zoom_focus_ranges.front().max_zoom) {
                return zoom_focus_ranges.front().effectiveZoomStep();
            }
        }
        return ZoomFocusRange::defaultZoomStepForMag(ref_mag);
    }

    bool getRangeForZoom(float zoom, int &out_start, int &out_end) const {
        int dummy_coarse = 0, dummy_fine = 0;
        return getRangeForZoom(zoom, out_start, out_end, dummy_coarse, dummy_fine);
    }

    bool getRangeForZoom(float zoom, int &out_start, int &out_end, int &out_coarse_step) const {
        int dummy_fine = 0;
        return getRangeForZoom(zoom, out_start, out_end, out_coarse_step, dummy_fine);
    }

    bool getRangeForZoom(float zoom, int &out_start, int &out_end, int &out_coarse_step, int &out_fine_step) const {
        if (!zoom_focus_map_enabled || zoom_focus_ranges.empty()) return false;
        bool found = false;
        int hard_limit = max_step;
        int cand_start = out_start;
        int cand_end = out_end;
        int cand_coarse = out_coarse_step;
        int cand_fine = out_fine_step;
        for (size_t i = 0; i < zoom_focus_ranges.size(); ++i) {
            const auto &r = zoom_focus_ranges[i];
            if (!(r.focus_min < r.focus_max)) continue;
            bool in_range = (i + 1 == zoom_focus_ranges.size())
                ? (zoom >= (r.min_zoom - 0.05f) && zoom <= (r.max_zoom + 0.1f))
                : (zoom >= (r.min_zoom - 0.05f) && zoom < (r.max_zoom - 0.001f));
            if (in_range) {
                hard_limit = r.focus_limit > min_step ? std::min(max_step, r.focus_limit) : max_step;
                cand_start = std::max(min_step, r.focus_min);
                cand_end = std::min(hard_limit, r.focus_max);
                if (cand_start >= cand_end) continue;
                cand_coarse = r.coarse_step > 0 ? r.coarse_step : two_stage_coarse_step;
                cand_fine = r.fine_step > 0 ? r.fine_step : two_stage_fine_step;
                found = true;
                break;
            }
        }
        if (!found) {
            if (zoom >= zoom_focus_ranges.back().min_zoom - 0.05f) {
                const auto &r = zoom_focus_ranges.back();
                if (r.focus_min < r.focus_max) {
                    hard_limit = r.focus_limit > min_step ? std::min(max_step, r.focus_limit) : max_step;
                    cand_start = std::max(min_step, r.focus_min);
                    cand_end = std::min(hard_limit, r.focus_max);
                    if (cand_start < cand_end) {
                        cand_coarse = r.coarse_step > 0 ? r.coarse_step : two_stage_coarse_step;
                        cand_fine = r.fine_step > 0 ? r.fine_step : two_stage_fine_step;
                        found = true;
                    }
                }
            }
        }
        if (!found) return false;

        if (zoom_focus_formula_enabled && focus_envelope_fn) {
            int dyn_start = 0, dyn_end = 0;
            const int margin = (zoom_focus_formula_margin > 0) ? zoom_focus_formula_margin : 30;
            if (focus_envelope_fn(zoom, dyn_start, dyn_end, margin)) {
                cand_start = std::max(min_step, dyn_start);
                cand_end = std::min(hard_limit, dyn_end);
            }
        }
        if (cand_start >= cand_end) return false;
        out_start = cand_start;
        out_end = cand_end;
        out_coarse_step = cand_coarse;
        out_fine_step = cand_fine;
        return true;
    }

    int getFocusMinForZoom(float zoom) const {
        if (!zoom_focus_map_enabled || zoom_focus_ranges.empty()) return min_step;
        for (size_t i = 0; i < zoom_focus_ranges.size(); ++i) {
            const auto &r = zoom_focus_ranges[i];
            bool in_range = (i + 1 == zoom_focus_ranges.size())
                ? (zoom >= (r.min_zoom - 0.05f) && zoom <= (r.max_zoom + 0.1f))
                : (zoom >= (r.min_zoom - 0.05f) && zoom < (r.max_zoom - 0.001f));
            if (in_range && r.focus_min < r.focus_max) {
                return std::max(min_step, r.focus_min);
            }
        }
        if (zoom >= zoom_focus_ranges.back().min_zoom - 0.05f &&
            zoom_focus_ranges.back().focus_min < zoom_focus_ranges.back().focus_max) {
            return std::max(min_step, zoom_focus_ranges.back().focus_min);
        }
        return min_step;
    }

    int getFocusLimitForZoom(float zoom) const {
        if (!zoom_focus_map_enabled || zoom_focus_ranges.empty()) return max_step;
        for (size_t i = 0; i < zoom_focus_ranges.size(); ++i) {
            const auto &r = zoom_focus_ranges[i];
            bool in_range = (i + 1 == zoom_focus_ranges.size())
                ? (zoom >= (r.min_zoom - 0.05f) && zoom <= (r.max_zoom + 0.1f))
                : (zoom >= (r.min_zoom - 0.05f) && zoom < (r.max_zoom - 0.001f));
            if (in_range && r.focus_limit > min_step) {
                return std::min(max_step, r.focus_limit);
            }
        }
        if (zoom >= zoom_focus_ranges.back().min_zoom - 0.05f &&
            zoom_focus_ranges.back().focus_limit > min_step) {
            return std::min(max_step, zoom_focus_ranges.back().focus_limit);
        }
        return max_step;
    }

    // Timing & Mechanics
    int skip_frames = timing::kDefaultSkipFrames;
    int motor_settle_time_ms = timing::kDefaultMotorSettleTimeMs;
    int max_search_time_ms = algorithm::kDefaultMaxSearchTimeMs;
    bool use_discrete_max = false;
    bool unidirectional = true;
    int backlash_steps = 0;
};

using AfConfig = HillClimbingConfig;

/**
 * @brief Convert M10 product HillClimbingConfig to rkdv_af_core AfAlgoConfig.
 */
inline AfAlgoConfig toAfAlgoConfig(const HillClimbingConfig &cfg) {
    AfAlgoConfig out;
    out.min_step = cfg.min_step;
    out.max_step = cfg.max_step;
    out.backlash_steps = cfg.backlash_steps;
    out.motor_settle_time_ms = cfg.motor_settle_time_ms;
    out.skip_frames = cfg.skip_frames;
    out.max_search_time_ms = cfg.max_search_time_ms;

    out.auto_start_policy = AutoStartPolicy::DEEP_DEFOCUS_FIRST;
    if (cfg.post_zoom_af_mode == "none") {
        out.post_zoom_mode = PostZoomMode::NONE;
    } else if (cfg.post_zoom_af_mode == "auto") {
        out.post_zoom_mode = PostZoomMode::AUTO;
    } else {
        out.post_zoom_mode = PostZoomMode::FAST;
    }
    out.fine_strategy = cfg.fine_strategy;

    out.two_stage_coarse_start = cfg.two_stage_coarse_start;
    out.two_stage_coarse_end = cfg.two_stage_coarse_end;
    out.two_stage_coarse_step = cfg.two_stage_coarse_step;
    out.two_stage_coarse_drop_limit = cfg.two_stage_coarse_drop_limit;
    out.two_stage_coarse_drop_ratio = cfg.two_stage_coarse_drop_ratio;
    out.coarse_early_break_zoom_max = 0.0f;

    out.two_stage_fine_radius = cfg.two_stage_fine_radius;
    out.two_stage_fine_step = cfg.two_stage_fine_step;
    out.two_stage_fine_drop_limit = cfg.two_stage_drop_limit;

    out.direct_fine_radius = cfg.direct_fine_radius;
    out.direct_fine_step = cfg.direct_fine_step;
    out.direct_fine_drop_limit = cfg.direct_fine_drop_limit;
    out.direct_fine_autoscale_samples = 10;

    out.use_discrete_max = cfg.use_discrete_max;
    out.skip_coarse_sweep = cfg.skip_coarse_sweep;
    out.unidirectional = cfg.unidirectional;

    out.deep_blur_fv = cfg.deep_blur_fv;
    out.contrast_ratio_min = cfg.contrast_ratio_min;
    out.zoom_focus_map_enabled = cfg.zoom_focus_map_enabled;
    out.zoom_focus_formula_enabled = cfg.zoom_focus_formula_enabled;
    out.zoom_focus_formula_margin = cfg.zoom_focus_formula_margin;
    out.zoom_focus_ranges = cfg.zoom_focus_ranges;
    out.focus_envelope_fn = cfg.focus_envelope_fn;

    return out;
}

/**
 * @brief Convert M10 product HillClimbingConfig to rkdv_af_core CafConfig (M10 profile).
 */
inline CafConfig toCafConfig(const HillClimbingConfig &cfg) {
    CafConfig out;
    out.loop_interval_ms = caf::kLoopMs;
    out.pending_ttl_ms = caf::kPendingTtlMs;
    out.baseline_grace_ms = caf::kBaselineGraceMs;
    out.focus_settle_ms = caf::kFocusSettleMs;

    out.min_cooldown_sec = cfg.caf_cooldown_sec;
    out.drop_ratio = cfg.caf_drop_ratio;
    out.drop_min_diff = cfg.caf_drop_min_diff;
    out.confirm_cycles = cfg.caf_confirm_cycles;
    out.motion_threshold = cfg.motion_threshold;
    out.min_texture_std = cfg.caf_min_texture_std;
    out.deep_blur_fv = cfg.deep_blur_fv;

    // M10 platform profile: dual-camera tele active check on; M14-only branches off
    out.enable_ir_cut_branch = false;
    out.enable_ae_settling_branch = false;
    out.enable_low_light_hold = false;
    out.enable_no_gain_penalty = false;
    out.enable_high_zoom_scaling = false;
    out.enable_tele_active_branch = true;
    return out;
}

} // namespace af
} // namespace rkdv
