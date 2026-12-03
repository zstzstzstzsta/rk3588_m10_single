#include "m10_log.hpp"

#include <log_utils.hpp>

#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>

namespace rkdv {
namespace af {
namespace Log {

namespace {

void propagateM10EnvToLixin() {
    auto bridge = [](const char *m10_key, const char *lixin_key) {
        const char *lixin_val = std::getenv(lixin_key);
        if (lixin_val && lixin_val[0] != '\0') return;
        const char *m10_val = std::getenv(m10_key);
        if (m10_val && m10_val[0] != '\0') {
            setenv(lixin_key, m10_val, 0);
        }
    };
    bridge("M10_LOG_LEVEL", "LIXIN_LOG_LEVEL");
    bridge("M10_LOG_TO_FILE", "LIXIN_LOG_TO_FILE");
    bridge("M10_LOG_TO_CONSOLE", "LIXIN_LOG_TO_CONSOLE");
    bridge("M10_LOG_MODULES", "LIXIN_LOG_MODULES");
    bridge("M10_LOG_EXCLUDES", "LIXIN_LOG_EXCLUDES");

    // Default M10 log level to info (not LixinLogger's debug default) when unset
    const char *eff_level = std::getenv("LIXIN_LOG_LEVEL");
    if (!eff_level || eff_level[0] == '\0') {
        setenv("LIXIN_LOG_LEVEL", "info", 0);
    }

    const char *m10_file = std::getenv("M10_LOG_FILE");
    const char *lixin_file = std::getenv("LIXIN_LOG_FILE");
    const std::string target_path =
        (lixin_file && lixin_file[0] != '\0')
            ? std::string(lixin_file)
            : ((m10_file && m10_file[0] != '\0')
                   ? std::string(m10_file)
                   : std::string("/userdata/rk3588_m10_single/logs/app.log"));

    if (!LixinLogger::detail::is_env_disabled(std::getenv("LIXIN_LOG_TO_FILE"))) {
        std::error_code ec;
        const auto parent = std::filesystem::path(target_path).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
        }
    }
    LixinLogger::set_log_file_path(target_path);
}

void ensureInit() {
    static std::once_flag once;
    std::call_once(once, []() {
        propagateM10EnvToLixin();
        (void)LixinLogger::get("Server");
    });
}

} // namespace

void init() {
    ensureInit();
}

std::shared_ptr<spdlog::logger> get(const std::string &module) {
    ensureInit();
    return LixinLogger::get(module.empty() ? "Server" : module);
}

WebLogSnapshot webLogEntries(std::uint64_t since_id, std::size_t max_lines) {
    ensureInit();
    const auto raw = LixinLogger::get_web_log_snapshot(since_id, max_lines);
    WebLogSnapshot out;
    out.latest_id = raw.latest_id;
    out.entries.reserve(raw.entries.size());
    for (const auto &e : raw.entries) {
        out.entries.push_back(WebLogEntry{e.id, e.level, e.logger, e.line});
    }
    return out;
}

void clearWebLog() {
    ensureInit();
    LixinLogger::clear_web_log_entries(true);
}

void setGlobalLevel(spdlog::level::level_enum level) {
    ensureInit();
    LixinLogger::set_global_level(level);
}

void shutdown() {
    LixinLogger::shutdown();
}

} // namespace Log
} // namespace af
} // namespace rkdv
