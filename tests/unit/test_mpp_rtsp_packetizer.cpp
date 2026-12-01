#include "mpp_rtsp_packetizer.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

using namespace rkdv::media;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond "\n";  \
            std::exit(1);                                                         \
        }                                                                         \
    } while (0)

int main() {
    std::cout << "=== Running test_mpp_rtsp_packetizer ===\n";

    // 1. 16-pixel stride alignment for 4000x3000 (3000 % 16 == 8 -> 3008)
    CHECK(align16(4000) == 4000);
    CHECK(align16(3000) == 3008);
    CHECK(nv12AlignedBufferSize(4000, 3000) == 4000ULL * 3008ULL * 3ULL / 2ULL);

    // 2. H.265 multi-slice partition reassembly + missing VPS header injection
    {
        MppFrameAssembler asm_h265;
        const std::vector<uint8_t> h265_hdr = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01};
        const std::vector<uint8_t> slice1 = {0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xAA};
        const std::vector<uint8_t> slice2 = {0x00, 0x00, 0x00, 0x01, 0x26, 0x02, 0xBB};

        std::vector<uint8_t> out;
        uint64_t out_pts = 0;
        CHECK(!asm_h265.appendPartition(slice1.data(), slice1.size(), 1000, true, false, "h265", h265_hdr, out, out_pts));
        CHECK(asm_h265.appendPartition(slice2.data(), slice2.size(), 1000, true, true, "h265", h265_hdr, out, out_pts));
        CHECK(out_pts == 1000);
        CHECK(out.size() == h265_hdr.size() + slice1.size() + slice2.size());
        CHECK(hasParameterSetHeader(out.data(), out.size(), "h265"));
    }

    // 3. H.264 SPS detection: do not duplicate if SPS already present; inject if missing
    {
        MppFrameAssembler asm_h264;
        const std::vector<uint8_t> h264_hdr = {0x00, 0x00, 0x00, 0x01, 0x67, 0x64};
        const std::vector<uint8_t> idr_only = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88};

        std::vector<uint8_t> out;
        uint64_t out_pts = 0;
        CHECK(asm_h264.appendPartition(idr_only.data(), idr_only.size(), 2000, true, true, "h264", h264_hdr, out, out_pts));
        CHECK(out.size() == h264_hdr.size() + idr_only.size());
        CHECK(hasParameterSetHeader(out.data(), out.size(), "h264"));

        std::vector<uint8_t> with_sps = h264_hdr;
        with_sps.insert(with_sps.end(), idr_only.begin(), idr_only.end());
        CHECK(asm_h264.appendPartition(with_sps.data(), with_sps.size(), 3000, true, true, "h264", h264_hdr, out, out_pts));
        CHECK(out.size() == with_sps.size());
    }

    // 4. 30fps PLL PTS monotonicity and zero forward drift (33333 us nominal)
    {
        RtspPllClock pll(30);
        uint64_t wall = 1000000;
        uint64_t prev_pts = pll.nextPts(wall);
        for (int i = 1; i <= 300; ++i) {
            wall += 33333;
            uint64_t pts = pll.nextPts(wall);
            CHECK(pts > prev_pts);
            prev_pts = pts;
        }
        const int64_t drift = static_cast<int64_t>(prev_pts) - static_cast<int64_t>(wall);
        CHECK(drift < 5000 && drift > -5000);
    }

    std::cout << "ALL test_mpp_rtsp_packetizer CHECKS PASSED!\n";
    return 0;
}
