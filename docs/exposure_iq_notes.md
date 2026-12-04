# 曝光控制与 IQ 配置耦合说明

本文档记录 `rk3588_m10_single` 新增曝光配置能力（自动曝光范围限制 / 手动曝光）后，应用层接口与 `/etc/iqfiles/` IQ 文件、Sensor 驱动之间的全部耦合点，供 IQ 工程师对齐确认，并作为上板实测记录表。

- 平台：RK3588（ISP30 / RKAIQ V2）+ IMX586，`4000x3000 @ 30fps` Linear 模式
- 场景：白天户外电瓶车违章抓拍，帧率固定不降，通过 33 ms 内的短曝光抑制运动拖影
- 代码位置：`src/media/singlecam_pipeline_manager.cpp`（`applyExposureConfigLocked` / `queryExposureHwLimitsLocked` / `getExposureLiveStatus`）

---

## 1. 物理曝光与增益合法范围

- 应用层做法：通过 `rk_aiq_user_api2_ae_queryExpResInfo` 读取 `LinAeInfo.LinAeRange`，将 `stExpTimeRange` / `stGainRange` 作为硬件合法范围上报给 Web 与 HTTP 接口（`hw_limits`）。
- 需要 IQ 确认：
  1. `4000x3000@30fps` 下 IQ 与驱动允许的最小曝光时间（能否稳定下探到 `0.1 ms` / `0.25 ms`，极短曝光是否存在行间亮度不均或偏色）。
  2. 纯模拟增益上限与总传感器增益上限（如 16x / 32x）。
  3. 白天场景是否允许 AE 使用 ISP 数字增益；当前实现要求手动模式锁定 `IspDGainValue = 1.0`，自动模式的自定义范围会继承 IQ 的 `stIspDGainRange`，不会主动放宽。

## 2. 固定帧率策略

- 应用层做法：每次下发均保持 `stAuto.stFrmRate.isFpsFix = true`；仅当 `FpsValue <= 0` 时才用 `rtsp_fps` 补齐。曝光时间上限同时受 `min(33.0 ms, 1000 / rtsp_fps)` 约束，HTTP 层非法值直接返回 400。
- 需要 IQ 确认：
  1. IQ 文件中 `AecFrameRateMode.isFpsFix` 是否默认 `true`、`FpsValue` 是否为 `30`。
  2. `isFpsFix = true` 时 IMX586 单帧最大曝光时间的精确值（通常因 VBLANK 略小于 `33.33 ms`，约 `32.5 ~ 33.0 ms`）。

## 3. 50Hz 工频抗闪烁与短快门冲突

- 背景：国内 50Hz 电网下，IQ 通常默认开启抗闪烁，曝光时间偏向 10 ms 整数倍；而抓拍常用上限为 `0.25 ~ 4.0 ms`。
- 应用层做法：自动模式自定义范围且 `ae_max_time_ms < 10.0 ms` 时，将 `stAuto.stAntiFlicker.enable` 置为 `false`；恢复默认范围或上限 `>= 10 ms` 时，从启动时缓存的 IQ 原始属性完整还原 `stAntiFlicker`。
- 需要 IQ 确认：
  1. IQ 的 `AecAntiFlicker.Mode` 默认是 `AECV2_ANTIFLICKER_AUTO_MODE` 还是 `NORMAL_MODE`。
  2. 路口存在 LED 信号灯 / 补光屏时，`1/1000s ~ 1/2000s` 短快门可能拍到 LED 频闪条纹（光学物理现象）。是否有推荐快门值（如 `1/500s`、`1/250s`）可规避。

## 4. AE 路由曲线与自定义范围的叠加优先级

- 应用层做法：自动模式自定义范围时下发 `stAdvanced.SetAeRangeEn = true` 与 `stAdvanced.SetLinAeRange`；取消自定义时置回 `false` 并还原 IQ 的 `SetLinAeRange`。
- 需要 IQ 确认：
  1. `LinAeRoute`（`TimeDot` / `GainDot`）在白天亮度区间内是优先压曝光时间还是先压增益。抓拍期望：光线充足时先把增益降到 `1.0x` 再缩快门；转阴时先把快门放到上限再提增益。
  2. 当前 `librkaiq.so` 中 `SetLinAeRange` 对 `LinAeRoute` 是否为硬截断，不会因路线节点设定被绕过。
- 实现注意：硬件边界 `hw_limits` 只在「默认自动范围」状态下从 `queryExpResInfo` 刷新，自定义范围生效后不再覆盖，避免把用户收窄后的范围误当成硬件极限。

