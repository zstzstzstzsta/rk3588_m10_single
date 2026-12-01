#pragma once

#include <rkdv_af_core/af_constants.hpp>

namespace rkdv {
namespace af {
namespace timing {

// M10 serial/hardware lifecycle timing constants not defined in rkdv_af_core
constexpr int kSerialPortOpenStabilizeMs = 1000;
constexpr int kMotorInitCommandIntervalMs = 50;
constexpr int kMotorZeroingCalibrateDelayMs = 1000;

constexpr int kSerialPingTimeoutMs = 250;
constexpr int kSerialReadPosTimeoutMs = 250;
constexpr int kSerialReadPpwTimeoutMs = 250;
constexpr int kSerialZoomMoveTimeoutMs = 25000;
constexpr int kSerialZoomStepTimeoutMs = 10000;
constexpr int kSerialHomingTimeoutMs = 60000;
constexpr int kSerialStopTimeoutMs = 250;
constexpr int kSerialGenericCmdTimeoutMs = 250;

} // namespace timing
} // namespace af
} // namespace rkdv
