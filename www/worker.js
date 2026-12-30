// worker.js — decodificacion WebCodecs + pintado en OffscreenCanvas fuera del
// hilo principal. El hilo principal solo atiende input/UI; aqui llegan los
// binarios del WebSocket por transferencia (zero-copy) y se pintan en cuanto
// el decoder entrega el frame, sin esperar a rAF ni bloquear eventos.
'use strict';

let canvas = null;
let ctx = null;
let mode = 'h264';
let W = 1920, H = 1080;

let decoder = null;
let decoderBase = null;
let decoderCfg = null;
let sps = null, pps = null, avcc = null;
let waitingKey = false;
let lastKeyReq = 0;
let decodeErrors = 0;
let framesDecoded = 0;
let lastFrameAt = 0;
let configAt = 0;
let gotBinary = false;
let fallbackPosted = false;

let framesInSec = 0;
let renderFps = 0;
let decLatSum = 0, decLatN = 0, decLat = 0;
let lastStatAt = 0;

function post(msg, transfer) {
  self.postMessage(msg, transfer || []);
}

function requestKey() {
  const now = performance.now();
  if (now - lastKeyReq < 800) return;
  lastKeyReq = now;
  post({ t: 'needkey' });
}

// ---------- H.264: Annex-B -> AVCC + WebCodecs ----------
function splitNals(buf) {
  const b = new Uint8Array(buf);
  const nals = [];
  let start = -1;
  for (let i = 0; i + 2 < b.length; i++) {
    if (b[i] === 0 && b[i + 1] === 0 && b[i + 2] === 1) {
      if (start >= 0) {
        let end = i;
        // x264 escribe start codes de 4 bytes: el 0x00 previo al 00 00 01
        // es relleno, no parte del NAL anterior.
        while (end > start && b[end - 1] === 0) end--;
        if (end > start) nals.push(b.subarray(start, end));
      }
      start = i + 3;
      i += 2;
    }
  }
  if (start >= 0 && start < b.length) nals.push(b.subarray(start));
  return nals;
}

function buildAvcC(s, p) {
  const out = new Uint8Array(11 + s.length + p.length);
  out[0] = 1; out[1] = s[1]; out[2] = s[2]; out[3] = s[3];
  out[4] = 0xff; out[5] = 0xe1;
  out[6] = s.length >> 8; out[7] = s.length & 255;
  out.set(s, 8);
  out[8 + s.length] = 1;
  out[9 + s.length] = p.length >> 8; out[10 + s.length] = p.length & 255;
  out.set(p, 11 + s.length);
  return out;
}

function toAvcc(nals) {
  let size = 0;
  const keep = [];
  for (const n of nals) {
    if (!n.length) continue;
    if ((n[0] & 0x1f) === 9) continue; // AUD
    keep.push(n);
    size += 4 + n.length;
  }
  const out = new Uint8Array(size);
  let o = 0;
  for (const n of keep) {
    const l = n.length;
    out[o++] = (l >>> 24) & 255; out[o++] = (l >>> 16) & 255;
    out[o++] = (l >>> 8) & 255; out[o++] = l & 255;
    out.set(n, o); o += l;
  }
  return out;
}

function closeDecoder() {
  try { decoder?.close(); } catch (_) {}
  decoder = null;
  decoderCfg = null;
  waitingKey = false;
}

function configureDecoder(codec, w, h) {
  closeDecoder();
  sps = null; pps = null; avcc = null;
  framesDecoded = 0;
  configAt = performance.now();
  gotBinary = false;
  fallbackPosted = false;
  decoderBase = (!codec || typeof VideoDecoder === 'undefined')
    ? null : { codec, codedWidth: w, codedHeight: h, optimizeForLatency: true };
}

function ensureDecoder() {
  if (decoder || !avcc || !decoderBase) return;
  const cfg = Object.assign({}, decoderBase, { description: avcc });
  try {
    const dec = new VideoDecoder({
      output: (frame) => {
        framesDecoded++;
        lastFrameAt = performance.now();
        decLatSum += Math.max(0, performance.now() - frame.timestamp / 1000);
        decLatN++;
        try {
          if (ctx) ctx.drawImage(frame, 0, 0, canvas.width, canvas.height);
        } catch (_) {}
        try { frame.close(); } catch (_) {}
        framesInSec++;
      },
      error: (err) => {
        console.warn('decode(worker):', err);
        decoder = null;
        decoderCfg = null;
        avcc = null;
        waitingKey = true;
        decodeErrors++;
        if (decodeErrors >= 3) {
          if (!fallbackPosted) { fallbackPosted = true; post({ t: 'fallback' }); }
        } else {
          requestKey();
        }
      },
    });
    dec.configure(cfg);
    decoder = dec;
    decoderCfg = cfg;
    decodeErrors = 0;
  } catch (err) {
    console.warn('decode config(worker):', err);
    decoder = null;
    decoderCfg = null;
    decodeErrors++;
    if (decodeErrors >= 3) {
      if (!fallbackPosted) { fallbackPosted = true; post({ t: 'fallback' }); }
    }
  }
}

