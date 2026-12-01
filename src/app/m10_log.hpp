#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

namespace rkdv {
namespace af {
namespace Log {

// Web console ring-buffer capacity. M10 keeps its 512-entry contract; the
// spdlog sink is only the writer, not the storage policy.
inline constexpr std::size_t kWebLogCapacity = 512;

struct WebLogEntry {
    std::uint64_t id{0};
    std::string level;
    std::string logger;
    std::string line;
};

struct WebLogSnapshot {
    std::uint64_t latest_id{0};
    std::vector<WebLogEntry> entries;
};

// Configure console/web/file sinks once. Safe to call eagerly from main() or
// lazily through get(); repeated and concurrent calls are idempotent.
void init();

// Return the shared spdlog logger for a module ("Server", "HTTP", "AF", ...).
// Modules are created lazily and share the same sinks, so every log site lands
// in the web ring buffer automatically.
std::shared_ptr<spdlog::logger> get(const std::string &module);

// M10 tail-selection semantics (RV-01): since_id == 0 returns the newest
// max_lines entries; since_id > 0 returns the newest max_lines entries with
// id > since_id. M14's first-N helper is intentionally not used here because
// it permanently drops the newest entries when a poll backlog exceeds one page.
WebLogSnapshot webLogEntries(std::uint64_t since_id, std::size_t max_lines);

// Drop every retained entry and restart the monotonic id sequence at 1. This
// mirrors the M14 ca463ac clear behavior while keeping it in one atomic call.
void clearWebLog();

// Runtime level control (M14 log_utils parity).
void setGlobalLevel(spdlog::level::level_enum level);

// Flush and shut down spdlog registry cleanly on process exit (M14 log_utils parity).
void shutdown();

} // namespace Log
} // namespace af
} // namespace rkdv
