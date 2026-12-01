(function () {
    const { state, elements, addLog } = window.M10AF;

    function clampRoiSize(size) {
        const n = Math.round(Number(size) || 512);
        const clamped = Math.max(128, Math.min(1600, n));
        return clamped & ~1;
    }

    function clampRoiCenter(cx, cy, size) {
        const half = Math.floor(size / 2);
        const fw = state.frameW || 4000;
        const fh = state.frameH || 3000;
        return {
            cx: Math.max(half, Math.min(fw - half, Math.round(cx))),
            cy: Math.max(half, Math.min(fh - half, Math.round(cy)))
        };
    }

    function drawRoiOverlay() {
        const canvas = elements.roiCanvas;
        if (!canvas) return;
        const ctx = canvas.getContext('2d');
        if (!ctx) return;

        const w = canvas.width || 960;
        const h = canvas.height || 720;
        ctx.clearRect(0, 0, w, h);

        if (state.showGrid) {
            ctx.strokeStyle = 'rgba(255, 255, 255, 0.18)';
            ctx.lineWidth = 1;
            for (let i = 1; i <= 2; i++) {
                ctx.beginPath();
                ctx.moveTo((w * i) / 3, 0);
                ctx.lineTo((w * i) / 3, h);
                ctx.stroke();
                ctx.beginPath();
                ctx.moveTo(0, (h * i) / 3);
                ctx.lineTo(w, (h * i) / 3);
                ctx.stroke();
            }
        }

        const fw = state.frameW || 4000;
        const fh = state.frameH || 3000;
        const sx = w / fw;
        const sy = h / fh;

        const boxW = state.roiSize * sx;
        const boxH = state.roiSize * sy;
        const x0 = state.roiCx * sx - boxW / 2;
        const y0 = state.roiCy * sy - boxH / 2;

        const stUpper = String(state.afState || 'IDLE').toUpperCase();
        const isSearching = stUpper !== 'IDLE' && stUpper !== 'FOCUSED' && stUpper !== 'FAILED' && stUpper !== 'ABORTED';
        ctx.strokeStyle = isSearching ? '#3b82f6' : '#22c55e';
        ctx.lineWidth = 2;
        ctx.strokeRect(x0, y0, boxW, boxH);

        if (elements.roiCoordsDisplay) {
            elements.roiCoordsDisplay.innerText = `ROI: (${state.roiCx}, ${state.roiCy}) ${state.roiSize}×${state.roiSize}`;
        }
        if (elements.valRoiSizeSidebar) {
            elements.valRoiSizeSidebar.innerText = `${state.roiSize} × ${state.roiSize}`;
        }
    }

    async function sendRoiUpdate(cx, cy, size) {
        const cleanSize = clampRoiSize(size);
        const pos = clampRoiCenter(cx, cy, cleanSize);
        state.roiCx = pos.cx;
        state.roiCy = pos.cy;
        state.roiSize = cleanSize;
        drawRoiOverlay();

        if (elements.roiSyncStatus) {
            if (elements.roiSyncStatus.style) elements.roiSyncStatus.style.color = '#93c5fd';
            elements.roiSyncStatus.innerText = '同步中...';
        }
        try {
            const resp = await fetch('/api/af/roi', {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify({ cx: pos.cx, cy: pos.cy, size: cleanSize })
            });
            const data = await resp.json();
            if (resp.ok && data.ok) {
                state.roiCx = data.roi_cx;
                state.roiCy = data.roi_cy;
                state.roiSize = data.roi_size;
                if (elements.roiSyncStatus) {
                    if (elements.roiSyncStatus.style) elements.roiSyncStatus.style.color = '';
                    elements.roiSyncStatus.innerText = '已同步';
                }
                drawRoiOverlay();
            } else if (elements.roiSyncStatus) {
                if (elements.roiSyncStatus.style) elements.roiSyncStatus.style.color = '#fca5a5';
                elements.roiSyncStatus.innerText = '同步失败';
            }
        } catch (err) {
            if (elements.roiSyncStatus) {
                if (elements.roiSyncStatus.style) elements.roiSyncStatus.style.color = '#fca5a5';
                elements.roiSyncStatus.innerText = '同步失败';
            }
            addLog('ERR', state.currentStep, state.liveFv, 'ROI update failed');
        }
    }

    function bindCanvasEvents() {
        const canvas = elements.roiCanvas;
        if (!canvas) return;
        canvas.addEventListener('click', (ev) => {
            const rect = canvas.getBoundingClientRect();
            const normX = (ev.clientX - rect.left) / Math.max(1, rect.width);
            const normY = (ev.clientY - rect.top) / Math.max(1, rect.height);
            const cx = normX * (state.frameW || 4000);
            const cy = normY * (state.frameH || 3000);
            const size = elements.roiSizeInput ? Number(elements.roiSizeInput.value) : state.roiSize;
            sendRoiUpdate(cx, cy, size);
        });
    }

    bindCanvasEvents();
    drawRoiOverlay();

    window.M10AF.streamViewer = {
        clampRoiSize,
        clampRoiCenter,
        drawRoiOverlay,
        sendRoiUpdate
    };
})();
