#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rkdv {
namespace media {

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
