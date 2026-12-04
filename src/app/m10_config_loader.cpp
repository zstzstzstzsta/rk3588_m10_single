#include "m10_config_loader.hpp"

#include <rkdv_m10_lens/m10_lens_motor.hpp>
#include <rkdv_m10_lens/m10_lens_profile.hpp>

extern "C" {
#include "iniparser.h"
}

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <unistd.h>

namespace rkdv {
namespace af {

namespace {

std::string toLowerCopy(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trimCopy(const std::string &s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string fmtFloat(float v, int prec) {
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(prec) << v;
    return ss.str();
}

AfEvalSource parseEvalSource(const char *raw) {
    if (!raw) return AfEvalSource::ISP_HARDWARE;
    std::string s = toLowerCopy(raw);
    if (s == "cpu" || s == "tenengrad" || s == "cpu_tenengrad") {
        return AfEvalSource::CPU_TENENGRAD;
    }
    if (s == "coc" || s == "cpu_coc" || s == "cpu_coc_box7") {
        return AfEvalSource::CPU_COC_BOX7;
    }
    return AfEvalSource::ISP_HARDWARE;
}

void fsyncParentDir(const std::string &file_path) {
    const size_t slash = file_path.find_last_of('/');
    const std::string dir = (slash == std::string::npos) ? "." : (slash == 0 ? "/" : file_path.substr(0, slash));
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
}

bool atomicWriteFileWithFsync(const std::string &target_path, const std::string &content) {
    static std::mutex s_save_mtx;
    std::lock_guard<std::mutex> lock(s_save_mtx);

    const std::string tmp_path = target_path + ".tmp";
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    size_t written = 0;
    const char *buf = content.data();
    const size_t total = content.size();
    while (written < total) {
        const ssize_t n = ::write(fd, buf + written, total - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            ::close(fd);
            std::remove(tmp_path.c_str());
            return false;
        }
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        std::remove(tmp_path.c_str());
        return false;
    }
    ::close(fd);
    if (std::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        return false;
    }
    fsyncParentDir(target_path);
    return true;
}

} // namespace

bool M10ConfigLoader::validateZoomMagRange(float min_mag, float max_mag,
                                           float &out_min, float &out_max) {
    bool valid = std::isfinite(min_mag) && std::isfinite(max_mag) &&
                 min_mag >= kMinOpticalZoomMag && max_mag <= kMaxOpticalZoomMag &&
                 min_mag <= max_mag;
    if (!valid) {
        std::cerr << "[M10ConfigLoader] Warning: invalid zoom mag range ["
                  << min_mag << ", " << max_mag << "], falling back to ["
                  << kMinOpticalZoomMag << ", " << kMaxOpticalZoomMag << "]\n";
        out_min = kMinOpticalZoomMag;
        out_max = kMaxOpticalZoomMag;
        return false;
    }
    out_min = min_mag;
    out_max = max_mag;
    return true;
}

bool M10ConfigLoader::loadFromFile(const std::string &ini_path,
                                   HillClimbingConfig &af_cfg,
                                   M10ServerConfig &server_cfg) {
    af_cfg.applyLensProfile(e5739aLensProfile());
    server_cfg = M10ServerConfig{};
    server_cfg.config_file_path = ini_path;

    dictionary *ini = iniparser_load(ini_path.c_str());
    if (!ini) {
        std::cerr << "[M10ConfigLoader] Failed to load INI: " << ini_path << "\n";
        return false;
    }

    // [motor]
    server_cfg.lens_type = iniparser_getstring(ini, "motor:lens_type", server_cfg.lens_type.c_str());
    int min_f = iniparser_getint(ini, "motor:min_focus_step", server_cfg.min_focus_step);
    int max_f = iniparser_getint(ini, "motor:max_focus_step", server_cfg.max_focus_step);
    if (min_f == 0 && max_f == 2045) {
        std::cerr << "[M10ConfigLoader] Rejected legacy M14 focus range [0, 2045]\n";
        iniparser_freedict(ini);
        return false;
    }
    if (min_f < M10LensMotor::M10_RAW_MIN_FOCUS_STEP ||
        max_f > M10LensMotor::M10_RAW_MAX_FOCUS_STEP ||
        min_f >= max_f) {
        std::cerr << "[M10ConfigLoader] Invalid focus range [" << min_f << ", " << max_f << "]\n";
        iniparser_freedict(ini);
        return false;
    }
    server_cfg.min_focus_step = min_f;
    server_cfg.max_focus_step = max_f;
    af_cfg.min_step = min_f;
    af_cfg.max_step = max_f;
    af_cfg.two_stage_coarse_start = min_f;
    af_cfg.two_stage_coarse_end = max_f;

    float raw_min_z = static_cast<float>(iniparser_getdouble(ini, "motor:min_zoom_mag", kMinOpticalZoomMag));
    float raw_max_z = static_cast<float>(iniparser_getdouble(ini, "motor:max_zoom_mag", kMaxOpticalZoomMag));
    validateZoomMagRange(raw_min_z, raw_max_z, server_cfg.min_zoom_mag, server_cfg.max_zoom_mag);

    server_cfg.backlash_steps = std::max(0, iniparser_getint(ini, "motor:backlash_steps", 0));
    af_cfg.backlash_steps = server_cfg.backlash_steps;
    server_cfg.distance_curve = std::clamp(iniparser_getint(ini, "motor:distance_curve", 0), 0, 6);
    server_cfg.allow_raw_step = (iniparser_getboolean(ini, "motor:allow_raw_step", 0) != 0);
    {
        const float z = static_cast<float>(iniparser_getdouble(ini, "motor:last_zoom_mag", server_cfg.min_zoom_mag));
        server_cfg.last_zoom_mag = std::isfinite(z)
            ? std::clamp(z, server_cfg.min_zoom_mag, server_cfg.max_zoom_mag)
            : server_cfg.min_zoom_mag;
        const int f = iniparser_getint(ini, "motor:last_focus_step", kDefaultHomeFocusStep);
        server_cfg.last_focus_step = std::clamp(f, server_cfg.min_focus_step, server_cfg.max_focus_step);
    }

    // [camera]
    server_cfg.camera_device = iniparser_getstring(ini, "camera:device", server_cfg.camera_device.c_str());
    server_cfg.sensor_name = iniparser_getstring(ini, "camera:sensor_name", server_cfg.sensor_name.c_str());
    server_cfg.iq_dir = iniparser_getstring(ini, "camera:iq_dir", server_cfg.iq_dir.c_str());
    server_cfg.camera_width = std::max(64, iniparser_getint(ini, "camera:width", 4000));
    server_cfg.camera_height = std::max(64, iniparser_getint(ini, "camera:height", 3000));
    server_cfg.preview_width = std::max(0, iniparser_getint(ini, "camera:preview_width", 960));
    server_cfg.preview_height = std::max(0, iniparser_getint(ini, "camera:preview_height", 720));
    if (server_cfg.preview_width == 0) server_cfg.preview_width = server_cfg.camera_width;
    if (server_cfg.preview_height == 0) server_cfg.preview_height = server_cfg.camera_height;
    if ((server_cfg.preview_width % 16) != 0 || (server_cfg.preview_height % 16) != 0) {
        std::cerr << "[M10ConfigLoader] Warning: preview resolution "
                  << server_cfg.preview_width << "x" << server_cfg.preview_height
                  << " is not 16-pixel aligned!\n";
    }
    server_cfg.jpeg_quality = std::clamp(iniparser_getint(ini, "camera:jpeg_quality", 75), 10, 99);

    // [server]
    server_cfg.http_port = iniparser_getint(ini, "server:http_port", 8088);
    server_cfg.bind_address = iniparser_getstring(ini, "server:bind_address", "0.0.0.0");
    server_cfg.web_root = iniparser_getstring(ini, "server:web_root", "web");
    server_cfg.api_prefix = iniparser_getstring(ini, "server:api_prefix", "/api/af");
    server_cfg.live_poll_ms = std::clamp(iniparser_getint(ini, "server:live_poll_ms", 200), 50, 5000);
    server_cfg.rtsp_port = iniparser_getint(ini, "server:rtsp_port", 554);
    server_cfg.rtsp_path = iniparser_getstring(ini, "server:rtsp_path", "/live/0");
    {
        const int rw = iniparser_getint(ini, "server:rtsp_width", server_cfg.camera_width);
        const int rh = iniparser_getint(ini, "server:rtsp_height", server_cfg.camera_height);
        server_cfg.rtsp_width = (rw == 0) ? server_cfg.camera_width : std::clamp(rw, 640, server_cfg.camera_width);
        server_cfg.rtsp_height = (rh == 0) ? server_cfg.camera_height : std::clamp(rh, 480, server_cfg.camera_height);
    }

    std::string codec = toLowerCopy(iniparser_getstring(ini, "server:rtsp_codec", "h265"));
    if (codec != "h265" && codec != "h264") {
        std::cerr << "[M10ConfigLoader] Warning: invalid rtsp_codec '" << codec << "', using h265\n";
        codec = "h265";
    }
    server_cfg.rtsp_codec = codec;

    std::string rc = toLowerCopy(iniparser_getstring(ini, "server:rtsp_rc_mode", "cbr"));
    if (rc != "cbr" && rc != "vbr") {
        std::cerr << "[M10ConfigLoader] Warning: invalid rtsp_rc_mode '" << rc << "', using cbr\n";
        rc = "cbr";
    }
    server_cfg.rtsp_rc_mode = rc;

    server_cfg.rtsp_fps = std::clamp(iniparser_getint(ini, "server:rtsp_fps", 30), 1, 60);
    server_cfg.rtsp_gop = std::clamp(iniparser_getint(ini, "server:rtsp_gop", 30), 1, 300);
    server_cfg.rtsp_bitrate_kbps = std::clamp(iniparser_getint(ini, "server:rtsp_bitrate_kbps", 40000), 2000, 150000);
    server_cfg.rtsp_slice_split = (iniparser_getboolean(ini, "server:rtsp_slice_split", 1) != 0);
    server_cfg.rtsp_slice_size_kb = std::clamp(iniparser_getint(ini, "server:rtsp_slice_size_kb", 500), 64, 2048);

    // [af]
    server_cfg.eval_source = parseEvalSource(iniparser_getstring(ini, "af:eval_source", "isp"));
    server_cfg.roi_cx = iniparser_getint(ini, "af:roi_cx", server_cfg.camera_width / 2);
    server_cfg.roi_cy = iniparser_getint(ini, "af:roi_cy", server_cfg.camera_height / 2);
    server_cfg.roi_size = std::clamp(iniparser_getint(ini, "af:roi_size", 512), 32, std::min(server_cfg.camera_width, server_cfg.camera_height));
    server_cfg.roi_ae_sync = (iniparser_getboolean(ini, "af:roi_ae_sync", 0) != 0);
    server_cfg.parfocal_track = (iniparser_getboolean(ini, "af:parfocal_track", 1) != 0);

    af_cfg.skip_frames = std::clamp(iniparser_getint(ini, "af:skip_frames", 2), 0, 10);
    {
        int settle = af_cfg.motor_settle_time_ms;
        if (iniparser_find_entry(ini, "af:motor_settle_time_ms")) {
            settle = iniparser_getint(ini, "af:motor_settle_time_ms", settle);
        } else if (iniparser_find_entry(ini, "af:settle_time_ms")) {
            settle = iniparser_getint(ini, "af:settle_time_ms", settle);
        } else {
            settle = 45;
        }
        af_cfg.motor_settle_time_ms = std::clamp(settle, 0, 1000);
    }
    af_cfg.deep_blur_fv = static_cast<float>(iniparser_getdouble(ini, "af:deep_blur_fv", 60.0));
    af_cfg.contrast_ratio_min = static_cast<float>(iniparser_getdouble(ini, "af:contrast_ratio_min", 1.3));
    af_cfg.use_discrete_max = (iniparser_getboolean(ini, "af:use_discrete_max", 0) != 0);
    af_cfg.unidirectional = (iniparser_getboolean(ini, "af:unidirectional", 1) != 0);
    af_cfg.skip_coarse_sweep = (iniparser_getboolean(ini, "af:skip_coarse_sweep", 1) != 0);
    af_cfg.post_zoom_af_mode = iniparser_getstring(ini, "af:post_zoom_af_mode", "fast");

    af_cfg.caf_enabled = (iniparser_getboolean(ini, "af:caf_enabled", 0) != 0);
    af_cfg.caf_drop_ratio = static_cast<float>(iniparser_getdouble(ini, "af:caf_drop_ratio", 0.20));
    af_cfg.caf_drop_min_diff = static_cast<float>(iniparser_getdouble(ini, "af:caf_drop_min_diff", 2.0));
    af_cfg.caf_confirm_cycles = std::max(1, iniparser_getint(ini, "af:caf_confirm_cycles", 2));
    af_cfg.caf_cooldown_sec = static_cast<float>(iniparser_getdouble(ini, "af:caf_cooldown_sec", 2.0));
    af_cfg.motion_threshold = static_cast<float>(iniparser_getdouble(ini, "af:motion_threshold", 8.0));
    af_cfg.caf_min_texture_std = static_cast<float>(iniparser_getdouble(ini, "af:caf_min_texture_std", 4.0));

    {
        int c_step = af_cfg.two_stage_coarse_step;
        if (iniparser_find_entry(ini, "af:two_stage_coarse_step")) {
            c_step = iniparser_getint(ini, "af:two_stage_coarse_step", c_step);
        } else if (iniparser_find_entry(ini, "af:coarse_step")) {
            c_step = iniparser_getint(ini, "af:coarse_step", c_step);
        }
        af_cfg.two_stage_coarse_step = std::clamp(c_step, 4, 200);

        int f_step = af_cfg.two_stage_fine_step;
        if (iniparser_find_entry(ini, "af:two_stage_fine_step")) {
            f_step = iniparser_getint(ini, "af:two_stage_fine_step", f_step);
        } else if (iniparser_find_entry(ini, "af:fine_step")) {
            f_step = iniparser_getint(ini, "af:fine_step", f_step);
        }
        af_cfg.two_stage_fine_step = std::clamp(f_step, 1, 50);
    }

    af_cfg.two_stage_fine_radius = std::clamp(
        iniparser_getint(ini, "af:fine_search_range", af_cfg.two_stage_fine_radius), 4, 200);
    {
        const char *fs = iniparser_getstring(ini, "af:fine_strategy", af_cfg.fine_strategy.c_str());
        std::string strategy = fs ? toLowerCopy(trimCopy(fs)) : "climb";
        if (strategy == "gs" || strategy == "climb") {
            af_cfg.fine_strategy = strategy;
        } else {
            af_cfg.fine_strategy = "climb";
        }
    }
    af_cfg.two_stage_coarse_drop_limit = std::max(
        1, iniparser_getint(ini, "af:two_stage_coarse_drop_limit", af_cfg.two_stage_coarse_drop_limit));
    af_cfg.two_stage_coarse_drop_ratio = static_cast<float>(
        iniparser_getdouble(ini, "af:two_stage_coarse_drop_ratio", af_cfg.two_stage_coarse_drop_ratio));
    af_cfg.two_stage_drop_limit = std::max(
        1, iniparser_getint(ini, "af:two_stage_drop_limit", af_cfg.two_stage_drop_limit));
    af_cfg.direct_fine_step = std::clamp(
        iniparser_getint(ini, "af:direct_fine_step", af_cfg.direct_fine_step), 1, 100);
    af_cfg.direct_fine_radius = std::clamp(
        iniparser_getint(ini, "af:direct_fine_radius", af_cfg.direct_fine_radius), 10, 400);
    af_cfg.direct_fine_drop_limit = std::max(
        1, iniparser_getint(ini, "af:direct_fine_drop_limit", af_cfg.direct_fine_drop_limit));
    af_cfg.zoom_focus_formula_enabled = (iniparser_getboolean(
        ini, "af:zoom_focus_formula_enabled", af_cfg.zoom_focus_formula_enabled ? 1 : 0) != 0);
    af_cfg.zoom_focus_formula_margin = std::clamp(
        iniparser_getint(ini, "af:zoom_focus_formula_margin", af_cfg.zoom_focus_formula_margin), 0, 200);

    // [zoom_focus_map] E5739A zoom-to-focus adaptive search range table
    {
        bool map_default = af_cfg.zoom_focus_map_enabled;
        if (iniparser_find_entry(ini, "af:zoom_focus_map_enabled")) {
            map_default = (iniparser_getboolean(ini, "af:zoom_focus_map_enabled", map_default ? 1 : 0) != 0);
        }
        af_cfg.zoom_focus_map_enabled = (iniparser_getboolean(
            ini, "zoom_focus_map:enabled", map_default ? 1 : 0) != 0);

        const char *ranges_str = iniparser_getstring(ini, "zoom_focus_map:ranges", nullptr);
        if (ranges_str && std::strlen(ranges_str) > 0) {
            std::vector<ZoomFocusRange> parsed_ranges;
            std::stringstream ss(ranges_str);
            std::string token;
            while (std::getline(ss, token, ',')) {
                token = trimCopy(token);
                if (token.empty()) continue;
                float z_min = 0.0f, z_max = 0.0f, z_step = 0.0f;
                int f_limit = max_f, f_min = min_f, f_max = max_f;
                int c_step = af_cfg.two_stage_coarse_step;
                int f_step = af_cfg.two_stage_fine_step;
                int matched = std::sscanf(token.c_str(), "%f-%f:%d:%d-%d:%d:%d:%f",
                                          &z_min, &z_max, &f_limit, &f_min, &f_max,
                                          &c_step, &f_step, &z_step);
                if (matched == 8 || matched == 7) {
                    if (matched == 7 || z_step < 0.1f) {
                        z_step = ZoomFocusRange::defaultZoomStepForMag(z_min);
                    }
                    z_step = std::round(std::clamp(z_step, 0.1f, 5.0f) * 10.0f) / 10.0f;
                    z_min = std::clamp(z_min, server_cfg.min_zoom_mag, server_cfg.max_zoom_mag);
                    z_max = std::clamp(z_max, server_cfg.min_zoom_mag, server_cfg.max_zoom_mag);
                    f_limit = std::clamp(f_limit, min_f, max_f);
                    f_min = std::clamp(f_min, min_f, max_f);
                    f_max = std::clamp(f_max, min_f, max_f);
                    if (z_max > z_min && f_max > f_min && c_step > 0 && f_step > 0) {
                        parsed_ranges.push_back({z_min, z_max, f_limit, f_min, f_max, c_step, f_step, z_step});
                    }
                }
            }
            if (!parsed_ranges.empty()) {
                std::sort(parsed_ranges.begin(), parsed_ranges.end(),
                          [](const ZoomFocusRange &a, const ZoomFocusRange &b) {
                              return a.min_zoom < b.min_zoom;
                          });
                af_cfg.zoom_focus_ranges = std::move(parsed_ranges);
            }
        }
    }

    // [zoom_dynamics]
    server_cfg.zoom_psum_max = std::clamp(iniparser_getint(ini, "zoom_dynamics:zoom_psum_max", kDefaultZoomPsumMax), 8, 36);
    server_cfg.motor_beat_period_sec = static_cast<float>(iniparser_getdouble(ini, "zoom_dynamics:motor_beat_period_sec", kDefaultMotorBeatPeriodSec));
    server_cfg.enable_dynamic_beat_period = (iniparser_getboolean(ini, "zoom_dynamics:enable_dynamic_beat_period", 0) != 0);

    // [isp]
    server_cfg.isp_socket = iniparser_getstring(ini, "isp:socket", "/tmp/UNIX.domain0");
    server_cfg.isp_timeout_ms = std::clamp(iniparser_getint(ini, "isp:timeout_ms", 400), 50, 5000);
    server_cfg.isp_fallback_cpu = (iniparser_getboolean(ini, "isp:fallback_cpu", 0) != 0);

    // [exposure] (missing section keeps the safe defaults for old config files)
    {
        ExposureConfig &exp = server_cfg.exposure;
        const char *mode = iniparser_getstring(ini, "exposure:mode", exp.mode.c_str());
        exp.mode = mode ? toLowerCopy(trimCopy(mode)) : "auto";
        exp.ae_range_custom = (iniparser_getboolean(ini, "exposure:ae_range_custom", exp.ae_range_custom ? 1 : 0) != 0);
        exp.ae_min_time_ms = static_cast<float>(
            iniparser_getdouble(ini, "exposure:ae_min_time_ms", exp.ae_min_time_ms));
        exp.ae_max_time_ms = static_cast<float>(
            iniparser_getdouble(ini, "exposure:ae_max_time_ms", exp.ae_max_time_ms));
        exp.ae_min_gain = static_cast<float>(
            iniparser_getdouble(ini, "exposure:ae_min_gain", exp.ae_min_gain));
        exp.ae_max_gain = static_cast<float>(
            iniparser_getdouble(ini, "exposure:ae_max_gain", exp.ae_max_gain));
        exp.manual_time_ms = static_cast<float>(
            iniparser_getdouble(ini, "exposure:manual_time_ms", exp.manual_time_ms));
        exp.manual_gain = static_cast<float>(
            iniparser_getdouble(ini, "exposure:manual_gain", exp.manual_gain));
        if (!isExposureModeValid(exp.mode)) {
            std::cerr << "[M10ConfigLoader] Warning: invalid exposure mode '" << exp.mode
                      << "', falling back to auto\n";
            exp.mode = "auto";
        }
        normalizeExposureConfig(exp, server_cfg.rtsp_fps);
    }

    iniparser_freedict(ini);
    return true;
}

bool M10ConfigLoader::saveToFile(const std::string &ini_path,
                                 const HillClimbingConfig &af_cfg,
                                 const M10ServerConfig &server_cfg) {
    std::ostringstream ofs;
    const char *eval_str = (server_cfg.eval_source == AfEvalSource::CPU_TENENGRAD) ? "tenengrad"
                         : (server_cfg.eval_source == AfEvalSource::CPU_COC_BOX7) ? "coc"
                                                                                  : "isp";

    ofs << "[camera]\n"
        << "device = " << server_cfg.camera_device << "\n"
        << "sensor_name = " << server_cfg.sensor_name << "\n";
    if (!server_cfg.iq_dir.empty()) {
        ofs << "iq_dir = " << server_cfg.iq_dir << "\n";
    }
    ofs << "width = " << server_cfg.camera_width << "\n"
        << "height = " << server_cfg.camera_height << "\n"
        << "preview_width = " << server_cfg.preview_width << "\n"
        << "preview_height = " << server_cfg.preview_height << "\n"
        << "jpeg_quality = " << server_cfg.jpeg_quality << "\n\n"

        << "[server]\n"
        << "http_port = " << server_cfg.http_port << "\n"
        << "bind_address = " << server_cfg.bind_address << "\n"
        << "web_root = " << server_cfg.web_root << "\n"
        << "api_prefix = " << server_cfg.api_prefix << "\n"
        << "live_poll_ms = " << server_cfg.live_poll_ms << "\n"
        << "rtsp_port = " << server_cfg.rtsp_port << "\n"
        << "rtsp_path = " << server_cfg.rtsp_path << "\n"
        << "rtsp_width = " << server_cfg.rtsp_width << "\n"
        << "rtsp_height = " << server_cfg.rtsp_height << "\n"
        << "rtsp_codec = " << server_cfg.rtsp_codec << "\n"
        << "rtsp_rc_mode = " << server_cfg.rtsp_rc_mode << "\n"
        << "rtsp_fps = " << server_cfg.rtsp_fps << "\n"
        << "rtsp_gop = " << server_cfg.rtsp_gop << "\n"
        << "rtsp_bitrate_kbps = " << server_cfg.rtsp_bitrate_kbps << "\n"
        << "rtsp_slice_split = " << (server_cfg.rtsp_slice_split ? "true" : "false") << "\n"
        << "rtsp_slice_size_kb = " << server_cfg.rtsp_slice_size_kb << "\n\n"

        << "[af]\n"
        << "eval_source = " << eval_str << "\n"
        << "roi_cx = " << server_cfg.roi_cx << "\n"
        << "roi_cy = " << server_cfg.roi_cy << "\n"
        << "roi_size = " << server_cfg.roi_size << "\n"
        << "roi_ae_sync = " << (server_cfg.roi_ae_sync ? "true" : "false") << "\n"
        << "parfocal_track = " << (server_cfg.parfocal_track ? "true" : "false") << "\n"
        << "skip_frames = " << af_cfg.skip_frames << "\n"
        << "motor_settle_time_ms = " << af_cfg.motor_settle_time_ms << "\n"
        << "deep_blur_fv = " << af_cfg.deep_blur_fv << "\n"
        << "contrast_ratio_min = " << af_cfg.contrast_ratio_min << "\n"
        << "use_discrete_max = " << (af_cfg.use_discrete_max ? "true" : "false") << "\n"
        << "unidirectional = " << (af_cfg.unidirectional ? "true" : "false") << "\n"
        << "skip_coarse_sweep = " << (af_cfg.skip_coarse_sweep ? "true" : "false") << "\n"
        << "post_zoom_af_mode = " << af_cfg.post_zoom_af_mode << "\n"
        << "caf_enabled = " << (af_cfg.caf_enabled ? "true" : "false") << "\n"
        << "caf_drop_ratio = " << af_cfg.caf_drop_ratio << "\n"
        << "caf_drop_min_diff = " << af_cfg.caf_drop_min_diff << "\n"
        << "caf_confirm_cycles = " << af_cfg.caf_confirm_cycles << "\n"
        << "caf_cooldown_sec = " << af_cfg.caf_cooldown_sec << "\n"
        << "motion_threshold = " << af_cfg.motion_threshold << "\n"
        << "caf_min_texture_std = " << af_cfg.caf_min_texture_std << "\n"
        << "two_stage_coarse_step = " << af_cfg.two_stage_coarse_step << "\n"
        << "two_stage_fine_step = " << af_cfg.two_stage_fine_step << "\n"
        << "fine_search_range = " << af_cfg.two_stage_fine_radius << "\n"
        << "fine_strategy = " << af_cfg.fine_strategy << "\n"
        << "two_stage_coarse_drop_limit = " << af_cfg.two_stage_coarse_drop_limit << "\n"
        << "two_stage_coarse_drop_ratio = " << af_cfg.two_stage_coarse_drop_ratio << "\n"
        << "two_stage_drop_limit = " << af_cfg.two_stage_drop_limit << "\n"
        << "direct_fine_step = " << af_cfg.direct_fine_step << "\n"
        << "direct_fine_radius = " << af_cfg.direct_fine_radius << "\n"
        << "direct_fine_drop_limit = " << af_cfg.direct_fine_drop_limit << "\n"
        << "zoom_focus_formula_enabled = " << (af_cfg.zoom_focus_formula_enabled ? "true" : "false") << "\n"
        << "zoom_focus_formula_margin = " << af_cfg.zoom_focus_formula_margin << "\n\n"

        << "[zoom_focus_map]\n"
        << "enabled = " << (af_cfg.zoom_focus_map_enabled ? "true" : "false") << "\n"
        << "ranges = ";
    for (size_t i = 0; i < af_cfg.zoom_focus_ranges.size(); ++i) {
        const auto &r = af_cfg.zoom_focus_ranges[i];
        if (i > 0) ofs << ", ";
        ofs << fmtFloat(r.min_zoom, 2) << "-" << fmtFloat(r.max_zoom, 2) << ":"
            << r.focus_limit << ":" << r.focus_min << "-" << r.focus_max << ":"
            << r.coarse_step << ":" << r.fine_step << ":"
            << fmtFloat(r.effectiveZoomStep(), 1);
    }
    ofs << "\n\n"

        << "[motor]\n"
        << "lens_type = " << server_cfg.lens_type << "\n"
        << "min_zoom_mag = " << server_cfg.min_zoom_mag << "\n"
        << "max_zoom_mag = " << server_cfg.max_zoom_mag << "\n"
        << "min_focus_step = " << server_cfg.min_focus_step << "\n"
        << "max_focus_step = " << server_cfg.max_focus_step << "\n"
        << "backlash_steps = " << af_cfg.backlash_steps << "\n"
        << "distance_curve = " << server_cfg.distance_curve << "\n"
        << "allow_raw_step = " << (server_cfg.allow_raw_step ? "true" : "false") << "\n"
        << "last_zoom_mag = " << fmtFloat(server_cfg.last_zoom_mag, 2) << "\n"
        << "last_focus_step = " << server_cfg.last_focus_step << "\n\n"

        << "[zoom_dynamics]\n"
        << "zoom_psum_max = " << server_cfg.zoom_psum_max << "\n"
        << "motor_beat_period_sec = " << server_cfg.motor_beat_period_sec << "\n"
        << "enable_dynamic_beat_period = " << (server_cfg.enable_dynamic_beat_period ? "true" : "false") << "\n\n"

        << "[isp]\n"
        << "socket = " << server_cfg.isp_socket << "\n"
        << "timeout_ms = " << server_cfg.isp_timeout_ms << "\n"
        << "fallback_cpu = " << (server_cfg.isp_fallback_cpu ? "true" : "false") << "\n\n"

        << "[exposure]\n"
        << "mode = " << server_cfg.exposure.mode << "\n"
        << "ae_range_custom = " << (server_cfg.exposure.ae_range_custom ? "true" : "false") << "\n"
        << "ae_min_time_ms = " << fmtFloat(server_cfg.exposure.ae_min_time_ms, 2) << "\n"
        << "ae_max_time_ms = " << fmtFloat(server_cfg.exposure.ae_max_time_ms, 2) << "\n"
        << "ae_min_gain = " << fmtFloat(server_cfg.exposure.ae_min_gain, 3) << "\n"
        << "ae_max_gain = " << fmtFloat(server_cfg.exposure.ae_max_gain, 3) << "\n"
        << "manual_time_ms = " << fmtFloat(server_cfg.exposure.manual_time_ms, 2) << "\n"
        << "manual_gain = " << fmtFloat(server_cfg.exposure.manual_gain, 3) << "\n";

    if (!atomicWriteFileWithFsync(ini_path, ofs.str())) {
        std::cerr << "[M10ConfigLoader] Failed to write & fsync INI: " << ini_path << "\n";
        return false;
    }
    return true;
}

void M10ConfigLoader::printConfig(const HillClimbingConfig &af_cfg,
                                  const M10ServerConfig &server_cfg) {
    std::cout << "=== RK3588 M10 SingleCam Config ===\n"
              << "  Camera:   " << server_cfg.camera_device << " (" << server_cfg.sensor_name << ") "
              << server_cfg.camera_width << "x" << server_cfg.camera_height << "\n"
              << "  Preview:  " << server_cfg.preview_width << "x" << server_cfg.preview_height
              << " JPEG q=" << server_cfg.jpeg_quality << "\n"
              << "  RTSP:     port=" << server_cfg.rtsp_port << " path=" << server_cfg.rtsp_path
              << " codec=" << server_cfg.rtsp_codec << " rc=" << server_cfg.rtsp_rc_mode
              << " " << server_cfg.rtsp_fps << "fps gop=" << server_cfg.rtsp_gop
              << " " << server_cfg.rtsp_bitrate_kbps << "kbps"
              << " slice_split=" << (server_cfg.rtsp_slice_split ? "on" : "off")
              << " (" << server_cfg.rtsp_slice_size_kb << "KB)\n"
              << "  ROI:      center=(" << server_cfg.roi_cx << "," << server_cfg.roi_cy
              << ") size=" << server_cfg.roi_size << "\n"
              << "  Optical:  zoom=[" << server_cfg.min_zoom_mag << "x, " << server_cfg.max_zoom_mag
              << "x], focus=[" << af_cfg.min_step << ", " << af_cfg.max_step << "]\n"
              << "==================================\n";
}

} // namespace af
} // namespace rkdv
