import assert from 'assert';
import fs from 'fs';
import path from 'path';
import vm from 'vm';
import { fileURLToPath } from 'url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const streamViewerPath = path.resolve(__dirname, '../../web/js/stream_viewer.js');
const streamViewerCode = fs.readFileSync(streamViewerPath, 'utf8');

function createHarness(fetchImpl) {
    let clickHandler = null;
    const ctx2d = {
        clearRect() {},
        beginPath() {},
        moveTo() {},
        lineTo() {},
        stroke() {},
        strokeRect() {}
    };
    const roiCanvas = {
        width: 960,
        height: 720,
        getContext() { return ctx2d; },
        getBoundingClientRect() { return { width: 960, height: 720, left: 0, top: 0 }; },
        addEventListener(evt, fn) { if (evt === 'click') clickHandler = fn; }
    };
    const elements = {
        roiCanvas,
        roiSyncStatus: { className: '', innerText: '', style: {} },
        roiCoordsDisplay: { innerText: '' },
        roiSizeInput: { value: '512' },
        valRoiSizeSidebar: { innerText: '' }
    };
    const state = {
        currentStep: -715,
        liveFv: 10.0,
        afState: 'idle',
        roiCx: 2000,
        roiCy: 1500,
        roiSize: 512,
        frameW: 4000,
        frameH: 3000,
        showGrid: false
    };
    const sandbox = {
        window: {
            M10AF: { state, elements, addLog() {} }
        },
        console: { log() {}, warn() {}, error() {} },
        fetch: fetchImpl
    };
    vm.runInNewContext(streamViewerCode, sandbox);
    return { state, elements, streamViewer: sandbox.window.M10AF.streamViewer, clickHandler };
}

(async function main() {
    const calls = [];
    const h = createHarness(async (_url, opts) => {
        const body = JSON.parse(opts.body);
        calls.push(body);
        return {
            ok: true,
            async json() {
                return { ok: true, roi_cx: body.cx, roi_cy: body.cy, roi_size: body.size };
            }
        };
    });

    // Click center of 960x720 canvas -> (2000, 1500)
    h.clickHandler({ clientX: 480, clientY: 360 });
    await new Promise((r) => setTimeout(r, 15));
    assert.strictEqual(calls[0].cx, 2000);
    assert.strictEqual(calls[0].cy, 1500);
    assert.strictEqual(calls[0].size, 512);

    // Clamp size [128, 1600] even
    assert.strictEqual(h.streamViewer.clampRoiSize(64), 128);
    assert.strictEqual(h.streamViewer.clampRoiSize(2001), 1600);
    assert.strictEqual(h.streamViewer.clampRoiSize(513), 512);

    // Clamp corner center inside 4000x3000
    const corner = h.streamViewer.clampRoiCenter(3999, 2999, 512);
    assert.strictEqual(corner.cx, 4000 - 256);
    assert.strictEqual(corner.cy, 3000 - 256);

    console.log('ALL test_stream_viewer_roi.mjs CHECKS PASSED!');
})();
