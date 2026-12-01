#include "af_http_router.hpp"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace rkdv {
namespace af {

std::string HttpRequest::getQuery(const std::string &key, const std::string &default_val) const {
    auto it = query_params.find(key);
    if (it != query_params.end()) {
        return it->second;
    }
    return default_val;
}

nlohmann::json HttpRequest::parseJsonBody() const {
    size_t start = body.find_first_not_of(" \t\r\n");
    if (start != std::string::npos && body[start] == '{') {
        try {
            return nlohmann::json::parse(body.substr(start));
        } catch (...) {}
    }
    return nlohmann::json::object();
}

HttpResponse HttpResponse::json(const nlohmann::json &j, int code, const std::string &text) {
    HttpResponse r;
    r.status_code = code;
    r.status_text = text;
    r.content_type = "application/json; charset=utf-8";
    r.body = j.dump();
    return r;
}

HttpResponse HttpResponse::error(int code, const std::string &msg, const std::string &text) {
    nlohmann::json j = {
        {"code", -1},
        {"msg", msg}
    };
    return HttpResponse::json(j, code, text);
}

HttpResponse HttpResponse::text(const std::string &txt, const std::string &type, int code) {
    HttpResponse r;
    r.status_code = code;
    r.status_text = (code == 200) ? "OK" : "Status";
    r.content_type = type;
    r.body = txt;
    return r;
}

HttpResponse HttpResponse::binary(const std::string &bin, const std::string &type, const std::string &extra) {
    HttpResponse r;
    r.status_code = 200;
    r.status_text = "OK";
    r.content_type = type;
    r.extra_headers = extra;
    r.body = bin;
    return r;
}

void HttpResponse::setError(int code, const std::string &msg) {
    nlohmann::json j = {
        {"code", -1},
        {"msg", msg}
    };
    status_code = code;
    status_text = (code == 400) ? "400 Bad Request" :
                  (code == 413) ? "413 Payload Too Large" :
                  (code == 500) ? "500 Internal Server Error" : "Error";
    content_type = "application/json; charset=utf-8";
    extra_headers.clear();
    body = j.dump();
}

std::string HttpResponse::toString() const {
    std::stringstream ss;
    ss << "HTTP/1.1 " << status_code << " " << status_text << "\r\n"
       << "Content-Type: " << content_type << "\r\n"
       << "Access-Control-Allow-Origin: *\r\n"
       << "Access-Control-Allow-Methods: GET, POST, OPTIONS, PUT, DELETE\r\n"
       << "Access-Control-Allow-Headers: Content-Type, Authorization\r\n";
    if (!extra_headers.empty()) {
        ss << extra_headers;
    }
    ss << "Content-Length: " << body.size() << "\r\n"
       << "Connection: close\r\n\r\n"
       << body;
    return ss.str();
}

AfHttpRouter::AfHttpRouter() = default;

void AfHttpRouter::addRoute(const std::string &method, const std::string &path, RouteHandler handler) {
    exact_routes_[method + " " + path] = std::move(handler);
}

void AfHttpRouter::addPrefixRoute(const std::string &method, const std::string &prefix, RouteHandler handler) {
    prefix_routes_.push_back({method, {prefix, std::move(handler)}});
}

namespace {
std::string urlDecode(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%') {
            if (i + 2 < in.size()) {
                int hex_val = 0;
                std::istringstream hex_stream(in.substr(i + 1, 2));
                if (hex_stream >> std::hex >> hex_val) {
                    out += static_cast<char>(hex_val);
                    i += 2;
                } else {
                    out += '%';
                }
            } else {
                out += '%';
            }
        } else if (in[i] == '+') {
            out += ' ';
        } else {
            out += in[i];
        }
    }
    return out;
}
} // namespace

