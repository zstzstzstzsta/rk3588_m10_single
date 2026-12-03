(function () {
    const state = {
        currentStep: -716,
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
        isStreamPaused: false,
        expMode: 'auto',
        expTimeMs: 0.0,
        expGain: 1.0
    };

    const elements = {};
    const ids = [
        'badgeHome', 'badgeAf', 'badgeCaf', 'roiSyncStatus',
        'btnOpenRtspModal', 'btnOpenNetModal', 'btnOpenExposureModal',
        'roiCoordsDisplay', 'btnToggleGrid', 'btnSnapshot', 'btnSnapshotFull',
        'viewerTitle', 'liveStream', 'roiCanvas', 'valFrameSize', 'valZoom', 'valFocusStep',
        'valFv', 'valExposure', 'valRtspUrl', 'zoomSlider', 'zoomSliderVal',
        'chkParfocalTrack', 'chkCaf', 'backlashInput', 'btnApplyBacklash',
        'btnTriggerAf', 'btnAbortAf', 'btnHome', 'absFocusLabel', 'absFocusInput', 'btnMoveFocusAbs',
        'roiSizeInput', 'valRoiSizeSidebar', 'btnApplyRoiSize', 'btnCenterRoi',
        'chkRoiAeSync', 'btnClearLog', 'logBox',
        'netConfigModal', 'btnCloseNetModal', 'btnCancelNetModal', 'btnApplyNetConfig',
        'netLinkInfo', 'netIpInput', 'netMaskInput', 'netGwInput', 'netDns1Input', 'netDns2Input', 'netModalMsg',
        'netRedirectOverlay', 'netRedirectMsg', 'netRedirectCountdown',
        'exposureConfigModal', 'btnCloseExposureModal', 'btnCancelExposureModal',
        'btnApplyExposureConfig', 'btnResetExposure', 'exposureLiveStatus', 'exposureModalMsg',
        'exposureAutoPanel', 'exposureManualPanel', 'chkAeRangeCustom',
        'aeMinTimeInput', 'aeMaxTimeInput', 'aeMinGainInput', 'aeMaxGainInput', 'aeShutterHint',
        'manualTimeSlider', 'manualTimeInput', 'manualTimeVal', 'manualShutterHint',
        'manualGainSlider', 'manualGainInput', 'manualGainVal',
        'rtspConfigModal', 'btnCloseRtspModal', 'btnCancelRtspModal', 'btnApplyRtspConfig',
        'rtspModalUrl', 'btnCopyRtspUrl', 'rtspModalStatus', 'rtspResolutionSelect',
        'rtspCodecSelect', 'rtspRcSelect', 'rtspBitrateInput', 'rtspFpsSelect',
        'rtspGopInput', 'rtspSliceSplitChk', 'rtspSliceSizeInput', 'rtspPortInput', 'rtspPathInput', 'rtspModalMsg'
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
        while (box.children.length > 200) {
            box.removeChild(box.lastChild);
        }
    }

    function appendSystemLogEntry(entry) {
        const box = elements.logBox;
        if (!box || !entry) return;
        const line = document.createElement('div');
        const lvl = entry.level || 'info';
        if (lvl === 'warn' || lvl === 'warning' || lvl === 'error' || lvl === 'err') {
            line.style.color = '#fca5a5';
        }
        line.textContent = entry.line || `[${lvl}] ${entry.logger || ''}`;
        box.prepend(line);
        while (box.children.length > 200) {
            box.removeChild(box.lastChild);
        }
    }

    window.M10AF = {
        state,
        elements,
        addLog,
        appendSystemLogEntry
    };
})();
