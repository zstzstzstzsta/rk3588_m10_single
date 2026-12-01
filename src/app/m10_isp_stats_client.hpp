#pragma once

#include "af_types.hpp"

#include <cstddef>
#include <mutex>
#include <string>

namespace rkdv {
namespace af {

/**
 * Read-only client for the external rkaiq_3A_server legacy UNIX-socket protocol.
 * Every fetch uses a short-lived connection and sends only GET3ASTATSBLK.
 */
class M10IspStatsClient {
public:
    M10IspStatsClient();
    ~M10IspStatsClient();

    bool init(const std::string &socket_path, int timeout_ms);
    void close();

    bool fetch(AfFrameStats &out, std::string &error, int timeout_ms = -1);

    static bool isCompiledWithRkaiq();
    static size_t expectedStatsSize();

private:
    bool recvExact(int fd, void *buf, size_t len, std::string &error);
    bool sendExact(int fd, const void *buf, size_t len, std::string &error);
    int connectWithTimeout(std::string &error, int timeout_ms = -1);

    std::string socket_path_;
    int timeout_ms_{400};
    bool hash_mismatch_logged_{false};
    std::mutex fetch_mutex_;
};

} // namespace af
} // namespace rkdv
