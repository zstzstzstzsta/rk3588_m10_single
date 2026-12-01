#pragma once

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>
#include <json.hpp>

namespace rkdv {
namespace af {

struct HttpRequest {
    std::string raw_req;
    std::string method;
    std::string path;
    std::string query_string;
    std::unordered_map<std::string, std::string> query_params;
    std::unordered_map<std::string, std::string> headers;
    std::string body;

    std::string getQuery(const std::string &key, const std::string &default_val = "") const;
    nlohmann::json parseJsonBody() const;
};

struct HttpResponse {
    int status_code{200};
    std::string status_text{"OK"};
    std::string content_type{"application/json; charset=utf-8"};
    std::string extra_headers;
    std::string body;

    // s-02: when non-empty, the response body is streamed from this file in
    // fixed-size chunks with HTTP chunked transfer encoding, so peak memory
    // stays bounded by one chunk instead of the whole file. The handler must
    // still set content_type / extra_headers (and status_code / status_text)
    // as usual; body and Content-Length are then ignored by the sender.
    std::string stream_path;

    static HttpResponse json(const nlohmann::json &j, int code = 200, const std::string &text = "OK");
    static HttpResponse error(int code, const std::string &msg, const std::string &text = "Error");
    static HttpResponse text(const std::string &txt, const std::string &type = "text/plain; charset=utf-8", int code = 200);
    static HttpResponse binary(const std::string &bin, const std::string &type, const std::string &extra = "");

    /**
     * @brief Fill this response with a JSON error payload (used by the dispatch
     *        exception barriers so no handler exception can escape the HTTP thread).
     */
    void setError(int code, const std::string &msg);

    std::string toString() const;
};

class AfHttpRouter {
public:
    using RouteHandler = std::function<HttpResponse(const HttpRequest &req)>;

    AfHttpRouter();

    void addRoute(const std::string &method, const std::string &path, RouteHandler handler);
    void addPrefixRoute(const std::string &method, const std::string &prefix, RouteHandler handler);

    static HttpRequest parseRequest(const std::string &raw);

    /**
     * @brief Route a request into resp.
     *
     * Every handler invocation is wrapped in a try-catch barrier: malformed JSON
     * fields / numeric parameters yield 400, unexpected failures yield 500, and no
     * exception is ever allowed to escape into the HTTP worker thread (which would
     * terminate the whole daemon).
     */
    void dispatch(const HttpRequest &req, HttpResponse &resp) const;

    static HttpResponse serveStaticFile(const std::string &relative_path);
    static std::string detectMimeType(const std::string &path);

private:
    std::unordered_map<std::string, RouteHandler> exact_routes_;
    std::vector<std::pair<std::string, std::pair<std::string, RouteHandler>>> prefix_routes_; // (method, (prefix, handler))
};

} // namespace af
} // namespace rkdv
