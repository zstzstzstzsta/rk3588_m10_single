#pragma once

#include <cstdint>
#include <vector>

namespace rkdv {
namespace media {

class RockitJpegVenc {
public:
    RockitJpegVenc() = default;
    ~RockitJpegVenc();

    RockitJpegVenc(const RockitJpegVenc &) = delete;
    RockitJpegVenc &operator=(const RockitJpegVenc &) = delete;

    bool init(int preview_w, int preview_h, int fullres_w, int fullres_h, int quality);
    void deinit();

    int previewFd() const { return preview_fd_; }
    int fullresFd() const { return fullres_fd_; }
    int previewHs() const { return preview_hs_; }
    int previewVs() const { return preview_vs_; }
    int fullresHs() const { return fullres_hs_; }
    int fullresVs() const { return fullres_vs_; }

    bool encode(bool fullres, std::vector<uint8_t> &out_jpeg);

private:
    bool sys_inited_{false};
    bool chn0_created_{false};
    bool chn1_created_{false};

    uint32_t preview_pool_{0xFFFFFFFFu};
    void *preview_blk_{nullptr};
    int preview_fd_{-1};
    int preview_w_{0};
    int preview_h_{0};
    int preview_hs_{0};
    int preview_vs_{0};

    uint32_t fullres_pool_{0xFFFFFFFFu};
    void *fullres_blk_{nullptr};
    int fullres_fd_{-1};
    int fullres_w_{0};
    int fullres_h_{0};
    int fullres_hs_{0};
    int fullres_vs_{0};
};

} // namespace media
} // namespace rkdv
