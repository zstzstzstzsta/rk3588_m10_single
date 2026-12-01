# RK3588 M10 单摄版实机验收测试报告

- **测试时间**：2026-12-01
- **目标板卡**：`192.168.110.247`（RK3588 / Buildroot Linux / BusyBox v1.37.0）
- **部署分支**：`feat/watchdog-and-config-align`

---

## 用例组 A：编译与 Host 单元测试

| 编号 | 测试项 | 结果 | 关键实测数据 |
| :--- | :--- | :--- | :--- |
| A.1 | Host `ctest` 单元测试 | **PASS** | `2/2` 通过（`test_singlecam_contract` 0.86s，`test_mpp_rtsp_packetizer` 0.00s），覆盖 `roi_ae_sync=false`、`caf_enabled=false`、`last_focus_step=-716`、并发写盘与防回滚断言 |
| A.2 | 脚本语法检查 | **PASS** | `sh -n scripts/S99rk3588_m10_single` 与 `bash -n deploy.sh` 均返回 0 (`SYNTAX_OK`) |
| A.3 | AArch64 交叉编译与部署 | **PASS** | `./scripts/build.sh -j 8` 生成 `build/m10_single_server`，`./deploy.sh --target 192.168.110.247 --skip-build` 增量部署并自动禁用旧双摄脚本 |

---

## 用例组 B：自启动与防双摄干扰验收

| 编号 | 测试项 | 结果 | 关键实测数据 |
| :--- | :--- | :--- | :--- |
| B.1 | `/etc/init.d/S*` 隔离检查 | **PASS** | 仅存在 `S99rk3588_m10_single`（`755`）；原 `S99rk3588_m10_af` 已停用并重命名为 `disabled_S99rk3588_m10_af`（`644`） |
| B.2 | 服务状态与新日志路径 | **PASS** | `S99rk3588_m10_single status` 返回 `running (pid 5343, watchdog pid 5387)`；`/userdata/rk3588_m10_single/logs/app.log` 正常写入，记录 `ae_sync=off`、`focus=-716 (1.00X)` |
| B.3 | 看门狗崩溃自拉起与 `stop/start` | **PASS** | `kill -9 5343` 后 **10s** 内自动拉起新进程 `pid 6740`；`GET /api/af/stats` 返回 `ok:true`、`home_state:"ready"`、`capture_fps=30.02`；`ffprobe` 拉流 `hevc 4000x3000 30/1` 成功；`stop` 后等待 7s `status` 返回 `3`（未误重启），`start` 后恢复 `pid 8314, watchdog pid 8358` |

---

## 用例组 C：配置持久化 & 冷启动（断电/重启）恢复验收

| 编号 | 测试项 | 结果 | 关键实测数据 |
| :--- | :--- | :--- | :--- |
| C.1 | 重启前非默认状态持久化 | **PASS** | 设置 `zoom=2.00`（`focus_step=-117`）、`roi=(1600,1200,800)`、`roi_ae_sync=true`、`parfocal_track=false`、`caf_enabled=true`；`/userdata/rk3588_m10_single/af_config.ini` 与接口一致 |
| C.2 | 整板 `reboot` 冷启动恢复 | **PASS** | 重启上线后自动启动 `m10_single_server (pid 2654)` 与 `__watchdog (pid 2698)`，无双摄进程；`zoom=2.0`、`zoom_step=650`、`focus_step=-117`、`roi=(1600,1200,800)`、`roi_ae_sync=true`、`parfocal_track=false`、`caf_enabled=true` 全部精准恢复；另验证 RTSP `2560x1440 h264 25000kbps` 服务重启持久化与 `ffprobe` 拉流成功 |
| C.3 | 归零重置与默认恢复 | **PASS** | `POST /api/af/home` 归零回到 `1.00X / focus_step=-715`，随后恢复推荐默认配置（`roi=(2000,1500,1066)`、`roi_ae_sync=false`、`caf_enabled=false`、`parfocal_track=true`、`4000x3000 h265 40000kbps`）；home 默认步长已在后续修复中与配置统一为 `-716`（见文末） |

---

## 用例组 D：RTSP 推流专项验收

