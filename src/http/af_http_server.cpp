#include "af_http_server.hpp"

#include "m10_log.hpp"
#include <rkdv_m10_lens/m10_sdk.h>
#include <rkdv_m10_lens/m10_zoom_tracking.hpp>

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <ifaddrs.h>
#include <iomanip>
#include <iostream>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace rkdv {
namespace af {

namespace {

std::string mimeTypeForPath(const std::string &path) {
    auto dot = path.rfind('.');
    if (dot == std::string::npos) return "application/octet-stream";
    const std::string ext = path.substr(dot);
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".png") return "image/png";
    if (ext == ".svg") return "image/svg+xml";
    return "application/octet-stream";
}

std::string detectPrimaryIpv4() {
    struct ifaddrs *ifaddr = nullptr;
    if (::getifaddrs(&ifaddr) != 0 || !ifaddr) {
        return "127.0.0.1";
    }
    std::string found = "127.0.0.1";
    for (struct ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & IFF_LOOPBACK) || !(ifa->ifa_flags & IFF_UP)) continue;
        char buf[INET_ADDRSTRLEN]{};
        auto *sin = reinterpret_cast<struct sockaddr_in *>(ifa->ifa_addr);
        if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
            found = buf;
            break;
        }
    }
    ::freeifaddrs(ifaddr);
    return found;
}

size_t parseContentLength(const std::string &hdr_block) {
    std::istringstream iss(hdr_block);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        for (char &c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (key == "content-length") {
            try {
                return static_cast<size_t>(std::stoul(line.substr(colon + 1)));
            } catch (...) {
                return 0;
            }
        }
    }
    return 0;
}

} // namespace

AfHttpServer::AfHttpServer(const M10ServerConfig &srv_cfg,
                           const HillClimbingConfig &af_cfg,
                           M10LensMotor *motor,
                           M10AfStatsProvider *stats_provider,
                           SingleCamPipelineManager *pipeline)
    : srv_cfg_(srv_cfg),
      af_cfg_(af_cfg),
      motor_(motor),
      stats_provider_(stats_provider),
      pipeline_(pipeline) {
    registerRoutes();
    if (pipeline_) {
        pipeline_->registerMjpegCallback([this](const std::vector<uint8_t> &jpeg) {
            broadcastMjpegFrame(jpeg);
        });
    }
}

AfHttpServer::~AfHttpServer() {
    stop();
}

