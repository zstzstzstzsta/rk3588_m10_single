#pragma once

#include "mpp_rtsp_packetizer.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/rk_venc_cmd.h>

#include "rtsp_demo.h"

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
    int bitrate_kbps{24000};
    bool slice_split{true};
    int slice_size_kb{500};
};

class MppRtspEncoder {
public:
    explicit MppRtspEncoder(const MppRtspConfig &cfg);
    ~MppRtspEncoder();

    MppRtspEncoder(const MppRtspEncoder &) = delete;
    MppRtspEncoder &operator=(const MppRtspEncoder &) = delete;

    bool start();
    void stop();

    /**
     * @brief Push a tightly-packed NV12 V4L2 DMA-BUF (wstride=width, hstride=height)
     *        into an aligned (hor_stride x ver_stride) MPP DMA slot via RGA copy.
     */
    void pushV4l2DmaBuf(int src_dma_fd, int src_w, int src_h);

    bool isRunning() const { return running_.load(); }
    int getClientCount() const;

private:
    struct Slot {
        MppBuffer mpp_buf{nullptr};
        int dma_fd{-1};
        uint64_t pts_us{0};
    };

    struct EncodedFrame {
        std::vector<uint8_t> data;
        uint64_t pts_us{0};
    };

    bool initEncoder();
    void deinitEncoder();
    void eventLoopThread();
    void encodeWorkerThread();
    void txWorkerThread();

    MppRtspConfig cfg_;
    int hor_stride_{0};
    int ver_stride_{0};

    MppCtx mpp_ctx_{nullptr};
    MppApi *mpp_mpi_{nullptr};
    MppBufferGroup buf_group_{nullptr};
    bool encoder_inited_{false};

    static constexpr size_t kPoolSize = 4;
    std::vector<Slot> slot_pool_;
    std::deque<int> free_slots_;
    std::deque<int> ready_slots_;
    std::mutex pool_mutex_;
    std::condition_variable pool_cv_;

    std::deque<EncodedFrame> tx_queue_;
    std::mutex tx_mutex_;
    std::condition_variable tx_cv_;

    std::vector<uint8_t> header_cache_;
    RtspPllClock pll_clock_;
    MppFrameAssembler assembler_;

    mutable std::mutex rtsp_mutex_;
    rtsp_demo_handle rtsp_demo_{nullptr};
    rtsp_session_handle rtsp_session_{nullptr};

    std::thread event_thread_;
    std::thread encode_thread_;
    std::thread tx_thread_;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> total_bytes_sent_{0};
    std::chrono::steady_clock::time_point last_stat_time_;
};

} // namespace media
} // namespace rkdv