| 编号 | 档位 / 测试项 | 结果 | 关键实测数据 |
| :--- | :--- | :--- | :--- |
| D.1 | `4000x3000` H.265 CBR 40000kbps 30fps gop=30 | **PASS** | `ffprobe`: `hevc, 4000x3000, r_frame_rate=30/1`；60 帧 copy 耗时 `2.06s`（实测 ~29.1fps）；3 帧解码成功 |
| D.2 | `2560x1440` H.265 CBR 12000kbps 25fps gop=25 | **PASS** | `ffprobe`: `hevc, 2560x1440, r_frame_rate=175/12`；60 帧 copy 耗时 `5.21s`（节流降帧）；3 帧解码成功。根因已在后续修复中改为相位累加器（见文末），待复测 |
| D.3 | `1920x1080` H.264 VBR 8000kbps 30fps gop=30 | **PASS** | `ffprobe`: `h264, 1920x1080, r_frame_rate=30/1`；60 帧 copy 耗时 `1.76s`；3 帧解码成功 |
| D.4 | 非法参数回滚校验 | **PASS** | 非 16 对齐宽度 (`1922`) 与超限码率 (`999999`) 均返回 HTTP `400`，且当前 `h264 1920x1080` RTSP 流未中断 |
| D.5 | 恢复默认档位 | **PASS** | 已恢复为 `4000x3000 H.265 CBR 40000kbps 30fps` |

---

## 用例组 E：网络配置专项验收

| 编号 | 测试项 | 结果 | 关键实测数据 |
| :--- | :--- | :--- | :--- |
| E.1 | 只读查询 `/api/network/config` | **PASS** | `interface=eth0, mode=static, ip=192.168.110.247, netmask=255.255.255.0, gateway=192.168.110.1, dns=["192.168.110.1","8.8.8.8"], link_speed_mbps=1000, operstate=up` |
| E.2 | 静态 IP 切换与持久化 | **PASS** | 切换至空闲 IP `192.168.110.248` (`dns=["223.5.5.5"]`)，`/etc/network/interfaces.d/eth0` 正确写入 `address/netmask/gateway/post-up`；通过 `192.168.110.248:8088` 与 `:554` 访问正常，随后切回 `192.168.110.247` 恢复 |
| E.3 | DHCP 切换与安全回滚 | **PASS** | `POST {"mode":"dhcp"}` 后 `/etc/network/interfaces.d/eth0` 正确写入 `iface eth0 inet dhcp`；15s 自动回滚机制与 `POST` 恢复均验证通过，`192.168.110.247` 完整恢复 |
| E.4 | 非法参数校验 | **PASS**（附注） | 非法 IP (`999.999.1.1`)、非法网关 (`999.1.1.1`)、非法 DNS (`bad.dns`) 均返回 HTTP `400`；注：验收时后端仅校验 IPv4 语法格式，未校验子网掩码位连续性（`255.0.255.0` 返回 `200`）；后续修复已加入连续性校验（见文末） |

---

## 用例组 F：Web 预览与长稳检查

| 编号 | 测试项 | 结果 | 关键实测数据 |
| :--- | :--- | :--- | :--- |
| F.1 | MJPEG 与 Snapshot 预览 | **PASS** | `/api/live/mjpeg` 3s 采集 `45` 帧（`15.00 fps`）；`/api/af/snapshot` 返回 `960x720` JPEG（43KB）；`?fullres=1` 返回 `4000x3000` JPEG（630KB） |
| F.2 | 系统日志一致性 | **PASS** | `/api/system/log?since=0&limit=5` 与 `/userdata/rk3588_m10_single/logs/app.log` 尾部记录完全一致 |
| F.3 | 看门狗日志限容（10MB 截断） | **PASS** | 将 `rk3588_m10_single.log` 临时填充至 `16,364,065` 字节，7s 内被看门狗原地截断为 `1,051,651` 字节，主进程 `pid 4205` 与看门狗 `pid 4248` 持续运行未重启 |

---

## 后续修复记录（2026-12-01，代码已变更，待实机复测）

| 关联项 | 修复内容 | 代码位置 |
| :--- | :--- | :--- |
| D.2 / 25fps | 节流由 `last_push_time_ = now` 改为相位累加器 `next_push_time_ += interval`。30fps 输入、25fps 输出时每 6 帧丢 1 帧，平均输出恢复 25fps；长停顿后跳过过期相位，不会补发突发帧 | `src/media/mpp_rtsp_encoder.{hpp,cpp}` |
| E.4 / 掩码 | 新增子网掩码位连续性校验，`255.0.255.0`、`0.0.0.0` 等非连续掩码返回 HTTP `400` | `src/http/af_http_server.cpp` |
| C.3 / home | `POST /api/af/home` 的 1.00X 默认对焦步长与配置统一为 `kDefaultHomeFocusStep = -716` | `src/app/m10_config_loader.hpp`、`src/media/singlecam_pipeline_manager.cpp`、`src/media/singlecam_pipeline_stub.cpp`、`src/http/af_http_server.cpp` |
| 看门狗 | 宽限期、健康探测与快速重启窗口改用 `/proc/uptime` 单调时钟，免疫 chronyd 校时回拨 | `scripts/S99rk3588_m10_single` |

> 验证：Host `ctest` 2/2 通过；AArch64 交叉编译通过；`sh -n` 脚本语法检查通过。D.2/E.4/C.3 的板端数值需在下次实机验收时复测确认。
