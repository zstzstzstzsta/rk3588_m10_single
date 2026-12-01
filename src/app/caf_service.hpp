#pragma once

#include "af_types.hpp"
#include <rkdv_af_core/caf_controller.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace rkdv {
namespace af {

/**
 * @brief One CAF evaluation frame: FV plus the CPU-domain scene fingerprint.
 */
struct CafLiveSample {
    float fv{0.0f};
    float motion{0.0f};
    float texture_std{0.0f};
    float luma{0.0f};
    uint64_t frame_id{0};
    bool valid{false};
    bool stale{false};
};

/**
 * @brief Thin M10 Continuous Autofocus service delegating core state-machine
 *        and periodic runner logic to rkdv_af_core's CafController + CafRunner.
 */
class CafService {
public:
    using SampleFn = std::function<CafLiveSample()>;
    using ConfigFn = std::function<HillClimbingConfig()>;
    using DispatchFn = std::function<bool()>;
    using InvalidateFn = std::function<void()>;
    using BusyFn = std::function<bool()>;
    using EngineStateFn = std::function<AfState()>;
    using BoolFn = std::function<bool()>;

    CafService();
    ~CafService();

    CafService(const CafService &) = delete;
    CafService &operator=(const CafService &) = delete;

    void configure(SampleFn sample,
                   ConfigFn config,
                   DispatchFn dispatch_auto,
                   InvalidateFn invalidate_prior,
                   BusyFn busy,
                   EngineStateFn engine_state,
                   BoolFn last_search_global,
                   BoolFn last_search_low_confidence,
                   BoolFn motor_online);

    void start();
    void stop();

    bool isEnabled() const { return controller_.isEnabled(); }
    void setEnabled(bool enable);
    bool toggle();
    void setTeleActiveCheck(BoolFn tele_active) { tele_active_ = std::move(tele_active); }
    void setZoomAnimatingCheck(BoolFn zoom_animating) { zoom_animating_ = std::move(zoom_animating); }
    void setZoomMagGetter(std::function<float()> zoom_mag) { zoom_mag_ = std::move(zoom_mag); }
    void setBestFvGetter(std::function<float()> best_fv) { best_fv_ = std::move(best_fv); }
    void setForceGlobalSweep(std::function<void()> force_global) { force_global_ = std::move(force_global); }
    void notifyManualFocus(float cooldown_sec = 4.0f);

    std::string getState() const { return controller_.getStateName(); }
    float getBaselineFv() const { return controller_.getBaselineFv(); }
    float getMotionNoiseFloor() const { return controller_.getMotionNoiseFloor(); }
    float getCooldownRemainSec() const { return controller_.getCooldownRemainSec(sleeper_.nowMs()); }
    int getDropFrames() const { return controller_.getDropFrames(); }
    bool isLowConfidenceHeld() const { return controller_.isLowConfidenceHeld(); }
    bool wasGlobalSearched() const { return controller_.wasGlobalSearched(); }
    int getF6Retries() const { return controller_.getF6Retries(); }

private:
    CafTickInput sampleTickInput();

    SampleFn sample_;
    ConfigFn config_;
    DispatchFn dispatch_auto_;
    InvalidateFn invalidate_prior_;
    BusyFn busy_;
    EngineStateFn engine_state_;
    BoolFn last_search_global_;
    BoolFn last_search_low_confidence_;
    BoolFn motor_online_;
    BoolFn tele_active_;
    BoolFn zoom_animating_;
    std::function<float()> zoom_mag_;
    std::function<float()> best_fv_;
    std::function<void()> force_global_;

    SteadySleeper sleeper_;
    CafController controller_;
    std::unique_ptr<CafRunner> runner_;

    std::atomic<AfState> last_engine_state_{AfState::IDLE};
    std::atomic<bool> zoom_was_animating_{false};
    std::atomic<bool> last_tele_active_{true};
    mutable std::mutex runner_mutex_;
};

} // namespace af
} // namespace rkdv
