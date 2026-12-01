#include "mpp_rtsp_encoder.hpp"

#include <im2d.h>
#include <rga.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <iomanip>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {

// Override setsockopt called by librtsp.a to enforce 16 MB socket buffers
int setsockopt(int sockfd, int level, int optname, const void *optval, socklen_t optlen) {
    static auto real_setsockopt =
        reinterpret_cast<int (*)(int, int, int, const void *, socklen_t)>(dlsym(RTLD_NEXT, "setsockopt"));
    if (!real_setsockopt) return -1;

    if (level == SOL_SOCKET && (optname == SO_SNDBUF || optname == SO_RCVBUF)) {
        int buf_size = 16777216; // 16 MB
        return real_setsockopt(sockfd, level, optname, &buf_size, sizeof(buf_size));
    }
    return real_setsockopt(sockfd, level, optname, optval, optlen);
}

// Override send called by librtsp.a (which passes flags=0) to prevent EAGAIN truncation on large IDR bursts.
// IMPORTANT: Non-blocking callers (e.g., Web MJPEG sendAllNonBlock) pass MSG_DONTWAIT and bypass this loop!
ssize_t send(int sockfd, const void *buf, size_t len, int flags) {
    static auto real_send =
        reinterpret_cast<ssize_t (*)(int, const void *, size_t, int)>(dlsym(RTLD_NEXT, "send"));
    if (!real_send) return -1;

    if (flags & MSG_DONTWAIT) {
        return real_send(sockfd, buf, len, flags | MSG_NOSIGNAL);
    }

    const uint8_t *ptr = static_cast<const uint8_t *>(buf);
    size_t remaining = len;

    while (remaining > 0) {
        ssize_t n = real_send(sockfd, ptr, remaining, flags | MSG_NOSIGNAL);
        if (n > 0) {
            ptr += n;
            remaining -= static_cast<size_t>(n);
        } else if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd {};
                pfd.fd = sockfd;
                pfd.events = POLLOUT;
                int ret = poll(&pfd, 1, 200);
                if (ret <= 0) {
                    return (len - remaining > 0) ? static_cast<ssize_t>(len - remaining) : -1;
                }
                continue;
            } else if (errno == EINTR) {
                continue;
            } else {
                return -1;
            }
        } else {
            break;
        }
    }
    return static_cast<ssize_t>(len - remaining);
}

} // extern "C"