function resetDecoder() {
  const dec = decoder;
  if (!dec || !decoderCfg) return;
  try { dec.reset(); dec.configure(decoderCfg); }
  catch (_) { decoder = null; decoderCfg = null; }
}

function handleVideoFrame(buf) {
  const tRecv = performance.now();
  gotBinary = true;
  const nals = splitNals(buf);
  let key = false;
  for (const n of nals) {
    const t = n[0] & 0x1f;
    if (t === 7) sps = n;
    else if (t === 8) pps = n;
    else if (t === 5) key = true;
  }
  if (!avcc && sps && pps) avcc = buildAvcC(sps, pps);
  ensureDecoder();
  const dec = decoder;
  if (!dec) {
    waitingKey = true;
    requestKey();
    return;
  }
  const congested = (dec.decodeQueueSize || 0) > 10;
  if (key) {
    if (waitingKey || congested) resetDecoder();
    waitingKey = false;
  } else if (waitingKey || congested) {
    if (!waitingKey) resetDecoder();
    waitingKey = true;
    requestKey();
    return;
  }
  try {
    dec.decode(new EncodedVideoChunk({
      type: key ? 'key' : 'delta',
      timestamp: Math.round(tRecv * 1000),
      data: toAvcc(nals),
    }));
  } catch (err) {
    console.warn('decode frame(worker):', err);
    decoder = null; decoderCfg = null; avcc = null;
    waitingKey = true;
    requestKey();
  }
}

function handleBinary(buf, m) {
  if (m === 'jpeg') {
    gotBinary = true;
    const blob = new Blob([buf], { type: 'image/jpeg' });
    createImageBitmap(blob).then((bmp) => {
      try { if (ctx) ctx.drawImage(bmp, 0, 0, canvas.width, canvas.height); } catch (_) {}
      try { bmp.close(); } catch (_) {}
      framesInSec++;
    }).catch(() => {});
    return;
  }
  handleVideoFrame(buf);
}

self.onmessage = (ev) => {
  const m = ev.data || {};
  if (m.t === 'probe') {
    let oc = false;
    try { oc = typeof OffscreenCanvas !== 'undefined' && !!new OffscreenCanvas(1, 1).getContext('2d'); } catch (_) {}
    post({ t: 'probe', vdec: typeof VideoDecoder !== 'undefined' && typeof EncodedVideoChunk !== 'undefined',
           oc, bmp: typeof createImageBitmap === 'function' });
  } else if (m.t === 'init') {
    canvas = m.canvas;
    try { ctx = canvas.getContext('2d', { alpha: false, desynchronized: true }) || canvas.getContext('2d'); }
    catch (_) { try { ctx = canvas.getContext('2d'); } catch (__) { ctx = null; } }
  } else if (m.t === 'config') {
    mode = m.mode === 'jpeg' ? 'jpeg' : 'h264';
    if (m.w && m.h) {
      W = m.w; H = m.h;
      if (canvas && (canvas.width !== W || canvas.height !== H)) {
        canvas.width = W; canvas.height = H;
      }
    }
    if (mode === 'h264') {
      if (!decoderBase || decoderBase.codec !== m.codec || decoderBase.codedWidth !== W || decoderBase.codedHeight !== H) {
        configureDecoder(m.codec, W, H);
      } else {
        configAt = performance.now();
      }
      framesDecoded = 0;
      decodeErrors = 0;
      waitingKey = true;
      gotBinary = false;
      fallbackPosted = false;
    } else {
      closeDecoder();
      decoderBase = null;
    }
  } else if (m.t === 'bin') {
    handleBinary(m.buf, m.mode);
  }
};

setInterval(() => {
  if (!ctx) return;
  const now = performance.now();
  if (!lastStatAt) lastStatAt = now - 500;
  renderFps = Math.round(framesInSec * 1000 / Math.max(1, now - lastStatAt));
  framesInSec = 0;
  lastStatAt = now;
  decLat = decLatN ? Math.round(decLatSum / decLatN) : 0;
  decLatSum = 0; decLatN = 0;
  post({
    t: 'wstat', fps: renderFps, decLat,
    queue: decoder ? decoder.decodeQueueSize : -1,
    framesDecoded, decodeErrors, mode,
  });
  if (mode === 'h264' && !fallbackPosted && configAt && gotBinary && framesDecoded === 0 && now - configAt > 5000) {
    fallbackPosted = true;
    post({ t: 'fallback' });
  }
}, 500);
