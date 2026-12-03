#include "af_http_server.hpp"

#include "m10_log.hpp"
#include <rkdv_m10_lens/m10_sdk.h>
#include <rkdv_m10_lens/m10_zoom_tracking.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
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
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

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

std::string trimCopy(const std::string &s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string readFileFirstLine(const std::string &path) {
    std::ifstream f(path);
    if (!f.is_open()) return "";
    std::string line;
    std::getline(f, line);
    return trimCopy(line);
}

bool isValidIpv4(const std::string &ip_str) {
    if (ip_str.empty()) return false;
    struct in_addr addr{};
    return (::inet_pton(AF_INET, ip_str.c_str(), &addr) == 1);
}

// A netmask must be a contiguous run of leading 1 bits (255.255.255.0), not
// merely a syntactically valid IPv4 address (255.0.255.0 is not routable).
bool isValidNetmask(const std::string &mask_str) {
    struct in_addr addr{};
    if (::inet_pton(AF_INET, mask_str.c_str(), &addr) != 1) return false;
    const uint32_t mask = ntohl(addr.s_addr);
    if (mask == 0U) return false;
    const uint32_t inverted = ~mask;
    return (inverted & (inverted + 1U)) == 0U;
}

std::string readDefaultGateway(const std::string &iface_name = "eth0") {
    std::ifstream rt("/proc/net/route");
    if (!rt.is_open()) return "";
    std::string line;
    if (!std::getline(rt, line)) return "";
    while (std::getline(rt, line)) {
        std::istringstream ss(line);
        std::string iface, dest, gw;
        if (!(ss >> iface >> dest >> gw)) continue;
        if (iface != iface_name || dest != "00000000") continue;
        char *end = nullptr;
        const unsigned long v = std::strtoul(gw.c_str(), &end, 16);
        if (end == gw.c_str() || (end && *end != '\0')) continue;
        char buf[INET_ADDRSTRLEN] = {0};
        std::snprintf(buf, sizeof(buf), "%lu.%lu.%lu.%lu",
                      v & 0xFFul, (v >> 8) & 0xFFul, (v >> 16) & 0xFFul, (v >> 24) & 0xFFul);
        return buf;
    }
    return "";
}

std::vector<std::string> readResolvConfDns() {
    std::vector<std::string> servers;
    std::ifstream f("/etc/resolv.conf");
    if (!f.is_open()) return servers;
    std::string line;
    while (std::getline(f, line)) {
        std::string clean = trimCopy(line);
        if (clean.empty() || clean[0] == '#' || clean[0] == ';') continue;
        std::istringstream ss(clean);
        std::string key, val;
        if (ss >> key >> val) {
            if (key == "nameserver" && isValidIpv4(val)) {
                if (std::find(servers.begin(), servers.end(), val) == servers.end()) {
                    servers.push_back(val);
                }
            }
        }
    }
    return servers;
}

void readInterfaceIpv4AndMask(const std::string &target_iface,
                              std::string &out_ip,
                              std::string &out_mask) {
    out_ip.clear();
    out_mask.clear();
    struct ifaddrs *ifap = nullptr;
    if (::getifaddrs(&ifap) != 0 || !ifap) return;

    std::string fallback_ip, fallback_mask;
    for (struct ifaddrs *ifa = ifap; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr) continue;
        if (ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & IFF_LOOPBACK) != 0 || (ifa->ifa_flags & IFF_UP) == 0) continue;

        char ip_buf[INET_ADDRSTRLEN] = {0};
        const auto *sin = reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_addr);
        if (::inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) continue;

        char mask_buf[INET_ADDRSTRLEN] = {0};
        if (ifa->ifa_netmask && ifa->ifa_netmask->sa_family == AF_INET) {
            const auto *msin = reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_netmask);
            ::inet_ntop(AF_INET, &msin->sin_addr, mask_buf, sizeof(mask_buf));
        }

        if (target_iface == ifa->ifa_name) {
            out_ip = ip_buf;
            out_mask = mask_buf;
            break;
        }
        if (fallback_ip.empty()) {
            fallback_ip = ip_buf;
            fallback_mask = mask_buf;
        }
    }
    ::freeifaddrs(ifap);
    if (out_ip.empty()) {
        out_ip = fallback_ip;
        out_mask = fallback_mask;
    }
}

std::string resolveNetworkInterfacesPath(bool &is_real_board_path) {
    const char *env_path = std::getenv("RK_NET_INTERFACES_PATH");
    if (env_path && *env_path != '\0') {
        is_real_board_path = false;
        return std::string(env_path);
    }
    if (::access("/etc/network/interfaces.d", W_OK) == 0 || ::access("/etc/network", W_OK) == 0) {
        is_real_board_path = true;
        return "/etc/network/interfaces.d/eth0";
    }
    is_real_board_path = false;
    return "/tmp/rk_network_eth0";
}

std::string detectNetworkMode() {
    static const char *kDhcpClients[] = {"udhcpc", "dhcpcd", "dhclient", "NetworkManager"};
    DIR *proc = ::opendir("/proc");
    if (proc) {
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(proc)) != nullptr) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            const std::string comm = readFileFirstLine(std::string("/proc/") + ent->d_name + "/comm");
            for (const char *client : kDhcpClients) {
                if (comm == client) {
                    ::closedir(proc);
                    return "dhcp";
                }
            }
        }
        ::closedir(proc);
    }

    bool dummy_real = false;
    const std::string cfg_path = resolveNetworkInterfacesPath(dummy_real);
    std::ifstream ifs(cfg_path);
    if (ifs.is_open()) {
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.find("inet dhcp") != std::string::npos) return "dhcp";
            if (line.find("inet static") != std::string::npos) return "static";
        }
    }
    return "static";
}

