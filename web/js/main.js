(function () {
    const { state, elements, addLog, streamViewer } = window.M10AF;

    async function postJson(url, payload) {
        const resp = await fetch(url, {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify(payload || {})
        });
        return { ok: resp.ok, status: resp.status, data: await resp.json().catch(() => ({})) };
    }

    async function setOpticalZoom(mag) {
        const z = Math.max(state.minZoom, Math.min(state.maxZoom, Number(mag) || 1.0));
        if (elements.zoomSlider) elements.zoomSlider.value = z.toFixed(2);
        if (elements.zoomSliderVal) elements.zoomSliderVal.innerText = `${z.toFixed(2)}X`;
        const res = await postJson('/api/af/zoom', { zoom: z });
        if (!res.ok) {
            addLog('ZOOM_ERR', state.currentStep, state.liveFv, res.data.error || `HTTP ${res.status}`);
        }
    }

    let initialRoiSynced = false;

    async function pollStats() {
        try {
            const resp = await fetch('/api/af/stats');
            if (!resp.ok) return;
            const d = await resp.json();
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
            state.liveFv = (d.fv != null) ? d.fv : 0.0;
            state.afState = d.af_state || 'idle';
            state.cafState = d.caf_state || 'OFF';
            state.homeState = d.home_state || 'idle';

            if (elements.viewerTitle && d.preview_w && d.preview_h) {
                elements.viewerTitle.innerText = `4:3 实时预览 (${d.preview_w}×${d.preview_h}) & ${state.frameW}×${state.frameH} 1:1 ROI`;
            }
            if (elements.valFrameSize) elements.valFrameSize.innerText = `${state.frameW}×${state.frameH}`;
            if (elements.valZoom) elements.valZoom.innerText = `${Number(state.zoomMag).toFixed(2)}X`;
            if (elements.valFocusStep) elements.valFocusStep.innerText = String(state.currentStep);
            if (elements.valFv) elements.valFv.innerText = Number(state.liveFv).toFixed(2);
            if (elements.valRtspUrl) elements.valRtspUrl.innerText = d.rtsp_url || '--';

            if (elements.badgeHome) elements.badgeHome.innerText = `归位: ${state.homeState}`;
            if (elements.badgeAf) elements.badgeAf.innerText = `AF: ${state.afState}`;
            if (elements.badgeCaf) elements.badgeCaf.innerText = `CAF: ${state.cafState}`;

            if (elements.chkCaf) elements.chkCaf.checked = Boolean(d.caf_enabled);
            if (elements.chkParfocalTrack) elements.chkParfocalTrack.checked = Boolean(d.parfocal_track);

            if (document.activeElement !== elements.zoomSlider && elements.zoomSlider) {
                elements.zoomSlider.value = Number(state.zoomMag).toFixed(2);
                if (elements.zoomSliderVal) elements.zoomSliderVal.innerText = `${Number(state.zoomMag).toFixed(2)}X`;
            }
            streamViewer.drawRoiOverlay();
        } catch (_) {
            // ignore transient poll failure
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
            if (res.ok) addLog('STEP', res.data.focus_step, state.liveFv, `delta=${delta}`);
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

    setInterval(pollStats, 300);
    pollStats();
})();