bool AfHttpServer::sendAllNonBlock(int fd, const void *data, size_t len) {
    const uint8_t *ptr = static_cast<const uint8_t *>(data);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, ptr + sent, len - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool AfHttpServer::sendAllWithTimeout(int fd, const void *data, size_t len, int timeout_ms) {
    const uint8_t *ptr = static_cast<const uint8_t *>(data);
    size_t sent = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeout_ms));
    while (sent < len) {
        ssize_t n = ::send(fd, ptr + sent, len - sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            const int rem_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            struct pollfd pfd {};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            if (::poll(&pfd, 1, std::max(1, rem_ms)) <= 0) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

bool AfHttpServer::sendAllReliable(int fd, const void *data, size_t len) {
    const uint8_t *ptr = static_cast<const uint8_t *>(data);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, ptr + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd {};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            if (::poll(&pfd, 1, 2000) <= 0) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

void AfHttpServer::broadcastMjpegFrame(const std::vector<uint8_t> &jpeg_bytes) {
    if (jpeg_bytes.empty()) return;

    std::ostringstream hdr;
    hdr << "--mjpegboundary\r\n"
        << "Content-Type: image/jpeg\r\n"
        << "Content-Length: " << jpeg_bytes.size() << "\r\n\r\n";
    const std::string header_str = hdr.str();

    std::string frame_buf;
    frame_buf.reserve(header_str.size() + jpeg_bytes.size() + 2);
    frame_buf.append(header_str);
    frame_buf.append(reinterpret_cast<const char *>(jpeg_bytes.data()), jpeg_bytes.size());
    frame_buf.append("\r\n", 2);

    std::lock_guard<std::mutex> lock(mjpeg_clients_mutex_);
    auto it = mjpeg_clients_.begin();
    while (it != mjpeg_clients_.end()) {
        const int fd = *it;
        if (!sendAllWithTimeout(fd, frame_buf.data(), frame_buf.size(), 150)) {
            ::close(fd);
            it = mjpeg_clients_.erase(it);
        } else {
            ++it;
        }
    }
    if (pipeline_) {
        pipeline_->setMjpegClientCount(static_cast<int>(mjpeg_clients_.size()));
    }
}

std::string AfHttpServer::buildRtspUrl(const HttpRequest &req) const {
    std::string host;
    for (const auto &kv : req.headers) {
        std::string k = kv.first;
        for (char &c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (k == "host" && !kv.second.empty()) {
            host = kv.second;
            break;
        }
    }
    if (!host.empty()) {
        if (host.front() == '[') {
            auto rbr = host.find(']');
            if (rbr != std::string::npos) host = host.substr(0, rbr + 1);
        } else {
            auto colon = host.find(':');
            if (colon != std::string::npos) host = host.substr(0, colon);
        }
    } else {
        host = detectPrimaryIpv4();
    }

    std::ostringstream ss;
    ss << "rtsp://" << host << ":" << srv_cfg_.rtsp_port << srv_cfg_.rtsp_path;
    return ss.str();
}

HttpResponse AfHttpServer::serveStaticFile(const std::string &rel_path) const {
    if (rel_path.find("..") != std::string::npos) {
        return HttpResponse::error(403, "Forbidden");
    }
    std::string clean = rel_path;
    if (clean.empty() || clean == "/") clean = "/index.html";
    if (clean.front() == '/') clean.erase(clean.begin());

    const std::string full = srv_cfg_.web_root + "/" + clean;
    std::ifstream ifs(full, std::ios::binary);
    if (!ifs.is_open()) {
        return HttpResponse::error(404, "Not found: " + clean, "Not Found");
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    HttpResponse resp;
    resp.status_code = 200;
    resp.status_text = "OK";
    resp.content_type = mimeTypeForPath(full);
    resp.body = ss.str();
    return resp;
}

void AfHttpServer::registerRoutes() {
    router_.addRoute("GET", "/api/af/stats", [this](const HttpRequest &req) {
        LiveStatsSnapshot snap;
        if (stats_provider_) {
            snap = stats_provider_->getLiveSnapshot();
        }
        int roi_cx = srv_cfg_.roi_cx;
        int roi_cy = srv_cfg_.roi_cy;
        int roi_size = srv_cfg_.roi_size;
        if (pipeline_) {
            pipeline_->getRoi(roi_cx, roi_cy, roi_size);
        }
        const float zoom_mag = pipeline_ ? pipeline_->getCurrentZoom() : srv_cfg_.min_zoom_mag;
        const float target_zoom = pipeline_ ? pipeline_->getTargetZoom() : zoom_mag;
        const int zoom_step = motor_ ? motor_->readZoomPosition() : -399;
        const int focus_step = motor_ ? motor_->getCurrentStep() : -715;
        const bool pos_valid = motor_ ? motor_->isPositionValid() : false;

        nlohmann::json j = {
            {"ok", true},
            {"single_cam", true},
            {"dualcam_enabled", false},
            {"digital_zoom_enabled", false},
            {"frame_w", srv_cfg_.camera_width},
            {"frame_h", srv_cfg_.camera_height},
            {"preview_w", srv_cfg_.preview_width},
            {"preview_h", srv_cfg_.preview_height},
            {"zoom", zoom_mag},
            {"target_zoom", target_zoom},
            {"min_zoom", srv_cfg_.min_zoom_mag},
            {"max_zoom", srv_cfg_.max_zoom_mag},
            {"zoom_step", zoom_step},
            {"focus_step", focus_step},
            {"position_valid", pos_valid},
            {"zooming", pipeline_ ? pipeline_->isZooming() : false},
            {"parfocal_track", pipeline_ ? pipeline_->isParfocalTrackEnabled() : true},
            {"roi_cx", roi_cx},
            {"roi_cy", roi_cy},
            {"roi_size", roi_size},
            {"fv", snap.fv},
            {"fv_valid", snap.valid},
            {"fv_stale", snap.stale},
            {"fv_age_ms", snap.fv_age_ms},
            {"eval_source", snap.active_source == AfEvalSource::ISP_HARDWARE ? "isp"
                           : (snap.active_source == AfEvalSource::CPU_COC_BOX7 ? "coc" : "tenengrad")},
            {"af_state", pipeline_ ? afStateToString(pipeline_->getAfState()) : "idle"},
            {"best_fv", pipeline_ ? pipeline_->getLastBestFv() : 0.0f},
            {"home_state", pipeline_ ? pipeline_->getHomeStateName() : "idle"},
            {"caf_enabled", pipeline_ ? pipeline_->cafService().isEnabled() : false},
            {"caf_state", pipeline_ ? pipeline_->cafService().getState() : "OFF"},
            {"rtsp_url", buildRtspUrl(req)},
            {"rtsp_codec", srv_cfg_.rtsp_codec},
            {"rtsp_slice_split", srv_cfg_.rtsp_slice_split},
            {"rtsp_slice_size_kb", srv_cfg_.rtsp_slice_size_kb},
            {"rtsp_bitrate_kbps", srv_cfg_.rtsp_bitrate_kbps},
            {"rtsp_fps", srv_cfg_.rtsp_fps},
            {"rtsp_gop", srv_cfg_.rtsp_gop},
            {"capture_fps", pipeline_ ? pipeline_->getCaptureFps() : 0.0}
        };
        return HttpResponse::json(j);
    });

    router_.addRoute("POST", "/api/af/zoom", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        if (!body.contains("zoom") && !body.contains("mag")) {
            return HttpResponse::error(400, "Missing 'zoom' field");
        }
        const float mag = body.contains("zoom") ? body["zoom"].get<float>() : body["mag"].get<float>();
        if (!std::isfinite(mag) || mag < srv_cfg_.min_zoom_mag || mag > srv_cfg_.max_zoom_mag) {
            return HttpResponse::error(400, "Optical zoom out of range [" +
                                                std::to_string(srv_cfg_.min_zoom_mag) + ", " +
                                                std::to_string(srv_cfg_.max_zoom_mag) + "]");
        }
        if (pipeline_ && !pipeline_->setTargetZoom(mag)) {
            return HttpResponse::error(400, "Failed to set optical zoom");
        }
        return HttpResponse::json({{"ok", true}, {"target_zoom", mag}});
    });

    router_.addRoute("POST", "/api/af/roi", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        int cur_cx = srv_cfg_.roi_cx;
        int cur_cy = srv_cfg_.roi_cy;
        int cur_sz = srv_cfg_.roi_size;
        if (pipeline_) pipeline_->getRoi(cur_cx, cur_cy, cur_sz);

        const int cx = body.value("cx", cur_cx);
        const int cy = body.value("cy", cur_cy);
        const int size = body.value("size", cur_sz);
        if (pipeline_) pipeline_->setRoi(cx, cy, size);

        int applied_cx = cx, applied_cy = cy, applied_sz = size;
        if (pipeline_) pipeline_->getRoi(applied_cx, applied_cy, applied_sz);
        return HttpResponse::json({
            {"ok", true},
            {"roi_cx", applied_cx},
            {"roi_cy", applied_cy},
            {"roi_size", applied_sz}
        });
    });

    router_.addRoute("POST", "/api/af/trigger", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const bool force_global = body.value("force_global", false);
        const bool started = pipeline_ ? pipeline_->triggerAf(force_global) : false;
        return HttpResponse::json({{"ok", started}, {"started", started}});
    });

    router_.addRoute("POST", "/api/af/abort", [this](const HttpRequest &) {
        if (pipeline_) pipeline_->abortAf();
        return HttpResponse::json({{"ok", true}});
    });

    router_.addRoute("POST", "/api/af/stop", [this](const HttpRequest &) {
        if (pipeline_) pipeline_->abortAf();
        if (motor_) motor_->stop();
        return HttpResponse::json({{"ok", true}});
    });

    router_.addRoute("POST", "/api/af/step", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        if (!body.contains("delta")) return HttpResponse::error(400, "Missing 'delta'");
        if (pipeline_ && (pipeline_->isAfBusy() || pipeline_->isZooming())) {
            return HttpResponse::error(409, "Motor busy with AF or optical zoom");
        }
        if (!motor_) return HttpResponse::error(409, "Motor unavailable");
        MotionLeaseGuard lease(*motor_, "http_manual", 200);
        if (!lease.acquired()) return HttpResponse::error(409, "Motor lease busy");
        const int delta = body["delta"].get<int>();
        if (!motor_->stepBy(delta, false, "http_manual")) {
            return HttpResponse::error(409, "Motor step failed or not ready");
        }
        if (pipeline_) pipeline_->cafService().notifyManualFocus();
        return HttpResponse::json({{"ok", true}, {"focus_step", motor_->getCurrentStep()}});
    });

    auto handleMoveTo = [this](const HttpRequest &req) -> HttpResponse {
        nlohmann::json body = req.parseJsonBody();
        if (!body.contains("step")) return HttpResponse::error(400, "Missing 'step'");
        if (pipeline_ && (pipeline_->isAfBusy() || pipeline_->isZooming())) {
            return HttpResponse::error(409, "Motor busy with AF or optical zoom");
        }
        if (!motor_) return HttpResponse::error(409, "Motor unavailable");
        MotionLeaseGuard lease(*motor_, "http_manual", 200);
        if (!lease.acquired()) return HttpResponse::error(409, "Motor lease busy");
        const int step = body["step"].get<int>();
        if (!motor_->moveTo(step, false, "http_manual")) {
            return HttpResponse::error(409, "Motor moveTo failed or not ready");
        }
        if (pipeline_) pipeline_->cafService().notifyManualFocus();
        return HttpResponse::json({{"ok", true}, {"focus_step", motor_->getCurrentStep()}});
    };
    router_.addRoute("POST", "/api/af/moveto", handleMoveTo);
    router_.addRoute("POST", "/api/af/goto", handleMoveTo);

    router_.addRoute("POST", "/api/af/home", [this](const HttpRequest &) {
        const bool started = pipeline_ ? pipeline_->triggerHome() : false;
        return HttpResponse::json({{"ok", true}, {"started", started}});
    });

    router_.addRoute("GET", "/api/af/home/status", [this](const HttpRequest &) {
        return HttpResponse::json({
            {"ok", true},
            {"home_state", pipeline_ ? pipeline_->getHomeStateName() : "idle"}
        });
    });

    router_.addRoute("GET", "/api/af/config", [this](const HttpRequest &) {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        HillClimbingConfig af = pipeline_ ? pipeline_->getAfConfig() : af_cfg_;
        return HttpResponse::json({
            {"ok", true},
            {"camera_width", srv_cfg_.camera_width},
            {"camera_height", srv_cfg_.camera_height},
            {"preview_width", srv_cfg_.preview_width},
            {"preview_height", srv_cfg_.preview_height},
            {"min_zoom_mag", srv_cfg_.min_zoom_mag},
            {"max_zoom_mag", srv_cfg_.max_zoom_mag},
            {"min_focus_step", af.min_step},
            {"max_focus_step", af.max_step},
            {"post_zoom_af_mode", af.post_zoom_af_mode},
            {"caf_enabled", af.caf_enabled},
            {"zoom_psum_max", srv_cfg_.zoom_psum_max},
            {"rtsp_codec", srv_cfg_.rtsp_codec},
            {"rtsp_bitrate_kbps", srv_cfg_.rtsp_bitrate_kbps},
            {"rtsp_slice_split", srv_cfg_.rtsp_slice_split},
            {"rtsp_slice_size_kb", srv_cfg_.rtsp_slice_size_kb}
        });
    });

    router_.addRoute("POST", "/api/af/config", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        HillClimbingConfig af = pipeline_ ? pipeline_->getAfConfig() : af_cfg_;
        if (body.contains("post_zoom_af_mode")) {
            af.post_zoom_af_mode = body["post_zoom_af_mode"].get<std::string>();
        }
        if (body.contains("caf_enabled")) {
            af.caf_enabled = body["caf_enabled"].get<bool>();
            if (pipeline_) pipeline_->cafService().setEnabled(af.caf_enabled);
        }
        if (body.contains("zoom_psum_max")) {
            srv_cfg_.zoom_psum_max = std::clamp(body["zoom_psum_max"].get<int>(), 8, 36);
        }
        af_cfg_ = af;
        if (pipeline_) {
            pipeline_->updateAfConfig(af);
            pipeline_->updateServerConfig(srv_cfg_);
        } else if (motor_ && motor_->isPositionValid()) {
            motor_->setPsumMax(srv_cfg_.zoom_psum_max);
        }
        M10ConfigLoader::saveToFile(srv_cfg_.config_file_path, af_cfg_, srv_cfg_);
        return HttpResponse::json({{"ok", true}});
    });

    router_.addRoute("GET", "/api/af/ranges", [this](const HttpRequest &) {
        return HttpResponse::json({
            {"ok", true},
            {"single_cam", true},
            {"zoom_min", srv_cfg_.min_zoom_mag},
            {"zoom_max", srv_cfg_.max_zoom_mag},
            {"focus_min", af_cfg_.min_step},
            {"focus_max", af_cfg_.max_step},
            {"roi_max_w", srv_cfg_.camera_width},
            {"roi_max_h", srv_cfg_.camera_height}
        });
    });

    router_.addRoute("GET", "/api/af/curve", [](const HttpRequest &) {
        nlohmann::json rows = nlohmann::json::array();
        const int count = m10_zoom_count();
        for (int i = 0; i < count; ++i) {
            int z = 0, f = 0, focal = 0;
            if (m10_curve_at(0, i, &z, &f, &focal) == 0) {
                rows.push_back({{"index", i}, {"zoom_step", z}, {"focus_step", f}, {"focal_x100", focal}});
            }
        }
        return HttpResponse::json({{"ok", true}, {"curve", rows}});
    });

    router_.addRoute("POST", "/api/af/caf/toggle", [this](const HttpRequest &) {
        const bool en = pipeline_ ? pipeline_->cafService().toggle() : false;
        return HttpResponse::json({{"ok", true}, {"caf_enabled", en}});
    });

    router_.addRoute("POST", "/api/af/caf/enable", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const bool en = body.value("enabled", true);
        if (pipeline_) pipeline_->cafService().setEnabled(en);
        return HttpResponse::json({{"ok", true}, {"caf_enabled", en}});
    });

    router_.addRoute("GET", "/api/af/caf/status", [this](const HttpRequest &) {
        return HttpResponse::json({
            {"ok", true},
            {"enabled", pipeline_ ? pipeline_->cafService().isEnabled() : false},
            {"state", pipeline_ ? pipeline_->cafService().getState() : "OFF"}
        });
    });

    router_.addRoute("POST", "/api/af/track", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const bool en = body.value("enabled", true);
        if (pipeline_) pipeline_->setParfocalTrackEnabled(en);
        return HttpResponse::json({{"ok", true}, {"parfocal_track", en}});
    });

    router_.addRoute("POST", "/api/af/backlash", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const int steps = std::max(0, body.value("steps", 0));
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        af_cfg_.backlash_steps = steps;
        srv_cfg_.backlash_steps = steps;
        if (motor_) motor_->setBacklashSteps(steps);
        if (pipeline_) pipeline_->updateAfConfig(af_cfg_);
        return HttpResponse::json({{"ok", true}, {"backlash_steps", steps}});
    });

    router_.addRoute("GET", "/api/af/snapshot", [this](const HttpRequest &req) {
        const bool fullres = (req.getQuery("fullres", "0") == "1");
        std::vector<uint8_t> jpeg;
        if (!pipeline_ || !pipeline_->captureJpegSnapshot(jpeg, fullres)) {
            return HttpResponse::error(503, "Snapshot unavailable");
        }
        std::string bin(reinterpret_cast<const char *>(jpeg.data()), jpeg.size());
        return HttpResponse::binary(bin, "image/jpeg", "Cache-Control: no-cache\r\n");
    });

    router_.addRoute("GET", "/api/system/log", [](const HttpRequest &req) {
        uint64_t since_id = 0;
        size_t max_lines = 100;
        try {
            if (!req.getQuery("since_id", "").empty()) since_id = std::stoull(req.getQuery("since_id", "0"));
            if (!req.getQuery("limit", "").empty()) max_lines = std::clamp<size_t>(std::stoul(req.getQuery("limit", "100")), 1, 512);
        } catch (...) {}
        Log::WebLogSnapshot snap = Log::webLogEntries(since_id, max_lines);
        nlohmann::json lines = nlohmann::json::array();
        for (const auto &e : snap.entries) {
            lines.push_back({{"id", e.id}, {"level", e.level}, {"logger", e.logger}, {"line", e.line}});
        }
        return HttpResponse::json({{"ok", true}, {"latest_id", snap.latest_id}, {"lines", lines}});
    });

    router_.addRoute("GET", "/api/net/info", [this](const HttpRequest &req) {
        return HttpResponse::json({{"ok", true}, {"rtsp_url", buildRtspUrl(req)}});
    });

    // Reject legacy dualcam/digital-zoom routes explicitly
    auto rejectDualcam = [](const HttpRequest &) {
        return HttpResponse::error(400, "DualCam and digital zoom are disabled in rk3588_m10_single");
    };
    router_.addPrefixRoute("GET", "/api/af/dualcam", rejectDualcam);
    router_.addPrefixRoute("POST", "/api/af/dualcam", rejectDualcam);
    router_.addPrefixRoute("POST", "/api/af/handover", rejectDualcam);
    router_.addPrefixRoute("POST", "/api/af/digital_zoom", rejectDualcam);
    router_.addRoute("POST", "/api/af/mode", rejectDualcam);
    router_.addRoute("POST", "/api/af/stream/mode", rejectDualcam);
    router_.addRoute("POST", "/api/af/zoom/mode", rejectDualcam);
    router_.addRoute("POST", "/api/af/transition_mode", rejectDualcam);

    router_.addPrefixRoute("GET", "/", [this](const HttpRequest &req) {
        return serveStaticFile(req.path);
    });
}

