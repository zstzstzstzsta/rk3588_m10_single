#include "m10_isp_stats_client.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <memory>
#include <vector>

#if __has_include(<rk_aiq_types.h>)
#include <rk_aiq_types.h>
#define M10_HAVE_RKAIQ_STATS 1
#else
#define M10_HAVE_RKAIQ_STATS 0
#endif

namespace rkdv {
namespace af {

namespace {

constexpr uint32_t kCmdGet3AStatsBlk = 0x1F02;
constexpr uint32_t kMaxResponseSize = 4 * 1024 * 1024;
constexpr size_t kRequestSize = 22;

// RKAIQ_AF_HW_V33 in rk_aiq_types_af_algo_int.h (V20=0, V30=1, V31=2, V32_LITE=3, V33=4)
constexpr int kAfHwV33 = 4;

int64_t steadyNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

uint32_t getLE32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void putLE32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

// Mirrors RkMSG::MessageParser::MurMurHash (seed 97).
uint32_t murmurHash(const void *key, int len) {
    const uint32_t m = 0x5bd1e995u;
    const int r = 24;
    const uint32_t seed = 97;
    uint32_t h = seed ^ static_cast<uint32_t>(len);
    const uint8_t *data = static_cast<const uint8_t *>(key);
    while (len >= 4) {
        uint32_t k = static_cast<uint32_t>(data[0]) |
                     (static_cast<uint32_t>(data[1]) << 8) |
                     (static_cast<uint32_t>(data[2]) << 16) |
                     (static_cast<uint32_t>(data[3]) << 24);
        k *= m;
        k ^= k >> r;
        k *= m;
        h *= m;
        h ^= k;
        data += 4;
        len -= 4;
    }
    switch (len) {
        case 3: h ^= static_cast<uint32_t>(data[2]) << 16; [[fallthrough]];
        case 2: h ^= static_cast<uint32_t>(data[1]) << 8;  [[fallthrough]];
        case 1:
            h ^= data[0];
            h *= m;
            break;
        default: break;
    }
    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;
    return h;
}

#if M10_HAVE_RKAIQ_STATS
constexpr int kIspGridDim = 15;
constexpr int kIspGridCount = kIspGridDim * kIspGridDim;
constexpr int kIspCenterGridIdx = 112;

struct GaussianLut15x15 {
    float w[kIspGridCount];
    float sum_w;
    GaussianLut15x15() : sum_w(0.0f) {
        for (int r = 0; r < kIspGridDim; ++r) {
            for (int c = 0; c < kIspGridDim; ++c) {
                float dr = static_cast<float>(r - 7);
                float dc = static_cast<float>(c - 7);
                float val = std::exp(-(dr * dr + dc * dc) / (2.0f * 2.5f * 2.5f));
                w[r * kIspGridDim + c] = val;
                sum_w += val;
            }
        }
    }
};

const GaussianLut15x15 g_gauss_lut;

bool parseIspStatsPayload(const uint8_t *payload, AfFrameStats &out, std::string &error) {
    auto holder = std::make_unique<rk_aiq_isp_stats_t>();
    std::memcpy(holder.get(), payload, sizeof(rk_aiq_isp_stats_t));
    const rk_aiq_isp_stats_t *stats = holder.get();
    out.frame_id = stats->frame_id;

    bool use_ns = (stats->af_hw_ver == kAfHwV33) ||
                  (stats->afStats_stats.mainWin.hw_af_hFilt1Fv_val[kIspCenterGridIdx] > 0 ||
                   stats->afStats_stats.mainWin.hw_af_luma_val[kIspCenterGridIdx] > 0);

    // AF 评价口径（试验）：与 RkaiqAfAdapter::parseIspStats 严格一致，生效代码采用 RV1126B 低频 FV（h1 + v1）。
    // RK3588 若需回退至高频口径，去掉下方 [RK3588 旧口径] 注释并注释对应 [RV1126B] 行；
    // 归一化口径与 af_algorithm_constants.hpp 阈值量纲须同步成对切换。
    double weighted_high_freq = 0.0;
    double weighted_luma = 0.0;
    double raw_luma_sum = 0.0;
    for (int idx = 0; idx < kIspGridCount; ++idx) {
        double w = g_gauss_lut.w[idx];
        uint64_t h1 = use_ns ? stats->afStats_stats.mainWin.hw_af_hFilt1Fv_val[idx]
                             : stats->af_stats_v3x.wnda_fv_h1[idx];
        // uint64_t h2 = use_ns ? stats->afStats_stats.mainWin.hw_af_hFilt2Fv_val[idx]
        //                      : stats->af_stats_v3x.wnda_fv_h2[idx];  // [RK3588 旧口径]
        uint64_t v1 = use_ns ? stats->afStats_stats.mainWin.hw_af_vFilt1Fv_val[idx]
                             : stats->af_stats_v3x.wnda_fv_v1[idx];
        // uint64_t v2 = use_ns ? stats->afStats_stats.mainWin.hw_af_vFilt2Fv_val[idx]
        //                      : stats->af_stats_v3x.wnda_fv_v2[idx];  // [RK3588 旧口径]
        uint32_t lum = use_ns ? stats->afStats_stats.mainWin.hw_af_luma_val[idx]
                              : stats->af_stats_v3x.wnda_luma[idx];
        // double cell_hf = static_cast<double>(h2 + v2) + 0.8 * static_cast<double>(h1 + v1);  // [RK3588 旧口径]
        double cell_hf = static_cast<double>(h1 + v1);  // [RV1126B]
        weighted_high_freq += w * cell_hf;
        weighted_luma += w * static_cast<double>(lum);
        raw_luma_sum += static_cast<double>(lum);
    }

    const double grid_mean_luma = raw_luma_sum / static_cast<double>(kIspGridCount);
    const double luma_scale = (grid_mean_luma > 255.0) ? static_cast<double>(algorithm::kIspHighLumaScale) : 1.0;
    out.sharpness_sum = static_cast<uint64_t>(weighted_high_freq);
    out.luma_sum = static_cast<uint32_t>(weighted_luma);
    out.mean_luma = static_cast<float>(grid_mean_luma * luma_scale);

    double mean_luma = (g_gauss_lut.sum_w > 0.0f) ? (weighted_luma / g_gauss_lut.sum_w) : 1.0;
    double mean_hf = (g_gauss_lut.sum_w > 0.0f) ? (weighted_high_freq / g_gauss_lut.sum_w) : 0.0;
    // double luma_ref = std::max(25.0, mean_luma);             // [RK3588 旧口径]
    // double normalized = mean_hf / luma_ref;                  // [RK3588 旧口径]
    double normalized = (mean_luma > 1.0) ? ((mean_hf / mean_luma) * 0.1) : (mean_hf * 0.001);  // [RV1126B]

    if (!std::isfinite(normalized) || normalized <= 0.0) {
        error = "ISP normalized FV is zero";
        return false;
    }

    out.normalized_fv = static_cast<float>(normalized);
    (void)use_ns;
    // RkAiqCore::copyIspStats() does not populate bValid_af_stats, so it cannot be
    // used as a validity gate here; a zero normalized FV is the real failure signal.
    out.valid = true;
    return true;
}
#endif

} // namespace

M10IspStatsClient::M10IspStatsClient() = default;

M10IspStatsClient::~M10IspStatsClient() = default;

bool M10IspStatsClient::isCompiledWithRkaiq() {
#if M10_HAVE_RKAIQ_STATS
    return true;
#else
    return false;
#endif
}

size_t M10IspStatsClient::expectedStatsSize() {
#if M10_HAVE_RKAIQ_STATS
    return sizeof(rk_aiq_isp_stats_t);
#else
    return 0;
#endif
}

bool M10IspStatsClient::init(const std::string &socket_path, int timeout_ms) {
    socket_path_ = socket_path;
    timeout_ms_ = (timeout_ms > 0) ? timeout_ms : 400;
    if (!isCompiledWithRkaiq()) {
        std::cerr << "[M10IspStatsClient] Warning: built without rkaiq headers, ISP source unavailable\n";
        return false;
    }
    std::cout << "[M10IspStatsClient] Configured IPC " << socket_path_
              << " (timeout=" << timeout_ms_ << "ms, sizeof(rk_aiq_isp_stats_t)="
              << expectedStatsSize() << ")\n";
    return true;
}

void M10IspStatsClient::close() {
}

int M10IspStatsClient::connectWithTimeout(std::string &error, int timeout_ms) {
    const int effective_timeout = (timeout_ms > 0) ? timeout_ms : timeout_ms_;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error = std::string("socket() failed: ") + std::strerror(errno);
        return -1;
    }

    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (socket_path_.empty() || socket_path_.size() >= sizeof(addr.sun_path)) {
        error = "invalid ISP socket path";
        ::close(fd);
        return -1;
    }
    std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        error = std::string("fcntl() failed: ") + std::strerror(errno);
        ::close(fd);
        return -1;
    }

