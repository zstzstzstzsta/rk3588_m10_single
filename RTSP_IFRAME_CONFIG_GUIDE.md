# RTSP 大 I 帧风险评估与前端配置告警设计文档

本文档记录 `rk3588_m10_single` 在低帧率 + 高码率场景下出现的大 I 帧突发与播放卡顿成因，并给出后续前端实时估算 I 帧大小、输出配置 Warning 提示的计算模型与实现规范。

---

## 1. 背景与根因分析

### 1.1 实测现象
在保持默认 `4000x3000`、`H.265`、`CBR 40000 kbps`、`GOP = 30`、`slice_split = true (500 KB)` 的前提下，仅将 `rtsp_fps` 降至 `10 fps` 时：
- 低容错接收端（如 UVC 桥接 / 小缓冲客户端）：显示第 1 帧后画面停滞不动。
- 高容错播放器（如 PotPlayer）：显示第 1 帧后卡顿数秒，随后恢复正常播放。
- 实际业务常用档位（`25 fps` / `30 fps`）表现正常。

### 1.2 为什么勾选了“大 I 帧分片 (Slice Split)”仍然会卡顿？
1. **分片只切 NALU，不减少单帧总字节数，也无发包平滑**：
   - `src/media/mpp_rtsp_encoder.cpp` 中 `MPP_ENC_SPLIT_BY_BYTE` 将超过 `500 KB` 的单帧拆为多个 Slice NALU，解决了单 NALU 过大导致的解码器/协议栈超限问题。
   - 但 `MppFrameAssembler` 仍会将同一帧的所有 Slice 拼接为一个完整 Access Unit，并在一次 `rtsp_tx_video()` 调用中瞬间全部推送。
   - 当码率维持 `40 Mbps CBR`、帧率从 `30 fps` 降到 `10 fps` 时，平均每帧体积从 `~167 KB` 暴涨到 **`500 KB/帧`**，单个 I 帧峰值可达 **`1.8 ~ 2.5 MB`**（约 `1300 ~ 1800` 个 RTP 包瞬时突发），极易触发接收端 UDP 缓冲溢出或丢包。
2. **GOP 未随帧率缩短，丢包后的恢复窗口被拉长至 3 秒**：
   - `GOP = 30` 在 `30 fps` 下对应 `1.0 s` 一个关键帧；在 `10 fps` 下拉长至 **`3.0 s`**。
   - 首帧（I 帧）解码后，若紧随其后的大 P 帧发生丢包导致参考链断裂，PotPlayer 需要等待整整一个 GOP（约 3 秒）直到下一个 I 帧到来才恢复；而 UVC / 严格接收端容易直接触发超时停滞。

### 1.3 纯代码优化 vs 配置联动限制的边界
- **物理/算术约束不可被纯代码消除**：在 CBR 模式下，`平均单帧大小 = bitrate_kbps / (8 * fps)` 是守恒关系。只要用户配置了 `40 Mbps CBR @ 10 fps`，无论后端怎么优化编码器，单帧平均都必须消耗 `500 KB`。
- **结论**：必须采用 **“前端实时估算 + 配置 Warning/联动提示”**（主）与 **“后端码控/传输平滑优化”**（辅）相结合的方式，防止用户误配出物理上失衡的参数组合。

---

## 2. 前端 I 帧体积与风险估算模型

### 2.1 输入参数
直接读取 RTSP 配置弹窗（`web/index.html`）或 `/api/rtsp/config` 的当前表单值：

| 参数 | DOM ID | 说明 |
| :--- | :--- | :--- |
| `width`, `height` | `#rtspResolutionSelect` | 分辨率（如 `4000x3000`） |
| `codec` | `#rtspCodecSelect` | `h265` / `h264` |
| `rcMode` | `#rtspRcSelect` | `cbr` / `vbr` |
| `bitrateKbps` | `#rtspBitrateInput` | 目标码率（kbps，`2000 ~ 100000`） |
| `fps` | `#rtspFpsSelect` | 帧率（fps） |
| `gop` | `#rtspGopInput` | I 帧间隔（帧数，`1 ~ 300`） |
| `sliceSplit` | `#rtspSliceSplitChk` | 是否开启大 I 帧分片 |
| `sliceSizeKb` | `#rtspSliceSizeInput` | 分片阈值（KB，`64 ~ 2048`） |

### 2.2 核心估算公式

1. **平均单帧体积（KB）**
   ```text
   avgFrameKB = bitrateKbps / (8 * fps)
   ```