HttpResponse AfHttpServer::dispatchRequestForTest(const HttpRequest &req) {
    return [&]() {
        HttpResponse resp;
        router_.dispatch(req, resp);
        return resp;
    }();
}

bool AfHttpServer::start() {
    if (running_.load()) return true;

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;

    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(srv_cfg_.http_port));
    addr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 32) != 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    running_.store(true);
    accept_thread_ = std::thread(&AfHttpServer::acceptLoop, this);
    std::cout << "[HTTP] Listening on http://" << srv_cfg_.bind_address << ":" << srv_cfg_.http_port << "\n";
    return true;
}

void AfHttpServer::stop() {
    if (!running_.exchange(false)) return;
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    {
        std::unique_lock<std::mutex> lock(client_drain_mutex_);
        client_drain_cv_.wait_for(lock, std::chrono::milliseconds(2500), [this]() {
            return active_clients_.load() == 0;
        });
    }
    std::lock_guard<std::mutex> lock(mjpeg_clients_mutex_);
    for (int fd : mjpeg_clients_) {
        ::close(fd);
    }
    mjpeg_clients_.clear();
}

void AfHttpServer::acceptLoop() {
    while (running_.load()) {
        struct pollfd pfd {};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 200) <= 0) continue;

        int client_fd = ::accept(listen_fd_, nullptr, nullptr);
        if (client_fd < 0) continue;
        active_clients_.fetch_add(1);
        std::thread([this, client_fd]() {
            handleClient(client_fd);
            if (active_clients_.fetch_sub(1) == 1) {
                client_drain_cv_.notify_all();
            }
        }).detach();
    }
}