bool applyNetworkConfig(bool is_dhcp,
                        const std::string &ip,
                        const std::string &netmask,
                        const std::string &gateway,
                        const std::vector<std::string> &dns_servers,
                        std::string &err_msg) {
    bool is_real_board_path = false;
    const std::string target_file = resolveNetworkInterfacesPath(is_real_board_path);

    std::ostringstream oss;
    oss << "# Auto-generated by m10_single_server\n";
    oss << "auto eth0\n";
    if (is_dhcp) {
        oss << "iface eth0 inet dhcp\n";
    } else {
        oss << "iface eth0 inet static\n";
        oss << "    address " << ip << "\n";
        oss << "    netmask " << netmask << "\n";
        if (!gateway.empty()) {
            oss << "    gateway " << gateway << "\n";
        }
        for (size_t i = 0; i < dns_servers.size(); ++i) {
            oss << "    post-up echo \"nameserver " << dns_servers[i]
                << (i == 0 ? "\" > /etc/resolv.conf\n" : "\" >> /etc/resolv.conf\n");
        }
    }

    const size_t last_slash = target_file.find_last_of('/');
    if (last_slash != std::string::npos) {
        const std::string parent_dir = target_file.substr(0, last_slash);
        struct stat st{};
        if (::stat(parent_dir.c_str(), &st) != 0) {
            ::mkdir(parent_dir.c_str(), 0755);
        }
    }

    std::string tmp_file = target_file + ".writing.tmp";
    if (is_real_board_path && target_file.find("/interfaces.d/") != std::string::npos) {
        tmp_file = "/etc/network/.eth0_cfg.tmp";
    }

    {
        const std::string content = oss.str();
        const int fd = ::open(tmp_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) {
            err_msg = "Cannot open file for writing: " + tmp_file;
            return false;
        }
        size_t written = 0;
        while (written < content.size()) {
            const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
            if (n > 0) {
                written += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                ::close(fd);
                ::unlink(tmp_file.c_str());
                err_msg = "Failed to write network config to " + tmp_file;
                return false;
            }
        }
        if (::fsync(fd) != 0) {
            ::close(fd);
            ::unlink(tmp_file.c_str());
            err_msg = "Failed to fsync network config " + tmp_file;
            return false;
        }
        ::close(fd);
    }

    if (::rename(tmp_file.c_str(), target_file.c_str()) != 0) {
        if (errno == EXDEV) {
            std::ifstream src(tmp_file, std::ios::binary);
            std::ofstream dst(target_file, std::ios::binary | std::ios::trunc);
            if (src.is_open() && dst.is_open()) {
                dst << src.rdbuf();
                dst.flush();
                src.close();
                dst.close();
                ::unlink(tmp_file.c_str());
            } else {
                err_msg = "Failed to copy across device to " + target_file;
                return false;
            }
        } else {
            err_msg = "Failed to rename tmp file to " + target_file + ": " + std::strerror(errno);
            return false;
        }
    }

    if (last_slash != std::string::npos) {
        const std::string parent_dir = (last_slash == 0) ? "/" : target_file.substr(0, last_slash);
        const int dfd = ::open(parent_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            ::fsync(dfd);
            ::close(dfd);
        }
    }

    if (is_real_board_path && target_file.rfind("/etc/network/", 0) == 0) {
        std::thread([]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const char *net_cmd =
                "export PATH=/usr/sbin:/usr/bin:/sbin:/bin:$PATH; "
                "killall -9 udhcpc 2>/dev/null; "
                "ip addr flush dev eth0 2>/dev/null; "
                "ifdown -f eth0 2>/dev/null; "
                "ifup -f eth0 2>/dev/null";
            int rc = std::system(net_cmd);
            (void)rc;
        }).detach();
    }

    return true;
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

    int rtsp_port = 554;
    std::string rtsp_path;
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        rtsp_port = srv_cfg_.rtsp_port;
        rtsp_path = srv_cfg_.rtsp_path;
    }

    std::ostringstream ss;
    ss << "rtsp://" << host << ":" << rtsp_port << rtsp_path;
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
        M10ServerConfig cfg_snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg_snap = srv_cfg_;
        }

        int roi_cx = cfg_snap.roi_cx;
        int roi_cy = cfg_snap.roi_cy;
        int roi_size = cfg_snap.roi_size;
        if (pipeline_) {
            pipeline_->getRoi(roi_cx, roi_cy, roi_size);
        }
        const float zoom_mag = pipeline_ ? pipeline_->getCurrentZoom() : cfg_snap.min_zoom_mag;
        const float target_zoom = pipeline_ ? pipeline_->getTargetZoom() : zoom_mag;
        const int zoom_step = motor_ ? motor_->readZoomPosition() : -399;
        const int focus_step = motor_ ? motor_->getCurrentStep() : kDefaultHomeFocusStep;
        const bool pos_valid = motor_ ? motor_->isPositionValid() : false;
        const ExposureLiveStatus exp_live = pipeline_ ? pipeline_->getExposureLiveStatus()
                                                      : ExposureLiveStatus{};

        nlohmann::json j = {
            {"ok", true},
            {"single_cam", true},
            {"dualcam_enabled", false},
            {"digital_zoom_enabled", false},
            {"frame_w", cfg_snap.camera_width},
            {"frame_h", cfg_snap.camera_height},
            {"preview_w", cfg_snap.preview_width},
            {"preview_h", cfg_snap.preview_height},
            {"zoom", zoom_mag},
            {"target_zoom", target_zoom},
            {"min_zoom", cfg_snap.min_zoom_mag},
            {"max_zoom", cfg_snap.max_zoom_mag},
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
            {"rtsp_codec", cfg_snap.rtsp_codec},
            {"rtsp_slice_split", cfg_snap.rtsp_slice_split},
            {"rtsp_slice_size_kb", cfg_snap.rtsp_slice_size_kb},
            {"rtsp_bitrate_kbps", cfg_snap.rtsp_bitrate_kbps},
            {"rtsp_fps", cfg_snap.rtsp_fps},
            {"rtsp_gop", cfg_snap.rtsp_gop},
            {"exp_mode", cfg_snap.exposure.mode},
            {"exp_time_ms", exp_live.valid ? exp_live.exp_time_ms : 0.0f},
            {"exp_gain", exp_live.valid ? exp_live.total_gain : 1.0f},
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
        {
            M10ServerConfig srv_snap;
            HillClimbingConfig af_snap;
            {
                std::lock_guard<std::mutex> lock(cfg_mutex_);
                if (pipeline_) {
                    srv_cfg_ = pipeline_->getServerConfig();
                    af_cfg_ = pipeline_->getAfConfig();
                }
                srv_cfg_.roi_cx = applied_cx;
                srv_cfg_.roi_cy = applied_cy;
                srv_cfg_.roi_size = applied_sz;
                srv_snap = srv_cfg_;
                af_snap = af_cfg_;
            }
            if (pipeline_) pipeline_->updateServerConfig(srv_snap);
            if (!srv_snap.config_file_path.empty()) {
                M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
            }
        }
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
        const int cur_step = motor_->getCurrentStep();
        lease.release();
        if (pipeline_) {
            pipeline_->persistFocusAndZoomState(pipeline_->getCurrentZoom(), cur_step);
        }
        Log::get("Motor")->info("Manual step delta={} -> focus_step={}", delta, cur_step);
        return HttpResponse::json({{"ok", true}, {"focus_step", cur_step}});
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
        const int cur_step = motor_->getCurrentStep();
        lease.release();
        if (pipeline_) {
            pipeline_->persistFocusAndZoomState(pipeline_->getCurrentZoom(), cur_step);
        }
        Log::get("Motor")->info("Absolute focus moveTo target={} -> focus_step={}", step, cur_step);
        return HttpResponse::json({{"ok", true}, {"focus_step", cur_step}});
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
            {"roi_ae_sync", pipeline_ ? pipeline_->isRoiAeSyncEnabled() : srv_cfg_.roi_ae_sync},
            {"zoom_psum_max", srv_cfg_.zoom_psum_max},
            {"rtsp_width", srv_cfg_.rtsp_width},
            {"rtsp_height", srv_cfg_.rtsp_height},
            {"rtsp_codec", srv_cfg_.rtsp_codec},
            {"rtsp_bitrate_kbps", srv_cfg_.rtsp_bitrate_kbps},
            {"rtsp_slice_split", srv_cfg_.rtsp_slice_split},
            {"rtsp_slice_size_kb", srv_cfg_.rtsp_slice_size_kb}
        });
    });

    router_.addRoute("POST", "/api/af/config", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        M10ServerConfig srv_snap;
        HillClimbingConfig af_snap;
        bool caf_changed = false;
        bool roi_ae_changed = false;
        bool roi_ae_val = true;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pipeline_) {
                srv_cfg_ = pipeline_->getServerConfig();
                af_cfg_ = pipeline_->getAfConfig();
            }
            if (body.contains("post_zoom_af_mode") && body["post_zoom_af_mode"].is_string()) {
                af_cfg_.post_zoom_af_mode = body["post_zoom_af_mode"].get<std::string>();
            }
            if (body.contains("caf_enabled") && body["caf_enabled"].is_boolean()) {
                af_cfg_.caf_enabled = body["caf_enabled"].get<bool>();
                caf_changed = true;
            }
            if (body.contains("zoom_psum_max") && body["zoom_psum_max"].is_number_integer()) {
                srv_cfg_.zoom_psum_max = std::clamp(body["zoom_psum_max"].get<int>(), 8, 36);
            }
            if (body.contains("roi_ae_sync") && body["roi_ae_sync"].is_boolean()) {
                roi_ae_val = body["roi_ae_sync"].get<bool>();
                srv_cfg_.roi_ae_sync = roi_ae_val;
                roi_ae_changed = true;
            }
            srv_snap = srv_cfg_;
            af_snap = af_cfg_;
        }

        if (pipeline_) {
            pipeline_->updateAfConfig(af_snap);
            pipeline_->updateServerConfig(srv_snap);
            if (caf_changed) {
                pipeline_->cafService().setEnabled(af_snap.caf_enabled);
            }
            if (roi_ae_changed) {
                pipeline_->setRoiAeSync(roi_ae_val);
            }
        } else if (motor_ && motor_->isPositionValid()) {
            motor_->setPsumMax(srv_snap.zoom_psum_max);
        }
        if (!srv_snap.config_file_path.empty()) {
            M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
        }
        return HttpResponse::json({{"ok", true}, {"roi_ae_sync", srv_snap.roi_ae_sync}});
    });

    // ---- Exposure control (AE range / manual exposure, fixed frame rate) ----
    auto buildExposureState = [this]() {
        ExposureConfig cfg;
        ExposureHwLimits limits;
        ExposureLiveStatus live;
        bool roi_ae_sync = false;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg = srv_cfg_.exposure;
            roi_ae_sync = srv_cfg_.roi_ae_sync;
        }
        if (pipeline_) {
            cfg = pipeline_->getExposureConfig();
            limits = pipeline_->getExposureHwLimits();
            live = pipeline_->getExposureLiveStatus();
            roi_ae_sync = pipeline_->isRoiAeSyncEnabled();
        }
        return nlohmann::json{
            {"ok", true},
            {"mode", cfg.mode},
            {"ae_range_custom", cfg.ae_range_custom},
            {"ae_min_time_ms", cfg.ae_min_time_ms},
            {"ae_max_time_ms", cfg.ae_max_time_ms},
            {"ae_min_gain", cfg.ae_min_gain},
            {"ae_max_gain", cfg.ae_max_gain},
            {"manual_time_ms", cfg.manual_time_ms},
            {"manual_gain", cfg.manual_gain},
            {"roi_ae_sync", roi_ae_sync},
            {"hw_limits", {
                {"min_time_ms", limits.min_time_ms},
                {"max_time_ms", limits.max_time_ms},
                {"min_gain", limits.min_gain},
                {"max_gain", limits.max_gain},
                {"from_hardware", limits.from_hardware}
            }},
            {"live", {
                {"valid", live.valid},
                {"exp_time_ms", live.exp_time_ms},
                {"analog_gain", live.analog_gain},
                {"digital_gain", live.digital_gain},
                {"isp_dgain", live.isp_dgain},
                {"total_gain", live.total_gain},
                {"mean_luma", live.mean_luma},
                {"fps", live.fps},
                {"converged", live.converged}
            }}
        };
    };

    router_.addRoute("GET", "/api/exposure/config", [buildExposureState](const HttpRequest &) {
        return HttpResponse::json(buildExposureState());
    });

    router_.addRoute("POST", "/api/exposure/config", [this, buildExposureState](const HttpRequest &req) {
        const nlohmann::json body = req.parseJsonBody();

        if (body.contains("reset")) {
            if (!body["reset"].is_boolean()) {
                return HttpResponse::error(400, "Invalid 'reset' flag", "400 Bad Request");
            }
            if (body["reset"].get<bool>()) {
                std::string err;
                if (pipeline_) {
                    if (!pipeline_->resetExposureConfig(err)) {
                        return HttpResponse::error(500,
                                                   err.empty() ? "Failed to restore default exposure" : err,
                                                   "500 Internal Server Error");
                    }
                    std::lock_guard<std::mutex> lock(cfg_mutex_);
                    srv_cfg_ = pipeline_->getServerConfig();
                } else {
                    M10ServerConfig srv_snap;
                    HillClimbingConfig af_snap;
                    {
                        std::lock_guard<std::mutex> lock(cfg_mutex_);
                        srv_cfg_.exposure = ExposureConfig{};
                        srv_snap = srv_cfg_;
                        af_snap = af_cfg_;
                    }
                    if (!srv_snap.config_file_path.empty()) {
                        M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
                    }
                }
                return HttpResponse::json(buildExposureState());
            }
        }

        ExposureConfig cfg;
        ExposureHwLimits limits;
        int fps = 30;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg = srv_cfg_.exposure;
            fps = srv_cfg_.rtsp_fps;
        }
        if (pipeline_) {
            cfg = pipeline_->getExposureConfig();
            limits = pipeline_->getExposureHwLimits();
            fps = pipeline_->getServerConfig().rtsp_fps;
        }

        if (body.contains("mode")) {
            if (!body["mode"].is_string()) {
                return HttpResponse::error(400, "Invalid 'mode'", "400 Bad Request");
            }
            std::string mode = trimCopy(body["mode"].get<std::string>());
            for (char &c : mode) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (!isExposureModeValid(mode)) {
                return HttpResponse::error(400, "mode must be 'auto' or 'manual'", "400 Bad Request");
            }
            cfg.mode = mode;
        }
        if (body.contains("ae_range_custom")) {
            if (!body["ae_range_custom"].is_boolean()) {
                return HttpResponse::error(400, "Invalid 'ae_range_custom'", "400 Bad Request");
            }
            cfg.ae_range_custom = body["ae_range_custom"].get<bool>();
        }

        auto readFloatField = [&body](const char *key, float &dst) -> bool {
            if (!body.contains(key)) return true;
            const nlohmann::json &v = body[key];
            if (!v.is_number()) return false;
            const double d = v.get<double>();
            if (!std::isfinite(d)) return false;
            dst = static_cast<float>(d);
            return true;
        };
        const std::pair<const char *, float *> fields[] = {
            {"ae_min_time_ms", &cfg.ae_min_time_ms},
            {"ae_max_time_ms", &cfg.ae_max_time_ms},
            {"ae_min_gain", &cfg.ae_min_gain},
            {"ae_max_gain", &cfg.ae_max_gain},
            {"manual_time_ms", &cfg.manual_time_ms},
            {"manual_gain", &cfg.manual_gain},
        };
        for (const auto &f : fields) {
            if (!readFloatField(f.first, *f.second)) {
                return HttpResponse::error(400, std::string("Invalid '") + f.first + "'", "400 Bad Request");
            }
        }

        std::string err;
        if (!validateExposureConfig(cfg, limits, fps, err)) {
            return HttpResponse::error(400, err, "400 Bad Request");
        }

        if (pipeline_) {
            if (!pipeline_->setExposureConfig(cfg, err)) {
                return HttpResponse::error(500,
                                           err.empty() ? "Failed to apply exposure configuration" : err,
                                           "500 Internal Server Error");
            }
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            srv_cfg_ = pipeline_->getServerConfig();
        } else {
            M10ServerConfig srv_snap;
            HillClimbingConfig af_snap;
            {
                std::lock_guard<std::mutex> lock(cfg_mutex_);
                srv_cfg_.exposure = cfg;
                srv_snap = srv_cfg_;
                af_snap = af_cfg_;
            }
            if (!srv_snap.config_file_path.empty()) {
                M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
            }
        }
        return HttpResponse::json(buildExposureState());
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
        M10ServerConfig srv_snap;
        HillClimbingConfig af_snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pipeline_) {
                srv_cfg_ = pipeline_->getServerConfig();
                af_cfg_ = pipeline_->getAfConfig();
            }
            af_cfg_.caf_enabled = en;
            srv_snap = srv_cfg_;
            af_snap = af_cfg_;
        }
        if (pipeline_) pipeline_->updateAfConfig(af_snap);
        if (!srv_snap.config_file_path.empty()) {
            M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
        }
        return HttpResponse::json({{"ok", true}, {"caf_enabled", en}});
    });

    router_.addRoute("POST", "/api/af/caf/enable", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const bool en = body.value("enabled", true);
        if (pipeline_) pipeline_->cafService().setEnabled(en);
        M10ServerConfig srv_snap;
        HillClimbingConfig af_snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pipeline_) {
                srv_cfg_ = pipeline_->getServerConfig();
                af_cfg_ = pipeline_->getAfConfig();
            }
            af_cfg_.caf_enabled = en;
            srv_snap = srv_cfg_;
            af_snap = af_cfg_;
        }
        if (pipeline_) pipeline_->updateAfConfig(af_snap);
        if (!srv_snap.config_file_path.empty()) {
            M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
        }
        return HttpResponse::json({{"ok", true}, {"caf_enabled", en}});
    });

    router_.addRoute("GET", "/api/af/caf/status", [this](const HttpRequest &) {
        return HttpResponse::json({
            {"ok", true},
            {"enabled", pipeline_ ? pipeline_->cafService().isEnabled() : false},
            {"state", pipeline_ ? pipeline_->cafService().getState() : "OFF"},
            {"baseline_fv", pipeline_ ? pipeline_->cafService().getBaselineFv() : 0.0f},
            {"f6_retries", pipeline_ ? pipeline_->cafService().getF6Retries() : 0},
            {"cooldown_remain_sec", pipeline_ ? pipeline_->cafService().getCooldownRemainSec() : 0.0f}
        });
    });

    router_.addRoute("POST", "/api/af/track", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const bool en = body.value("enabled", true);
        if (pipeline_) pipeline_->setParfocalTrackEnabled(en);
        M10ServerConfig srv_snap;
        HillClimbingConfig af_snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pipeline_) {
                srv_cfg_ = pipeline_->getServerConfig();
                af_cfg_ = pipeline_->getAfConfig();
            }
            srv_cfg_.parfocal_track = en;
            srv_snap = srv_cfg_;
            af_snap = af_cfg_;
        }
        if (!srv_snap.config_file_path.empty()) {
            M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
        }
        return HttpResponse::json({{"ok", true}, {"parfocal_track", en}});
    });

    router_.addRoute("POST", "/api/af/backlash", [this](const HttpRequest &req) {
        nlohmann::json body = req.parseJsonBody();
        const int steps = std::max(0, body.value("steps", 0));
        M10ServerConfig srv_snap;
        HillClimbingConfig af_snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pipeline_) {
                srv_cfg_ = pipeline_->getServerConfig();
                af_cfg_ = pipeline_->getAfConfig();
            }
            af_cfg_.backlash_steps = steps;
            srv_cfg_.backlash_steps = steps;
            srv_snap = srv_cfg_;
            af_snap = af_cfg_;
        }
        if (motor_) motor_->setBacklashSteps(steps);
        if (pipeline_) {
            pipeline_->updateAfConfig(af_snap);
            pipeline_->updateServerConfig(srv_snap);
        }
        if (!srv_snap.config_file_path.empty()) {
            M10ConfigLoader::saveToFile(srv_snap.config_file_path, af_snap, srv_snap);
        }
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
            const std::string since_str = !req.getQuery("since", "").empty()
                ? req.getQuery("since", "")
                : req.getQuery("since_id", "");
            if (!since_str.empty()) since_id = std::stoull(since_str);
            if (!req.getQuery("limit", "").empty()) max_lines = std::clamp<size_t>(std::stoul(req.getQuery("limit", "100")), 1, 512);
        } catch (...) {}
        Log::WebLogSnapshot snap = Log::webLogEntries(since_id, max_lines);
        nlohmann::json lines = nlohmann::json::array();
        for (const auto &e : snap.entries) {
            lines.push_back({{"id", e.id}, {"level", e.level}, {"logger", e.logger}, {"line", e.line}});
        }
        return HttpResponse::json({{"ok", true}, {"latest_id", snap.latest_id}, {"lines", lines}});
    });

    auto get_net_config_handler = [](const HttpRequest &) {
        std::string ip, netmask;
        readInterfaceIpv4AndMask("eth0", ip, netmask);
        const std::string gateway = readDefaultGateway("eth0");
        const std::vector<std::string> dns = readResolvConfDns();
        const std::string mode = detectNetworkMode();

        int link_speed_mbps = 0;
        const std::string speed_str = readFileFirstLine("/sys/class/net/eth0/speed");
        if (!speed_str.empty()) {
            try {
                const int sp = std::stoi(speed_str);
                if (sp > 0) link_speed_mbps = sp;
            } catch (...) {}
        }
        std::string operstate = readFileFirstLine("/sys/class/net/eth0/operstate");
        if (operstate.empty()) operstate = "unknown";

        return HttpResponse::json({
            {"ok", true},
            {"interface", "eth0"},
            {"mode", mode},
            {"ip", ip},
            {"netmask", netmask},
            {"gateway", gateway},
            {"dns", dns},
            {"link_speed_mbps", link_speed_mbps},
            {"operstate", operstate}
        });
    };
    router_.addRoute("GET", "/api/network/config", get_net_config_handler);
    router_.addRoute("GET", "/api/system/network", get_net_config_handler);

    auto post_net_config_handler = [](const HttpRequest &req) {
        const nlohmann::json body = req.parseJsonBody();
        if (!body.contains("mode") || !body["mode"].is_string()) {
            return HttpResponse::error(400, "Missing or invalid mode (expected 'static' or 'dhcp')", "400 Bad Request");
        }
        const std::string mode = trimCopy(body["mode"].get<std::string>());
        if (mode != "static" && mode != "dhcp") {
            return HttpResponse::error(400, "Invalid mode (expected 'static' or 'dhcp')", "400 Bad Request");
        }
        const bool is_dhcp = (mode == "dhcp");

        std::string ip;
        std::string netmask;
        std::string gateway;
        std::vector<std::string> dns_servers;

        if (!is_dhcp) {
            if (!body.contains("ip") || !body["ip"].is_string()) {
                return HttpResponse::error(400, "Missing static ip", "400 Bad Request");
            }
            ip = trimCopy(body["ip"].get<std::string>());
            if (!isValidIpv4(ip)) {
                return HttpResponse::error(400, "Invalid static IPv4 address", "400 Bad Request");
            }

            if (!body.contains("netmask") || !body["netmask"].is_string()) {
                return HttpResponse::error(400, "Missing static netmask", "400 Bad Request");
            }
            netmask = trimCopy(body["netmask"].get<std::string>());
            if (!isValidNetmask(netmask)) {
                return HttpResponse::error(400, "Invalid static netmask (must be a contiguous IPv4 mask)", "400 Bad Request");
            }

            if (body.contains("gateway")) {
                if (!body["gateway"].is_string()) {
                    return HttpResponse::error(400, "Invalid gateway type", "400 Bad Request");
                }
                gateway = trimCopy(body["gateway"].get<std::string>());
                if (!gateway.empty() && !isValidIpv4(gateway)) {
                    return HttpResponse::error(400, "Invalid gateway IPv4 address", "400 Bad Request");
                }
            }

            if (body.contains("dns")) {
                if (body["dns"].is_array()) {
                    for (const auto &item : body["dns"]) {
                        if (!item.is_string()) {
                            return HttpResponse::error(400, "Invalid DNS entry type", "400 Bad Request");
                        }
                        const std::string d = trimCopy(item.get<std::string>());
                        if (!d.empty()) {
                            if (!isValidIpv4(d)) {
                                return HttpResponse::error(400, "Invalid DNS IPv4 address: " + d, "400 Bad Request");
                            }
                            dns_servers.push_back(d);
                        }
                    }
                } else if (body["dns"].is_string()) {
                    std::stringstream ss(body["dns"].get<std::string>());
                    std::string item;
                    while (std::getline(ss, item, ',')) {
                        const std::string d = trimCopy(item);
                        if (!d.empty()) {
                            if (!isValidIpv4(d)) {
                                return HttpResponse::error(400, "Invalid DNS IPv4 address: " + d, "400 Bad Request");
                            }
                            dns_servers.push_back(d);
                        }
                    }
                } else if (!body["dns"].is_null()) {
                    return HttpResponse::error(400, "Invalid dns field", "400 Bad Request");
                }
            }

            for (const char *k : {"dns1", "dns2"}) {
                if (body.contains(k) && body[k].is_string()) {
                    const std::string d = trimCopy(body[k].get<std::string>());
                    if (!d.empty()) {
                        if (!isValidIpv4(d)) {
                            return HttpResponse::error(400, std::string("Invalid ") + k + " IPv4 address: " + d, "400 Bad Request");
                        }
                        dns_servers.push_back(d);
                    }
                }
            }
        }

        std::string err;
        if (!applyNetworkConfig(is_dhcp, ip, netmask, gateway, dns_servers, err)) {
            Log::get("HTTP")->warn("Network config apply failed: {}", err);
            return HttpResponse::error(500, "Failed to apply network configuration: " + err, "500 Internal Server Error");
        }

        Log::get("HTTP")->info("Network config applied: mode={}, ip={}, netmask={}, gateway={}, dns_count={}",
                               mode, ip, netmask, gateway, dns_servers.size());

        return HttpResponse::json({
            {"ok", true},
            {"interface", "eth0"},
            {"mode", mode},
            {"ip", ip},
            {"netmask", netmask},
            {"gateway", gateway},
            {"dns", dns_servers},
            {"msg", is_dhcp ? "DHCP configured, reloading network..." : "Static IP configured, reloading network..."}
        });
    };
    router_.addRoute("POST", "/api/network/config", post_net_config_handler);
    router_.addRoute("POST", "/api/system/network", post_net_config_handler);

    router_.addRoute("GET", "/api/rtsp/config", [this](const HttpRequest &req) {
        M10ServerConfig cfg_snap;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg_snap = srv_cfg_;
        }
        const int rw = (cfg_snap.rtsp_width > 0) ? cfg_snap.rtsp_width : cfg_snap.camera_width;
        const int rh = (cfg_snap.rtsp_height > 0) ? cfg_snap.rtsp_height : cfg_snap.camera_height;
        return HttpResponse::json({
            {"ok", true},
            {"rtsp_url", buildRtspUrl(req)},
            {"rtsp_port", cfg_snap.rtsp_port},
            {"rtsp_path", cfg_snap.rtsp_path},
            {"rtsp_width", rw},
            {"rtsp_height", rh},
            {"rtsp_codec", cfg_snap.rtsp_codec},
            {"rtsp_rc_mode", cfg_snap.rtsp_rc_mode},
            {"rtsp_bitrate_kbps", cfg_snap.rtsp_bitrate_kbps},
            {"rtsp_fps", cfg_snap.rtsp_fps},
            {"rtsp_gop", cfg_snap.rtsp_gop},
            {"rtsp_slice_split", cfg_snap.rtsp_slice_split},
            {"rtsp_slice_size_kb", cfg_snap.rtsp_slice_size_kb},
            {"client_count", pipeline_ ? pipeline_->getRtspClientCount() : 0},
            {"running", pipeline_ ? pipeline_->isRtspRunning() : false}
        });
    });

    router_.addRoute("POST", "/api/rtsp/config", [this](const HttpRequest &req) {
        const nlohmann::json body = req.parseJsonBody();
        M10ServerConfig cur;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cur = srv_cfg_;
        }

        media::MppRtspConfig next_cfg;
        next_cfg.width = (cur.rtsp_width > 0) ? cur.rtsp_width : cur.camera_width;
        next_cfg.height = (cur.rtsp_height > 0) ? cur.rtsp_height : cur.camera_height;
        next_cfg.port = cur.rtsp_port;
        next_cfg.mount_path = cur.rtsp_path;
        next_cfg.codec = cur.rtsp_codec;
        next_cfg.rc_mode = cur.rtsp_rc_mode;
        next_cfg.bitrate_kbps = cur.rtsp_bitrate_kbps;
        next_cfg.fps = cur.rtsp_fps;
        next_cfg.gop = cur.rtsp_gop;
        next_cfg.slice_split = cur.rtsp_slice_split;
        next_cfg.slice_size_kb = cur.rtsp_slice_size_kb;

        if (body.contains("rtsp_width")) {
            if (!body["rtsp_width"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_width", "400 Bad Request");
            }
            next_cfg.width = body["rtsp_width"].get<int>();
        }
        if (body.contains("rtsp_height")) {
            if (!body["rtsp_height"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_height", "400 Bad Request");
            }
            next_cfg.height = body["rtsp_height"].get<int>();
        }
        if (next_cfg.width < 640 || next_cfg.width > 4000 || (next_cfg.width % 16) != 0 ||
            next_cfg.height < 480 || next_cfg.height > 3000 || (next_cfg.height % 8) != 0) {
            return HttpResponse::error(400, "rtsp_width must be multiple of 16 and rtsp_height multiple of 8 within [640,4000]x[480,3000]", "400 Bad Request");
        }

        if (body.contains("rtsp_codec")) {
            if (!body["rtsp_codec"].is_string()) {
                return HttpResponse::error(400, "Invalid rtsp_codec", "400 Bad Request");
            }
            next_cfg.codec = trimCopy(body["rtsp_codec"].get<std::string>());
            for (char &c : next_cfg.codec) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (next_cfg.codec != "h265" && next_cfg.codec != "h264") {
            return HttpResponse::error(400, "rtsp_codec must be 'h265' or 'h264'", "400 Bad Request");
        }

        if (body.contains("rtsp_rc_mode")) {
            if (!body["rtsp_rc_mode"].is_string()) {
                return HttpResponse::error(400, "Invalid rtsp_rc_mode", "400 Bad Request");
            }
            next_cfg.rc_mode = trimCopy(body["rtsp_rc_mode"].get<std::string>());
            for (char &c : next_cfg.rc_mode) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (next_cfg.rc_mode != "cbr" && next_cfg.rc_mode != "vbr") {
            return HttpResponse::error(400, "rtsp_rc_mode must be 'cbr' or 'vbr'", "400 Bad Request");
        }

        if (body.contains("rtsp_bitrate_kbps")) {
            if (!body["rtsp_bitrate_kbps"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_bitrate_kbps", "400 Bad Request");
            }
            next_cfg.bitrate_kbps = body["rtsp_bitrate_kbps"].get<int>();
        }
        if (next_cfg.bitrate_kbps < 2000 || next_cfg.bitrate_kbps > 100000) {
            return HttpResponse::error(400, "rtsp_bitrate_kbps must be in [2000, 100000]", "400 Bad Request");
        }

        if (body.contains("rtsp_fps")) {
            if (!body["rtsp_fps"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_fps", "400 Bad Request");
            }
            next_cfg.fps = body["rtsp_fps"].get<int>();
        }
        if (next_cfg.fps < 5 || next_cfg.fps > 30) {
            return HttpResponse::error(400, "rtsp_fps must be in [5, 30]", "400 Bad Request");
        }

        if (body.contains("rtsp_gop")) {
            if (!body["rtsp_gop"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_gop", "400 Bad Request");
            }
            next_cfg.gop = body["rtsp_gop"].get<int>();
        }
        if (next_cfg.gop < 1 || next_cfg.gop > 300) {
            return HttpResponse::error(400, "rtsp_gop must be in [1, 300]", "400 Bad Request");
        }

        if (body.contains("rtsp_slice_split")) {
            if (!body["rtsp_slice_split"].is_boolean()) {
                return HttpResponse::error(400, "Invalid rtsp_slice_split", "400 Bad Request");
            }
            next_cfg.slice_split = body["rtsp_slice_split"].get<bool>();
        }

        if (body.contains("rtsp_slice_size_kb")) {
            if (!body["rtsp_slice_size_kb"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_slice_size_kb", "400 Bad Request");
            }
            next_cfg.slice_size_kb = body["rtsp_slice_size_kb"].get<int>();
        }
        if (next_cfg.slice_size_kb < 64 || next_cfg.slice_size_kb > 2048) {
            return HttpResponse::error(400, "rtsp_slice_size_kb must be in [64, 2048]", "400 Bad Request");
        }

        if (body.contains("rtsp_port")) {
            if (!body["rtsp_port"].is_number_integer()) {
                return HttpResponse::error(400, "Invalid rtsp_port", "400 Bad Request");
            }
            next_cfg.port = body["rtsp_port"].get<int>();
        }
        if (next_cfg.port < 1 || next_cfg.port > 65535) {
            return HttpResponse::error(400, "rtsp_port must be in [1, 65535]", "400 Bad Request");
        }

        if (body.contains("rtsp_path")) {
            if (!body["rtsp_path"].is_string()) {
                return HttpResponse::error(400, "Invalid rtsp_path", "400 Bad Request");
            }
            next_cfg.mount_path = trimCopy(body["rtsp_path"].get<std::string>());
        }
        if (next_cfg.mount_path.empty() || next_cfg.mount_path.front() != '/') {
            return HttpResponse::error(400, "rtsp_path must start with '/'", "400 Bad Request");
        }

        if (pipeline_) {
            std::string err_msg;
            if (!pipeline_->reconfigureRtsp(next_cfg, err_msg)) {
                return HttpResponse::error(500, err_msg.empty() ? "Failed to reconfigure RTSP" : err_msg,
                                           "500 Internal Server Error");
            }
        }

        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            srv_cfg_.rtsp_width = next_cfg.width;
            srv_cfg_.rtsp_height = next_cfg.height;
            srv_cfg_.rtsp_port = next_cfg.port;
            srv_cfg_.rtsp_path = next_cfg.mount_path;
            srv_cfg_.rtsp_codec = next_cfg.codec;
            srv_cfg_.rtsp_rc_mode = next_cfg.rc_mode;
            srv_cfg_.rtsp_bitrate_kbps = next_cfg.bitrate_kbps;
            srv_cfg_.rtsp_fps = next_cfg.fps;
            srv_cfg_.rtsp_gop = next_cfg.gop;
            srv_cfg_.rtsp_slice_split = next_cfg.slice_split;
            srv_cfg_.rtsp_slice_size_kb = next_cfg.slice_size_kb;
            if (!pipeline_ && !srv_cfg_.config_file_path.empty()) {
                M10ConfigLoader::saveToFile(srv_cfg_.config_file_path, af_cfg_, srv_cfg_);
            }
        }

        return HttpResponse::json({
            {"ok", true},
            {"rtsp_url", buildRtspUrl(req)},
            {"rtsp_port", next_cfg.port},
            {"rtsp_path", next_cfg.mount_path},
            {"rtsp_width", next_cfg.width},
            {"rtsp_height", next_cfg.height},
            {"rtsp_codec", next_cfg.codec},
            {"rtsp_rc_mode", next_cfg.rc_mode},
            {"rtsp_bitrate_kbps", next_cfg.bitrate_kbps},
            {"rtsp_fps", next_cfg.fps},
            {"rtsp_gop", next_cfg.gop},
            {"rtsp_slice_split", next_cfg.slice_split},
            {"rtsp_slice_size_kb", next_cfg.slice_size_kb},
            {"client_count", pipeline_ ? pipeline_->getRtspClientCount() : 0},
            {"running", pipeline_ ? pipeline_->isRtspRunning() : false}
        });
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

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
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

        int client_fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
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