2. **预估 I 帧体积（KB）**
   假设一个 GOP 含 `1` 个 I 帧与 `(gop - 1)` 个 P 帧，I 帧与 P 帧的平均体积比为 `R`（结合本项目 MPP 参数 `qp_ip = 2` 且未强限 `max_i_prop`，工程上建议按典型值 `R_typ = 4.0` 计算常规估算值，按 `R_peak = 5.5` 计算高纹理场景峰值）：
   ```text
   factor(R, gop) = (R * gop) / (gop - 1 + R)
   estIFrameKB    = avgFrameKB * factor(4.0, gop)
   peakIFrameKB   = avgFrameKB * factor(5.5, gop)
   ```
   - 当 `gop = 1`（全 I 帧）时，`factor = 1.0`，退化为 `estIFrameKB = avgFrameKB`。
   - 当 `rcMode === 'vbr'` 时，静态场景实际码率通常会低于目标上限，但高动态/高纹理瞬间仍可达目标码率，因此告警计算按同一公式保守估算，仅在文案中区分 CBR/VBR 风险等级。

3. **GOP 关键帧时间间隔（秒）**
   ```text
   gopSec = gop / fps
   ```

4. **单 I 帧预估 RTP 发包数**
   本工程 `3rd_party/rtsp/lib/librtsp.a` 的 RTP 单包上限为 `1456 B`（有效负载按 `1400 B` 估算）：
   ```text
   estIFrameRtpPkts = ceil((estIFrameKB * 1024) / 1400)
   ```

5. **每像素比特率 BPP（Bits Per Pixel，检测低帧率过饱和码率）**
   ```text
   bpp = (bitrateKbps * 1000) / (width * height * fps)
   ```
   - `H.265` 推荐参考区间：`0.05 ~ 0.15 bpp`（`4000x3000@30fps 40Mbps` 对应 `0.111 bpp`）。
   - `H.264` 推荐参考区间：`0.08 ~ 0.22 bpp`。

6. **预估分片数（开启 `sliceSplit` 时）**
   ```text
   estSlices = sliceSplit ? max(1, ceil(estIFrameKB / sliceSizeKb)) : 1
   ```

### 2.3 典型档位测算对照表（`4000x3000`, `H.265`, `CBR 40000 kbps`, `GOP = 30`）

| FPS | BPP | 平均单帧 | 预估 I 帧（典型 / 峰值） | 单 I 帧 RTP 包数 | GOP 间隔 | 风险等级 |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `30` | `0.111` | `167 KB` | `606 KB` / `796 KB` | `~443` | `1.0 s` | 正常 |
| `25` | `0.133` | `200 KB` | `727 KB` / `955 KB` | `~532` | `1.2 s` | 正常 |
| `20` | `0.167` | `250 KB` | `909 KB` / `1194 KB` | `~665` | `1.5 s` | 关注 |
| `15` | `0.222` | `333 KB` | `1212 KB` / `1592 KB` | `~887` | `2.0 s` | Warning |
| `10` | `0.333` | `500 KB` | `1818 KB` / `2388 KB` | `~1330` | `3.0 s` | High Warning |

---

## 3. 前端配置 Warning 规则设计

### 3.1 交互原则
- **实时预览，软告警不硬阻断**：修改表单任一字段时实时更新预估摘要与告警列表；仍允许点击“应用并重启推流”，避免影响工程调试。
- **给出可执行建议**：每条 Warning 尽量附带明确的推荐值（如建议码率上限、建议 GOP 数值），后续可扩展“一键填入推荐值”按钮。

### 3.2 告警分级与触发条件

