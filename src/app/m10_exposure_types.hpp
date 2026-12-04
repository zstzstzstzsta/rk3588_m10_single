#pragma once

#include <algorithm>
#include <cmath>
#include <string>

namespace rkdv {
namespace af {

// Fixed-frame-rate exposure budget for daytime capture. The exposure time is
// never allowed to exceed one sensor frame period, otherwise the ISP would
// have to drop frames while the RTSP stream must stay at a constant rate.
constexpr float kExposureMaxTimeMs = 33.0f;
// Software floor: 0.01 ms resolution is enough for the short shutters used by
// passing-vehicle capture (0.25 / 0.50 / 1.00 / 2.00 ms).
constexpr float kExposureMinTimeMs = 0.01f;
constexpr float kExposureMinGain = 1.123f;
constexpr float kExposureMaxGain = 256.0f;
// Below this exposure time the 50 Hz anti-flicker constraint would snap the
// shutter back to 10 ms multiples, so it has to be suspended.
constexpr float kExposureAntiFlickerTimeMs = 10.0f;
constexpr float kExposureUnityIspDgain = 1.0f;

struct ExposureConfig {
    std::string mode{"auto"};          // "auto" | "manual"
    bool ae_range_custom{false};       // false: keep the IQ default AE range
    float ae_min_time_ms{0.10f};       // auto exposure min time (ms)
    float ae_max_time_ms{33.00f};      // auto exposure max time (ms), <= 33.0
    float ae_min_gain{kExposureMinGain}; // auto exposure min sensor gain (x)
    float ae_max_gain{16.0f};          // auto exposure max sensor gain (x)
    float manual_time_ms{2.00f};       // manual exposure time (ms)
    float manual_gain{kExposureMinGain}; // manual sensor gain (x)
};

struct ExposureHwLimits {
    float min_time_ms{0.05f};
    float max_time_ms{33.00f};
    float min_gain{kExposureMinGain};
    float max_gain{16.0f};
    bool from_hardware{false};         // true: probed via queryExpResInfo
};

struct ExposureLiveStatus {
    bool valid{false};
    float exp_time_ms{0.0f};
    float analog_gain{1.0f};
    float digital_gain{1.0f};
    float isp_dgain{1.0f};
    float total_gain{1.0f};
    float mean_luma{0.0f};
    float fps{0.0f};
    bool converged{false};
};

inline bool isExposureModeValid(const std::string &mode) {
    return mode == "auto" || mode == "manual";
}

// Upper exposure bound for the fixed frame rate: min(33 ms, 1 / fps).
inline float exposureTimeUpperBoundMs(int fps) {
    float bound = kExposureMaxTimeMs;
    if (fps > 0) {
        bound = std::min(bound, 1000.0f / static_cast<float>(fps));
    }
    return std::max(bound, kExposureMinTimeMs);
}

inline void normalizeExposureConfig(ExposureConfig &cfg, int fps) {
    if (!isExposureModeValid(cfg.mode)) {
        cfg.mode = "auto";
    }
    const float max_time = exposureTimeUpperBoundMs(fps);

    auto clamp_time = [max_time](float v) {
        if (!std::isfinite(v)) return kExposureMinTimeMs;
        return std::clamp(v, kExposureMinTimeMs, max_time);
    };
    auto clamp_gain = [](float v) {
        if (!std::isfinite(v)) return kExposureMinGain;
        return std::clamp(v, kExposureMinGain, kExposureMaxGain);
    };

    cfg.ae_min_time_ms = clamp_time(cfg.ae_min_time_ms);
    cfg.ae_max_time_ms = clamp_time(cfg.ae_max_time_ms);
    cfg.manual_time_ms = clamp_time(cfg.manual_time_ms);
    cfg.ae_min_gain = clamp_gain(cfg.ae_min_gain);
    cfg.ae_max_gain = clamp_gain(cfg.ae_max_gain);
    cfg.manual_gain = clamp_gain(cfg.manual_gain);

    if (cfg.ae_min_time_ms > cfg.ae_max_time_ms) {
        std::swap(cfg.ae_min_time_ms, cfg.ae_max_time_ms);
    }
    if (cfg.ae_min_gain > cfg.ae_max_gain) {
        std::swap(cfg.ae_min_gain, cfg.ae_max_gain);
    }
}

// Strict validation shared by the HTTP layer, the pipeline and the host stub.
// The HTTP layer rejects with 400 instead of clamping, so the live view never
// disagrees with what the operator asked for.
inline bool validateExposureConfig(const ExposureConfig &cfg,
                                   const ExposureHwLimits &limits,
                                   int fps,
                                   std::string &err_msg) {
    if (!isExposureModeValid(cfg.mode)) {
        err_msg = "mode must be 'auto' or 'manual'";
        return false;
    }

    const float max_time = std::min(limits.max_time_ms, exposureTimeUpperBoundMs(fps));
    const float min_time = std::max(limits.min_time_ms, kExposureMinTimeMs);
    const float min_gain = std::max(limits.min_gain, kExposureMinGain);
    // Before the hardware limits are probed (or when the probe failed) the gain
    // ceiling is unknown: do not reject a persisted value such as 20x on a
    // sensor that actually supports 32x.
    const float max_gain = limits.from_hardware ? std::max(limits.max_gain, min_gain)
                                                : kExposureMaxGain;

    constexpr float kBoundEps = 1e-4f;
    auto check_time = [&](float v) -> bool {
        if (!std::isfinite(v)) {
            err_msg = "exposure time must be a finite number";
            return false;
        }
        if (v < min_time - kBoundEps || v > max_time + kBoundEps) {
            err_msg = "exposure time must be in [" + std::to_string(min_time) + ", " +
                      std::to_string(std::min(max_time, kExposureMaxTimeMs)) + "] ms";
            return false;
        }
        return true;
    };
    auto check_gain = [&](float v) -> bool {
        if (!std::isfinite(v)) {
            err_msg = "gain must be a finite number";
            return false;
        }
        if (v < min_gain - kBoundEps || v > max_gain + kBoundEps) {
            err_msg = "gain must be in [" + std::to_string(min_gain) + ", " +
                      std::to_string(max_gain) + "] x";
            return false;
        }
        return true;
    };

    // Only the fields that actually drive the current mode are validated: a
    // stale ae_max_time_ms (e.g. 33.00 ms while the sensor tops out at 32.8 ms)
    // must not block switching to manual exposure or restoring the IQ range.
    if (cfg.mode == "manual") {
        return check_time(cfg.manual_time_ms) && check_gain(cfg.manual_gain);
    }

    if (cfg.ae_range_custom) {
        if (!check_time(cfg.ae_min_time_ms) || !check_time(cfg.ae_max_time_ms) ||
            !check_gain(cfg.ae_min_gain) || !check_gain(cfg.ae_max_gain)) {
            return false;
        }
        if (cfg.ae_min_time_ms > cfg.ae_max_time_ms) {
            err_msg = "ae_min_time_ms must be <= ae_max_time_ms";
            return false;
        }
        if (cfg.ae_min_gain > cfg.ae_max_gain) {
            err_msg = "ae_min_gain must be <= ae_max_gain";
            return false;
        }
    }
    return true;
}

} // namespace af
} // namespace rkdv