HttpRequest AfHttpRouter::parseRequest(const std::string &raw) {
    HttpRequest req;
    req.raw_req = raw;

    size_t line_end = raw.find("\r\n");
    if (line_end == std::string::npos) {
        line_end = raw.find('\n');
    }
    if (line_end == std::string::npos) return req;

    std::string first_line = raw.substr(0, line_end);
    std::stringstream first_ss(first_line);
    first_ss >> req.method;
    std::string full_url;
    first_ss >> full_url;

    auto parseParams = [&req](const std::string &str) {
        std::stringstream ss(str);
        std::string pair;
        while (std::getline(ss, pair, '&')) {
            size_t eq = pair.find('=');
            if (eq != std::string::npos) {
                std::string k = urlDecode(pair.substr(0, eq));
                std::string v = urlDecode(pair.substr(eq + 1));
                req.query_params[k] = v;
            } else if (!pair.empty()) {
                req.query_params[urlDecode(pair)] = "";
            }
        }
    };

    // Split path and query
    size_t qpos = full_url.find('?');
    if (qpos != std::string::npos) {
        req.path = full_url.substr(0, qpos);
        req.query_string = full_url.substr(qpos + 1);
        parseParams(req.query_string);
    } else {
        req.path = full_url;
    }

    // Extract headers and body
    size_t hdr_end = raw.find("\r\n\r\n");
    size_t body_offset = 4;
    if (hdr_end == std::string::npos) {
        hdr_end = raw.find("\n\n");
        body_offset = 2;
    }

    const size_t hdr_block_end = (hdr_end != std::string::npos) ? hdr_end : raw.size();
    size_t pos = line_end + ((raw[line_end] == '\r' && line_end + 1 < raw.size() && raw[line_end + 1] == '\n') ? 2 : 1);
    while (pos < hdr_block_end) {
        size_t next = raw.find('\n', pos);
        if (next == std::string::npos || next > hdr_block_end) next = hdr_block_end;
        std::string hline = raw.substr(pos, next - pos);
        if (!hline.empty() && hline.back() == '\r') hline.pop_back();
        size_t colon = hline.find(':');
        if (colon != std::string::npos) {
            std::string k = hline.substr(0, colon);
            std::string v = hline.substr(colon + 1);
            for (char &c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            size_t vs = v.find_first_not_of(" \t");
            size_t ve = v.find_last_not_of(" \t");
            v = (vs == std::string::npos) ? "" : v.substr(vs, ve - vs + 1);
            req.headers[k] = v;
        }
        pos = next + 1;
    }

    if (hdr_end != std::string::npos) {
        req.body = raw.substr(hdr_end + body_offset);
    }

    // If body contains form-urlencoded data (not JSON), parse parameters too
    size_t bstart = req.body.find_first_not_of(" \t\r\n");
    if (bstart != std::string::npos && req.body[bstart] != '{' && req.body[bstart] != '[') {
        parseParams(req.body.substr(bstart));
    }

    return req;
}

std::string AfHttpRouter::detectMimeType(const std::string &path) {
    size_t dot = path.rfind('.');
    if (dot == std::string::npos) return "application/octet-stream";
    std::string ext = path.substr(dot);
    for (auto &c : ext) c = (char)std::tolower((unsigned char)c);

    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".js" || ext == ".mjs") return "application/javascript; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".png") return "image/png";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".txt") return "text/plain; charset=utf-8";
    if (ext == ".csv") return "text/csv; charset=utf-8";
    if (ext == ".zip") return "application/zip";
    return "application/octet-stream";
}

HttpResponse AfHttpRouter::serveStaticFile(const std::string &relative_path) {
    std::string clean = relative_path;
    while (!clean.empty() && (clean.front() == '/' || clean.front() == '\\')) {
        clean.erase(clean.begin());
    }
    if (clean.empty()) {
        clean = "index.html";
    }

    // Path traversal security check
    if (clean.find("..") != std::string::npos) {
        return HttpResponse::error(403, "Access denied (invalid path)", "403 Forbidden");
    }

    std::vector<std::string> base_dirs = {
        "/userdata/rk3588_m10_single/web/",
        "/userdata/web/",
        "web/"
    };

    for (const auto &base : base_dirs) {
        std::string full_path = base + clean;
        std::ifstream ifs(full_path, std::ios::binary);
        if (ifs.is_open()) {
            std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            HttpResponse r;
            r.status_code = 200;
            r.status_text = "OK";
            r.content_type = detectMimeType(clean);
            r.body = std::move(content);
            return r;
        }
    }

    return HttpResponse::error(404, "Static file not found: " + clean, "404 Not Found");
}

void AfHttpRouter::dispatch(const HttpRequest &req, HttpResponse &resp) const {
    resp = HttpResponse();  // reset to a clean 200 default

    if (req.method == "OPTIONS") {
        resp.status_code = 204;
        resp.status_text = "No Content";
        resp.content_type = "text/plain";
        return;
    }

    try {
        // Exact matching
        std::string route_key = req.method + " " + req.path;
        auto it = exact_routes_.find(route_key);
        if (it != exact_routes_.end()) {
            resp = it->second(req);
            return;
        }

        // Prefix matching
        for (const auto &entry : prefix_routes_) {
            if (entry.first == req.method || entry.first.empty()) {
                const std::string &pfx = entry.second.first;
                if (req.path.rfind(pfx, 0) == 0) {
                    resp = entry.second.second(req);
                    return;
                }
            }
        }

        // Static web files fallback for GET / HEAD
        if (req.method == "GET" || req.method == "HEAD") {
            std::string static_req_path = req.path;
            if (static_req_path == "/" || static_req_path == "/index.html") {
                resp = serveStaticFile("index.html");
                return;
            }
            HttpResponse static_resp = serveStaticFile(static_req_path);
            if (static_resp.status_code == 200) {
                resp = std::move(static_resp);
                return;
            }
        }

        resp = HttpResponse::error(404, "Endpoint not found: " + route_key, "404 Not Found");
    } catch (const nlohmann::json::exception &e) {
        // Malformed JSON field types (e.g. "step": "100" where an int is expected)
        resp.setError(400, std::string("Invalid JSON field: ") + e.what());
    } catch (const std::invalid_argument &e) {
        // std::stoi / std::stof / std::stoul on garbage input
        resp.setError(400, std::string("Invalid numeric parameter: ") + e.what());
    } catch (const std::out_of_range &e) {
        resp.setError(400, std::string("Invalid numeric parameter: ") + e.what());
    } catch (const std::exception &e) {
        resp.setError(500, std::string("Server error: ") + e.what());
    } catch (...) {
        resp.setError(500, "Unknown internal error");
    }
}

} // namespace af
} // namespace rkdv
