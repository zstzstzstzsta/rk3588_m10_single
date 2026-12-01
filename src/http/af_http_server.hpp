#pragma once

#include "af_http_router.hpp"
#include "m10_af_stats_provider.hpp"
#include "m10_config_loader.hpp"
#include "singlecam_pipeline_manager.hpp"

#include <rkdv_m10_lens/m10_lens_motor.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rkdv {
namespace af {

class AfHttpServer {
public:
    AfHttpServer(const M10ServerConfig &srv_cfg,
                 const HillClimbingConfig &af_cfg,
                 M10LensMotor *motor,
                 M10AfStatsProvider *stats_provider,
                 SingleCamPipelineManager *pipeline);
    ~AfHttpServer();

    AfHttpServer(const AfHttpServer &) = delete;
    AfHttpServer &operator=(const AfHttpServer &) = delete;

    bool start();
    void stop();

    HttpResponse dispatchRequestForTest(const HttpRequest &req);
    void broadcastMjpegFrame(const std::vector<uint8_t> &jpeg_bytes);

private:
    void registerRoutes();
    void acceptLoop();
    void handleClient(int client_fd);
    static bool sendAllNonBlock(int fd, const void *data, size_t len);
    static bool sendAllWithTimeout(int fd, const void *data, size_t len, int timeout_ms);
    static bool sendAllReliable(int fd, const void *data, size_t len);
    std::string buildRtspUrl(const HttpRequest &req) const;
    HttpResponse serveStaticFile(const std::string &rel_path) const;

    M10ServerConfig srv_cfg_;
    HillClimbingConfig af_cfg_;
    mutable std::mutex cfg_mutex_;

    M10LensMotor *motor_{nullptr};
    M10AfStatsProvider *stats_provider_{nullptr};
    SingleCamPipelineManager *pipeline_{nullptr};

    AfHttpRouter router_;
    int listen_fd_{-1};
    std::atomic<bool> running_{false};
    std::thread accept_thread_;

    std::mutex client_drain_mutex_;
    std::condition_variable client_drain_cv_;
    std::atomic<int> active_clients_{0};

    std::mutex mjpeg_clients_mutex_;
    std::vector<int> mjpeg_clients_;
};

} // namespace af
} // namespace rkdv
