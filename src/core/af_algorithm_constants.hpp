#pragma once

#include <rkdv_af_core/af_constants.hpp>
#include <rkdv_af_core/af_math_utils.hpp>

namespace rkdv {
namespace af {
namespace algorithm {

// Parabola fit tolerances (forwarded from rkdv::af::math for backward compatibility)
constexpr double kParabola5PointMinDet = math::kParabola5PointMinDet;
constexpr double kParabola3PointMinDenom = math::kParabola3PointMinDenom;

// ISP High-Frequency Statistics Calculation (RK3588 ISP30 RKAIQ Adapter)
constexpr float kGaussianLutCenter = 7.0f;
constexpr float kGaussianLutSigma = 3.5f;
constexpr float kIspHfLowFreqWeight = 0.8f;
constexpr float kIspMinLumaRef = 25.0f;
constexpr float kIspHighLumaScale = 0.25f;

} // namespace algorithm
} // namespace af
} // namespace rkdv