void AfHttpServer::handleClient(int client_fd) {
    constexpr size_t kMaxRequestBytes = 1024 * 1024;
    std::string raw;
    raw.reserve(4096);
    size_t header_end = std::string::npos;
    size_t sep_len = 0;
    size_t content_length = 0;

    while (raw.size() < kMaxRequestBytes) {
        struct pollfd pfd {};
        pfd.fd = client_fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 2000) <= 0) {
            break;
        }
        char buf[4096];
        ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        raw.append(buf, static_cast<size_t>(n));
        if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            sep_len = 4;
            if (header_end == std::string::npos) {
                header_end = raw.find("\n\n");
                sep_len = 2;
            }
            if (header_end != std::string::npos) {
                content_length = parseContentLength(raw.substr(0, header_end));
            }
        }
        if (header_end != std::string::npos && raw.size() >= header_end + sep_len + content_length) {
            break;
        }
    }

    if (raw.empty()) {
        ::close(client_fd);
        return;
    }

    HttpRequest req = AfHttpRouter::parseRequest(raw);
    if (req.method == "GET" && req.path == "/api/live/mjpeg") {
        int nodelay = 1;
        ::setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        int sndbuf = 512 * 1024;
        ::setsockopt(client_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

        const char *hdr =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: multipart/x-mixed-replace; boundary=mjpegboundary\r\n"
            "Cache-Control: no-cache\r\n"
            "Connection: close\r\n\r\n";
        if (!sendAllWithTimeout(client_fd, hdr, std::strlen(hdr), 150)) {
            ::close(client_fd);
            return;
        }
        std::lock_guard<std::mutex> lock(mjpeg_clients_mutex_);
        mjpeg_clients_.push_back(client_fd);
        if (pipeline_) {
            pipeline_->setMjpegClientCount(static_cast<int>(mjpeg_clients_.size()));
        }
        return; // Socket stays open in mjpeg_clients_
    }

    HttpResponse resp;
    router_.dispatch(req, resp);
    const std::string resp_str = resp.toString();
    sendAllReliable(client_fd, resp_str.data(), resp_str.size());
    ::close(client_fd);
}

} // namespace af
} // namespace rkdv