namespace rkdv {
namespace media {

MppRtspEncoder::MppRtspEncoder(const MppRtspConfig &cfg)
    : cfg_(cfg),
      hor_stride_(align16(cfg.width)),
      ver_stride_(align16(cfg.height)),
      pll_clock_(cfg.fps) {
    last_stat_time_ = std::chrono::steady_clock::now();
}

MppRtspEncoder::~MppRtspEncoder() {
    stop();
}

bool MppRtspEncoder::start() {
    if (running_.load()) return true;
    if (!initEncoder()) {
        return false;
    }
    running_.store(true);
    event_thread_ = std::thread(&MppRtspEncoder::eventLoopThread, this);
    encode_thread_ = std::thread(&MppRtspEncoder::encodeWorkerThread, this);
    tx_thread_ = std::thread(&MppRtspEncoder::txWorkerThread, this);
    return true;
}

void MppRtspEncoder::stop() {
    if (!running_.exchange(false) && !encoder_inited_) {
        return;
    }
    pool_cv_.notify_all();
    tx_cv_.notify_all();

    if (encode_thread_.joinable()) encode_thread_.join();
    if (tx_thread_.joinable()) tx_thread_.join();
    if (event_thread_.joinable()) event_thread_.join();

    deinitEncoder();

    {
        std::lock_guard<std::mutex> lock(rtsp_mutex_);
        if (rtsp_session_) {
            rtsp_del_session(rtsp_session_);
            rtsp_session_ = nullptr;
        }
        if (rtsp_demo_) {
            rtsp_del_demo(rtsp_demo_);
            rtsp_demo_ = nullptr;
        }
    }
}

int MppRtspEncoder::getClientCount() const {
    return 0;
}

bool MppRtspEncoder::initEncoder() {
    if (encoder_inited_) return true;

    const MppCodingType coding = (cfg_.codec == "h264") ? MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;
    MPP_RET ret = mpp_create(&mpp_ctx_, &mpp_mpi_);
    if (ret != MPP_OK || !mpp_ctx_ || !mpp_mpi_) {
        std::cerr << "[MPP_RTSP ERR] mpp_create failed: " << ret << "\n";
        return false;
    }

    ret = mpp_init(mpp_ctx_, MPP_CTX_ENC, coding);
    if (ret != MPP_OK) {
        std::cerr << "[MPP_RTSP ERR] mpp_init failed: " << ret << "\n";
        mpp_destroy(mpp_ctx_);
        mpp_ctx_ = nullptr;
        mpp_mpi_ = nullptr;
        return false;
    }

    MppEncCfg cfg = nullptr;
    mpp_enc_cfg_init(&cfg);
    mpp_mpi_->control(mpp_ctx_, MPP_ENC_GET_CFG, cfg);

    mpp_enc_cfg_set_s32(cfg, "prep:width", cfg_.width);
    mpp_enc_cfg_set_s32(cfg, "prep:height", cfg_.height);
    mpp_enc_cfg_set_s32(cfg, "prep:hor_stride", hor_stride_);
    mpp_enc_cfg_set_s32(cfg, "prep:ver_stride", ver_stride_);
    mpp_enc_cfg_set_s32(cfg, "prep:format", MPP_FMT_YUV420SP);
    mpp_enc_cfg_set_s32(cfg, "prep:range", MPP_FRAME_RANGE_JPEG);

    const MppEncRcMode rc_mode = (cfg_.rc_mode == "cbr") ? MPP_ENC_RC_MODE_CBR : MPP_ENC_RC_MODE_VBR;
    const long clamped_bps = std::clamp<long>(static_cast<long>(cfg_.bitrate_kbps) * 1000L, 2000000L, 150000000L);

    mpp_enc_cfg_set_s32(cfg, "rc:mode", rc_mode);
    mpp_enc_cfg_set_s32(cfg, "rc:bps_target", static_cast<int>(clamped_bps));
    if (rc_mode == MPP_ENC_RC_MODE_CBR) {
        mpp_enc_cfg_set_s32(cfg, "rc:bps_max", static_cast<int>(clamped_bps * 17 / 16));
        mpp_enc_cfg_set_s32(cfg, "rc:bps_min", static_cast<int>(clamped_bps * 15 / 16));
    } else {
        mpp_enc_cfg_set_s32(cfg, "rc:bps_max", static_cast<int>(clamped_bps * 17 / 16));
        mpp_enc_cfg_set_s32(cfg, "rc:bps_min", static_cast<int>(clamped_bps * 1 / 16));
    }

    mpp_enc_cfg_set_s32(cfg, "rc:fps_in_num", cfg_.fps);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_in_denom", 1);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_out_num", cfg_.fps);
    mpp_enc_cfg_set_s32(cfg, "rc:fps_out_denom", 1);
    mpp_enc_cfg_set_s32(cfg, "rc:gop", cfg_.gop);
    mpp_enc_cfg_set_u32(cfg, "rc:drop_mode", MPP_ENC_RC_DROP_FRM_DISABLED);