## 5. 手动曝光下的 ISP 联动

- 应用层做法：手动模式同时置 `ManualTimeEn`、`ManualGainEn`、`ManualIspDgainEn = true` 且 `IspDGainValue = 1.0f`，防止切换瞬间残留上一次 AE 的 ISP 数字增益。
- 需要 IQ 确认：切到手动后，AWB / DRC / LSC / NR 仍按实际生效曝光与增益自动插值，低增益到中高增益的 ISO 分档过渡平滑，无偏色或亮度突变。

## 6. 抓拍画质优化建议（可选讨论）

1. 强光过曝抑制：确认 IQ 是否开启高光抑制（`OverExp` / `BackLight`），白天白色车牌、浅色头盔优先保字符不溢出。
2. 时域降噪（3DNR / Bayertnr）：曝光已压到 `1 ~ 2 ms` 时，白天低增益档位的时域降噪若过强，快速驶过的电瓶车边缘仍会出现算法拖尾。建议核对 `1x ~ 4x` 档位的运动权重，抓拍场景宜调弱时域降噪或提高运动检测灵敏度。
3. 动态范围与锐化（DRC / Sharp）：逆光路口适度 DRC 提亮阴影中的人脸；锐化不宜过度，避免车牌边缘白边影响 OCR。

---

## 7. 上板实测核对表（2026-12-04 真机实测记录）

| 验证项 | 预期结果 | 实测结果 | 备注 / IQ 调整需求 |
| :--- | :--- | :--- | :--- |
| 当前加载的 IQ 文件路径与版本 | 记录实际 `/etc/iqfiles/*.json` | `/etc/iqfiles/imx586_CAM0_ms41908.json` | `AecFrameRateMode.isFpsFix=0`, `AecAntiFlicker=50Hz AUTO`, `OverExpCtrl=0`, `BackLightCtrl=0` |
| 初始 `LinAeRange` 曝光范围 (ms) | 如 `0.05 ~ 33.00 ms` | `0.087 ~ 30.00 ms` (`probed=yes`) | 50Hz 抗闪烁开启导致 33.33 ms 内上限为 30.00 ms |
| 初始 `LinAeRange` 增益范围 (x) | 如 `1.0 ~ 16.0x` | `1.123 ~ 128.00x`，`isp_dgain=[1.00, 1.00]` | `CISAgainRange=[1.123, 64]`，软件默认最小增益已同步对齐为 `1.123x` |
| 自动模式上限 `2.0 ms`（`[0.10, 2.00] ms`, `[1.20, 16.0]x`） | 回读 `exp_time_ms <= 2.0 ms`，FPS 保持 30 | `2.002 ms` / `16.00x` / `30.0 fps` | `< 10 ms` 自动关闭抗闪烁，短快门精准生效 |
| 自动模式上限 `0.5 ms`（`[0.10, 0.50] ms`, `[1.20, 4.0]x`） | 回读 `exp_time_ms <= 0.5 ms`，无偏色 | `0.500 ms` / `4.00x` / `30.0 fps` | 精准生效（待白天户外强光实拍验色） |
| 自动模式上限 `15.0 ms`（`[0.10, 15.00] ms`, `[1.20, 8.0]x`） | 回读 `total_gain <= 8.0x` | `9.998 ms` / `8.00x` / `30.0 fps` | `>= 10 ms` 恢复 50Hz 抗闪烁，15 ms 被吸附至 10 ms 整倍 |
| 手动 `1.0 ms` + `2.0x` | 回读时间约 `1.0 ms`、增益约 `2.0x`、`isp_dgain == 1.0` | `1.001 ms` / `2.00x` / `isp=1.00` / `30.0 fps` | 精准生效 |
| 手动 `0.25 ms (1/4000s)` + `4.0x` | 回读时间约 `0.25 ms`、增益约 `4.0x`、`isp_dgain == 1.0` | `0.250 ms` / `4.00x` / `isp=1.00` / `capture_fps=30.02` | 精准生效 |
| 恢复默认 | 回到 IQ 原始自动曝光范围与目标亮度，抗闪烁恢复 | `30.004 ms` / `128.00x` / `30.0 fps`，`hw_limits` 保持不变 | 通过 |
| 实拍行驶电瓶车（25 km/h） | 车牌清晰无运动拖影、无 3DNR 鬼影 | 待白天路测 | 结合 IQ 工程师确认 `OverExpCtrl` / `3DNR` |
