// =============================================================================
// M10 logging facade
//
// Architecture follows M14's lixin/spdlog setup: one shared sink set
// (console + web ring + rotating file), one lazily-created logger per module,
// and env-driven level/exclusion configuration. The web ring intentionally
// keeps M10's storage policy (capacity 512, tail-selection queries, atomic
// clear with id reset) instead of lixin's 500/first-N behavior.
// =============================================================================

#include "m10_log.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string_view>
#include <system_error>
#include <vector>

#include "spdlog/details/log_msg.h"
#include "spdlog/sinks/base_sink.h"
#include "spdlog/sinks/rotating_file_sink.h"
#include "spdlog/sinks/stdout_color_sinks.h"

namespace rkdv {
namespace af {
namespace Log {
namespace {

std::mutex g_factory_mutex;
std::once_flag g_sinks_once;
std::vector<spdlog::sink_ptr> g_sinks;
spdlog::level::level_enum g_global_level = spdlog::level::info;
std::map<std::string, spdlog::level::level_enum> g_module_levels;
std::set<std::string> g_excluded_modules;

std::mutex g_web_mutex;
std::deque<WebLogEntry> g_web_entries;
std::uint64_t g_web_next_id = 1;

std::string trimCopy(std::string value) {
    const auto begin = value.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return "";
    }
    const auto end = value.find_last_not_of(" \t\r\n");
    return value.substr(begin, end - begin + 1);
}

spdlog::level::level_enum levelFromString(std::string value) {
    value = trimCopy(std::move(value));
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (value == "trace") return spdlog::level::trace;
    if (value == "debug") return spdlog::level::debug;
    if (value == "info") return spdlog::level::info;
    if (value == "warn" || value == "warning") return spdlog::level::warn;
    if (value == "error" || value == "err") return spdlog::level::err;
    if (value == "critical") return spdlog::level::critical;
    if (value == "off") return spdlog::level::off;
    return spdlog::level::info;
}

std::string envOr(const char *name, const std::string &fallback) {
    const char *value = std::getenv(name);
    return value ? std::string(value) : fallback;
}

bool envFlag(const char *name, bool fallback) {
    const char *value = std::getenv(name);
    if (!value) {
        return fallback;
    }
    const std::string text = trimCopy(value);
    return !(text == "0" || text == "false" || text == "off" || text == "no");
}

void parseCsv(const std::string &csv, const std::function<void(const std::string &)> &fn) {
    std::size_t start = 0;
    while (start <= csv.size()) {
        const std::size_t comma = csv.find(',', start);
        const std::string item = trimCopy(csv.substr(
            start, comma == std::string::npos ? std::string::npos : comma - start));
        if (!item.empty()) {
            fn(item);
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
}

spdlog::level::level_enum effectiveLevel(const std::string &module) {
    if (g_excluded_modules.find(module) != g_excluded_modules.end()) {
        return spdlog::level::off;
    }
    const auto it = g_module_levels.find(module);
    if (it != g_module_levels.end()) {
        return it->second;
    }
    return g_global_level;
}

class WebLogSink final : public spdlog::sinks::base_sink<std::mutex> {
protected:
    void sink_it_(const spdlog::details::log_msg &msg) override {
        spdlog::memory_buf_t formatted;
        this->formatter_->format(msg, formatted);
        std::string line(formatted.data(), formatted.size());
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.pop_back();
        }

        WebLogEntry entry;
        const auto level_view = spdlog::level::to_string_view(msg.level);
        entry.level.assign(level_view.data(), level_view.size());
        // M10's /api/system/log contract uses "warn"; spdlog spells it "warning".
        // Keep the wire value stable so web badges and existing clients agree.
        if (entry.level == "warning") {
            entry.level = "warn";
        }
        entry.logger.assign(msg.logger_name.data(), msg.logger_name.size());
        entry.line = std::move(line);

        std::lock_guard<std::mutex> lock(g_web_mutex);
        entry.id = g_web_next_id++;
        if (g_web_entries.size() >= kWebLogCapacity) {
            g_web_entries.pop_front();
        }
        g_web_entries.push_back(std::move(entry));
    }

    void flush_() override {}
};

void configureSinks() {
    const char *level_env = std::getenv("M10_LOG_LEVEL");
    if (level_env) {
        g_global_level = levelFromString(level_env);
    }

    const char *modules_env = std::getenv("M10_LOG_MODULES");
    if (modules_env) {
        parseCsv(modules_env, [](const std::string &item) {
            const std::size_t colon = item.find(':');
            if (colon == std::string::npos) {
                return;
            }
            const std::string module = trimCopy(item.substr(0, colon));
            if (!module.empty()) {
                g_module_levels[module] = levelFromString(item.substr(colon + 1));
            }
        });
    }

    const char *excludes_env = std::getenv("M10_LOG_EXCLUDES");
    if (excludes_env) {
        parseCsv(excludes_env, [](const std::string &item) {
            g_excluded_modules.insert(item);
        });
    }

    if (envFlag("M10_LOG_TO_CONSOLE", true)) {
        auto console = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        console->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%n] %v");
        g_sinks.push_back(console);
    }

    auto web = std::make_shared<WebLogSink>();
    // Match the legacy SystemLogRingBuffer line format exactly so the web
    // console, /api/system/log and the text export keep their parsing contract.
    web->set_pattern("%Y-%m-%d %H:%M:%S.%e [%n] %v");
    g_sinks.push_back(web);

    if (envFlag("M10_LOG_TO_FILE", true)) {
        const std::string path = envOr("M10_LOG_FILE", "/userdata/rk3588_m10_single/logs/app.log");
        if (!path.empty()) {
            std::error_code ec;
            const auto parent = std::filesystem::path(path).parent_path();
            if (!parent.empty()) {
                std::filesystem::create_directories(parent, ec);
            }
            if (ec && !std::filesystem::exists(parent)) {
                std::fprintf(stderr, "[M10Log] file sink disabled: cannot create %s (%s)\n",
                             parent.string().c_str(), ec.message().c_str());
            } else {
                try {
                    auto file = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                        path, 5 * 1024 * 1024, 3);
                    file->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [%n] %v");
                    g_sinks.push_back(file);
                } catch (const spdlog::spdlog_ex &ex) {
                    std::fprintf(stderr, "[M10Log] file sink disabled: %s\n", ex.what());
                }
            }
        }
    }
}

}  // namespace

void init() {
    std::call_once(g_sinks_once, configureSinks);
}

std::shared_ptr<spdlog::logger> get(const std::string &module) {
    init();

    if (auto existing = spdlog::get(module)) {
        return existing;
    }

    std::lock_guard<std::mutex> lock(g_factory_mutex);
    if (auto existing = spdlog::get(module)) {
        return existing;
    }

    auto logger = std::make_shared<spdlog::logger>(module, g_sinks.begin(), g_sinks.end());
    logger->set_level(effectiveLevel(module));
    logger->flush_on(spdlog::level::info);
    logger->set_error_handler([](const std::string &msg) {
        std::fprintf(stderr, "[M10Log] %s\n", msg.c_str());
    });

    try {
        spdlog::register_logger(logger);
    } catch (const spdlog::spdlog_ex &) {
        // Another thread or module registered the same name first.
        if (auto raced = spdlog::get(module)) {
            return raced;
        }
        throw;
    }
    return logger;
}

WebLogSnapshot webLogEntries(std::uint64_t since_id, std::size_t max_lines) {
    WebLogSnapshot snapshot;
    std::lock_guard<std::mutex> lock(g_web_mutex);

    if (g_web_entries.empty()) {
        return snapshot;
    }
    snapshot.latest_id = g_web_entries.back().id;
    if (max_lines == 0) {
        return snapshot;
    }

    if (since_id == 0) {
        const std::size_t count = std::min(g_web_entries.size(), max_lines);
        const std::size_t start = g_web_entries.size() - count;
        snapshot.entries.reserve(count);
        for (std::size_t i = start; i < g_web_entries.size(); ++i) {
            snapshot.entries.push_back(g_web_entries[i]);
        }
        return snapshot;
    }

    // RV-01: keep the LAST max_lines matching entries. Returning the first
    // max_lines instead drops the newest entries whenever a polling backlog
    // exceeds max_lines, and the caller has already advanced since_id past them.
    snapshot.entries.reserve(std::min(g_web_entries.size(), max_lines));
    for (auto it = g_web_entries.rbegin(); it != g_web_entries.rend(); ++it) {
        if (it->id <= since_id) {
            break;
        }
        snapshot.entries.push_back(*it);
        if (snapshot.entries.size() >= max_lines) {
            break;
        }
    }
    std::reverse(snapshot.entries.begin(), snapshot.entries.end());
    return snapshot;
}

void clearWebLog() {
    std::lock_guard<std::mutex> lock(g_web_mutex);
    g_web_entries.clear();
    g_web_next_id = 1;
}

void setGlobalLevel(spdlog::level::level_enum level) {
    init();
    std::lock_guard<std::mutex> lock(g_factory_mutex);
    g_global_level = level;
    spdlog::set_level(level);
    spdlog::apply_all([&](const std::shared_ptr<spdlog::logger> &logger) {
        if (logger) {
            logger->set_level(effectiveLevel(logger->name()));
        }
    });
}

void shutdown() {
    std::lock_guard<std::mutex> lock(g_factory_mutex);
    spdlog::apply_all([](const std::shared_ptr<spdlog::logger> &logger) {
        if (logger) {
            logger->flush();
        }
    });
    spdlog::shutdown();
}

}  // namespace Log
}  // namespace af
}  // namespace rkdv
