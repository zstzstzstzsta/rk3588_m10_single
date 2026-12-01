#include "rockit_jpeg_venc.hpp"
#include "mpp_rtsp_packetizer.hpp"

#include <rk_mpi_mb.h>
#include <rk_mpi_sys.h>
#include <rk_mpi_venc.h>

#include <algorithm>
#include <iostream>

namespace rkdv {
namespace media {

RockitJpegVenc::~RockitJpegVenc() {
    deinit();
}

bool RockitJpegVenc::init(int preview_w, int preview_h, int fullres_w, int fullres_h, int quality) {
    preview_w_ = preview_w;
    preview_h_ = preview_h;
    preview_hs_ = align16(preview_w);
    preview_vs_ = align16(preview_h);

    fullres_w_ = fullres_w;
    fullres_h_ = fullres_h;
    fullres_hs_ = align16(fullres_w);
    fullres_vs_ = align16(fullres_h);

    const int q = std::clamp(quality, 10, 99);

    if (RK_MPI_SYS_Init() != RK_SUCCESS) {
        std::cerr << "[RockitJpeg] RK_MPI_SYS_Init failed\n";
        deinit();
        return false;
    }
    sys_inited_ = true;

    auto allocSlot = [](int hs, int vs, uint32_t &pool_out, void *&blk_out, int &fd_out) -> bool {
        const RK_U64 sz = static_cast<RK_U64>(hs) * static_cast<RK_U64>(vs) * 3 / 2;
        MB_POOL_CONFIG_S pc{};
        pc.u64MBSize = sz;
        pc.u32MBCnt = 1;
        pc.enAllocType = MB_ALLOC_TYPE_DMA;
        pc.bPreAlloc = RK_TRUE;
        MB_POOL p = RK_MPI_MB_CreatePool(&pc);
        if (p == MB_INVALID_POOLID) return false;
        MB_BLK b = RK_MPI_MB_GetMB(p, sz, RK_TRUE);
        if (b == MB_INVALID_HANDLE) {
            RK_MPI_MB_DestroyPool(p);
            return false;
        }
        int fd = RK_MPI_MB_Handle2Fd(b);
        if (fd < 0) {
            RK_MPI_MB_ReleaseMB(b);
            RK_MPI_MB_DestroyPool(p);
            return false;
        }
        pool_out = static_cast<uint32_t>(p);
        blk_out = b;
        fd_out = fd;
        return true;
    };

    if (!allocSlot(preview_hs_, preview_vs_, preview_pool_, preview_blk_, preview_fd_) ||
        !allocSlot(fullres_hs_, fullres_vs_, fullres_pool_, fullres_blk_, fullres_fd_)) {
        std::cerr << "[RockitJpeg] DMA pool alloc failed\n";
        deinit();
        return false;
    }

    auto createChn = [q](VENC_CHN chn, int w, int h, int hs, int vs) -> bool {
        VENC_CHN_ATTR_S attr{};
        attr.stVencAttr.enType = RK_VIDEO_ID_JPEG;
        attr.stVencAttr.enPixelFormat = RK_FMT_YUV420SP;
        attr.stVencAttr.u32PicWidth = static_cast<RK_U32>(w);
        attr.stVencAttr.u32PicHeight = static_cast<RK_U32>(h);
        attr.stVencAttr.u32VirWidth = static_cast<RK_U32>(hs);
        attr.stVencAttr.u32VirHeight = static_cast<RK_U32>(vs);
        attr.stVencAttr.u32StreamBufCnt = 2;
        attr.stVencAttr.u32BufSize = static_cast<RK_U32>(hs * vs * 3 / 2);
        attr.stVencAttr.stAttrJpege.bSupportDCF = RK_FALSE;
        attr.stVencAttr.stAttrJpege.enReceiveMode = VENC_PIC_RECEIVE_SINGLE;
        if (RK_MPI_VENC_CreateChn(chn, &attr) != RK_SUCCESS) return false;

        VENC_JPEG_PARAM_S jp{};
        if (RK_MPI_VENC_GetJpegParam(chn, &jp) == RK_SUCCESS) {
            jp.u32Qfactor = static_cast<RK_U32>(q);
            RK_MPI_VENC_SetJpegParam(chn, &jp);
        }
        VENC_RECV_PIC_PARAM_S rp{};
        rp.s32RecvPicNum = -1;
        return RK_MPI_VENC_StartRecvFrame(chn, &rp) == RK_SUCCESS;
    };

    if (!createChn(0, preview_w_, preview_h_, preview_hs_, preview_vs_)) {
        std::cerr << "[RockitJpeg] chn0 create failed\n";
        deinit();
        return false;
    }
    chn0_created_ = true;

    if (!createChn(1, fullres_w_, fullres_h_, fullres_hs_, fullres_vs_)) {
        std::cerr << "[RockitJpeg] chn1 create failed\n";
        deinit();
        return false;
    }
    chn1_created_ = true;
    return true;
}

void RockitJpegVenc::deinit() {
    if (chn0_created_) {
        RK_MPI_VENC_StopRecvFrame(0);
        RK_MPI_VENC_DestroyChn(0);
        chn0_created_ = false;
    }
    if (chn1_created_) {
        RK_MPI_VENC_StopRecvFrame(1);
        RK_MPI_VENC_DestroyChn(1);
        chn1_created_ = false;
    }
    if (preview_blk_) {
        RK_MPI_MB_ReleaseMB(static_cast<MB_BLK>(preview_blk_));
        preview_blk_ = nullptr;
    }
    if (preview_pool_ != 0xFFFFFFFFu) {
        RK_MPI_MB_DestroyPool(static_cast<MB_POOL>(preview_pool_));
        preview_pool_ = 0xFFFFFFFFu;
    }
    if (fullres_blk_) {
        RK_MPI_MB_ReleaseMB(static_cast<MB_BLK>(fullres_blk_));
        fullres_blk_ = nullptr;
    }
    if (fullres_pool_ != 0xFFFFFFFFu) {
        RK_MPI_MB_DestroyPool(static_cast<MB_POOL>(fullres_pool_));
        fullres_pool_ = 0xFFFFFFFFu;
    }
    if (sys_inited_) {
        RK_MPI_SYS_Exit();
        sys_inited_ = false;
    }
}

bool RockitJpegVenc::encode(bool fullres, std::vector<uint8_t> &out_jpeg) {
    void *blk = fullres ? fullres_blk_ : preview_blk_;
    if (!blk) return false;
    const VENC_CHN chn = fullres ? 1 : 0;
    const int w = fullres ? fullres_w_ : preview_w_;
    const int h = fullres ? fullres_h_ : preview_h_;
    const int hs = fullres ? fullres_hs_ : preview_hs_;
    const int vs = fullres ? fullres_vs_ : preview_vs_;

    VIDEO_FRAME_INFO_S frame{};
    frame.stVFrame.pMbBlk = static_cast<MB_BLK>(blk);
    frame.stVFrame.u32Width = static_cast<RK_U32>(w);
    frame.stVFrame.u32Height = static_cast<RK_U32>(h);
    frame.stVFrame.u32VirWidth = static_cast<RK_U32>(hs);
    frame.stVFrame.u32VirHeight = static_cast<RK_U32>(vs);
    frame.stVFrame.enPixelFormat = RK_FMT_YUV420SP;
    frame.stVFrame.enCompressMode = COMPRESS_MODE_NONE;

    if (RK_MPI_VENC_SendFrame(chn, &frame, 200) != RK_SUCCESS) {
        return false;
    }

    VENC_PACK_S pack{};
    VENC_STREAM_S stream{};
    stream.pstPack = &pack;
    stream.u32PackCount = 1;

    bool ok = false;
    if (RK_MPI_VENC_GetStream(chn, &stream, 500) == RK_SUCCESS) {
        out_jpeg.clear();
        for (RK_U32 i = 0; i < stream.u32PackCount; ++i) {
            void *pData = RK_MPI_MB_Handle2VirAddr(stream.pstPack[i].pMbBlk);
            const RK_U32 len = stream.pstPack[i].u32Len;
            if (pData && len > 0) {
                const uint8_t *bytes = static_cast<const uint8_t *>(pData) + stream.pstPack[i].u32Offset;
                out_jpeg.insert(out_jpeg.end(), bytes, bytes + len);
                ok = true;
            }
        }
        RK_MPI_VENC_ReleaseStream(chn, &stream);
    }
    return ok;
}

} // namespace media
} // namespace rkdv