| 级别 | 规则 ID | 触发条件 | 提示文案建议 |
| :--- | :--- | :--- | :--- |
| `danger` | `IFRAME_EXTREME` | `estIFrameKB >= 1536` 或 `avgFrameKB >= 400` | 预估单 I 帧约 `{estIFrameKB} KB`（单帧均值 `{avgFrameKB} KB`），瞬时突发极大，UVC 或低缓冲客户端可能出现首帧卡死/长停顿；建议提高帧率或按比例下调码率（推荐 `<= {recBitrate} kbps`）。 |
| `danger` | `LOW_FPS_LONG_GOP` | `fps < 15 && gopSec >= 2.5` | 当前帧率较低且关键帧间隔达 `{gopSec} s`，丢包后画面恢复耗时较长；建议将 GOP 调整为 `{fps}` ~ `{fps * 2}`。 |
| `warn` | `IFRAME_LARGE` | `1024 <= estIFrameKB < 1536` 或 `estIFrameRtpPkts >= 750` | 预估单 I 帧约 `{estIFrameKB} KB`（约 `{estIFrameRtpPkts}` 个 RTP 包），建议使用 RTSP over TCP 拉流，或适当降低码率 / 切换 VBR。 |
| `warn` | `CBR_OVERSATURATED` | `rcMode === 'cbr'` 且 `(codec === 'h265' ? bpp > 0.20 : bpp > 0.30)` | 当前分辨率与帧率下 CBR 码率偏高（`{bpp} bpp`），静态帧也会占用较大体积；建议下调码率至 `<= {recBitrate} kbps` 或切换为 VBR。 |
| `warn` | `GOP_TOO_LONG` | `gopSec > 2.0`（未命中 `LOW_FPS_LONG_GOP` 时） | 关键帧间隔为 `{gopSec} s`（超过 2 秒），首帧出图和丢包恢复会偏慢，建议将 GOP 设为 `{fps}`（1 秒）或 `{fps * 2}`（2 秒）。 |
| `warn` | `SLICE_SPLIT_OFF` | `!sliceSplit && estIFrameKB >= 512` | 预估 I 帧超过 `512 KB` 且未开启大 I 帧分片，建议勾选“大 I 帧分片 (Slice Split)”以降低单 NALU 超限风险。 |
| `warn` | `SLICE_SIZE_LARGE` | `sliceSplit && sliceSizeKb > 512 && estIFrameKB >= 800` | 当前分片大小设为 `{sliceSizeKb} KB`，大 I 帧场景建议保持在 `256 ~ 500 KB`。 |

其中 `recBitrate`（推荐码率上限，向下取整到 1000 kbps 步进）可按目标安全 BPP 反推：
```text
safeBpp    = (codec === 'h265') ? 0.14 : 0.20
recBitrate = clamp(Math.floor((width * height * fps * safeBpp) / 1000000) * 1000, 2000, 100000)
```
例如 `4000x3000 H.265`：
- `30 fps` -> 推荐码率参考 `~50000 kbps`（当前默认 `40000 kbps` 处于安全区间）
- `25 fps` -> 推荐码率参考 `~42000 kbps`
- `15 fps` -> 推荐码率参考 `~25000 kbps`
- `10 fps` -> 推荐码率参考 `~16000 kbps`（此时 `avgFrameKB = 200 KB`，`estIFrameKB ≈ 727 KB`，与 25fps@40Mbps 相当）

---

## 4. 前端落地接入参考

### 4.1 独立纯计算模块（建议路径：`web/js/rtsp_estimator.js`）
建议将估算与校验封装为无 DOM 依赖的纯函数，便于复用与 Node 单元测试（参考 `tests/unit/test_stream_viewer_roi.mjs`）：

