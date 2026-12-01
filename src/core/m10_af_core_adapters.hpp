#pragma once

#include <rkdv_m10_lens/lens_motor_base.hpp>
#include <rkdv_m10_lens/m10_lens_motor.hpp>
#include <rkdv_af_core/af_interfaces.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>

namespace rkdv {
namespace af {

/**
 * @brief Thin adapter bridging M10 ILensMotor to rkdv_af_core IFocusActuator.
 */
class M10FocusActuatorAdapter : public IFocusActuator {
public:
    explicit M10FocusActuatorAdapter(ILensMotor *motor = nullptr) : motor_(motor) {}

    void attachMotor(ILensMotor *motor) { motor_ = motor; }
    ILensMotor *motor() const { return motor_; }
    void setLeaseOwner(const std::string &owner) { lease_owner_ = owner; }
    const std::string &leaseOwner() const { return lease_owner_; }

    bool moveTo(int step) override {
        if (!motor_) return false;
        bool ok = false;
        if (!lease_owner_.empty()) {
            if (auto *m10 = dynamic_cast<M10LensMotor *>(motor_)) {
                ok = m10->moveTo(step, false, lease_owner_);
            } else {
                ok = motor_->moveTo(step, false);
            }
        } else {
            ok = motor_->moveTo(step, false);
        }
        if (ok) {
            const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            last_ack_us_.store(now_us, std::memory_order_release);
        }
        return ok;
    }

    int getCurrentStep() const override {
        return motor_ ? motor_->getCurrentStep() : 0;
    }

    int getMinStep() const override {
        return motor_ ? motor_->getMinStep() : 0;
    }

    int getMaxStep() const override {
        return motor_ ? motor_->getMaxStep() : 0;
    }

    void setTravelRange(int lo, int hi) override {
        if (motor_) motor_->setTravelRange(lo, hi);
    }

    int syncPosition() override {
        return motor_ ? motor_->syncPosition() : 0;
    }

    bool isPositionValid() const override {
        return motor_ ? motor_->isPositionValid() : false;
    }

    void stop() override {
        if (motor_) motor_->stop();
    }

    float getCurrentZoomMag() const override {
        return motor_ ? motor_->getCurrentZoomMag() : 1.0f;
    }

    int consumeLastMoveDelta() override {
        return motor_ ? motor_->consumeLastMoveDelta() : 0;
    }

    int64_t getLastAckTimestampUs() const override {
        return last_ack_us_.load(std::memory_order_acquire);
    }

private:
    ILensMotor *motor_ = nullptr;
    std::string lease_owner_;
    std::atomic<int64_t> last_ack_us_{0};
};

/**
 * @brief Thin adapter bridging M10 stats sampling / ROI callbacks to IFocusStatsProvider.
 */
class M10FocusStatsProviderAdapter : public IFocusStatsProvider {
public:
    using SampleFn = std::function<AfFrameStats()>;
    using RoiFn = std::function<void(int, int, int)>;

    M10FocusStatsProviderAdapter(SampleFn sample_fn = nullptr, RoiFn roi_fn = nullptr)
        : sample_fn_(std::move(sample_fn)), roi_fn_(std::move(roi_fn)) {}

    AfFrameStats sampleSettledStats(int64_t min_ack_us, int timeout_ms, int skip_frames) override {
        (void)min_ack_us;
        (void)timeout_ms;
        (void)skip_frames;
        return sample_fn_ ? sample_fn_() : AfFrameStats{};
    }

    void updateEvalRoi(int cx, int cy, int size) override {
        if (roi_fn_) roi_fn_(cx, cy, size);
    }

private:
    SampleFn sample_fn_;
    RoiFn roi_fn_;
};

/**
 * @brief Thin adapter bridging M10 logging/state callbacks to ITelemetrySink.
 */
class M10TelemetrySinkAdapter : public ITelemetrySink {
public:
    using LogFn = std::function<void(const std::string &, int, float, const std::string &)>;
    using StateFn = std::function<void(AfState, int, float)>;
    using GlobalSweepFn = std::function<void(bool)>;

    M10TelemetrySinkAdapter(LogFn log_fn = nullptr,
                            StateFn state_fn = nullptr,
                            GlobalSweepFn global_sweep_fn = nullptr)
        : log_fn_(std::move(log_fn)),
          state_fn_(std::move(state_fn)),
          global_sweep_fn_(std::move(global_sweep_fn)) {}

    void logEvent(const std::string &op_type, int target_step, int current_step,
                  uint32_t frame_id, uint64_t sharpness, uint32_t luminance,
                  float normalized_fv, const std::string &method,
                  const std::string &notes,
                  int64_t motor_ack_us = 0, int64_t frame_ts_us = 0) override {
        (void)target_step;
        (void)frame_id;
        (void)sharpness;
        (void)luminance;
        (void)method;
        (void)motor_ack_us;
        (void)frame_ts_us;
        if (log_fn_) log_fn_(op_type, current_step, normalized_fv, notes);
    }

    void onAfStateTransition(AfState state, int step, float fv) override {
        if (state_fn_) state_fn_(state, step, fv);
    }

    void onNeedsGlobalSweepChanged(bool needs_sweep) override {
        if (global_sweep_fn_) global_sweep_fn_(needs_sweep);
    }

private:
    LogFn log_fn_;
    StateFn state_fn_;
    GlobalSweepFn global_sweep_fn_;
};

} // namespace af
} // namespace rkdv
