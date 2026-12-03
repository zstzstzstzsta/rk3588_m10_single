#include "af_http_router.hpp"
#include "af_http_server.hpp"
#include "af_server_types.hpp"
#include "m10_af_stats_provider.hpp"
#include "m10_config_loader.hpp"
#include "m10_log.hpp"
#include "singlecam_pipeline_manager.hpp"

#include <rkdv_m10_lens/m10_lens_motor.hpp>

#include <atomic>
#include <csignal>
#include <execinfo.h>
#include <iostream>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
std::atomic<bool> g_stop_requested{false};

void onSignal(int) {
    g_stop_requested.store(true);
}

void onCrashSignal(int sig) {
    void *frames[32];
    int n = ::backtrace(frames, 32);
    std::cerr << "\n[CRASH] Caught signal " << sig << ", backtrace:\n";
    ::backtrace_symbols_fd(frames, n, STDERR_FILENO);
    std::_Exit(128 + sig);
}
} // namespace

int main(int argc, char *argv[]) {
    std::string config_path = "config/af_config.ini";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--config" || std::string(argv[i]) == "-c") {
            config_path = argv[i + 1];
        }
    }

    rkdv::af::HillClimbingConfig af_cfg;
    rkdv::af::M10ServerConfig srv_cfg;
    if (!rkdv::af::M10ConfigLoader::loadFromFile(config_path, af_cfg, srv_cfg)) {
        std::cerr << "[main] Failed to load config: " << config_path << "\n";
        return 1;
    }
    rkdv::af::M10ConfigLoader::printConfig(af_cfg, srv_cfg);

    rkdv::af::Log::init();
    rkdv::af::TelemetryLogger::getInstance().init(rkdv::af::kDefaultTelemetryCsvPath);

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGSEGV, onCrashSignal);
    std::signal(SIGABRT, onCrashSignal);

    rkdv::af::M10LensMotor motor;
    motor.setTravelRange(af_cfg.min_step, af_cfg.max_step);
    motor.setBacklashSteps(af_cfg.backlash_steps);

    rkdv::af::M10AfStatsProvider stats_provider;
    stats_provider.setStepCallbacks(
        [&motor]() { return motor.getCurrentStep(); },
        [&motor]() { return motor.consumeLastMoveDelta(); });
    stats_provider.init(af_cfg, srv_cfg, nullptr);
    stats_provider.start();

    rkdv::af::SingleCamPipelineManager pipeline;
    pipeline.init(srv_cfg, af_cfg, &motor, &stats_provider);
    if (!pipeline.start()) {
        std::cerr << "[main] Failed to start SingleCamPipelineManager\n";
        stats_provider.stop();
        return 1;
    }

    rkdv::af::AfHttpRouter::setStaticWebDirs({"/userdata/rk3588_m10_single/web/", "/userdata/web/", "web/"});
    rkdv::af::AfHttpServer http_server(srv_cfg, af_cfg, &motor, &stats_provider, &pipeline);
    if (!http_server.start()) {
        std::cerr << "[main] Failed to start AfHttpServer on port " << srv_cfg.http_port << "\n";
        pipeline.stop();
        stats_provider.stop();
        return 1;
    }

    while (!g_stop_requested.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "\n[main] Shutting down rk3588_m10_single...\n";
    http_server.stop();
    pipeline.stop();
    stats_provider.stop();
    rkdv::af::Log::shutdown();
    return 0;
}
