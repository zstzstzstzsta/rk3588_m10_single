#pragma once

#include <rkdv_af_core/af_constants.hpp>

namespace rkdv {
namespace af {
namespace caf {

// M10-specific CAF aliases and pending TTL (2000ms for M10 dual-camera)
constexpr int kDefaultLoopMs = kLoopMs;
constexpr int kPendingTtlMs = 2000;
constexpr float kDefaultPostLockCooldownSec = kPostLockCooldownSec;
constexpr float kDefaultPostLockGlobalCooldownSec = kPostLockGlobalCooldownSec;
constexpr float kDefaultZoomCooldownSec = kZoomCooldownSec;

} // namespace caf
} // namespace af
} // namespace rkdv