    int ret = connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
    if (ret < 0 && errno == EINPROGRESS) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int poll_ret = poll(&pfd, 1, effective_timeout);
        if (poll_ret <= 0) {
            error = (poll_ret == 0) ? "connect timeout" : (std::string("poll() failed: ") + std::strerror(errno));
            ::close(fd);
            return -1;
        }
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0 || so_error != 0) {
            error = std::string("connect failed: ") +
                    std::strerror(so_error != 0 ? so_error : errno);
            ::close(fd);
            return -1;
        }
    } else if (ret < 0) {
        error = std::string("connect failed: ") + std::strerror(errno);
        ::close(fd);
        return -1;
    }

    if (fcntl(fd, F_SETFL, flags) < 0) {
        error = std::string("fcntl restore failed: ") + std::strerror(errno);
        ::close(fd);
        return -1;
    }

    struct timeval tv;
    tv.tv_sec = effective_timeout / 1000;
    tv.tv_usec = (effective_timeout % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

bool M10IspStatsClient::sendExact(int fd, const void *buf, size_t len, std::string &error) {
    size_t sent = 0;
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = (errno == EAGAIN || errno == EWOULDBLOCK)
                        ? "send timeout"
                        : (std::string("send failed: ") + std::strerror(errno));
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool M10IspStatsClient::recvExact(int fd, void *buf, size_t len, std::string &error) {
    size_t received = 0;
    uint8_t *p = static_cast<uint8_t *>(buf);
    while (received < len) {
        ssize_t n = recv(fd, p + received, len - received, 0);
        if (n == 0) {
            error = "connection closed by 3A server";
            return false;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            error = (errno == EAGAIN || errno == EWOULDBLOCK)
                        ? "receive timeout"
                        : (std::string("recv failed: ") + std::strerror(errno));
            return false;
        }
        received += static_cast<size_t>(n);
    }
    return true;
}

bool M10IspStatsClient::fetch(AfFrameStats &out, std::string &error, int timeout_ms) {
#if M10_HAVE_RKAIQ_STATS
    std::lock_guard<std::mutex> fetch_lock(fetch_mutex_);
    error.clear();

    int fd = connectWithTimeout(error, timeout_ms);
    if (fd < 0) return false;

    uint8_t request[kRequestSize];
    request[0] = 'R';
    request[1] = 'K';
    putLE32(request + 2, static_cast<uint32_t>(kRequestSize));
    putLE32(request + 6, kCmdGet3AStatsBlk);
    putLE32(request + 10, 0xFFFFFFFFu);  // commandResult = -1
    putLE32(request + 14, 0);           // dataSize = 0
    putLE32(request + 18, murmurHash(nullptr, 0));

    bool ok = sendExact(fd, request, sizeof(request), error);

    uint8_t header[18];
    if (ok) ok = recvExact(fd, header, sizeof(header), error);
    if (!ok) {
        ::close(fd);
        return false;
    }

    if (header[0] != 'R' || header[1] != 'K') {
        error = "bad response magic";
        ::close(fd);
        return false;
    }

    uint32_t packet_size = getLE32(header + 2);
    uint32_t command_id = getLE32(header + 6);
    int32_t command_result = static_cast<int32_t>(getLE32(header + 10));
    uint32_t data_size = getLE32(header + 14);

    if (command_id != kCmdGet3AStatsBlk) {
        error = "unexpected commandID " + std::to_string(command_id);
        ::close(fd);
        return false;
    }
    if (data_size > kMaxResponseSize || packet_size != data_size + kRequestSize) {
        error = "invalid response size (packet=" + std::to_string(packet_size) +
                ", data=" + std::to_string(data_size) + ")";
        ::close(fd);
        return false;
    }

    if (data_size != sizeof(rk_aiq_isp_stats_t)) {
        error = "ISP stats ABI mismatch (expected " + std::to_string(sizeof(rk_aiq_isp_stats_t)) +
                ", got " + std::to_string(data_size) + ")";
        ::close(fd);
        return false;
    }

    std::vector<uint8_t> payload(data_size);
    ok = recvExact(fd, payload.data(), payload.size(), error);

    uint8_t hash_bytes[4];
    if (ok) ok = recvExact(fd, hash_bytes, sizeof(hash_bytes), error);
    if (!ok) {
        ::close(fd);
        return false;
    }

    uint32_t received_hash = getLE32(hash_bytes);
    uint32_t calculated_hash = murmurHash(payload.data(), static_cast<int>(payload.size()));
    if (received_hash != calculated_hash && !hash_mismatch_logged_) {
        // The 3A server leaves dataReply.dataHash uninitialized; log once, never reject.
        std::cerr << "[M10IspStatsClient] Warning: response hash mismatch (ignored)\n";
        hash_mismatch_logged_ = true;
    }

    ::close(fd);

    if (command_result != 0) {
        error = "GET3ASTATSBLK commandResult=" + std::to_string(command_result);
        return false;
    }

    out.timestamp_us = steadyNowUs();
    if (!parseIspStatsPayload(payload.data(), out, error)) {
        out.valid = false;
        return false;
    }
    return true;
#else
    (void)out;
    error = "ISP support not compiled (rkaiq headers missing)";
    return false;
#endif
}

} // namespace af
} // namespace rkdv
