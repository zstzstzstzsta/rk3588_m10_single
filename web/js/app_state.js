(function () {
    const state = {
        currentStep: -715,
        zoomStep: -399,
        zoomMag: 1.00,
        minZoom: 1.00,
        maxZoom: 3.24,
        liveFv: 0.0,
        afState: 'idle',
        cafState: 'OFF',
        homeState: 'idle',
        roiCx: 2000,
        roiCy: 1500,
        roiSize: 1066,
        frameW: 4000,
        frameH: 3000,
        showGrid: false,
        isStreamPaused: false
    };

    const elements = {};
    const ids = [
        'badgeHome', 'badgeAf', 'badgeCaf', 'roiSyncStatus',
        'roiCoordsDisplay', 'btnToggleGrid', 'btnSnapshot', 'btnSnapshotFull',
        'viewerTitle', 'liveStream', 'roiCanvas', 'valFrameSize', 'valZoom', 'valFocusStep',
        'valFv', 'valRtspUrl', 'zoomSlider', 'zoomSliderVal',
        'chkParfocalTrack', 'chkCaf', 'backlashInput', 'btnApplyBacklash',
        'btnTriggerAf', 'btnAbortAf', 'btnHome', 'roiSizeInput',
        'valRoiSizeSidebar', 'btnApplyRoiSize', 'btnCenterRoi', 'logBox'
    ];
    for (const id of ids) {
        elements[id] = document.getElementById(id);
    }

    function addLog(type, step, fv, msg) {
        const box = elements.logBox;
        if (!box) return;
        const ts = new Date().toLocaleTimeString();
        const line = document.createElement('div');
        line.textContent = `[${ts}] [${type}] step=${step} fv=${Number(fv || 0).toFixed(1)} ${msg || ''}`;
        box.prepend(line);
        while (box.children.length > 80) {
            box.removeChild(box.lastChild);
        }
    }

    window.M10AF = {
        state,
        elements,
        addLog
    };
})();
