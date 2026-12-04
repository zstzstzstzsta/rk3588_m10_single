#ifdef NDEBUG
#undef NDEBUG
#endif
#include "af_http_server.hpp"
#include "m10_af_core_adapters.hpp"
#include "m10_af_stats_provider.hpp"
#include "m10_config_loader.hpp"
#include "mpp_rtsp_packetizer.hpp"
#include "rkaiq_af_adapter.hpp"
#include "singlecam_pipeline_manager.hpp"

#include <rkdv_m10_lens/m10_lens_motor.hpp>
#include <rkdv_m10_lens/m10_sdk.h>

#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern "C" {
struct m10 *m10_create_mock(int homed, int pos_valid, int zoom, int focus, int zoom_idx, int dist);
void m10_free_mock(struct m10 *lens);
}

using namespace rkdv::af;

int main() {
    std::cout << "=== Running test_singlecam_contract ===\n";

    const std::string ini_path = std::string(M10_SINGLE_SOURCE_DIR) + "/config/af_config.ini";
    HillClimbingConfig af_cfg;
    M10ServerConfig srv_cfg;
    assert(M10ConfigLoader::loadFromFile(ini_path, af_cfg, srv_cfg));

    assert(srv_cfg.camera_width == 4000);
    assert(srv_cfg.camera_height == 3000);
    assert(srv_cfg.preview_width == 960);
    assert(srv_cfg.preview_height == 720);
    assert(srv_cfg.roi_cx == 2000);
    assert(srv_cfg.roi_cy == 1500);
    assert(srv_cfg.roi_size == 1066);
    assert(std::fabs(srv_cfg.min_zoom_mag - 1.00f) < 1e-4f);
    assert(std::fabs(srv_cfg.max_zoom_mag - 3.24f) < 1e-4f);
    assert(srv_cfg.rtsp_codec == "h265");
    assert(srv_cfg.rtsp_fps == 30);
    assert(srv_cfg.rtsp_slice_split);
    assert(srv_cfg.rtsp_slice_size_kb == 500);
    assert(srv_cfg.rtsp_width == 4000);
    assert(srv_cfg.rtsp_height == 3000);
    assert(srv_cfg.roi_ae_sync == false);
    assert(srv_cfg.parfocal_track == true);
    assert(af_cfg.caf_enabled == false);
    assert(std::fabs(srv_cfg.last_zoom_mag - 1.00f) < 0.01f);
    assert(srv_cfg.last_focus_step == -716);
    assert(af_cfg.zoom_focus_map_enabled == true);
    assert(af_cfg.zoom_focus_formula_enabled == true);
    assert(af_cfg.zoom_focus_ranges.size() == 15);
    assert(af_cfg.motor_settle_time_ms == 45);

    // Verify saveToFile round-trip
    const std::string tmp_ini = "/tmp/test_singlecam_config_roundtrip.ini";
    assert(M10ConfigLoader::saveToFile(tmp_ini, af_cfg, srv_cfg));
    HillClimbingConfig af_cfg2;
    M10ServerConfig srv_cfg2;
    assert(M10ConfigLoader::loadFromFile(tmp_ini, af_cfg2, srv_cfg2));
    assert(srv_cfg2.camera_width == 4000 && srv_cfg2.camera_height == 3000);
    assert(srv_cfg2.rtsp_slice_size_kb == 500);
    assert(af_cfg2.zoom_focus_map_enabled == true);
    assert(af_cfg2.zoom_focus_formula_enabled == true);
    assert(af_cfg2.zoom_focus_ranges.size() == 15);
    assert(af_cfg2.motor_settle_time_ms == 45);
    std::remove(tmp_ini.c_str());

    // Redirect runtime config saves to a temp INI file during unit tests
    const std::string runtime_tmp_ini = "/tmp/test_singlecam_runtime_af_config.ini";
    srv_cfg.config_file_path = runtime_tmp_ini;

    // Capture 1:1 4000x3000 hardware ROI hook calls
    uint16_t last_x = 0, last_y = 0, last_w = 0, last_h = 0;
    RkaiqAfAdapter::setRoiWindowHookForTesting(
        [&](const rk_aiq_sys_ctx_t *, uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
            last_x = x;
            last_y = y;
            last_w = w;
            last_h = h;
            return 0;
        });

    M10LensMotor motor;
    M10AfStatsProvider stats_provider;
    stats_provider.init(af_cfg, srv_cfg, nullptr);

    SingleCamPipelineManager pipeline;
    assert(pipeline.init(srv_cfg, af_cfg, &motor, &stats_provider));
    assert(pipeline.start());

    // 1:1 center ROI (2000, 1500, 512) -> (1744, 1244, 512, 512)
    assert(pipeline.setRoi(2000, 1500, 512));
    assert(last_x == 1744 && last_y == 1244 && last_w == 512 && last_h == 512);

    // Bottom-right corner near (3900, 2900) with size 512 -> clamped to (3488, 2488, 512, 512)
    assert(pipeline.setRoi(3900, 2900, 512));
    assert(last_x == 3488 && last_y == 2488 && last_w == 512 && last_h == 512);

    AfHttpServer server(srv_cfg, af_cfg, &motor, &stats_provider, &pipeline);

    // GET /api/af/stats via real AfHttpRouter::parseRequest (verifies Host header parsing -> rtsp_url)
    {
        HttpRequest req = AfHttpRouter::parseRequest(
            "GET /api/af/stats HTTP/1.1\r\nHost: 192.168.1.50:8088\r\n\r\n");
        assert(req.headers["host"] == "192.168.1.50:8088");
        HttpResponse resp = server.dispatchRequestForTest(req);
        assert(resp.status_code == 200);
        auto j = nlohmann::json::parse(resp.body);
        assert(j["single_cam"] == true);
        assert(j["dualcam_enabled"] == false);
        assert(j["digital_zoom_enabled"] == false);
        assert(j["frame_w"] == 4000);
        assert(j["frame_h"] == 3000);
        assert(j["preview_w"] == 960);
        assert(j["preview_h"] == 720);
        assert(j["rtsp_url"] == "rtsp://192.168.1.50:554/live/0");
    }

    // Legacy dualcam / mode routes rejected with 400
    for (const char *path : {"/api/af/dualcam/mode", "/api/af/mode", "/api/af/stream/mode",
                             "/api/af/zoom/mode", "/api/af/transition_mode"}) {
        HttpRequest req;
        req.method = "POST";
        req.path = path;
        req.body = R"({"mode": "HYBRID"})";
        HttpResponse resp = server.dispatchRequestForTest(req);
        assert(resp.status_code == 400);
    }

    // POST /api/af/zoom valid [1.00, 3.24] & out-of-range 400
    {
        HttpRequest req;
        req.method = "POST";
        req.path = "/api/af/zoom";
        req.body = R"({"zoom": 2.50})";
        HttpResponse resp = server.dispatchRequestForTest(req);
        assert(resp.status_code == 200);

        req.body = R"({"zoom": 3.25})";
        resp = server.dispatchRequestForTest(req);
        assert(resp.status_code == 400);

        req.body = R"({"zoom": 0.99})";
        resp = server.dispatchRequestForTest(req);
        assert(resp.status_code == 400);
    }

    // Legacy dualcam route rejected with 400
    {
        HttpRequest req;
        req.method = "POST";
        req.path = "/api/af/dualcam/mode";
        req.body = R"({"mode": "HYBRID"})";
        HttpResponse resp = server.dispatchRequestForTest(req);
        assert(resp.status_code == 400);
    }

    // Verify M10FocusActuatorAdapter propagates lease owner under MotionLeaseGuard
    {
        struct m10 *mock = m10_create_mock(1, 1, -399, -715, 0, 0);
        assert(mock != nullptr);
        M10LensMotor leased_motor;
        leased_motor.injectMockLensForTest(mock, true);

        MotionLeaseGuard lease(leased_motor, "af_task", 0);
        assert(lease.acquired());

        M10FocusActuatorAdapter adapter(&leased_motor);
        errno = 0;
        assert(!adapter.moveTo(-600));
        assert(errno == EBUSY);

        adapter.setLeaseOwner("af_task");
        assert(adapter.moveTo(-600));
        assert(leased_motor.getCurrentStep() == -600);

        adapter.setLeaseOwner("");
        errno = 0;
        assert(!adapter.moveTo(-500));
        assert(errno == EBUSY);

        lease.release();
        leased_motor.injectMockLensForTest(nullptr, false);
        m10_free_mock(mock);
    }

    // Verify GET/POST /api/network/config (isolated via RK_NET_INTERFACES_PATH)
    {
        const std::string net_tmp = "/tmp/test_rk_net_eth0_contract";
        std::remove(net_tmp.c_str());
        setenv("RK_NET_INTERFACES_PATH", net_tmp.c_str(), 1);

        HttpRequest get_req;
        get_req.method = "GET";
        get_req.path = "/api/network/config";
        HttpResponse get_resp = server.dispatchRequestForTest(get_req);
        assert(get_resp.status_code == 200);
        auto gj = nlohmann::json::parse(get_resp.body);
        assert(gj["ok"] == true);
        assert(gj["interface"] == "eth0");
        assert(gj.contains("mode") && gj.contains("ip") && gj.contains("netmask") &&
               gj.contains("gateway") && gj.contains("dns") &&
               gj.contains("link_speed_mbps") && gj.contains("operstate"));

        // Alias /api/system/network
        get_req.path = "/api/system/network";
        assert(server.dispatchRequestForTest(get_req).status_code == 200);

        // Valid static config
        HttpRequest post_req;
        post_req.method = "POST";
        post_req.path = "/api/network/config";
        post_req.body = R"({"mode":"static","ip":"192.168.110.248","netmask":"255.255.255.0","gateway":"192.168.110.1","dns":["223.5.5.5","114.114.114.114"]})";
        HttpResponse post_resp = server.dispatchRequestForTest(post_req);
        assert(post_resp.status_code == 200);
        {
            std::ifstream ifs(net_tmp);
            assert(ifs.is_open());
            std::ostringstream ss;
            ss << ifs.rdbuf();
            const std::string content = ss.str();
            assert(content.find("iface eth0 inet static") != std::string::npos);
            assert(content.find("address 192.168.110.248") != std::string::npos);
            assert(content.find("netmask 255.255.255.0") != std::string::npos);
            assert(content.find("gateway 192.168.110.1") != std::string::npos);
            assert(content.find("post-up echo \"nameserver 223.5.5.5\" > /etc/resolv.conf") != std::string::npos);
            assert(content.find("post-up echo \"nameserver 114.114.114.114\" >> /etc/resolv.conf") != std::string::npos);
        }

        // Valid DHCP config
        post_req.body = R"({"mode":"dhcp"})";
        post_resp = server.dispatchRequestForTest(post_req);
        assert(post_resp.status_code == 200);
        {
            std::ifstream ifs(net_tmp);
            std::ostringstream ss;
            ss << ifs.rdbuf();
            assert(ss.str().find("iface eth0 inet dhcp") != std::string::npos);
        }

        // Invalid IP/netmask/gateway/dns -> 400
        for (const char *bad_body : {
                 R"({"mode":"static","ip":"999.1.1.1","netmask":"255.255.255.0"})",
                 R"({"mode":"static","ip":"192.168.1.10","netmask":"bad_mask"})",
                 R"({"mode":"static","ip":"192.168.1.10","netmask":"255.0.255.0"})",
                 R"({"mode":"static","ip":"192.168.1.10","netmask":"0.0.0.0"})",
                 R"({"mode":"static","ip":"192.168.1.10","netmask":"255.255.255.0","gateway":"bad_gw"})",
                 R"({"mode":"static","ip":"192.168.1.10","netmask":"255.255.255.0","dns":["bad_dns"]})",
                 R"({"mode":"auto"})"
             }) {
            post_req.body = bad_body;
            assert(server.dispatchRequestForTest(post_req).status_code == 400);
        }

        unsetenv("RK_NET_INTERFACES_PATH");
        std::remove(net_tmp.c_str());
    }

    // Verify GET/POST /api/rtsp/config & validation
    {
        HttpRequest get_req;
        get_req.method = "GET";
        get_req.path = "/api/rtsp/config";
        HttpResponse get_resp = server.dispatchRequestForTest(get_req);
        assert(get_resp.status_code == 200);
        auto rj = nlohmann::json::parse(get_resp.body);
        assert(rj["ok"] == true);
        assert(rj["rtsp_width"] == 4000);
        assert(rj["rtsp_height"] == 3000);
        assert(rj["rtsp_codec"] == "h265");

        HttpRequest post_req;
        post_req.method = "POST";
        post_req.path = "/api/rtsp/config";
        post_req.body = R"({"rtsp_width":1920,"rtsp_height":1080,"rtsp_codec":"h264","rtsp_rc_mode":"vbr","rtsp_bitrate_kbps":12000,"rtsp_fps":25,"rtsp_gop":50,"rtsp_slice_split":false,"rtsp_slice_size_kb":256,"rtsp_port":554,"rtsp_path":"/live/0"})";
        HttpResponse post_resp = server.dispatchRequestForTest(post_req);
        assert(post_resp.status_code == 200);
        auto pj = nlohmann::json::parse(post_resp.body);
        assert(pj["ok"] == true);
        assert(pj["rtsp_width"] == 1920);
        assert(pj["rtsp_height"] == 1080);
        assert(pj["rtsp_codec"] == "h264");
        assert(pj["rtsp_rc_mode"] == "vbr");
        assert(pj["rtsp_bitrate_kbps"] == 12000);

        // Invalid parameters -> 400
        for (const char *bad_rtsp : {
                 R"({"rtsp_width":1922,"rtsp_height":1080})",
                 R"({"rtsp_width":1920,"rtsp_height":1082})",
                 R"({"rtsp_codec":"vp9"})",
                 R"({"rtsp_rc_mode":"abr"})",
                 R"({"rtsp_bitrate_kbps":500})",
                 R"({"rtsp_fps":60})",
                 R"({"rtsp_path":"live/0"})"
             }) {
            post_req.body = bad_rtsp;
            assert(server.dispatchRequestForTest(post_req).status_code == 400);
        }
    }

    // Verify MppRtspEncoder 4:3 and 16:9 crop geometry pure function
    {
        using rkdv::media::computeRtspSourceCropRect;
        const auto r_native = computeRtspSourceCropRect(4000, 3000, 4000, 3000);
        assert(r_native.x == 0 && r_native.y == 0 && r_native.w == 4000 && r_native.h == 3000);
        (void)r_native;

        const auto r_43 = computeRtspSourceCropRect(4000, 3000, 1920, 1440);
        assert(r_43.x == 0 && r_43.y == 0 && r_43.w == 4000 && r_43.h == 3000);
        (void)r_43;

        const auto r_1080p = computeRtspSourceCropRect(4000, 3000, 1920, 1080);
        assert(r_1080p.x == 0 && r_1080p.y == 374 && r_1080p.w == 4000 && r_1080p.h == 2250);
        (void)r_1080p;

        const auto r_4k169 = computeRtspSourceCropRect(4000, 3000, 3840, 2160);
        assert(r_4k169.x == 0 && r_4k169.y == 374 && r_4k169.w == 4000 && r_4k169.h == 2250);
        (void)r_4k169;
    }

    // Verify GET /api/system/log?since=0&limit=100 and roi_ae_sync toggle
    {
        HttpRequest log_req;
        log_req.method = "GET";
        log_req.path = "/api/system/log";
        log_req.query_params["since"] = "0";
        log_req.query_params["limit"] = "100";
        HttpResponse log_resp = server.dispatchRequestForTest(log_req);
        assert(log_resp.status_code == 200);
        auto lj = nlohmann::json::parse(log_resp.body);
        assert(lj["ok"] == true && lj.contains("latest_id") && lj["lines"].is_array());

        HttpRequest cfg_post;
        cfg_post.method = "POST";
        cfg_post.path = "/api/af/config";
        cfg_post.body = R"({"roi_ae_sync":false})";
        assert(server.dispatchRequestForTest(cfg_post).status_code == 200);
        assert(pipeline.isRoiAeSyncEnabled() == false);

        HttpRequest cfg_get;
        cfg_get.method = "GET";
        cfg_get.path = "/api/af/config";
        auto cj = nlohmann::json::parse(server.dispatchRequestForTest(cfg_get).body);
        assert(cj["roi_ae_sync"] == false);

        // Verify ROI, CAF, parfocal_track persist to runtime_tmp_ini
        HttpRequest roi_req;
        roi_req.method = "POST";
        roi_req.path = "/api/af/roi";
        roi_req.body = R"({"cx":1600,"cy":1200,"size":640})";
        assert(server.dispatchRequestForTest(roi_req).status_code == 200);

        HttpRequest track_req;
        track_req.method = "POST";
        track_req.path = "/api/af/track";
        track_req.body = R"({"enabled":false})";
        assert(server.dispatchRequestForTest(track_req).status_code == 200);

        HttpRequest caf_req;
        caf_req.method = "POST";
        caf_req.path = "/api/af/caf/enable";
        caf_req.body = R"({"enabled":false})";
        assert(server.dispatchRequestForTest(caf_req).status_code == 200);

        pipeline.persistFocusAndZoomState(2.50f, 120);

        // Cross-route anti-rollback check: POST /api/af/config after zoom/focus persist
        HttpRequest ae_on_req;
        ae_on_req.method = "POST";
        ae_on_req.path = "/api/af/config";
        ae_on_req.body = R"({"roi_ae_sync":true})";
        assert(server.dispatchRequestForTest(ae_on_req).status_code == 200);

        HttpRequest ae_off_req;
        ae_off_req.method = "POST";
        ae_off_req.path = "/api/af/config";
        ae_off_req.body = R"({"roi_ae_sync":false})";
        assert(server.dispatchRequestForTest(ae_off_req).status_code == 200);

        HillClimbingConfig reloaded_af;
        M10ServerConfig reloaded_srv;
        assert(M10ConfigLoader::loadFromFile(runtime_tmp_ini, reloaded_af, reloaded_srv));
        assert(reloaded_srv.roi_ae_sync == false);
        assert(reloaded_srv.roi_cx == 1600 && reloaded_srv.roi_cy == 1200 && reloaded_srv.roi_size == 640);
        assert(reloaded_srv.parfocal_track == false);
        assert(reloaded_af.caf_enabled == false);
        assert(std::fabs(reloaded_srv.last_zoom_mag - 2.50f) < 0.01f);
        assert(reloaded_srv.last_focus_step == 120);

        // Concurrent saveToFile() smoke test (4 threads x 20 writes)
        std::vector<std::thread> writers;
        for (int t = 0; t < 4; ++t) {
            writers.emplace_back([&, t]() {
                HillClimbingConfig t_af = reloaded_af;
                M10ServerConfig t_srv = reloaded_srv;
                for (int i = 0; i < 20; ++i) {
                    t_srv.last_focus_step = -500 + t * 50 + i;
                    assert(M10ConfigLoader::saveToFile(runtime_tmp_ini, t_af, t_srv));
                }
            });
        }
        for (auto &w : writers) {
            w.join();
        }
        HillClimbingConfig conc_af;
        M10ServerConfig conc_srv;
        assert(M10ConfigLoader::loadFromFile(runtime_tmp_ini, conc_af, conc_srv));
        assert(conc_srv.camera_width == 4000 && conc_srv.camera_height == 3000);
        assert(conc_srv.roi_ae_sync == false);
    }

    // Verify GET /api/af/caf/status exposes baseline_fv, f6_retries, cooldown_remain_sec
    {
        HttpRequest caf_status_req;
        caf_status_req.method = "GET";
        caf_status_req.path = "/api/af/caf/status";
        HttpResponse caf_status_resp = server.dispatchRequestForTest(caf_status_req);
        assert(caf_status_resp.status_code == 200);
        auto csj = nlohmann::json::parse(caf_status_resp.body);
        assert(csj["ok"] == true);
        assert(csj.contains("baseline_fv"));
        assert(csj.contains("f6_retries"));
        assert(csj.contains("cooldown_remain_sec"));
    }

    // Verify M10AfStatsProvider::sample() handles negative focus steps without false 999 delta
    {
        HillClimbingConfig neg_af_cfg = af_cfg;
        neg_af_cfg.motor_settle_time_ms = 120;
        neg_af_cfg.skip_frames = 2;
        M10ServerConfig neg_srv_cfg = srv_cfg;
        neg_srv_cfg.eval_source = AfEvalSource::CPU_TENENGRAD;

        int cur_neg_step = -650;
        M10AfStatsProvider neg_provider;
        neg_provider.init(neg_af_cfg, neg_srv_cfg, nullptr);
        neg_provider.setStepCallbacks([&]() { return cur_neg_step; }, []() { return 0; });

        // First call seeds the step cache (step_diff = 999 => settles 120 ms).
        (void)neg_provider.sample();

        // Second call at the same negative step (-650) must compute step_diff == 0 (no 120 ms settle).
        const auto t0 = std::chrono::steady_clock::now();
        (void)neg_provider.sample();
        const auto dt_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0).count();
        assert(dt_ms < 60);
    }

    // ---- Exposure configuration contract ----
    {
        // (1) [exposure] defaults survive a load -> save -> load round trip with
        //     sub-millisecond precision (0.25 / 0.50 ms).
        HillClimbingConfig exp_af;
        M10ServerConfig exp_srv;
        assert(M10ConfigLoader::loadFromFile(runtime_tmp_ini, exp_af, exp_srv));
        assert(exp_srv.exposure.mode == "auto");
        assert(exp_srv.exposure.ae_range_custom == false);
        assert(std::fabs(exp_srv.exposure.ae_min_time_ms - 0.10f) < 1e-4f);
        assert(std::fabs(exp_srv.exposure.ae_max_time_ms - 33.00f) < 1e-4f);
        assert(std::fabs(exp_srv.exposure.ae_min_gain - 1.123f) < 1e-4f);
        assert(std::fabs(exp_srv.exposure.ae_max_gain - 16.00f) < 1e-4f);
        assert(std::fabs(exp_srv.exposure.manual_time_ms - 2.00f) < 1e-4f);
        assert(std::fabs(exp_srv.exposure.manual_gain - 1.123f) < 1e-4f);

        exp_srv.exposure.ae_min_time_ms = 0.25f;
        exp_srv.exposure.ae_max_time_ms = 2.00f;
        exp_srv.exposure.ae_min_gain = 1.123f;
        exp_srv.exposure.manual_time_ms = 0.50f;
        exp_srv.exposure.manual_gain = 1.123f;
        const std::string exp_ini = "/tmp/test_singlecam_exposure_roundtrip.ini";
        assert(M10ConfigLoader::saveToFile(exp_ini, exp_af, exp_srv));
        HillClimbingConfig exp_af2;
        M10ServerConfig exp_srv2;
        assert(M10ConfigLoader::loadFromFile(exp_ini, exp_af2, exp_srv2));
        assert(std::fabs(exp_srv2.exposure.ae_min_time_ms - 0.25f) < 1e-4f);
        assert(std::fabs(exp_srv2.exposure.ae_max_time_ms - 2.00f) < 1e-4f);
        assert(std::fabs(exp_srv2.exposure.ae_min_gain - 1.123f) < 1e-4f);
        assert(std::fabs(exp_srv2.exposure.manual_time_ms - 0.50f) < 1e-4f);
        assert(std::fabs(exp_srv2.exposure.manual_gain - 1.123f) < 1e-4f);
        std::remove(exp_ini.c_str());

        // (2) GET /api/exposure/config exposes config + hw_limits + live.
        HttpRequest exp_get;
        exp_get.method = "GET";
        exp_get.path = "/api/exposure/config";
        HttpResponse exp_resp = server.dispatchRequestForTest(exp_get);
        assert(exp_resp.status_code == 200);
        auto ej = nlohmann::json::parse(exp_resp.body);
        assert(ej["ok"] == true && ej["mode"] == "auto");
        assert(ej.contains("ae_min_time_ms") && ej.contains("ae_max_time_ms"));
        assert(ej.contains("ae_min_gain") && ej.contains("ae_max_gain"));
        assert(ej.contains("manual_time_ms") && ej.contains("manual_gain"));
        assert(ej.contains("roi_ae_sync"));
        assert(ej["hw_limits"].contains("from_hardware"));
        assert(ej["hw_limits"]["min_time_ms"].get<float>() > 0.0f);
        assert(ej["live"].contains("exp_time_ms"));

        // (3) Auto short-shutter range is accepted and persisted.
        HttpRequest exp_post;
        exp_post.method = "POST";
        exp_post.path = "/api/exposure/config";
        exp_post.body = R"({"mode":"auto","ae_range_custom":true,"ae_min_time_ms":0.10,"ae_max_time_ms":2.00,"ae_min_gain":1.123,"ae_max_gain":8.0})";
        exp_resp = server.dispatchRequestForTest(exp_post);
        assert(exp_resp.status_code == 200);
        auto exp_ok = nlohmann::json::parse(exp_resp.body);
        assert(exp_ok["ae_range_custom"] == true);
        assert(std::fabs(exp_ok["ae_max_time_ms"].get<float>() - 2.00f) < 1e-4f);
        {
            HillClimbingConfig chk_af;
            M10ServerConfig chk_srv;
            assert(M10ConfigLoader::loadFromFile(runtime_tmp_ini, chk_af, chk_srv));
            assert(chk_srv.exposure.ae_range_custom == true);
            assert(std::fabs(chk_srv.exposure.ae_max_time_ms - 2.00f) < 1e-4f);
            assert(std::fabs(chk_srv.exposure.ae_max_gain - 8.00f) < 1e-4f);
        }

        // (4) Manual exposure is accepted; /api/af/stats reflects it.
        exp_post.body = R"({"mode":"manual","manual_time_ms":0.50,"manual_gain":1.5})";
        exp_resp = server.dispatchRequestForTest(exp_post);
        assert(exp_resp.status_code == 200);
        {
            HttpRequest stats_req;
            stats_req.method = "GET";
            stats_req.path = "/api/af/stats";
            HttpResponse stats_resp = server.dispatchRequestForTest(stats_req);
            assert(stats_resp.status_code == 200);
            auto sj = nlohmann::json::parse(stats_resp.body);
            assert(sj["exp_mode"] == "manual");
            assert(std::fabs(sj["exp_time_ms"].get<float>() - 0.50f) < 1e-3f);
            assert(std::fabs(sj["exp_gain"].get<float>() - 1.50f) < 1e-3f);
        }

        // (5) Invalid payloads are rejected with 400.
        for (const char *bad_exp : {
                 R"({"mode":"hdr"})",
                 R"({"mode":"auto","ae_max_time_ms":50.0})",
                 R"({"mode":"auto","ae_min_time_ms":0.0})",
                 R"({"mode":"auto","ae_range_custom":true,"ae_min_time_ms":4.0,"ae_max_time_ms":2.0})",
                 R"({"mode":"auto","ae_range_custom":true,"ae_min_gain":8.0,"ae_max_gain":2.0})",
                 R"({"mode":"auto","ae_range_custom":true,"ae_min_gain":1.0})",
                 R"({"mode":"manual","manual_gain":1.0})",
                 R"({"mode":"manual","manual_gain":0.2})",
                 R"({"mode":123})",
                 R"({"mode":"auto","ae_max_time_ms":"fast"})"
             }) {
            exp_post.body = bad_exp;
            assert(server.dispatchRequestForTest(exp_post).status_code == 400);
        }

        // (6) reset restores auto mode with the IQ default range.
        exp_post.body = R"({"reset": true})";
        exp_resp = server.dispatchRequestForTest(exp_post);
        assert(exp_resp.status_code == 200);
        auto reset_ok = nlohmann::json::parse(exp_resp.body);
        assert(reset_ok["mode"] == "auto");
        assert(reset_ok["ae_range_custom"] == false);
        {
            HillClimbingConfig chk_af;
            M10ServerConfig chk_srv;
            assert(M10ConfigLoader::loadFromFile(runtime_tmp_ini, chk_af, chk_srv));
            assert(chk_srv.exposure.mode == "auto");
            assert(chk_srv.exposure.ae_range_custom == false);
        }

        // (6b) Only the fields that drive the active mode are validated. A real
        //      IMX586 reports ~32.8 ms at 30 fps, so a stale ae_max_time_ms of
        //      33.00 ms must not block manual mode or the IQ default range.
        {
            ExposureHwLimits narrow;
            narrow.min_time_ms = 0.087f;
            narrow.max_time_ms = 30.00f;
            narrow.min_gain = 1.1230000257f;
            narrow.max_gain = 128.0f;
            narrow.from_hardware = true;

            ExposureConfig manual_cfg;
            manual_cfg.mode = "manual";
            manual_cfg.manual_time_ms = 1.00f;
            manual_cfg.manual_gain = 1.123f;
            manual_cfg.ae_max_time_ms = 33.00f; // stale, inactive in manual mode
            manual_cfg.ae_min_gain = 1.123f;
            manual_cfg.ae_max_gain = 16.0f;
            std::string err;
            assert(validateExposureConfig(manual_cfg, narrow, 30, err));

            ExposureConfig auto_default;
            auto_default.mode = "auto";
            auto_default.ae_range_custom = false;
            auto_default.ae_max_time_ms = 33.00f;
            assert(validateExposureConfig(auto_default, narrow, 30, err));

            ExposureConfig auto_custom = manual_cfg;
            auto_custom.mode = "auto";
            auto_custom.ae_range_custom = true;
            assert(!validateExposureConfig(auto_custom, narrow, 30, err));

            // Unprobed limits must not reject a persisted gain above the 16x
            // software default on a sensor that actually supports 32x.
            ExposureHwLimits unprobed;
            unprobed.from_hardware = false;
            ExposureConfig high_gain = auto_default;
            high_gain.ae_range_custom = true;
            high_gain.ae_min_time_ms = 0.10f;
            high_gain.ae_max_time_ms = 2.00f;
            high_gain.ae_min_gain = 1.123f;
            high_gain.ae_max_gain = 20.0f;
            assert(validateExposureConfig(high_gain, unprobed, 30, err));
        }

        // (6c) Same scenario through the HTTP route: switching to manual only
        //      sends manual fields and still succeeds with ae_max_time_ms = 33.
        exp_post.body = R"({"mode":"manual","manual_time_ms":1.00,"manual_gain":2.0})";
        assert(server.dispatchRequestForTest(exp_post).status_code == 200);
        exp_post.body = R"({"reset": true})";
        assert(server.dispatchRequestForTest(exp_post).status_code == 200);

        // (7) Cross-route anti-rollback: saving AF config afterwards must keep the
        //     exposure section (the HTTP cache is synced from the pipeline).
        exp_post.body = R"({"mode":"auto","ae_range_custom":true,"ae_min_time_ms":0.50,"ae_max_time_ms":1.00})";
        assert(server.dispatchRequestForTest(exp_post).status_code == 200);

        HttpRequest af_cfg_post;
        af_cfg_post.method = "POST";
        af_cfg_post.path = "/api/af/config";
        af_cfg_post.body = R"({"roi_ae_sync":true})";
        assert(server.dispatchRequestForTest(af_cfg_post).status_code == 200);

        {
            HillClimbingConfig chk_af;
            M10ServerConfig chk_srv;
            assert(M10ConfigLoader::loadFromFile(runtime_tmp_ini, chk_af, chk_srv));
            assert(chk_srv.roi_ae_sync == true);
            assert(chk_srv.exposure.ae_range_custom == true);
            assert(std::fabs(chk_srv.exposure.ae_min_time_ms - 0.50f) < 1e-4f);
            assert(std::fabs(chk_srv.exposure.ae_max_time_ms - 1.00f) < 1e-4f);
        }

        // Restore auto/full range so the remaining checks keep a neutral baseline.
        exp_post.body = R"({"reset": true})";
        assert(server.dispatchRequestForTest(exp_post).status_code == 200);
    }

    std::remove(runtime_tmp_ini.c_str());
    RkaiqAfAdapter::setRoiWindowHookForTesting(nullptr);
    pipeline.stop();
    std::cout << "ALL test_singlecam_contract CHECKS PASSED!\n";
    return 0;
}
