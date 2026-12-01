#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rkdv {
namespace media {

struct MppRtspConfig {
    int width{4000};
    int height{3000};
    int fps{30};
    int gop{30};
    int port{554};
    std::string mount_path{"/live/0"};
    std::string codec{"h265"};      // "h265" | "h264"
    std::string rc_mode{"cbr"};     // "cbr" | "vbr"
    int bitrate_kbps{40000};
    bool slice_split{true};
    int slice_size_kb{500};
};

struct RtspCropRect {
    int x{0};
    int y{0};
    int w{0};
    int h{0};
};

/**
 * @brief Compute even-aligned centered source crop rectangle for aspect-ratio-preserving
 *        RGA scaling from (src_w x src_h) to (dst_w x dst_h).
 */
inline RtspCropRect computeRtspSourceCropRect(int src_w, int src_h, int dst_w, int dst_h) {
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return {0, 0, src_w, src_h};
    }
    const int64_t lhs = static_cast<int64_t>(src_w) * static_cast<int64_t>(dst_h);
    const int64_t rhs = static_cast<int64_t>(dst_w) * static_cast<int64_t>(src_h);
    if (lhs == rhs) {
        return {0, 0, src_w, src_h};
    }
    if (lhs < rhs) {
        const int crop_w = std::max(2, src_w & ~1);
        const int raw_h = static_cast<int>(std::llround(static_cast<double>(src_w) * dst_h / dst_w));
        const int crop_h = std::max(2, std::min(src_h, raw_h) & ~1);
        const int y = std::max(0, ((src_h - crop_h) / 2) & ~1);
        return {0, y, crop_w, crop_h};
    }
    const int crop_h = std::max(2, src_h & ~1);
    const int raw_w = static_cast<int>(std::llround(static_cast<double>(src_h) * dst_w / dst_h));
    const int crop_w = std::max(2, std::min(src_w, raw_w) & ~1);
    const int x = std::max(0, ((src_w - crop_w) / 2) & ~1);
    return {x, 0, crop_w, crop_h};
}

inline int align16(int v) {
    return (v + 15) & ~15;
}

inline size_t nv12AlignedBufferSize(int width, int height) {
    const int hs = align16(width);
    const int vs = align16(height);
    return static_cast<size_t>(hs) * static_cast<size_t>(vs) * 3 / 2;
}

/**
 * @brief Check whether an Annex-B NALU buffer contains a parameter-set header:
 *        - H.265: VPS (nal_unit_type == 32)
 *        - H.264: SPS (nal_unit_type == 7)
 */
bool hasParameterSetHeader(const uint8_t *data, size_t len, const std::string &codec);

/**
 * @brief Reassembles multi-slice MPP partitions (MPP_ENC_SPLIT_BY_BYTE) into
 *        a complete access unit and injects cached VPS/SPS/PPS on IDR keyframes
 *        when missing.
 */
class MppFrameAssembler {
public:
    void reset();

    /**
     * @brief Append one MPP partition packet.
     * @return true when EOI is reached and out_frame is ready for transmission.
     */
    bool appendPartition(const uint8_t *data,
                         size_t len,
                         uint64_t pts_us,
                         bool is_intra,
                         bool is_eoi,
                         const std::string &codec,
                         const std::vector<uint8_t> &header_cache,
                         std::vector<uint8_t> &out_frame,
                         uint64_t &out_pts_us);

private:
    std::vector<uint8_t> buf_;
    uint64_t pts_us_{0};
    bool is_keyframe_{false};
    bool has_param_set_{false};
};

/**
 * @brief Frame-rate-adaptive monotonic PLL PTS generator (fixes 35ms 15fps floor
 *        that caused forward drift at 30fps).
 */
class RtspPllClock {
public:
    explicit RtspPllClock(int fps = 30);

    void reset(int fps);
    uint64_t nextPts(uint64_t now_us);
    double smoothIntervalUs() const { return smooth_interval_us_; }

private:
    int fps_{30};
    bool initialized_{false};
    uint64_t last_pts_us_{0};
    uint64_t last_wall_us_{0};
    uint64_t window_start_time_{0};
    uint64_t window_frames_{0};
    double smooth_interval_us_{33333.333};
};

} // namespace media
} // namespace rkdv
