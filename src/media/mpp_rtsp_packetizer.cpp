#include "mpp_rtsp_packetizer.hpp"

#include <algorithm>

namespace rkdv {
namespace media {

bool hasParameterSetHeader(const uint8_t *data, size_t len, const std::string &codec) {
    if (!data || len < 5) {
        return false;
    }
    const size_t scan_len = std::min<size_t>(len, 512);
    const bool is_h264 = (codec == "h264");
    for (size_t i = 0; i + 4 < scan_len; ++i) {
        if (data[i] == 0 && data[i + 1] == 0) {
            size_t header_offset = 0;
            if (data[i + 2] == 0 && data[i + 3] == 1 && i + 4 < scan_len) {
                header_offset = i + 4;
            } else if (data[i + 2] == 1 && i + 3 < scan_len) {
                header_offset = i + 3;
            }
            if (header_offset > 0) {
                const uint8_t nal_hdr = data[header_offset];
                if (is_h264) {
                    if ((nal_hdr & 0x1f) == 7) return true; // H.264 SPS
                } else {
                    if (((nal_hdr >> 1) & 0x3f) == 32) return true; // H.265 VPS
                }
            }
        }
    }
    return false;
}

void MppFrameAssembler::reset() {
    buf_.clear();
    pts_us_ = 0;
    is_keyframe_ = false;
    has_param_set_ = false;
}

bool MppFrameAssembler::appendPartition(const uint8_t *data,
                                        size_t len,
                                        uint64_t pts_us,
                                        bool is_intra,
                                        bool is_eoi,
                                        const std::string &codec,
                                        const std::vector<uint8_t> &header_cache,
                                        std::vector<uint8_t> &out_frame,
                                        uint64_t &out_pts_us) {
    if (pts_us_ == 0 && pts_us != 0) {
        pts_us_ = pts_us;
    }
    if (is_intra) {
        is_keyframe_ = true;
    }
    if (data && len > 0) {
        if (!has_param_set_ && hasParameterSetHeader(data, len, codec)) {
            has_param_set_ = true;
        }
        buf_.insert(buf_.end(), data, data + len);
    }

    if (!is_eoi) {
        return false;
    }

    if (buf_.empty()) {
        reset();
        return false;
    }

    if (is_keyframe_ && !has_param_set_ && !header_cache.empty()) {
        out_frame.clear();
        out_frame.reserve(header_cache.size() + buf_.size());
        out_frame.insert(out_frame.end(), header_cache.begin(), header_cache.end());
        out_frame.insert(out_frame.end(), buf_.begin(), buf_.end());
    } else {
        out_frame = std::move(buf_);
    }
    out_pts_us = pts_us_;
    reset();
    return true;
}

RtspPllClock::RtspPllClock(int fps) {
    reset(fps);
}

void RtspPllClock::reset(int fps) {
    fps_ = std::max(1, fps);
    initialized_ = false;
    last_pts_us_ = 0;
    last_wall_us_ = 0;
    window_start_time_ = 0;
    window_frames_ = 0;
    smooth_interval_us_ = 1000000.0 / static_cast<double>(fps_);
}

uint64_t RtspPllClock::nextPts(uint64_t now_us) {
    if (!initialized_) {
        last_pts_us_ = now_us;
        last_wall_us_ = now_us;
        window_start_time_ = now_us;
        window_frames_ = 0;
        smooth_interval_us_ = 1000000.0 / static_cast<double>(fps_);
        initialized_ = true;
        return now_us;
    }

    window_frames_++;
    const int64_t elapsed_us = static_cast<int64_t>(now_us) - static_cast<int64_t>(window_start_time_);
    if (elapsed_us >= 1000000 && window_frames_ >= 5) {
        const double measured_fps = (static_cast<double>(window_frames_) * 1000000.0) / static_cast<double>(elapsed_us);
        if (measured_fps >= 5.0 && measured_fps <= 60.0) {
            const double target_interval = 1000000.0 / measured_fps;
            smooth_interval_us_ = 0.8 * smooth_interval_us_ + 0.2 * target_interval;
        }
        window_start_time_ = now_us;
        window_frames_ = 0;
    }

    const int64_t wall_delta = static_cast<int64_t>(now_us) - static_cast<int64_t>(last_wall_us_);
    last_wall_us_ = now_us;

    if (wall_delta > 400000 || wall_delta < -100000) {
        last_pts_us_ = now_us;
        window_start_time_ = now_us;
        window_frames_ = 0;
        smooth_interval_us_ = 1000000.0 / static_cast<double>(fps_);
        return now_us;
    }

    uint64_t next_pts = last_pts_us_ + static_cast<uint64_t>(smooth_interval_us_ + 0.5);
    const int64_t drift = static_cast<int64_t>(now_us) - static_cast<int64_t>(next_pts);
    const int64_t correction = static_cast<int64_t>(static_cast<double>(drift) * 0.1);
    if (correction < 0 && static_cast<uint64_t>(-correction) > next_pts) {
        next_pts = 0;
    } else {
        next_pts += static_cast<uint64_t>(correction);
    }

    const uint64_t nominal_interval_us = static_cast<uint64_t>(1000000.0 / static_cast<double>(std::max(1, fps_)));
    uint64_t min_step = static_cast<uint64_t>(smooth_interval_us_ * 0.6);
    const uint64_t floor_step = std::max<uint64_t>(5000, nominal_interval_us / 3);
    if (min_step < floor_step) {
        min_step = floor_step;
    }

    if (next_pts > now_us + 100000) {
        next_pts = now_us + 100000;
    }
    if (next_pts < last_pts_us_ + min_step) {
        next_pts = last_pts_us_ + min_step;
    }

    last_pts_us_ = next_pts;
    return next_pts;
}

} // namespace media
} // namespace rkdv