    mpp_enc_cfg_set_s32(cfg, "rc:qp_init", -1);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_min", 10);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_max", 51);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_min_i", 10);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_max_i", 51);
    mpp_enc_cfg_set_s32(cfg, "rc:qp_ip", 2);
    mpp_enc_cfg_set_s32(cfg, "rc:fqp_min_i", 10);
    mpp_enc_cfg_set_s32(cfg, "rc:fqp_max_i", 45);
    mpp_enc_cfg_set_s32(cfg, "rc:fqp_min_p", 10);
    mpp_enc_cfg_set_s32(cfg, "rc:fqp_max_p", 45);

    if (cfg_.codec == "h264") {
        mpp_enc_cfg_set_s32(cfg, "h264:profile", 100); // High Profile
        mpp_enc_cfg_set_s32(cfg, "h264:level", 52);    // Level 5.2
    } else {
        mpp_enc_cfg_set_s32(cfg, "h265:profile", 1);   // Main Profile
        mpp_enc_cfg_set_s32(cfg, "h265:tier", 1);      // High Tier
        mpp_enc_cfg_set_s32(cfg, "h265:level", 183);   // Level 6.1
        mpp_enc_cfg_set_s32(cfg, "h265:diff_cu_qp_delta_depth", 0);
    }

    if (cfg_.slice_split) {
        const int slice_bytes = std::clamp(cfg_.slice_size_kb, 64, 2048) * 1024;
        mpp_enc_cfg_set_s32(cfg, "split:mode", 1); // MPP_ENC_SPLIT_BY_BYTE
        mpp_enc_cfg_set_s32(cfg, "split:arg", slice_bytes);
    } else {
        mpp_enc_cfg_set_s32(cfg, "split:mode", 0);
        mpp_enc_cfg_set_s32(cfg, "split:arg", 0);
    }

    mpp_enc_cfg_set_s32(cfg, "codec:header_mode", MPP_ENC_HEADER_MODE_EACH_IDR);

    ret = mpp_mpi_->control(mpp_ctx_, MPP_ENC_SET_CFG, cfg);
    mpp_enc_cfg_deinit(cfg);
    if (ret != MPP_OK) {
        std::cerr << "[MPP_RTSP ERR] MPP_ENC_SET_CFG failed: " << ret << "\n";
        deinitEncoder();
        return false;
    }

    ret = mpp_buffer_group_get_internal(&buf_group_, MPP_BUFFER_TYPE_DRM);
    if (ret != MPP_OK || !buf_group_) {
        std::cerr << "[MPP_RTSP ERR] mpp_buffer_group_get_internal failed: " << ret << "\n";
        deinitEncoder();
        return false;
    }

    const size_t slot_bytes = nv12AlignedBufferSize(cfg_.width, cfg_.height);
    slot_pool_.resize(kPoolSize);
    free_slots_.clear();
    ready_slots_.clear();

    for (size_t i = 0; i < kPoolSize; ++i) {
        ret = mpp_buffer_get(buf_group_, &slot_pool_[i].mpp_buf, slot_bytes);
        if (ret != MPP_OK || !slot_pool_[i].mpp_buf) {
            std::cerr << "[MPP_RTSP ERR] mpp_buffer_get failed for slot " << i << ": " << ret << "\n";
            deinitEncoder();
            return false;
        }
        slot_pool_[i].dma_fd = mpp_buffer_get_fd(slot_pool_[i].mpp_buf);
        if (slot_pool_[i].dma_fd < 0) {
            std::cerr << "[MPP_RTSP ERR] mpp_buffer_get_fd failed for slot " << i << "\n";
            deinitEncoder();
            return false;
        }
        free_slots_.push_back(static_cast<int>(i));
    }

    std::vector<uint8_t> hdr_buf(4096, 0);
    MppPacket extra_pkt = nullptr;
    if (mpp_packet_init(&extra_pkt, hdr_buf.data(), hdr_buf.size()) == MPP_OK && extra_pkt) {
        mpp_packet_set_length(extra_pkt, 0);
        ret = mpp_mpi_->control(mpp_ctx_, MPP_ENC_GET_HDR_SYNC, extra_pkt);
        if (ret == MPP_OK) {
            const size_t extra_len = mpp_packet_get_length(extra_pkt);
            if (extra_len > 0) {
                const uint8_t *p = static_cast<const uint8_t *>(mpp_packet_get_pos(extra_pkt));
                header_cache_.assign(p, p + extra_len);
                std::cout << "[MPP_RTSP] Header (" << cfg_.codec << ") cached via GET_HDR_SYNC: "
                          << extra_len << " bytes\n";
            }
        }
        mpp_packet_deinit(&extra_pkt);
    }

    {
        std::lock_guard<std::mutex> lock(rtsp_mutex_);
        rtsp_demo_ = rtsp_new_demo(cfg_.port);
        if (!rtsp_demo_) {
            std::cerr << "[MPP_RTSP ERR] rtsp_new_demo failed on port " << cfg_.port << "\n";
            deinitEncoder();
            return false;
        }
        const std::string path = cfg_.mount_path.empty() ? "/live/0" : cfg_.mount_path;
        rtsp_session_ = rtsp_new_session(rtsp_demo_, path.c_str());
        if (!rtsp_session_) {
            std::cerr << "[MPP_RTSP ERR] rtsp_new_session failed for " << path << "\n";
            rtsp_del_demo(rtsp_demo_);
            rtsp_demo_ = nullptr;
            deinitEncoder();
            return false;
        }
        const int codec_id = (cfg_.codec == "h264") ? RTSP_CODEC_ID_VIDEO_H264 : RTSP_CODEC_ID_VIDEO_H265;
        const uint8_t *extra_data = header_cache_.empty() ? nullptr : header_cache_.data();
        const int extra_len = static_cast<int>(header_cache_.size());
        rtsp_set_video(rtsp_session_, codec_id, extra_data, extra_len);
        rtsp_sync_video_ts(rtsp_session_, rtsp_get_reltime(), rtsp_get_ntptime());
        std::cout << "[MPP_RTSP] Mount point registered: rtsp://0.0.0.0:" << cfg_.port << path
                  << " (" << cfg_.width << "x" << cfg_.height << " stride=" << hor_stride_ << "x" << ver_stride_
                  << " @" << cfg_.fps << "fps " << cfg_.codec << " " << (cfg_.bitrate_kbps / 1000.0)
                  << "Mbps slice_split=" << (cfg_.slice_split ? "on" : "off") << ")\n";
    }

    pll_clock_.reset(cfg_.fps);
    assembler_.reset();
    encoder_inited_ = true;
    return true;
}

