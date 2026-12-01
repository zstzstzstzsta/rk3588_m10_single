# rk3588_m10_single

RK3588 single-camera 4000x3000 (12MP 4:3) pure optical zoom (1.00X - 3.24X) MPP+RTSP streaming and smart autofocus server for the LX-SE4800 / E5739A + IMX586 lens module.

## Architecture

- **Shared Submodules**:
  - `3rd_party/rkdv_af_core`: Unified AF/Sampling/CAF core & RKAIQ ISP30 adapter.
  - `3rd_party/rkdv_m10_lens`: MS41908 SPI driver, E5739A 33x7 zoom-tracking curve, `M10LensMotor` HAL & `LensProfile`.
- **Single-Cam 4000x3000 Capture & MPP+RTSP (`src/media/`)**:
  - Single RKAIQ pipeline (`/dev/video22`, `m00_b_imx586 7-001a`, 4000x3000 NV12) with 1:1 hardware AF stats.
  - Native Rockchip MPP H.265/H.264 encoder with `4000x3008` 16-pixel aligned DMA slots via RGA zero-copy.
  - Hardware `MPP_ENC_SPLIT_BY_BYTE` multi-slice partitioning for large IDR frames, `header_cache_` VPS/SPS injection, 30fps adaptive PLL PTS, and `send()` EAGAIN retry isolated from non-blocking Web MJPEG.
- **4:3 Preview & Pure Optical Zoom (`web/`, `src/http/`)**:
  - On-demand RGA 4:3 downscale (4000x3000 -> 1280x960) + hardware JPEG for MJPEG preview and snapshots.
  - Pure optical zoom `[1.00X, 3.24X]` with async startup homing (`zoom=-399, focus=-715`), par-focal curve tracking, post-zoom fast AF, and CAF.

## Build & Test

```bash
# Host unit tests
cmake -B build-host -S . -DM10_ENABLE_RKAIQ=OFF
cmake --build build-host -j
ctest --test-dir build-host --output-on-failure

# Cross-compile for RK3588 (aarch64)
./scripts/build.sh
```
