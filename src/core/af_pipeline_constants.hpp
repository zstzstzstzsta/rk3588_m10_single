#pragma once

#include <cstdint>
#include <cmath>
#include <algorithm>

namespace rkdv {
namespace af {
namespace pipeline {

// -----------------------------------------------------------------------------
// 1. Resolution, ROI and Sensor Defaults
// -----------------------------------------------------------------------------
constexpr int kDefaultSensorWidth = 2688;
constexpr int kDefaultSensorHeight = 1520;
constexpr int kDefault1080pWidth = 1920;
constexpr int kDefault1080pHeight = 1080;

constexpr int kDefaultEvalRoiSize = 512; ///< Fixed physical AF evaluation ROI window size (512x512, invariant across resolutions)
constexpr int kMinRoiSize = 64;          ///< Minimum allowable ROI dimension (pixels)

/**
 * @brief Dynamically calculate equivalent projected RGN reticle size on display/stream frame.
 * @param eval_roi_size Physical evaluation ROI size on input sensor frame (e.g. 512).
 * @param in_h Input/Sensor frame height (e.g. 1520).
 * @param out_h Output/Stream frame height (e.g. 1080 or 1520).
 * @param min_size Minimum allowable clamped size (default kMinRoiSize).
 * @return Dynamically scaled and even-aligned RGN reticle size.
 */
inline int calcProjectedRoiSize(int eval_roi_size, int in_h, int out_h, int min_size = kMinRoiSize) {
    if (in_h <= 0 || out_h <= 0 || eval_roi_size <= 0) return eval_roi_size;
    if (in_h == out_h) return eval_roi_size;
    int proj = static_cast<int>(std::round(static_cast<float>(eval_roi_size) * out_h / in_h));
    proj = std::max(min_size, (proj / 2) * 2);
    return proj;
}

/**
 * @brief Dynamically project physical ROI coordinates from input sensor space to output stream space.
 * @param in_cx Center X on input frame.
 * @param in_cy Center Y on input frame.
 * @param in_w Input frame width.
 * @param in_h Input frame height.
 * @param out_w Output frame width.
 * @param out_h Output frame height.
 * @param out_cx Projected center X on output frame.
 * @param out_cy Projected center Y on output frame.
 */
inline void projectRoiCoordinates(int in_cx, int in_cy, int in_w, int in_h,
                                 int out_w, int out_h, int &out_cx, int &out_cy) {
    if (in_w <= 0 || in_h <= 0 || out_w <= 0 || out_h <= 0 || (in_w == out_w && in_h == out_h)) {
        out_cx = in_cx;
        out_cy = in_cy;
        return;
    }
    out_cx = static_cast<int>(std::round(static_cast<float>(in_cx) * out_w / in_w));
    out_cy = static_cast<int>(std::round(static_cast<float>(in_cy) * out_h / in_h));
}

// -----------------------------------------------------------------------------
// 2. Evaluator Algorithm Constants
// -----------------------------------------------------------------------------
constexpr float kDefaultSobelNoiseThreshold = 60.0f;
constexpr int kBoxFilterWindowRadius = 3;  ///< Window radius for 7x7 BoxFilter (2 * 3 + 1 = 7)
constexpr int kMedianFilterWindowSize = 9; ///< 3x3 median filter pixel count
constexpr int kMedianFilterMedianIdx = 4;  ///< Median element index after sorting 9 elements

// -----------------------------------------------------------------------------
// 3. ITU-R BT.601 Color Matrix (NV12 YUV -> RGB24)
// R = Y + 1.402 * (V - 128)
// G = Y - 0.344136 * (U - 128) - 0.714136 * (V - 128)
// B = Y + 1.772 * (U - 128)
// -----------------------------------------------------------------------------
constexpr float kYuvToRgbCoeffR_V = 1.402f;
constexpr float kYuvToRgbCoeffG_U = -0.344136f;
constexpr float kYuvToRgbCoeffG_V = -0.714136f;
constexpr float kYuvToRgbCoeffB_U = 1.772f;
constexpr int kYuvChromaCenter = 128;

// -----------------------------------------------------------------------------
// 4. Video Encoder (VENC) & Streaming Defaults
// -----------------------------------------------------------------------------
constexpr int kDefaultVencH264Chn = 0;           ///< Primary H.264 RTSP channel
constexpr int kDefaultVencJpegChn = 1;           ///< Hardware JPEG channel for Web MJPEG & Snapshot

constexpr uint32_t kDefaultVencProfile = 100;     ///< H.264 High Profile
constexpr uint32_t kDefaultGopSize = 30;          ///< 1 second at 30 fps
constexpr uint32_t kDefaultBitrateKbps = 6000;    ///< 6000 kbps (6 Mbps for 4M stream)
constexpr uint32_t kDefaultFramerateNum = 30;
constexpr uint32_t kDefaultFramerateDen = 1;

constexpr int kDefaultRtspWidth = 2688;
constexpr int kDefaultRtspHeight = 1520;
constexpr int kDefaultRtspBitrateKbps = 6000;
constexpr int kDefaultRtspFps = 30;
constexpr int kDefaultRtspGop = 30;

constexpr int kDefaultJpegSnapshotQuality = 85;
constexpr int kDefaultMjpegStreamQuality = 75;
constexpr int kDefaultMjpegStreamWidth = 1280;
constexpr int kDefaultMjpegStreamHeight = 720;
constexpr int kDefaultMjpegStreamFps = 15;

// -----------------------------------------------------------------------------
// 5. Default Network Ports
// -----------------------------------------------------------------------------
constexpr int kDefaultHttpPort = 8088;
constexpr int kDefaultRtspPort = 554;
constexpr int kDefaultUdpDiscoveryPort = 8899;

// -----------------------------------------------------------------------------
// 6. Input & Key Service Parameters
// -----------------------------------------------------------------------------
constexpr uint32_t kDefaultLongPressThresholdMs = 300;
constexpr int kKeyPollTickMs = 20;

} // namespace pipeline
} // namespace af
} // namespace rkdv
