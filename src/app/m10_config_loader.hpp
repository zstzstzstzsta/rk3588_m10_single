#pragma once

#include "af_types.hpp"
#include "af_eval_source.hpp"
#include "m10_exposure_types.hpp"
#include <string>

namespace rkdv {
namespace af {

constexpr float kMinOpticalZoomMag = 1.00f;
constexpr float kMaxOpticalZoomMag = 3.24f;
constexpr int kDefaultZoomPsumMax = 36;
constexpr float kDefaultMotorBeatPeriodSec = 0.0112f;
// Factory focus step at 1.00x. Shared by config defaults and POST /api/af/home
// so a reset does not land one step away from the boot-time position.
constexpr int kDefaultHomeFocusStep = -716;

struct M10ServerConfig {
    std::string lens_type{"E5739A_MS41908"};
    int min_focus_step{-750};
    int max_focus_step{622};
    int default_focus_step{0};
    float min_zoom_mag{kMinOpticalZoomMag};
    float max_zoom_mag{kMaxOpticalZoomMag};
    int backlash_steps{0};
    int distance_curve{0};

    int http_port{8088};
    int rtsp_port{554};
    std::string rtsp_path{"/live/0"};
    int rtsp_width{4000};
    int rtsp_height{3000};
    std::string rtsp_codec{"h265"};
    std::string rtsp_rc_mode{"cbr"};
    int rtsp_fps{30};
    int rtsp_gop{30};
    int rtsp_bitrate_kbps{40000};
    bool rtsp_slice_split{true};
    int rtsp_slice_size_kb{500};

    std::string web_root{"web"};
    std::string api_prefix{"/api/af"};
    std::string config_file_path{"config/af_config.ini"};

    // Evaluation source & 4000x3000 1:1 ROI
    AfEvalSource eval_source{AfEvalSource::ISP_HARDWARE};
    int roi_cx{2000};
    int roi_cy{1500};
    int roi_size{512};
    bool roi_ae_sync{false};
    bool parfocal_track{true};
    float last_zoom_mag{1.00f};
    int last_focus_step{kDefaultHomeFocusStep};

    // Single-camera 4000x3000 capture & 1280x960 4:3 preview
    std::string camera_device{"/dev/video22"};
    std::string sensor_name{"m00_b_imx586 7-001a"};
    std::string iq_dir{""};
    int camera_width{4000};
    int camera_height{3000};
    int preview_width{960};
    int preview_height{720};
    int jpeg_quality{75};

    // ISP RAWAF IPC
    std::string isp_socket{"/tmp/UNIX.domain0"};
    int isp_timeout_ms{400};
    bool isp_fallback_cpu{false};

    // Safety & Debug switches
    bool allow_raw_step{false};

    // Server binding & polling
    std::string bind_address{"0.0.0.0"};
    int live_poll_ms{200};

    // Optical zoom dynamics [zoom_dynamics]
    int zoom_psum_max{kDefaultZoomPsumMax};
    float motor_beat_period_sec{kDefaultMotorBeatPeriodSec};
    bool enable_dynamic_beat_period{false};

    // Exposure control [exposure]
    ExposureConfig exposure;
};

class M10ConfigLoader {
public:
    static bool loadFromFile(const std::string &ini_path,
                             HillClimbingConfig &af_cfg,
                             M10ServerConfig &server_cfg);

    static bool saveToFile(const std::string &ini_path,
                           const HillClimbingConfig &af_cfg,
                           const M10ServerConfig &server_cfg);

    static void printConfig(const HillClimbingConfig &af_cfg,
                            const M10ServerConfig &server_cfg);

    static bool validateZoomMagRange(float min_mag, float max_mag,
                                     float &out_min, float &out_max);
};

} // namespace af
} // namespace rkdv