void MppRtspEncoder::deinitEncoder() {
    if (mpp_ctx_) {
        if (mpp_mpi_) {
            mpp_mpi_->reset(mpp_ctx_);
        }
        mpp_destroy(mpp_ctx_);
        mpp_ctx_ = nullptr;
        mpp_mpi_ = nullptr;
    }
    for (auto &slot : slot_pool_) {
        if (slot.mpp_buf) {
            mpp_buffer_put(slot.mpp_buf);
            slot.mpp_buf = nullptr;
        }
        slot.dma_fd = -1;
    }
    slot_pool_.clear();
    free_slots_.clear();
    ready_slots_.clear();
    if (buf_group_) {
        mpp_buffer_group_put(buf_group_);
        buf_group_ = nullptr;
    }
    encoder_inited_ = false;
}

void MppRtspEncoder::eventLoopThread() {
    while (running_.load()) {
        {
            std::lock_guard<std::mutex> lock(rtsp_mutex_);
            if (rtsp_demo_) {
                rtsp_do_event(rtsp_demo_);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void MppRtspEncoder::pushV4l2DmaBuf(int src_dma_fd, int src_w, int src_h) {
    if (src_dma_fd < 0 || !running_.load() || !encoder_inited_) {
        return;
    }

    if (cfg_.fps > 0 && cfg_.fps < 30) {
        const auto now = std::chrono::steady_clock::now();
        const auto interval = std::chrono::microseconds(1000000 / cfg_.fps);
        if (!push_clock_started_) {
            push_clock_started_ = true;
            next_push_time_ = now;
        }
        if (now < next_push_time_) {
            return;
        }
        // Advance the output phase by exactly one interval. If the source
        // stalled, skip the missed slots instead of emitting a catch-up burst.
        do {
            next_push_time_ += interval;
        } while (next_push_time_ <= now);
    }

    int slot_idx = -1;
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        if (!free_slots_.empty()) {
            slot_idx = free_slots_.front();
            free_slots_.pop_front();
        } else if (!ready_slots_.empty()) {
            slot_idx = ready_slots_.front();
            ready_slots_.pop_front();
        }
    }
    if (slot_idx < 0) return;

    rga_buffer_t src = wrapbuffer_fd(src_dma_fd, src_w, src_h, RK_FORMAT_YCbCr_420_SP, src_w, src_h);
    rga_buffer_t dst = wrapbuffer_fd(slot_pool_[slot_idx].dma_fd, cfg_.width, cfg_.height,
                                     RK_FORMAT_YCbCr_420_SP, hor_stride_, ver_stride_);
    const RtspCropRect crop = computeRtspSourceCropRect(src_w, src_h, cfg_.width, cfg_.height);

    IM_STATUS st = IM_STATUS_SUCCESS;
    if (src_w == cfg_.width && src_h == cfg_.height) {
        st = imcopy(src, dst);
    } else if (crop.x == 0 && crop.y == 0 && crop.w == src_w && crop.h == src_h) {
        st = imresize(src, dst);
    } else {
        im_rect srect{crop.x, crop.y, crop.w, crop.h};
        im_rect drect{0, 0, cfg_.width, cfg_.height};
        st = improcess(src, dst, {}, srect, drect, {}, IM_SYNC);
    }
    if (st != IM_STATUS_SUCCESS) {
        std::cerr << "[MPP_RTSP WARN] RGA copy/scale failed: " << imStrError(st) << "\n";
        std::lock_guard<std::mutex> lock(pool_mutex_);
        free_slots_.push_back(slot_idx);
        return;
    }

    slot_pool_[slot_idx].pts_us = pll_clock_.nextPts(rtsp_get_reltime());

    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        ready_slots_.push_back(slot_idx);
    }
    pool_cv_.notify_one();
}

void MppRtspEncoder::encodeWorkerThread() {
    uint64_t enc_frames_count = 0;
    double total_vpu_lat = 0.0;
    auto last_enc_stat = std::chrono::steady_clock::now();

    while (running_.load()) {
        int slot_idx = -1;
        {
            std::unique_lock<std::mutex> lock(pool_mutex_);
            pool_cv_.wait(lock, [this]() { return !running_.load() || !ready_slots_.empty(); });
            if (!running_.load()) break;
            slot_idx = ready_slots_.front();
            ready_slots_.pop_front();
        }
        if (slot_idx < 0) continue;

        auto &slot = slot_pool_[slot_idx];
        const auto t_start = std::chrono::steady_clock::now();

        MppFrame frame = nullptr;
        mpp_frame_init(&frame);
        mpp_frame_set_buffer(frame, slot.mpp_buf);
        mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
        mpp_frame_set_width(frame, cfg_.width);
        mpp_frame_set_height(frame, cfg_.height);
        mpp_frame_set_hor_stride(frame, hor_stride_);
        mpp_frame_set_ver_stride(frame, ver_stride_);
        mpp_frame_set_pts(frame, slot.pts_us);
        mpp_frame_set_eos(frame, 0);

        MPP_RET ret = mpp_mpi_->encode_put_frame(mpp_ctx_, frame);
        if (ret == MPP_OK) {
            assembler_.reset();
            RK_U32 eoi = 1;
            std::vector<uint8_t> assembled;
            uint64_t out_pts = 0;
            bool frame_ready = false;

            do {
                MppPacket packet = nullptr;
                int retry = 0;
                while (running_.load() && retry < 200) {
                    ret = mpp_mpi_->encode_get_packet(mpp_ctx_, &packet);
                    if (ret == MPP_OK && packet) break;
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                    retry++;
                }
                if (!packet) break;

                const void *data = mpp_packet_get_pos(packet);
                const size_t len = mpp_packet_get_length(packet);
                const uint64_t pkt_pts = mpp_packet_get_pts(packet);

                bool is_intra = false;
                MppMeta meta = mpp_packet_get_meta(packet);
                if (meta) {
                    rk_s32 intra_flag = 0;
                    mpp_meta_get_s32(meta, KEY_OUTPUT_INTRA, &intra_flag);
                    is_intra = (intra_flag != 0);
                }

                if (mpp_packet_is_partition(packet)) {
                    eoi = mpp_packet_is_eoi(packet);
                } else {
                    eoi = 1;
                }

                frame_ready = assembler_.appendPartition(
                    static_cast<const uint8_t *>(data), len, pkt_pts, is_intra, (eoi != 0),
                    cfg_.codec, header_cache_, assembled, out_pts);

                mpp_packet_deinit(&packet);
            } while (!eoi && running_.load());

            const auto t_vpu = std::chrono::steady_clock::now();
            total_vpu_lat += std::chrono::duration<double, std::milli>(t_vpu - t_start).count();
            enc_frames_count++;

            if (frame_ready && !assembled.empty()) {
                EncodedFrame ef;
                ef.data = std::move(assembled);
                ef.pts_us = out_pts;
                {
                    std::lock_guard<std::mutex> lock(tx_mutex_);
                    if (tx_queue_.size() >= 2) {
                        tx_queue_.pop_front();
                    }
                    tx_queue_.push_back(std::move(ef));
                }
                tx_cv_.notify_one();
            }
        } else {
            std::cerr << "[MPP_RTSP WARN] encode_put_frame failed: " << ret << "\n";
        }

        mpp_frame_deinit(&frame);

        {
            std::lock_guard<std::mutex> lock(pool_mutex_);
            free_slots_.push_back(slot_idx);
        }

        const auto now = std::chrono::steady_clock::now();
        const double elapsed_sec = std::chrono::duration<double>(now - last_enc_stat).count();
        if (elapsed_sec >= 5.0) {
            const double vpu_fps = static_cast<double>(enc_frames_count) / elapsed_sec;
            const double avg_vpu_ms = total_vpu_lat / static_cast<double>(enc_frames_count ? enc_frames_count : 1);
            std::cout << "[MPP_VPU STAT] Hardware VPU Encode: " << std::fixed << std::setprecision(2)
                      << vpu_fps << " fps (vpu_lat=" << avg_vpu_ms << "ms)\n"
                      << std::flush;
            enc_frames_count = 0;
            total_vpu_lat = 0.0;
            last_enc_stat = now;
        }
    }
}

void MppRtspEncoder::txWorkerThread() {
    uint64_t tx_frames_count = 0;
    double total_tx_lat = 0.0;

    while (running_.load()) {
        EncodedFrame pkt;
        {
            std::unique_lock<std::mutex> lock(tx_mutex_);
            tx_cv_.wait(lock, [this]() { return !running_.load() || !tx_queue_.empty(); });
            if (!running_.load()) break;
            pkt = std::move(tx_queue_.front());
            tx_queue_.pop_front();
        }

        if (!pkt.data.empty()) {
            const auto t_tx0 = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lock(rtsp_mutex_);
                if (rtsp_session_ && rtsp_demo_) {
                    const int sent = rtsp_tx_video(rtsp_session_, pkt.data.data(),
                                                   static_cast<int>(pkt.data.size()), pkt.pts_us);
                    if (sent > 0) {
                        total_bytes_sent_ += static_cast<uint64_t>(sent);
                    }
                    rtsp_do_event(rtsp_demo_);
                }
            }
            const auto t_tx1 = std::chrono::steady_clock::now();
            total_tx_lat += std::chrono::duration<double, std::milli>(t_tx1 - t_tx0).count();
            tx_frames_count++;
        }

        const auto now = std::chrono::steady_clock::now();
        const double elapsed_sec = std::chrono::duration<double>(now - last_stat_time_).count();
        if (elapsed_sec >= 5.0) {
            const double mbps = (static_cast<double>(total_bytes_sent_.exchange(0)) * 8.0) /
                                (elapsed_sec * 1000000.0);
            const double tx_fps = static_cast<double>(tx_frames_count) / elapsed_sec;
            const double avg_tx_ms = total_tx_lat / static_cast<double>(tx_frames_count ? tx_frames_count : 1);
            std::cout << "[MPP_RTSP STAT] TX: " << std::fixed << std::setprecision(2)
                      << tx_fps << " fps (tx_lat=" << avg_tx_ms << "ms) | Bitrate: " << mbps << " Mbps\n"
                      << std::flush;
            tx_frames_count = 0;
            total_tx_lat = 0.0;
            last_stat_time_ = now;
        }
    }
}

} // namespace media
} // namespace rkdv
