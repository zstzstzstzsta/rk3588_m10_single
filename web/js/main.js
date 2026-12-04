(function () {
    window.__M10_MAIN_LOADED = true;
    const { state, elements, addLog, appendSystemLogEntry, streamViewer } = window.M10AF;

    async function postJson(url, payload) {
        const resp = await fetch(url, {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify(payload || {})
        });
        return { ok: resp.ok, status: resp.status, data: await resp.json().catch(() => ({})) };
    }

    function setModalMsg(el, msg, isErr) {
        if (!el) return;
        el.textContent = msg || '';
        el.classList.remove('err', 'ok');
        if (msg) el.classList.add(isErr ? 'err' : 'ok');
    }

    let zoomTargetLock = null;

    async function setOpticalZoom(mag) {
        const z = Math.max(state.minZoom, Math.min(state.maxZoom, Number(mag) || 1.0));
        zoomTargetLock = { target: z, until: Date.now() + 2500 };
        if (elements.zoomSlider) elements.zoomSlider.value = z.toFixed(2);
        if (elements.zoomSliderVal) elements.zoomSliderVal.innerText = `${z.toFixed(2)}X`;
        const res = await postJson('/api/af/zoom', { zoom: z });
        if (!res.ok) {
            zoomTargetLock = null;
            addLog('ZOOM_ERR', state.currentStep, state.liveFv, res.data.error || `HTTP ${res.status}`);
        }
    }

    let initialRoiSynced = false;
    let initialFocusSynced = false;
    let configSynced = false;
    let statsSynced = false;
    let pollFailures = 0;
    let wasDisconnected = false;

    function showBootOverlay(msg) {
        const overlay = document.getElementById('bootLoadingOverlay');
        const txt = document.getElementById('bootLoadingText');
        if (txt && msg) txt.textContent = msg;
        if (overlay) overlay.classList.remove('hidden');
    }

    function maybeHideBootOverlay() {
        if (!configSynced || !statsSynced) return;
        const overlay = document.getElementById('bootLoadingOverlay');
        if (overlay) overlay.classList.add('hidden');
    }

    async function syncAfConfig() {
        try {
            const resp = await fetch('/api/af/config');
            if (!resp.ok) return false;
            const cfg = await resp.json();
            if (cfg.min_focus_step != null && cfg.max_focus_step != null) {
                if (elements.absFocusLabel) {
                    elements.absFocusLabel.textContent = `绝对步数 (${cfg.min_focus_step}~${cfg.max_focus_step}):`;
                }
                if (elements.absFocusInput) {
                    elements.absFocusInput.min = String(cfg.min_focus_step);
                    elements.absFocusInput.max = String(cfg.max_focus_step);
                }
            }
            if (elements.chkRoiAeSync && cfg.roi_ae_sync != null) {
                elements.chkRoiAeSync.checked = Boolean(cfg.roi_ae_sync);
            }
            configSynced = true;
            maybeHideBootOverlay();
            return true;
        } catch (_) {
            return false;
        }
    }

    let statsPolling = false;
    let configRetryTimer = null;

    async function pollStats() {
        if (statsPolling) return;
        statsPolling = true;
        const ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
        const timer = ctrl ? setTimeout(() => ctrl.abort(), 1500) : null;
        try {
            const resp = await fetch('/api/af/stats', ctrl ? { signal: ctrl.signal } : undefined);
            if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
            const d = await resp.json();
            pollFailures = 0;
            if (wasDisconnected) {
                wasDisconnected = false;
                lastLogId = 0;
                initialRoiSynced = false;
                initialFocusSynced = false;
                pollSystemLogs();
                if (elements.liveStream) {
                    elements.liveStream.src = `/api/live/mjpeg?t=${Date.now()}`;
                }
                ensureInitialConfig();
            }
            state.frameW = d.frame_w || 4000;
            state.frameH = d.frame_h || 3000;
            if (!initialRoiSynced && d.roi_cx != null && d.roi_cy != null && d.roi_size != null) {
                state.roiCx = d.roi_cx;
                state.roiCy = d.roi_cy;
                state.roiSize = d.roi_size;
                if (elements.roiSizeInput && document.activeElement !== elements.roiSizeInput) {
                    elements.roiSizeInput.value = String(d.roi_size);
                }
                initialRoiSynced = true;
            }
            state.zoomMag = d.zoom || 1.00;
            state.minZoom = d.min_zoom || 1.00;
            state.maxZoom = d.max_zoom || 3.24;
            state.currentStep = (d.focus_step != null) ? d.focus_step : state.currentStep;
            if (!initialFocusSynced && d.focus_step != null) {
                if (elements.absFocusInput && document.activeElement !== elements.absFocusInput) {
                    elements.absFocusInput.value = String(d.focus_step);
                }
                initialFocusSynced = true;
            }
            state.liveFv = (d.fv != null) ? d.fv : 0.0;
            state.afState = d.af_state || 'idle';
            state.cafState = d.caf_state || 'OFF';
            state.homeState = d.home_state || 'idle';

            if (elements.valFrameSize) elements.valFrameSize.innerText = `${state.frameW}×${state.frameH}`;
            if (elements.valZoom) elements.valZoom.innerText = `${Number(state.zoomMag).toFixed(2)}X`;
            if (elements.valFocusStep) elements.valFocusStep.innerText = String(state.currentStep);
            if (elements.valFv) elements.valFv.innerText = Number(state.liveFv).toFixed(2);
            state.expMode = d.exp_mode || 'auto';
            state.expTimeMs = Number(d.exp_time_ms) || 0;
            state.expGain = (d.exp_gain != null) ? Number(d.exp_gain) : 1.0;
            if (elements.valExposure) {
                elements.valExposure.innerText = formatExposureText(state.expMode, state.expTimeMs, state.expGain);
            }
            if (elements.valRtspUrl) elements.valRtspUrl.innerText = d.rtsp_url || '--';

            if (elements.badgeHome) elements.badgeHome.innerText = state.homeState;
            if (elements.badgeAf) elements.badgeAf.innerText = state.afState;
            if (elements.badgeCaf) elements.badgeCaf.innerText = state.cafState;

            if (elements.chkCaf) elements.chkCaf.checked = Boolean(d.caf_enabled);
            if (elements.chkParfocalTrack) elements.chkParfocalTrack.checked = Boolean(d.parfocal_track);

            if (zoomTargetLock) {
                if (Math.abs(Number(state.zoomMag) - zoomTargetLock.target) < 0.02 || Date.now() > zoomTargetLock.until) {
                    zoomTargetLock = null;
                }
            }
            if (document.activeElement !== elements.zoomSlider && !zoomTargetLock && elements.zoomSlider) {
                elements.zoomSlider.value = Number(state.zoomMag).toFixed(2);
                if (elements.zoomSliderVal) elements.zoomSliderVal.innerText = `${Number(state.zoomMag).toFixed(2)}X`;
            }
            streamViewer.drawRoiOverlay();
            if (!statsSynced) {
                statsSynced = true;
                maybeHideBootOverlay();
            }
        } catch (_) {
            pollFailures += 1;
            if (pollFailures >= 3 && !wasDisconnected) {
                wasDisconnected = true;
                statsSynced = false;
                configSynced = false;
                showBootOverlay('设备连接已断开，正在等待重连...');
            }
        } finally {
            if (timer) clearTimeout(timer);
            statsPolling = false;
        }
    }

    if (elements.zoomSlider) {
        elements.zoomSlider.addEventListener('input', (e) => {
            if (elements.zoomSliderVal) elements.zoomSliderVal.innerText = `${Number(e.target.value).toFixed(2)}X`;
        });
        elements.zoomSlider.addEventListener('change', (e) => setOpticalZoom(e.target.value));
    }

    document.querySelectorAll('.btn-preset').forEach((btn) => {
        btn.addEventListener('click', () => setOpticalZoom(btn.dataset.zoom));
    });

    document.querySelectorAll('.btn-step').forEach((btn) => {
        btn.addEventListener('click', async () => {
            const delta = Number(btn.dataset.delta || 0);
            const res = await postJson('/api/af/step', { delta });
            if (!res.ok) addLog('STEP_ERR', state.currentStep, state.liveFv, res.data.msg || `HTTP ${res.status}`);
        });
    });

    if (elements.btnTriggerAf) {
        elements.btnTriggerAf.addEventListener('click', () => postJson('/api/af/trigger', {}));
    }
    if (elements.btnAbortAf) {
        elements.btnAbortAf.addEventListener('click', () => postJson('/api/af/abort', {}));
    }
    if (elements.btnHome) {
        elements.btnHome.addEventListener('click', () => postJson('/api/af/home', {}));
    }
    if (elements.chkParfocalTrack) {
        elements.chkParfocalTrack.addEventListener('change', (e) => {
            postJson('/api/af/track', { enabled: e.target.checked });
        });
    }
    if (elements.chkCaf) {
        elements.chkCaf.addEventListener('change', (e) => {
            postJson('/api/af/caf/enable', { enabled: e.target.checked });
        });
    }
    if (elements.btnApplyBacklash) {
        elements.btnApplyBacklash.addEventListener('click', () => {
            const steps = Number(elements.backlashInput ? elements.backlashInput.value : 0);
            postJson('/api/af/backlash', { steps });
        });
    }
    if (elements.btnToggleGrid) {
        elements.btnToggleGrid.addEventListener('click', () => {
            state.showGrid = !state.showGrid;
            streamViewer.drawRoiOverlay();
        });
    }
    if (elements.btnApplyRoiSize) {
        elements.btnApplyRoiSize.addEventListener('click', () => {
            const size = Number(elements.roiSizeInput ? elements.roiSizeInput.value : 512);
            streamViewer.sendRoiUpdate(state.roiCx, state.roiCy, size);
        });
    }
    if (elements.btnCenterRoi) {
        elements.btnCenterRoi.addEventListener('click', () => {
            const fw = state.frameW || 4000;
            const fh = state.frameH || 3000;
            streamViewer.sendRoiUpdate(Math.round(fw / 2), Math.round(fh / 2), state.roiSize);
        });
    }
    if (elements.btnSnapshot) {
        elements.btnSnapshot.addEventListener('click', () => {
            window.open('/api/af/snapshot', '_blank');
        });
    }
    if (elements.btnSnapshotFull) {
        elements.btnSnapshotFull.addEventListener('click', () => {
            window.open('/api/af/snapshot?fullres=1', '_blank');
        });
    }

    async function moveFocusAbsolute() {
        if (!elements.absFocusInput) return;
        const step = Number(elements.absFocusInput.value);
        if (!Number.isFinite(step)) {
            addLog('MOVETO_ERR', state.currentStep, state.liveFv, '请输入有效步数');
            return;
        }
        const res = await postJson('/api/af/moveto', { step: Math.round(step) });
        if (!res.ok) {
            addLog('MOVETO_ERR', state.currentStep, state.liveFv, res.data.msg || `HTTP ${res.status}`);
        }
    }
    if (elements.btnMoveFocusAbs) {
        elements.btnMoveFocusAbs.addEventListener('click', moveFocusAbsolute);
    }
    if (elements.absFocusInput) {
        elements.absFocusInput.addEventListener('keydown', (e) => {
            if (e.key === 'Enter') {
                e.preventDefault();
                moveFocusAbsolute();
            }
        });
    }

    if (elements.chkRoiAeSync) {
        elements.chkRoiAeSync.addEventListener('change', async (e) => {
            const enabled = Boolean(e.target.checked);
            const res = await postJson('/api/af/config', { roi_ae_sync: enabled });
            if (!res.ok) {
                addLog('ROI_AE_ERR', state.currentStep, state.liveFv, res.data.msg || `HTTP ${res.status}`);
            }
        });
    }

    if (elements.btnClearLog) {
        elements.btnClearLog.addEventListener('click', () => {
            if (elements.logBox) elements.logBox.innerHTML = '';
        });
    }

    // --- System Log Polling ---
    let lastLogId = 0;
    async function pollSystemLogs() {
        try {
            const resp = await fetch(`/api/system/log?since=${lastLogId}&limit=100`);
            if (!resp.ok) return;
            const d = await resp.json();
            if (d.latest_id != null && d.latest_id < lastLogId) {
                lastLogId = 0;
            }
            if (Array.isArray(d.lines)) {
                for (const entry of d.lines) {
                    appendSystemLogEntry(entry);
                    if (entry.id != null && entry.id > lastLogId) {
                        lastLogId = entry.id;
                    }
                }
            }
            if (d.latest_id != null && d.latest_id > lastLogId) {
                lastLogId = d.latest_id;
            }
        } catch (_) {}
    }

    // --- Network Config Modal ---
    function updateNetInputsDisabled() {
        const checked = document.querySelector('input[name="netMode"]:checked');
        const isDhcp = checked && checked.value === 'dhcp';
        for (const el of [elements.netIpInput, elements.netMaskInput, elements.netGwInput, elements.netDns1Input, elements.netDns2Input]) {
            if (el) el.disabled = isDhcp;
        }
    }

    document.querySelectorAll('input[name="netMode"]').forEach((r) => {
        r.addEventListener('change', updateNetInputsDisabled);
    });

    async function openNetModal() {
        if (!elements.netConfigModal) return;
        setModalMsg(elements.netModalMsg, '正在读取网卡配置...', false);
        elements.netConfigModal.classList.remove('hidden');
        try {
            const resp = await fetch('/api/network/config');
            const d = await resp.json();
            if (!resp.ok) {
                setModalMsg(elements.netModalMsg, d.msg || '读取失败', true);
                return;
            }
            const speedTxt = d.link_speed_mbps ? `${d.link_speed_mbps} Mbps` : '--';
            if (elements.netLinkInfo) {
                elements.netLinkInfo.textContent = `${d.interface || 'eth0'} · ${d.operstate || 'unknown'} · ${speedTxt}`;
            }
            const modeVal = (d.mode === 'dhcp') ? 'dhcp' : 'static';
            const radio = document.querySelector(`input[name="netMode"][value="${modeVal}"]`);
            if (radio) radio.checked = true;
            if (elements.netIpInput) elements.netIpInput.value = d.ip || '';
            if (elements.netMaskInput) elements.netMaskInput.value = d.netmask || '255.255.255.0';
            if (elements.netGwInput) elements.netGwInput.value = d.gateway || '';
            const dnsList = Array.isArray(d.dns) ? d.dns : [];
            if (elements.netDns1Input) elements.netDns1Input.value = dnsList[0] || '';
            if (elements.netDns2Input) elements.netDns2Input.value = dnsList[1] || '';
            updateNetInputsDisabled();
            setModalMsg(elements.netModalMsg, '', false);
        } catch (err) {
            setModalMsg(elements.netModalMsg, `读取失败: ${err.message}`, true);
        }
    }

    function closeNetModal() {
        if (elements.netConfigModal) elements.netConfigModal.classList.add('hidden');
    }

    if (elements.btnOpenNetModal) elements.btnOpenNetModal.addEventListener('click', openNetModal);
    if (elements.btnCloseNetModal) elements.btnCloseNetModal.addEventListener('click', closeNetModal);
    if (elements.btnCancelNetModal) elements.btnCancelNetModal.addEventListener('click', closeNetModal);

    if (elements.btnApplyNetConfig) {
        elements.btnApplyNetConfig.addEventListener('click', async () => {
            const checked = document.querySelector('input[name="netMode"]:checked');
            const mode = checked ? checked.value : 'static';
            const ip = elements.netIpInput ? elements.netIpInput.value.trim() : '';
            const netmask = elements.netMaskInput ? elements.netMaskInput.value.trim() : '';
            const gateway = elements.netGwInput ? elements.netGwInput.value.trim() : '';
            const dns1 = elements.netDns1Input ? elements.netDns1Input.value.trim() : '';
            const dns2 = elements.netDns2Input ? elements.netDns2Input.value.trim() : '';
            const dns = [dns1, dns2].filter(Boolean);

            const confirmText = mode === 'dhcp'
                ? '确认切换为 DHCP 自动获取 IP？当前连接可能会暂时中断。'
                : `确认将 eth0 静态 IP 应用为 ${ip} / ${netmask} (网关: ${gateway || '无'})？`;
            if (!window.confirm(confirmText)) return;

            setModalMsg(elements.netModalMsg, '正在应用网络设置...', false);
            const payload = mode === 'dhcp'
                ? { mode: 'dhcp' }
                : { mode: 'static', ip, netmask, gateway, dns };
            const res = await postJson('/api/network/config', payload);
            if (!res.ok) {
                setModalMsg(elements.netModalMsg, res.data.msg || `HTTP ${res.status}`, true);
                return;
            }
            closeNetModal();
            if (mode === 'static' && ip) {
                if (elements.netRedirectOverlay) {
                    const port = window.location.port ? `:${window.location.port}` : '';
                    const targetUrl = `http://${ip}${port}/`;
                    if (elements.netRedirectMsg) {
                        elements.netRedirectMsg.textContent = `即将自动跳转至 ${targetUrl}`;
                    }
                    elements.netRedirectOverlay.classList.remove('hidden');
                    let sec = 5;
                    if (elements.netRedirectCountdown) elements.netRedirectCountdown.textContent = `${sec}s`;
                    const timer = setInterval(() => {
                        sec -= 1;
                        if (elements.netRedirectCountdown) elements.netRedirectCountdown.textContent = `${Math.max(0, sec)}s`;
                        if (sec <= 0) {
                            clearInterval(timer);
                            window.location.href = targetUrl;
                        }
                    }, 1000);
                }
            }
        });
    }

    // --- Exposure Config Modal ---
    function formatShutter(ms) {
        const v = Number(ms);
        if (!Number.isFinite(v) || v <= 0) return '--';
        const denom = Math.round(1000 / v);
        if (denom >= 1) return `1/${denom}s`;
        return `${v.toFixed(2)}ms`;
    }

    function formatExposureText(mode, timeMs, gain) {
        const modeText = (mode === 'manual') ? '手动' : '自动';
        const t = Number(timeMs) || 0;
        const g = Number(gain) || 1.0;
        if (t <= 0) return `${modeText} --`;
        return `${modeText} ${t.toFixed(2)}ms (${formatShutter(t)}) G:${g.toFixed(1)}x`;
    }

    let exposureRefreshTimer = null;
    let exposureHwLimits = null;

    function exposureModeValue() {
        const checked = document.querySelector('input[name="expMode"]:checked');
        return checked ? checked.value : 'auto';
    }

    function updateExposurePanels() {
        const manual = exposureModeValue() === 'manual';
        if (elements.exposureAutoPanel) elements.exposureAutoPanel.classList.toggle('hidden', manual);
        if (elements.exposureManualPanel) elements.exposureManualPanel.classList.toggle('hidden', !manual);
    }

    function updateAeInputsDisabled() {
        const custom = Boolean(elements.chkAeRangeCustom && elements.chkAeRangeCustom.checked);
        for (const el of [elements.aeMinTimeInput, elements.aeMaxTimeInput, elements.aeMinGainInput, elements.aeMaxGainInput]) {
            if (el) el.disabled = !custom;
        }
    }

    function updateExposureHints() {
        if (elements.aeShutterHint && elements.aeMaxTimeInput) {
            const ms = Number(elements.aeMaxTimeInput.value);
            elements.aeShutterHint.textContent = `上限等效快门 ${formatShutter(ms)}`;
        }
        if (elements.manualShutterHint && elements.manualTimeInput) {
            const ms = Number(elements.manualTimeInput.value);
            elements.manualShutterHint.textContent = `等效快门 ${formatShutter(ms)}`;
        }
    }

    function syncManualInputs(source) {
        if (source === 'slider') {
            const ms = elements.manualTimeSlider ? elements.manualTimeSlider.value : '';
            if (elements.manualTimeInput) elements.manualTimeInput.value = Number(ms).toFixed(2);
            if (elements.manualTimeVal) elements.manualTimeVal.textContent = Number(ms).toFixed(2);
            updateExposureHints();
            return;
        }
        // Typing path: never rewrite the field, otherwise "0." or a partially
        // deleted value is instantly reformatted and the caret jumps.
        const raw = elements.manualTimeInput ? String(elements.manualTimeInput.value).trim() : '';
        if (raw !== '' && Number.isFinite(Number(raw))) {
            if (elements.manualTimeSlider) elements.manualTimeSlider.value = raw;
            if (elements.manualTimeVal) elements.manualTimeVal.textContent = Number(raw).toFixed(2);
        }
        updateExposureHints();
    }

    function commitManualTimeInput() {
        if (!elements.manualTimeInput) return;
        const raw = String(elements.manualTimeInput.value).trim();
        if (raw === '' || !Number.isFinite(Number(raw))) return;
        let v = Number(raw);
        if (elements.manualTimeSlider) {
            elements.manualTimeSlider.value = raw;
            const clamped = Number(elements.manualTimeSlider.value);
            if (Number.isFinite(clamped)) v = clamped;
        }
        elements.manualTimeInput.value = v.toFixed(2);
        if (elements.manualTimeVal) elements.manualTimeVal.textContent = v.toFixed(2);
        updateExposureHints();
    }

    function formatGainInput(v) {
        const n = Number(v);
        if (!Number.isFinite(n)) return '1.123';
        const s3 = n.toFixed(3);
        return s3.endsWith('0') ? n.toFixed(2) : s3;
    }

    function syncManualGain(source) {
        if (source === 'slider') {
            const g = elements.manualGainSlider ? elements.manualGainSlider.value : '';
            const formatted = formatGainInput(g);
            if (elements.manualGainInput) elements.manualGainInput.value = formatted;
            if (elements.manualGainVal) elements.manualGainVal.textContent = formatted;
            return;
        }
        const raw = elements.manualGainInput ? String(elements.manualGainInput.value).trim() : '';
        if (raw !== '' && Number.isFinite(Number(raw))) {
            if (elements.manualGainSlider) elements.manualGainSlider.value = raw;
            if (elements.manualGainVal) elements.manualGainVal.textContent = formatGainInput(raw);
        }
    }

    function commitManualGainInput() {
        if (!elements.manualGainInput) return;
        const raw = String(elements.manualGainInput.value).trim();
        if (raw === '' || !Number.isFinite(Number(raw))) return;
        const limits = exposureHwLimits || {};
        const minG = Number(limits.min_gain) || 1.123;
        const maxG = Math.max(minG, Number(limits.max_gain) || 128);
        const v = Math.min(Math.max(Number(raw), minG), maxG);
        if (elements.manualGainSlider) {
            elements.manualGainSlider.value = String(v);
        }
        const formatted = formatGainInput(v);
        elements.manualGainInput.value = formatted;
        if (elements.manualGainVal) elements.manualGainVal.textContent = formatted;
    }

    function applyExposureLimitsToInputs(limits) {
        if (!limits) return;
        const minTime = Number(limits.min_time_ms) || 0.05;
        const maxTime = Math.min(33, Number(limits.max_time_ms) || 33);
        const minGain = Number(limits.min_gain) || 1.123;
        const maxGain = Number(limits.max_gain) || 128;
        for (const el of [elements.aeMinTimeInput, elements.aeMaxTimeInput, elements.manualTimeInput]) {
            if (!el) continue;
            el.min = String(minTime);
            el.max = String(maxTime);
        }
        if (elements.manualTimeSlider) {
            elements.manualTimeSlider.min = String(minTime);
            elements.manualTimeSlider.max = String(maxTime);
        }
        for (const el of [elements.aeMinGainInput, elements.aeMaxGainInput, elements.manualGainInput]) {
            if (!el) continue;
            el.min = String(minGain);
            el.max = String(maxGain);
        }
        if (elements.manualGainSlider) {
            elements.manualGainSlider.min = String(minGain);
            elements.manualGainSlider.max = String(maxGain);
        }
    }

    function fillExposureForm(d) {
        const manual = (d.mode === 'manual');
        const radio = document.querySelector(`input[name="expMode"][value="${manual ? 'manual' : 'auto'}"]`);
        if (radio) radio.checked = true;
        if (elements.chkAeRangeCustom) elements.chkAeRangeCustom.checked = Boolean(d.ae_range_custom);

        const limits = d.hw_limits || exposureHwLimits || {};
        const minT = Number(limits.min_time_ms) || 0.05;
        const maxT = Math.max(minT, Math.min(33, Number(limits.max_time_ms) || 33));
        const minG = Number(limits.min_gain) || 1.123;
        const maxG = Math.max(minG, Number(limits.max_gain) || 128);
        const clamp = (v, lo, hi) => Math.min(Math.max(Number(v), lo), hi);

        const aeMinT = clamp(d.ae_min_time_ms, minT, maxT);
        const aeMaxT = Math.max(aeMinT, clamp(d.ae_max_time_ms, minT, maxT));
        const aeMinG = clamp(d.ae_min_gain, minG, maxG);
        const aeMaxG = Math.max(aeMinG, clamp(d.ae_max_gain, minG, maxG));
        const manT = clamp(d.manual_time_ms, minT, maxT);
        const manG = clamp(d.manual_gain, minG, maxG);

        if (elements.aeMinTimeInput) elements.aeMinTimeInput.value = aeMinT.toFixed(2);
        if (elements.aeMaxTimeInput) elements.aeMaxTimeInput.value = aeMaxT.toFixed(2);
        if (elements.aeMinGainInput) elements.aeMinGainInput.value = formatGainInput(aeMinG);
        if (elements.aeMaxGainInput) elements.aeMaxGainInput.value = formatGainInput(aeMaxG);
        if (elements.manualTimeSlider) elements.manualTimeSlider.value = String(manT);
        if (elements.manualTimeInput) elements.manualTimeInput.value = manT.toFixed(2);
        if (elements.manualTimeVal) elements.manualTimeVal.textContent = manT.toFixed(2);
        if (elements.manualGainSlider) elements.manualGainSlider.value = String(manG);
        if (elements.manualGainInput) elements.manualGainInput.value = formatGainInput(manG);
        if (elements.manualGainVal) elements.manualGainVal.textContent = formatGainInput(manG);
        updateExposurePanels();
        updateAeInputsDisabled();
        updateExposureHints();
    }

    function renderExposureLive(d) {
        if (!elements.exposureLiveStatus) return;
        const live = d.live || {};
        const limits = d.hw_limits || {};
        exposureHwLimits = limits;
        const timeText = live.valid ? `${Number(live.exp_time_ms).toFixed(2)}ms (${formatShutter(live.exp_time_ms)})` : '--';
        const rangeText = `时间 ${Number(limits.min_time_ms || 0).toFixed(2)}~${Number(limits.max_time_ms || 33).toFixed(2)}ms`;
        const gainText = `增益 ${formatGainInput(limits.min_gain || 1.123)}~${formatGainInput(limits.max_gain || 128)}x`;
        elements.exposureLiveStatus.textContent =
            `${d.mode === 'manual' ? '手动' : '自动'} | 生效 ${timeText} | 总增益 ${Number(live.total_gain || 1).toFixed(2)}x | ` +
            `亮度 ${Number(live.mean_luma || 0).toFixed(1)} | ${Number(live.fps || 0).toFixed(0)}fps | ` +
            `${live.converged ? '已收敛' : '收敛中'} | ${rangeText} ${gainText}`;
    }

    async function refreshExposureState(fillForm) {
        try {
            const resp = await fetch('/api/exposure/config');
            const d = await resp.json();
            if (!resp.ok) return false;
            renderExposureLive(d);
            if (fillForm) {
                applyExposureLimitsToInputs(d.hw_limits);
                fillExposureForm(d);
            }
            return true;
        } catch (_) {
            return false;
        }
    }

    async function openExposureModal() {
        if (!elements.exposureConfigModal) return;
        setModalMsg(elements.exposureModalMsg, '正在读取曝光配置...', false);
        elements.exposureConfigModal.classList.remove('hidden');
        const ok = await refreshExposureState(true);
        // The operator may have closed the dialog while the request was in
        // flight; do not leave a polling timer behind in that case.
        if (elements.exposureConfigModal.classList.contains('hidden')) return;
        if (!ok) {
            setModalMsg(elements.exposureModalMsg, '读取曝光配置失败', true);
        } else {
            setModalMsg(elements.exposureModalMsg, '', false);
        }
        if (exposureRefreshTimer) clearInterval(exposureRefreshTimer);
        exposureRefreshTimer = setInterval(() => refreshExposureState(false), 1000);
    }

    function closeExposureModal() {
        if (elements.exposureConfigModal) elements.exposureConfigModal.classList.add('hidden');
        if (exposureRefreshTimer) {
            clearInterval(exposureRefreshTimer);
            exposureRefreshTimer = null;
        }
    }

    function buildExposurePayload() {
        const mode = exposureModeValue();
        const readNumber = (el, fallback) => {
            if (!el) return fallback;
            const raw = String(el.value).trim();
            if (raw === '') return null;
            const v = Number(raw);
            return Number.isFinite(v) ? v : null;
        };
        const payload = { mode };
        if (mode === 'auto') {
            payload.ae_range_custom = Boolean(elements.chkAeRangeCustom && elements.chkAeRangeCustom.checked);
            payload.ae_min_time_ms = readNumber(elements.aeMinTimeInput, 0.10);
            payload.ae_max_time_ms = readNumber(elements.aeMaxTimeInput, 30.0);
            payload.ae_min_gain = readNumber(elements.aeMinGainInput, 1.123);
            payload.ae_max_gain = readNumber(elements.aeMaxGainInput, 16.0);
        } else {
            payload.manual_time_ms = readNumber(elements.manualTimeInput, 2.0);
            payload.manual_gain = readNumber(elements.manualGainInput, 1.123);
        }
        for (const key of Object.keys(payload)) {
            if (typeof payload[key] === 'number' && !Number.isFinite(payload[key])) {
                return null;
            }
            if (payload[key] === null) {
                return null;
            }
        }
        return payload;
    }

    if (elements.btnOpenExposureModal) elements.btnOpenExposureModal.addEventListener('click', openExposureModal);
    if (elements.btnCloseExposureModal) elements.btnCloseExposureModal.addEventListener('click', closeExposureModal);
    if (elements.btnCancelExposureModal) elements.btnCancelExposureModal.addEventListener('click', closeExposureModal);

    document.querySelectorAll('input[name="expMode"]').forEach((r) => {
        r.addEventListener('change', () => {
            updateExposurePanels();
            setModalMsg(elements.exposureModalMsg, '', false);
        });
    });
    if (elements.chkAeRangeCustom) {
        elements.chkAeRangeCustom.addEventListener('change', updateAeInputsDisabled);
    }
    for (const el of [elements.aeMinTimeInput, elements.aeMaxTimeInput]) {
        if (el) el.addEventListener('input', updateExposureHints);
    }
    if (elements.manualTimeSlider) {
        elements.manualTimeSlider.addEventListener('input', () => syncManualInputs('slider'));
    }
    if (elements.manualTimeInput) {
        elements.manualTimeInput.addEventListener('input', () => syncManualInputs('input'));
        elements.manualTimeInput.addEventListener('change', commitManualTimeInput);
        elements.manualTimeInput.addEventListener('blur', commitManualTimeInput);
    }
    if (elements.manualGainSlider) {
        elements.manualGainSlider.addEventListener('input', () => syncManualGain('slider'));
    }
    if (elements.manualGainInput) {
        elements.manualGainInput.addEventListener('input', () => syncManualGain('input'));
        elements.manualGainInput.addEventListener('change', commitManualGainInput);
        elements.manualGainInput.addEventListener('blur', commitManualGainInput);
    }

    // Clamp quick-shutter presets to the range the hardware actually supports
    // (e.g. 32.8 ms on IMX586 at 30 fps), otherwise "33ms" would be rejected.
    function clampExposureTime(ms) {
        const limits = exposureHwLimits || {};
        const minT = Number(limits.min_time_ms) || 0.05;
        const maxT = Math.max(minT, Math.min(33, Number(limits.max_time_ms) || 33));
        const v = Number(ms);
        const fallback = Math.min(Math.max(1.0, minT), maxT);
        return Math.min(Math.max(Number.isFinite(v) ? v : fallback, minT), maxT);
    }

    function applyAutoQuickShutter(ms) {
        const clamped = clampExposureTime(ms);
        if (elements.chkAeRangeCustom) elements.chkAeRangeCustom.checked = true;
        updateAeInputsDisabled();
        if (elements.aeMaxTimeInput) elements.aeMaxTimeInput.value = clamped.toFixed(2);
        if (elements.aeMinTimeInput) {
            const minTime = Number(elements.aeMinTimeInput.value);
            if (!Number.isFinite(minTime) || minTime > clamped) {
                elements.aeMinTimeInput.value = clamped.toFixed(2);
            }
        }
        updateExposureHints();
        setModalMsg(elements.exposureModalMsg,
            `自动曝光上限已设为 ${clamped.toFixed(2)}ms (${formatShutter(clamped)})`, false);
    }

    document.querySelectorAll('.btn-ae-quick').forEach((btn) => {
        btn.addEventListener('click', () => applyAutoQuickShutter(btn.dataset.ms));
    });

    document.querySelectorAll('.btn-me-quick').forEach((btn) => {
        btn.addEventListener('click', () => {
            const ms = clampExposureTime(btn.dataset.ms);
            if (elements.manualTimeInput) elements.manualTimeInput.value = ms.toFixed(2);
            syncManualInputs('input');
            setModalMsg(elements.exposureModalMsg,
                `手动曝光时间已设为 ${ms.toFixed(2)}ms (${formatShutter(ms)})`, false);
        });
    });

    if (elements.btnApplyExposureConfig) {
        elements.btnApplyExposureConfig.addEventListener('click', async () => {
            const payload = buildExposurePayload();
            if (!payload) {
                setModalMsg(elements.exposureModalMsg, '请输入有效的数值参数', true);
                return;
            }
            elements.btnApplyExposureConfig.disabled = true;
            setModalMsg(elements.exposureModalMsg, '正在应用曝光配置...', false);
            try {
                const res = await postJson('/api/exposure/config', payload);
                if (!res.ok) {
                    setModalMsg(elements.exposureModalMsg, res.data.error || res.data.msg || `HTTP ${res.status}`, true);
                    return;
                }
                renderExposureLive(res.data);
                applyExposureLimitsToInputs(res.data.hw_limits);
                setModalMsg(elements.exposureModalMsg, '曝光配置已生效并保存', false);
            } catch (err) {
                setModalMsg(elements.exposureModalMsg, `请求失败: ${err.message}`, true);
            } finally {
                elements.btnApplyExposureConfig.disabled = false;
            }
        });
    }

    if (elements.btnResetExposure) {
        elements.btnResetExposure.addEventListener('click', async () => {
            if (elements.btnResetExposure.disabled) return;
            elements.btnResetExposure.disabled = true;
            setModalMsg(elements.exposureModalMsg, '正在恢复默认曝光...', false);
            try {
                const res = await postJson('/api/exposure/config', { reset: true });
                if (!res.ok) {
                    setModalMsg(elements.exposureModalMsg, res.data.error || res.data.msg || `HTTP ${res.status}`, true);
                    return;
                }
                renderExposureLive(res.data);
                applyExposureLimitsToInputs(res.data.hw_limits);
                fillExposureForm(res.data);
                setModalMsg(elements.exposureModalMsg, '已恢复 IQ 默认自动曝光', false);
            } catch (err) {
                setModalMsg(elements.exposureModalMsg, `请求失败: ${err.message}`, true);
            } finally {
                elements.btnResetExposure.disabled = false;
            }
        });
    }

    // --- RTSP Config Modal ---
    async function openRtspModal() {
        if (!elements.rtspConfigModal) return;
        setModalMsg(elements.rtspModalMsg, '正在读取 RTSP 配置...', false);
        elements.rtspConfigModal.classList.remove('hidden');
        try {
            const resp = await fetch('/api/rtsp/config');
            const d = await resp.json();
            if (!resp.ok) {
                setModalMsg(elements.rtspModalMsg, d.msg || '读取失败', true);
                return;
            }
            if (elements.rtspModalUrl) elements.rtspModalUrl.textContent = d.rtsp_url || '--';
            if (elements.rtspModalStatus) {
                elements.rtspModalStatus.textContent = `状态: ${d.running ? '运行中' : '未运行'} | 客户端数: ${d.client_count || 0}`;
            }
            const resKey = `${d.rtsp_width || 4000}x${d.rtsp_height || 3000}`;
            if (elements.rtspResolutionSelect) elements.rtspResolutionSelect.value = resKey;
            if (elements.rtspCodecSelect) elements.rtspCodecSelect.value = d.rtsp_codec || 'h265';
            if (elements.rtspRcSelect) elements.rtspRcSelect.value = d.rtsp_rc_mode || 'cbr';
            if (elements.rtspBitrateInput) elements.rtspBitrateInput.value = String(d.rtsp_bitrate_kbps || 40000);
            if (elements.rtspFpsSelect) elements.rtspFpsSelect.value = String(d.rtsp_fps || 30);
            if (elements.rtspGopInput) elements.rtspGopInput.value = String(d.rtsp_gop || 30);
            if (elements.rtspSliceSplitChk) elements.rtspSliceSplitChk.checked = Boolean(d.rtsp_slice_split);
            if (elements.rtspSliceSizeInput) elements.rtspSliceSizeInput.value = String(d.rtsp_slice_size_kb || 500);
            if (elements.rtspPortInput) elements.rtspPortInput.value = String(d.rtsp_port || 554);
            if (elements.rtspPathInput) elements.rtspPathInput.value = d.rtsp_path || '/live/0';
            setModalMsg(elements.rtspModalMsg, '', false);
        } catch (err) {
            setModalMsg(elements.rtspModalMsg, `读取失败: ${err.message}`, true);
        }
    }

    function closeRtspModal() {
        if (elements.rtspConfigModal) elements.rtspConfigModal.classList.add('hidden');
    }

    if (elements.btnOpenRtspModal) elements.btnOpenRtspModal.addEventListener('click', openRtspModal);
    if (elements.btnCloseRtspModal) elements.btnCloseRtspModal.addEventListener('click', closeRtspModal);
    if (elements.btnCancelRtspModal) elements.btnCancelRtspModal.addEventListener('click', closeRtspModal);

    if (elements.btnCopyRtspUrl) {
        elements.btnCopyRtspUrl.addEventListener('click', async () => {
            const url = elements.rtspModalUrl ? elements.rtspModalUrl.textContent.trim() : '';
            if (!url || url === '--') return;
            let copied = false;
            if (navigator.clipboard && window.isSecureContext) {
                try {
                    await navigator.clipboard.writeText(url);
                    copied = true;
                } catch (_) {
                    copied = false;
                }
            }
            if (!copied) {
                const ta = document.createElement('textarea');
                ta.value = url;
                ta.setAttribute('readonly', '');
                ta.style.position = 'fixed';
                ta.style.top = '-9999px';
                ta.style.left = '-9999px';
                document.body.appendChild(ta);
                ta.focus();
                ta.select();
                ta.setSelectionRange(0, url.length);
                try {
                    copied = document.execCommand('copy');
                } catch (_) {
                    copied = false;
                }
                document.body.removeChild(ta);
            }
            if (copied) {
                setModalMsg(elements.rtspModalMsg, 'RTSP 地址已复制到剪贴板', false);
            } else {
                setModalMsg(elements.rtspModalMsg, '复制失败，请手动选中复制', true);
            }
        });
    }

    document.querySelectorAll('.btn-bitrate').forEach((btn) => {
        btn.addEventListener('click', () => {
            if (elements.rtspBitrateInput) {
                elements.rtspBitrateInput.value = btn.dataset.kbps || '40000';
            }
        });
    });

    if (elements.btnApplyRtspConfig) {
        elements.btnApplyRtspConfig.addEventListener('click', async () => {
            const resParts = (elements.rtspResolutionSelect ? elements.rtspResolutionSelect.value : '4000x3000').split('x');
            const payload = {
                rtsp_width: Number(resParts[0]) || 4000,
                rtsp_height: Number(resParts[1]) || 3000,
                rtsp_codec: elements.rtspCodecSelect ? elements.rtspCodecSelect.value : 'h265',
                rtsp_rc_mode: elements.rtspRcSelect ? elements.rtspRcSelect.value : 'cbr',
                rtsp_bitrate_kbps: Number(elements.rtspBitrateInput ? elements.rtspBitrateInput.value : 40000),
                rtsp_fps: Number(elements.rtspFpsSelect ? elements.rtspFpsSelect.value : 30),
                rtsp_gop: Number(elements.rtspGopInput ? elements.rtspGopInput.value : 30),
                rtsp_slice_split: Boolean(elements.rtspSliceSplitChk ? elements.rtspSliceSplitChk.checked : true),
                rtsp_slice_size_kb: Number(elements.rtspSliceSizeInput ? elements.rtspSliceSizeInput.value : 500),
                rtsp_port: Number(elements.rtspPortInput ? elements.rtspPortInput.value : 554),
                rtsp_path: elements.rtspPathInput ? elements.rtspPathInput.value.trim() : '/live/0'
            };
            setModalMsg(elements.rtspModalMsg, '正在重建推流编码器，请稍候...', false);
            elements.btnApplyRtspConfig.disabled = true;
            try {
                const res = await postJson('/api/rtsp/config', payload);
                if (!res.ok) {
                    setModalMsg(elements.rtspModalMsg, res.data.msg || `HTTP ${res.status}`, true);
                    return;
                }
                if (elements.rtspModalUrl && res.data.rtsp_url) {
                    elements.rtspModalUrl.textContent = res.data.rtsp_url;
                }
                if (elements.rtspModalStatus) {
                    elements.rtspModalStatus.textContent = `状态: ${res.data.running ? '运行中' : '未运行'} | 客户端数: ${res.data.client_count || 0}`;
                }
                setModalMsg(elements.rtspModalMsg, 'RTSP 推流已热重载并保存配置', false);
            } catch (err) {
                setModalMsg(elements.rtspModalMsg, `请求失败: ${err.message}`, true);
            } finally {
                elements.btnApplyRtspConfig.disabled = false;
            }
        });
    }

    if (elements.liveStream) {
        let mjpegRetryTimer = null;
        elements.liveStream.addEventListener('error', () => {
            if (mjpegRetryTimer) return;
            addLog('STREAM', state.currentStep, state.liveFv, 'MJPEG disconnected, reconnecting in 1.5s...');
            mjpegRetryTimer = setTimeout(() => {
                mjpegRetryTimer = null;
                elements.liveStream.src = `/api/live/mjpeg?t=${Date.now()}`;
            }, 1500);
        });
    }

    async function ensureInitialConfig() {
        if (configRetryTimer) {
            clearTimeout(configRetryTimer);
            configRetryTimer = null;
        }
        const ok = await syncAfConfig();
        if (!ok && !configRetryTimer) {
            configRetryTimer = setTimeout(() => {
                configRetryTimer = null;
                ensureInitialConfig();
            }, 500);
        }
    }

    ensureInitialConfig();
    setInterval(pollStats, 300);
    setInterval(pollSystemLogs, 1000);
    pollStats();
    pollSystemLogs();
})();
