#pragma once

#include "af_types.hpp"
#include "af_constants.hpp"
#include <string>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <fstream>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <unistd.h>
#include <sys/stat.h>

namespace rkdv {
namespace af {

// Default telemetry decision-log path. main.cpp initializes the singleton
// with this path; GET /api/af/export/csv reads the path the logger reports
// instead of duplicating the constant.
inline constexpr const char *kDefaultTelemetryCsvPath = "/userdata/rk3588_m10_single/af_decision_log.csv";

class TelemetryLogger {
public:
    // Hard cap on the live CSV. A write that would cross this threshold
    // rotates first, so the export path never has to read an unbounded file.
    static constexpr std::uintmax_t kMaxFileBytes = 8 * 1024 * 1024;

    static TelemetryLogger& getInstance() {
        static TelemetryLogger instance;
        return instance;
    }

    void init(const std::string &filepath) {
        mkdir("/userdata/rk3588_m10_single/logs", 0755);

        std::lock_guard<std::mutex> lock(mtx_);
        if (csv_file_.is_open()) {
            csv_file_.close();
        }
        filepath_ = filepath;
        bytes_written_ = 0;
        if (filepath_.empty()) return;

        const bool exists = (access(filepath_.c_str(), F_OK) == 0);
        csv_file_.open(filepath_, std::ios::out | std::ios::app);
        if (!csv_file_.is_open()) return;
        if (!exists) {
            csv_file_ << kCsvHeader;
            csv_file_.flush();
        }

        struct stat st {};
        if (::stat(filepath_.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            bytes_written_ = static_cast<std::uintmax_t>(st.st_size);
        }
    }

    void log(const std::string &op_type, int target_step, int current_step,
             uint32_t frame_id, uint64_t sharpness, uint32_t luminance,
             float normalized_fv, const std::string &method, const std::string &notes,
             int64_t motor_ack_us = 0, int64_t frame_ts_us = 0) {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!csv_file_.is_open()) return;

        auto now = std::chrono::system_clock::now();
        std::time_t now_c = std::chrono::system_clock::to_time_t(now);
        char time_str[64];
        struct tm tm_buf;
        localtime_r(&now_c, &tm_buf);  // thread-safe: writes into the caller-provided buffer
        std::strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &tm_buf);

        // CSV-escape embedded double quotes in the notes field ("" per RFC 4180)
        std::string notes_escaped;
        notes_escaped.reserve(notes.size() + 8);
        for (char c : notes) {
            if (c == '"') {
                notes_escaped += "\"\"";
            } else {
                notes_escaped += c;
            }
        }

        // Fixed columns + numeric fields stay well below this bound; the notes
        // field is the only unbounded part.
        constexpr std::uintmax_t kFixedLineOverhead = 256;
        if (bytes_written_ > 0 &&
            bytes_written_ + kFixedLineOverhead + notes_escaped.size() > kMaxFileBytes) {
            rotateLocked();
        }

        csv_file_ << time_str << ","
                  << op_type << ","
                  << target_step << ","
                  << current_step << ","
                  << frame_id << ","
                  << sharpness << ","
                  << luminance << ","
                  << std::fixed << std::setprecision(2) << normalized_fv << ","
                  << motor_ack_us << ","
                  << frame_ts_us << ","
                  << method << ",\""
                  << notes_escaped << "\"\n";
        csv_file_.flush();

        const std::streampos pos = csv_file_.tellp();
        if (pos >= 0) {
            bytes_written_ = static_cast<std::uintmax_t>(pos);
        }
    }

    void rotate() {
        std::lock_guard<std::mutex> lock(mtx_);
        rotateLocked();
    }

    // Truncate the live CSV in place and keep the header. This mirrors M14
    // TelemetryLogger::clear() semantics; the fallback path is the M10 default,
    // not M14's hard-coded /userdata/m14_project path.
    void clear() {
        std::lock_guard<std::mutex> lock(mtx_);
        if (csv_file_.is_open()) {
            csv_file_.close();
        }
        if (filepath_.empty()) {
            filepath_ = kDefaultTelemetryCsvPath;
        }
        csv_file_.open(filepath_, std::ios::out | std::ios::trunc);
        bytes_written_ = 0;
        if (csv_file_.is_open()) {
            csv_file_ << kCsvHeader;
            csv_file_.flush();
            bytes_written_ = std::strlen(kCsvHeader);
        }
    }

    // Path the logger writes to; empty until init() succeeds.
    std::string filepath() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return filepath_;
    }

private:
    static constexpr const char *kCsvHeader =
        "Timestamp,OpType,TargetStep,CurrentStep,FrameID,SharpnessA,LuminanceA,NormalizedFV,"
        "MotorAckUs,FrameTimestampUs,Method,DecisionNotes\n";

    TelemetryLogger() = default;
    ~TelemetryLogger() {
        if (csv_file_.is_open()) {
            csv_file_.close();
        }
    }

    void rotateLocked() {
        if (csv_file_.is_open()) {
            csv_file_.close();
        }
        const std::string log_file = filepath_.empty() ? std::string(kDefaultTelemetryCsvPath) : filepath_;
        const std::string bak_file = log_file + ".bak";
        std::remove(bak_file.c_str());
        std::rename(log_file.c_str(), bak_file.c_str());

        csv_file_.open(log_file, std::ios::out | std::ios::trunc);
        bytes_written_ = 0;
        if (csv_file_.is_open()) {
            csv_file_ << kCsvHeader;
            csv_file_.flush();
            bytes_written_ = std::strlen(kCsvHeader);
        }
    }

    mutable std::mutex mtx_;
    std::ofstream csv_file_;
    std::string filepath_;
    std::uintmax_t bytes_written_{0};
};

} // namespace af
} // namespace rkdv