```javascript
export function estimateRtspConfig(cfg) {
    const width = Math.max(640, Number(cfg.rtsp_width) || 4000);
    const height = Math.max(480, Number(cfg.rtsp_height) || 3000);
    const codec = (cfg.rtsp_codec || 'h265').toLowerCase();
    const rcMode = (cfg.rtsp_rc_mode || 'cbr').toLowerCase();
    const bitrateKbps = Math.max(2000, Number(cfg.rtsp_bitrate_kbps) || 40000);
    const fps = Math.max(1, Number(cfg.rtsp_fps) || 30);
    const gop = Math.max(1, Number(cfg.rtsp_gop) || 30);
    const sliceSplit = Boolean(cfg.rtsp_slice_split);
    const sliceSizeKb = Math.max(64, Number(cfg.rtsp_slice_size_kb) || 500);

    const avgFrameKB = bitrateKbps / (8 * fps);
    const factorTyp = (4.0 * gop) / (gop - 1 + 4.0);
    const factorPeak = (5.5 * gop) / (gop - 1 + 5.5);
    const estIFrameKB = avgFrameKB * factorTyp;
    const peakIFrameKB = avgFrameKB * factorPeak;
    const gopSec = gop / fps;
    const estIFrameRtpPkts = Math.ceil((estIFrameKB * 1024) / 1400);
    const estSlices = sliceSplit ? Math.max(1, Math.ceil(estIFrameKB / sliceSizeKb)) : 1;
    const bpp = (bitrateKbps * 1000) / (width * height * fps);

    const safeBpp = codec === 'h265' ? 0.14 : 0.20;
    const recBitrateKbps = Math.min(
        100000,
        Math.max(2000, Math.floor((width * height * fps * safeBpp) / 1000000) * 1000)
    );

    const warnings = [];
    if (estIFrameKB >= 1536 || avgFrameKB >= 400) {
        warnings.push({
            level: 'danger',
            code: 'IFRAME_EXTREME',
            message: `预估 I 帧约 ${Math.round(estIFrameKB)} KB（单帧均值 ${Math.round(avgFrameKB)} KB），突发过大易导致 UVC/低缓冲端停滞，建议提高帧率或将码率降至 <= ${recBitrateKbps} kbps`
        });
    } else if (estIFrameKB >= 1024 || estIFrameRtpPkts >= 750) {
        warnings.push({
            level: 'warn',
            code: 'IFRAME_LARGE',
            message: `预估 I 帧约 ${Math.round(estIFrameKB)} KB（约 ${estIFrameRtpPkts} RTP 包），建议拉流端优先使用 RTSP over TCP，或切换 VBR / 适当降码率`
        });
    }

    if (rcMode === 'cbr' && (codec === 'h265' ? bpp > 0.20 : bpp > 0.30)) {
        warnings.push({
            level: 'warn',
            code: 'CBR_OVERSATURATED',
            message: `当前 CBR 码率相对分辨率与帧率偏高（${bpp.toFixed(3)} bpp），建议下调至 <= ${recBitrateKbps} kbps 或切换 VBR`
        });
    }

    if (fps < 15 && gopSec >= 2.5) {
        warnings.push({
            level: 'danger',
            code: 'LOW_FPS_LONG_GOP',
            message: `低帧率下关键帧间隔达 ${gopSec.toFixed(1)}s，丢包恢复较慢，建议将 GOP 设为 ${fps} ~ ${fps * 2}`
        });
    } else if (gopSec > 2.0) {
        warnings.push({
            level: 'warn',
            code: 'GOP_TOO_LONG',
            message: `关键帧间隔 ${gopSec.toFixed(1)}s 偏长，建议将 GOP 设为 ${fps}（1s）或 ${fps * 2}（2s）`
        });
    }

    if (!sliceSplit && estIFrameKB >= 512) {
        warnings.push({
            level: 'warn',
            code: 'SLICE_SPLIT_OFF',
            message: '预估 I 帧超过 512 KB 且未开启分片，建议勾选“大 I 帧分片”'
        });
    } else if (sliceSplit && sliceSizeKb > 512 && estIFrameKB >= 800) {
        warnings.push({
            level: 'warn',
            code: 'SLICE_SIZE_LARGE',
            message: `分片大小 ${sliceSizeKb} KB 偏大，大 I 帧场景建议设置在 256 ~ 500 KB`
        });
    }

    return {
        avgFrameKB,
        estIFrameKB,
        peakIFrameKB,
        gopSec,
        estIFrameRtpPkts,
        estSlices,
        bpp,
        recBitrateKbps,
        warnings
    };
}
```

### 4.2 页面挂载点建议
1. **`web/index.html`**：在 `#rtspModalMsg` 上方新增一个只读估算卡片区域（如 `#rtspEstimatePanel`）：
   - 第一行常驻展示实时估算指标：`预估单帧均值 / 预估 I 帧（典型~峰值）/ RTP 包数 / I 帧间隔`。
   - 下方按 `warnings` 列表渲染黄色（`warn`）或橙红色（`danger`）提示条。
2. **`web/js/main.js`**：
   - 在 `openRtspModal()` 回填完配置后调用一次 `updateRtspEstimate()`。
   - 为 `#rtspResolutionSelect`、`#rtspCodecSelect`、`#rtspRcSelect`、`#rtspBitrateInput`、`#rtspFpsSelect`、`#rtspGopInput`、`#rtspSliceSplitChk`、`#rtspSliceSizeInput` 及 `.btn-bitrate` 快捷按钮绑定 `input` / `change` / `click` 监听，实时刷新估算面板。

---

## 5. 后续后端可选增强项（备忘）

如后续客户现场确实有低帧率高画质或弱网长稳需求，可在后端 `src/media/mpp_rtsp_encoder.cpp` 叠加以下优化（与前端 Warning 互补）：

1. **限制 MPP I/P 帧码率比例**：在 `initEncoder()` 中配置 `rc:max_i_prop` / `rc:min_i_prop`（如 `10 ~ 25` 或按实机标定），从硬件码控侧直接压平 I 帧尖峰。
2. **RTP 发包平滑（Pacing）**：将单个大帧的 RTP 分包按微秒级节奏分批发出，避免单帧上千个 UDP 包瞬间冲击网卡与对端接收队列（需评估 `librtsp.a` 替换或自研发送调度）。
3. **新客户端接入触发 Force IDR**：在客户端 `PLAY` 时调用 `MPP_ENC_SET_IDR_FRAME`，缩短拉流首帧等待时间。
4. **实测 I 帧统计回传**：在 `MppRtspEncoder::encodeWorkerThread()` 中统计最近 5 秒的实际 `max_idr_kb` / `avg_frame_kb` 并通过 `/api/rtsp/config` 返回，方便前端直接对照实测值校验估算模型。
