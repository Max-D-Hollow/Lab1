(() => {
  'use strict';
  const $ = (id) => document.getElementById(id);
  const canvas = $('screen');
  // El contexto 2D se crea de forma perezosa: si se crea antes de
  // transferControlToOffscreen, el navegador prohibe transferir el canvas
  // al worker y este nunca se activa.
  let ctx = null;
  function getCtx() {
    if (!ctx) { try { ctx = canvas.getContext('2d'); } catch (_) { ctx = null; } }
    return ctx;
  }
  const zoomwrap = $('zoomwrap'), bar = $('bar'), hint = $('hint'), statsEl = $('stats');
  const dot = $('statusdot'), kbd = $('kbd');

  const BUILD = '20261223c';
  const token = (location.hash.match(/k=([^&]+)/) || [])[1]
    || new URLSearchParams(location.search).get('k') || '';
  const isCoarse = matchMedia('(pointer: coarse)').matches;
  const EVDEV = {
    Escape:1, Digit1:2, Digit2:3, Digit3:4, Digit4:5, Digit5:6, Digit6:7, Digit7:8, Digit8:9, Digit9:10, Digit0:11,
    Minus:12, Equal:13, Backspace:14, Tab:15, KeyQ:16, KeyW:17, KeyE:18, KeyR:19, KeyT:20, KeyY:21, KeyU:22,
    KeyI:23, KeyO:24, KeyP:25, BracketLeft:26, BracketRight:27, Enter:28, ControlLeft:29, KeyA:30, KeyS:31,
    KeyD:32, KeyF:33, KeyG:34, KeyH:35, KeyJ:36, KeyK:37, KeyL:38, Semicolon:39, Quote:40, Backquote:41,
    ShiftLeft:42, Backslash:43, KeyZ:44, KeyX:45, KeyC:46, KeyV:47, KeyB:48, KeyN:49, KeyM:50, Comma:51,
    Period:52, Slash:53, ShiftRight:54, NumpadMultiply:55, AltLeft:56, Space:57, CapsLock:58,
    F1:59, F2:60, F3:61, F4:62, F5:63, F6:64, F7:65, F8:66, F9:67, F10:68, NumLock:69, ScrollLock:70,
    Numpad7:71, Numpad8:72, Numpad9:73, NumpadSubtract:74, Numpad4:75, Numpad5:76, Numpad6:77, NumpadAdd:78,
    Numpad1:79, Numpad2:80, Numpad3:81, Numpad0:82, NumpadDecimal:83, F11:87, F12:88, NumpadEnter:96,
    ControlRight:97, NumpadDivide:98, PrintScreen:99, AltRight:100, Home:102, ArrowUp:103, PageUp:104,
    ArrowLeft:105, ArrowRight:106, End:107, ArrowDown:108, PageDown:109, Insert:110, Delete:111, Pause:119,
    MetaLeft:125, MetaRight:126, ContextMenu:127,
  };
  const CHAR_TO_CODE = {};
  'abcdefghijklmnopqrstuvwxyz'.split('').forEach((c) => { CHAR_TO_CODE[c] = 'Key' + c.toUpperCase(); });
  '0123456789'.split('').forEach((c) => { CHAR_TO_CODE[c] = 'Digit' + c; });
  Object.assign(CHAR_TO_CODE, { ' ': 'Space', '\n': 'Enter', '.': 'Period', ',': 'Comma', '-': 'Minus', '+': 'Equal', '_': 'Minus', '=': 'Equal', '?': 'Slash', '/': 'Slash', ':': 'Semicolon', ';': 'Semicolon', '*': 'Digit8', '@': 'Digit2', '#': 'Digit3', '$': 'Digit4', '%': 'Digit5', '^': 'Digit6', '&': 'Digit7', '(': 'Digit9', ')': 'Digit0', '!': 'Digit1' });

  const S = {
    ws: null, mode: 'h264', streamW: 1920, streamH: 1080,
    latest: null, latestIsVideo: false, renderFps: 0,
    controller: false, reconnects: 0, reconnectTimer: null,
    pingTs: 0, rtt: 0, srvFps: 0, srvKbps: 0, srvLat: null, srvRtt: null, srvDropped: 0, queue: -1,
    decLatSum: 0, decLatN: 0, decLat: 0,
    superSticky: false, metaSent: false, pendingPointer: null,
    authFailed: false, barManual: false, pressed: new Set(),
    zoom: 1, panX: 0, panY: 0,
    remoteClip: '', wakeLock: null,
    decoder: null, decoderCfg: null, decoderBase: null, decoderTs: 0,
    waitingKey: false, lastKeyReq: 0, config: null,
    sps: null, pps: null, avcc: null, decodeErrors: 0, forceJpeg: false,
    framesDecoded: 0, lastFrameAt: 0, configAt: 0, gotBinary: false,
    worker: null, workerActive: false, workerProbing: null,
  };

  let framesInSec = 0;
  function showHint(html) { hint.innerHTML = html; hint.classList.remove('hidden'); }
  function hideHint() { hint.classList.add('hidden'); }
  function setDot(cls) { dot.className = cls; }

  async function canDecodeH264() {
    if (typeof VideoDecoder === 'undefined' || typeof EncodedVideoChunk === 'undefined') return false;
    try {
      // Si isConfigSupported se atasca (visto en algun Brave/iPad), no
      // bloqueamos la conexion: se intenta H.264 y el fallback decide.
      const r = await Promise.race([
        VideoDecoder.isConfigSupported({ codec: 'avc1.42E01E', codedWidth: 1280, codedHeight: 720 }),
        new Promise((res) => setTimeout(() => res(null), 1500)),
      ]);
      return !r || r.supported === true;
    } catch (_) { return false; }
  }

  // ---------- H.264: Annex-B -> AVCC + WebCodecs ----------
  // El servidor manda Annex-B (start codes). Chrome acepta Annex-B sin
  // description, pero WebKit/Safari (iPad, iPhone, Mac Safari) exige el
  // avcC en `description` y NALs con longitud de 4 bytes. Convertimos
  // siempre: es el camino estandar de MP4 y funciona en ambos motores.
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
  function buildAvcC(sps, pps) {
    const out = new Uint8Array(11 + sps.length + pps.length);
    out[0] = 1; out[1] = sps[1]; out[2] = sps[2]; out[3] = sps[3];
    out[4] = 0xff; out[5] = 0xe1;
    out[6] = sps.length >> 8; out[7] = sps.length & 255;
    out.set(sps, 8);
    out[8 + sps.length] = 1;
    out[9 + sps.length] = pps.length >> 8; out[10 + sps.length] = pps.length & 255;
    out.set(pps, 11 + sps.length);
    return out;
  }

  function toAvcc(nals) {
    let size = 0;
    const keep = [];
    for (const n of nals) {
      if (!n.length) continue;
      if ((n[0] & 0x1f) === 9) continue; // AUD: no hace falta en AVCC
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

  function requestKey() {
    const now = performance.now();
    if (now - S.lastKeyReq < 800) return;
    S.lastKeyReq = now;
    send({ t: 'needkey' });
  }

  function closeDecoder() {
    try { S.decoder?.close(); } catch (_) {}
    S.decoder = null;
    S.decoderCfg = null;
    S.waitingKey = false;
  }

  function fallbackJpeg() {
    if (S.forceJpeg) return;
    S.forceJpeg = true;
    S.mode = 'jpeg';
    closeDecoder();
    if (S.workerActive) workerPost({ t: 'config', mode: 'jpeg', w: S.streamW, h: S.streamH });
    showHint('Este navegador no puede decodificar H.264: <b>cambiando a modo JPEG</b>…');
    clearTimeout(S.reconnectTimer);
    try { S.ws && S.ws.close(); } catch (_) {}
  }

  function ensureDecoder() {
    if (S.decoder || !S.avcc || !S.decoderBase) return;
    const cfg = Object.assign({}, S.decoderBase, { description: S.avcc });
    try {
      const dec = new VideoDecoder({
        output: (frame) => {
          S.framesDecoded++;
          S.lastFrameAt = performance.now();
          // Latencia de decodificacion: el timestamp del chunk es el
          // performance.now() del momento en que llego del WebSocket.
          S.decLatSum += Math.max(0, performance.now() - frame.timestamp / 1000);
          S.decLatN++;
          // Dibujar ya, sin esperar al rAF: menos latencia visible.
          const c2 = getCtx();
          if (c2) { try { c2.drawImage(frame, 0, 0, canvas.width, canvas.height); } catch (_) {} }
          try { frame.close(); } catch (_) {}
          framesInSec++;
        },
        error: (err) => {
          console.warn('decode:', err);
          S.decoder = null;
          S.decoderCfg = null;
          S.avcc = null; // reconstruir con el SPS/PPS del proximo keyframe
          S.waitingKey = true;
          S.decodeErrors++;
          if (S.decodeErrors >= 3) fallbackJpeg();
          else requestKey();
        },
      });
      dec.configure(cfg);
      S.decoder = dec;
      S.decoderCfg = cfg;
      S.decodeErrors = 0;
    } catch (err) {
      console.warn('decode config:', err);
      S.decoder = null;
      S.decoderCfg = null;
      S.decodeErrors++;
      if (S.decodeErrors >= 3) fallbackJpeg();
    }
  }

  function configureDecoder(codec, w, h) {
    closeDecoder();
    S.sps = null; S.pps = null; S.avcc = null;
    S.framesDecoded = 0;
    S.configAt = performance.now();
    S.decoderBase = (typeof VideoDecoder === 'undefined' || !codec)
      ? null : { codec, codedWidth: w, codedHeight: h, optimizeForLatency: true };
  }

  function resetDecoder() {
    const dec = S.decoder;
    if (!dec || !S.decoderCfg) return;
    try { dec.reset(); dec.configure(S.decoderCfg); } catch (_) { S.decoder = null; S.decoderCfg = null; }
  }

  function handleVideoFrame(buf) {
    const nals = splitNals(buf);
    let key = false;
    for (const n of nals) {
      const t = n[0] & 0x1f;
      if (t === 7) S.sps = n;
      else if (t === 8) S.pps = n;
      else if (t === 5) key = true;
    }
    if (!S.avcc && S.sps && S.pps) {
      S.avcc = buildAvcC(S.sps, S.pps);
    }
    ensureDecoder();
    const dec = S.decoder;
    if (!dec) {
      // Aun sin decoder (esperando SPS/PPS o tras un error): el servidor
      // reenvia cabeceras en cada keyframe, asi que pedir uno basta.
      S.waitingKey = true;
      requestKey();
      return;
    }
    const congested = (dec.decodeQueueSize || 0) > 10;
    if (key) {
      if (S.waitingKey || congested) resetDecoder();
      S.waitingKey = false;
    } else if (S.waitingKey || congested) {
      if (!S.waitingKey) resetDecoder();
      S.waitingKey = true;
      requestKey();
      return;
    }
    const tsUs = Math.round(performance.now() * 1000);
    try {
      dec.decode(new EncodedVideoChunk({
        type: key ? 'key' : 'delta', timestamp: tsUs, data: toAvcc(nals),
      }));
    } catch (err) {
      console.warn('decode frame:', err);
      S.decoder = null; S.decoderCfg = null;
      S.avcc = null;
      S.waitingKey = true;
      requestKey();
    }
  }

  // ---------- worker (WebCodecs + OffscreenCanvas fuera del hilo principal) ----------
  function workerPost(msg, transfer) {
    try { S.worker && S.worker.postMessage(msg, transfer || []); } catch (_) {}
  }

  function onWorkerMsg(ev) {
    const m = ev.data || {};
    if (m.t === 'wstat') {
      S.renderFps = m.fps;
      S.decLat = m.decLat;
      S.queue = m.queue;
      S.framesDecoded = m.framesDecoded;
      S.decodeErrors = m.decodeErrors;
    } else if (m.t === 'needkey') {
      send({ t: 'needkey' });
    } else if (m.t === 'fallback') {
      fallbackJpeg();
    }
  }

  function initWorker() {
    if (S.workerProbing) return S.workerProbing;
    S.workerProbing = new Promise((resolve) => {
      if (typeof Worker === 'undefined' || !canvas.transferControlToOffscreen) { resolve(false); return; }
      if (typeof VideoDecoder === 'undefined' || typeof EncodedVideoChunk === 'undefined') { resolve(false); return; }
      let w;
      try { w = new Worker('/static/worker.js?v=' + BUILD); } catch (_) { resolve(false); return; }
      let settled = false;
      const done = (ok) => { if (settled) return; settled = true; resolve(ok); };
      w.onmessage = (ev) => {
        const m = ev.data || {};
        if (m.t !== 'probe') return;
        if (!m.vdec || !m.oc || !m.bmp) { try { w.terminate(); } catch (_) {} done(false); return; }
        let off;
        try { off = canvas.transferControlToOffscreen(); } catch (_) { try { w.terminate(); } catch (_) {} done(false); return; }
        S.worker = w;
        S.workerActive = true;
        w.onmessage = onWorkerMsg;
        w.postMessage({ t: 'init', canvas: off }, [off]);
        done(true);
      };
      w.onerror = () => { if (!settled) { try { w.terminate(); } catch (_) {} done(false); } };
      w.postMessage({ t: 'probe' });
      setTimeout(() => { if (!settled) { try { w.terminate(); } catch (_) {} done(false); } }, 1500);
    });
    return S.workerProbing;
  }

  function sendConfigToWorker() {
    if (!S.workerActive || !S.worker) return;
    workerPost({
      t: 'config', mode: S.mode,
      codec: (S.config && S.config.codec) || (S.decoderBase && S.decoderBase.codec),
      w: S.streamW, h: S.streamH,
    });
  }

  function send(obj) {
    if (S.ws && S.ws.readyState === WebSocket.OPEN) S.ws.send(JSON.stringify(obj));
  }

  async function connect() {
    if (S.authFailed) return;
    S.mode = S.forceJpeg ? 'jpeg' : ((await canDecodeH264()) ? 'h264' : 'jpeg');
    if (S.mode === 'h264' && !S.workerActive) await initWorker();
    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const url = `${proto}//${location.host}/ws?k=${encodeURIComponent(token)}`;
    showHint(S.mode === 'jpeg'
      ? (S.forceJpeg ? 'Modo JPEG (H.264 no compatible).' : 'Este navegador no tiene WebCodecs H.264: <b>modo JPEG</b> (compatible, menos fluido).')
      : 'Conectando con Lab1…');
    setDot('warn');
    const ws = new WebSocket(url);
    S.ws = ws;
    ws.binaryType = 'arraybuffer';
    const openTimer = setTimeout(() => {
      if (ws.readyState !== WebSocket.OPEN) { try { ws.close(); } catch (_) {} }
    }, 7000);
    ws.onopen = () => {
      clearTimeout(openTimer);
      S.reconnects = 0;
      setDot('ok');
      hideHint();
      send({ t: 'hello', mode: S.mode, ua: navigator.userAgent, v: BUILD });
      acquireWake();
    };
    ws.onmessage = (e) => {
      if (typeof e.data === 'string') {
        let m; try { m = JSON.parse(e.data); } catch (_) { return; }
        if (m.t === 'config') {
          S.config = m;
          S.streamW = m.w; S.streamH = m.h;
          S.mode = m.mode === 'jpeg' ? 'jpeg' : 'h264';
          S.waitingKey = true; // el encoder nuevo empieza con IDR
          if (S.workerActive) {
            sendConfigToWorker();
            fitCanvas();
          } else {
            if (canvas.width !== m.w || canvas.height !== m.h) {
              canvas.width = m.w; canvas.height = m.h;
              fitCanvas();
            }
            if (m.mode === 'h264') {
              // Solo reconfigurar si cambia codec o tamano: un reinicio por
              // ABR/keyframe no debe tirar el decoder ni congelar la imagen.
              const b = S.decoderBase;
              if (!b || b.codec !== m.codec || b.codedWidth !== m.w || b.codedHeight !== m.h) {
                configureDecoder(m.codec, m.w, m.h);
              }
            } else {
              closeDecoder();
              S.decoderBase = null;
            }
          }
          hideHint();
        } else if (m.t === 'auth_error') {
          S.authFailed = true;
          setDot('');
          showHint('<b>Token incorrecto o caducado.</b><br>Abre el enlace completo de Lab1 (el de <i>remotelab url</i>) entero, incluido el <span class="dim">#k=…</span> o el <span class="dim">?k=…</span> del final.<br><span class="dim">Si el enlace se cortó al copiarlo, vuelve a copiarlo desde la terminal con <i>remotelab url</i>.</span>');
        } else if (m.t === 'role') {
          S.controller = !!m.controller;
        } else if (m.t === 'stats') {
          S.srvFps = m.fps; S.srvKbps = m.kbps;
          if (m.lat !== undefined && m.lat !== null) S.srvLat = m.lat;
          if (m.rtt !== undefined && m.rtt !== null) S.srvRtt = m.rtt;
          if (m.controller !== undefined) S.controller = !!m.controller;
        } else if (m.t === 'sping') {
          send({ t: 'spong', ts: m.ts });
        } else if (m.t === 'reload') {
          // El servidor tiene otra version del cliente: recargar una vez.
          try {
            const last = +sessionStorage.getItem('lab1_reload') || 0;
            if (Date.now() - last > 15000) {
              sessionStorage.setItem('lab1_reload', String(Date.now()));
              location.reload();
            }
          } catch (_) {}
        } else if (m.t === 'pong') {
          S.rtt = Math.round(performance.now() - m.ts);
        } else if (m.t === 'clip') {
          S.remoteClip = m.text;
          if (navigator.clipboard && document.hasFocus()) {
            navigator.clipboard.writeText(m.text).catch(() => {});
          }
        }
      } else {
        S.gotBinary = true;
        if (S.workerActive) {
          // Transferencia zero-copy al worker: decodifica y pinta alli.
          workerPost({ t: 'bin', mode: S.mode, buf: e.data }, [e.data]);
        } else if (S.mode === 'jpeg') {
          const blob = new Blob([e.data], { type: 'image/jpeg' });
          createImageBitmap(blob).then((bmp) => {
            if (S.latest && S.latestIsVideo) { try { S.latest.close(); } catch (_) {} }
            S.latest = bmp; S.latestIsVideo = false;
          }).catch(() => {});
        } else {
          handleVideoFrame(e.data);
        }
      }
    };
    ws.onclose = (ev) => {
      clearTimeout(openTimer);
      if (S.ws !== ws) return; // conexión vieja: ya hay otra en curso
      if (S.authFailed) return; // no reintentar: el hint ya explica el token
      setDot('');
      closeDecoder();
      const delay = Math.min(1000 * Math.pow(2, S.reconnects++), 8000);
      showHint(`Sin conexión con Lab1 (${ev.code || 'red'}). Reintentando en ${(delay / 1000).toFixed(0)} s…`);
      clearTimeout(S.reconnectTimer);
      S.reconnectTimer = setTimeout(connect, delay);
    };
    ws.onerror = () => { try { ws.close(); } catch (_) {} };
  }

  setInterval(() => {
    if (S.ws && S.ws.readyState === 1) {
      S.pingTs = performance.now();
      send({ t: 'ping', ts: S.pingTs });
      if (!S.workerActive) S.queue = S.decoder ? S.decoder.decodeQueueSize : -1;
    }
  }, 2000);

  // ---------- render ----------
  let lastRenderT = performance.now();
  let lastReportT = 0;
  function loop(now) {
    if (S.latest) {
      const c2 = getCtx();
      if (c2) { try { c2.drawImage(S.latest, 0, 0, canvas.width, canvas.height); } catch (_) {} }
      try { S.latest.close(); } catch (_) {}
      S.latest = null;
      framesInSec++;
    }
    // Si WebKit acepto el config y llegan frames pero no decodifica nada,
    // no dejar la pantalla colgada: pasar a JPEG una sola vez. Si no ha
    // llegado ningun frame (escritorio quieto), no hay nada que juzgar.
    // Con worker, esta vigilancia vive dentro del propio worker.
    if (!S.workerActive && !S.forceJpeg && S.mode === 'h264' && S.configAt && S.gotBinary && S.framesDecoded === 0
        && now - S.configAt > 5000) {
      fallbackJpeg();
    }
    if (now - lastRenderT >= 1000) {
      if (!S.workerActive) {
        S.renderFps = framesInSec;
        S.decLat = S.decLatN ? Math.round(S.decLatSum / S.decLatN) : 0;
        S.queue = S.decoder ? S.decoder.decodeQueueSize : -1;
      }
      framesInSec = 0; S.decLatSum = 0; S.decLatN = 0;
      lastRenderT = now;
      // Reporte al servidor (queda en el journal): asi se puede ver que pasa
      // en el navegador real sin abrir la consola del dispositivo.
      if (now - lastReportT >= 5000 && S.ws && S.ws.readyState === 1) {
        lastReportT = now;
        send({ t: 'cstat', fps: S.renderFps, dec: S.decLat, q: S.queue, mode: S.mode,
               worker: S.workerActive, vw: innerWidth, vh: innerHeight, dpr: Math.round((devicePixelRatio || 1) * 100) / 100 });
      }
      if (!statsEl.classList.contains('hidden')) {
        statsEl.textContent =
          `Lab1 · ${S.mode} ${canvas.width}x${canvas.height}\n` +
          `render ${S.renderFps} fps · servidor ${S.srvFps} fps · dec ${S.decLat} ms\n` +
          `${S.srvKbps} kbps · cola ${S.queue} · red ${S.rtt}/${S.srvRtt ?? '-'} ms · enc ${S.srvLat ?? '-'} ms\n` +
          `control total · ${S.mode === 'jpeg' ? 'sin WebCodecs' : (S.workerActive ? 'WebCodecs worker' : 'WebCodecs')}`;
      }
    }
    requestAnimationFrame(loop);
  }
  requestAnimationFrame(loop);

  // ---------- layout ----------
  function fitCanvas() {
    const vw = innerWidth, vh = innerHeight;
    const cw = S.streamW || canvas.width, ch = S.streamH || canvas.height;
    const scale = Math.min(vw / cw, vh / ch);
    canvas.style.width = Math.round(cw * scale) + 'px';
    canvas.style.height = Math.round(ch * scale) + 'px';
  }
  function applyZoom() {
    zoomwrap.style.transform = `translate(${S.panX}px, ${S.panY}px) scale(${S.zoom})`;
  }
  function resetZoom() { S.zoom = 1; S.panX = 0; S.panY = 0; applyZoom(); }
  addEventListener('resize', fitCanvas);

  function normPos(clientX, clientY) {
    const r = canvas.getBoundingClientRect();
    return {
      x: Math.min(1, Math.max(0, (clientX - r.left) / r.width)),
      y: Math.min(1, Math.max(0, (clientY - r.top) / r.height)),
    };
  }

  // ---------- puntero ----------
  // Coalescencia: los ratones de Mac pueden emitir 120-1000 eventos/s. Al
  // servidor solo le interesa la ultima posicion; enviamos como maximo ~120/s
  // (8 ms) sin perder el ultimo movimiento, y siempre vaciamos antes de un
  // boton/tecla para conservar el orden.
  const mv = { kind: null, x: 0, y: 0, dx: 0, dy: 0, timer: 0, lastAt: 0 };
  function flushMove() {
    if (mv.timer) { clearTimeout(mv.timer); mv.timer = 0; }
    if (mv.kind === 'abs') send({ t: 'pointer', x: mv.x, y: mv.y });
    else if (mv.kind === 'rel') send({ t: 'rel', dx: mv.dx, dy: mv.dy });
    mv.kind = null; mv.dx = 0; mv.dy = 0; mv.lastAt = performance.now();
  }
  function scheduleMove() {
    if (mv.timer) return;
    const wait = Math.max(0, 8 - (performance.now() - mv.lastAt));
    if (wait <= 0) flushMove();
    else mv.timer = setTimeout(flushMove, wait);
  }
  function queueAbs(x, y) {
    mv.kind = 'abs'; mv.x = x; mv.y = y;
    if (performance.now() - mv.lastAt >= 8) flushMove(); else scheduleMove();
  }
  function queueRel(dx, dy) {
    if (mv.kind === 'rel') { mv.dx += dx; mv.dy += dy; }
    else { mv.kind = 'rel'; mv.dx = dx; mv.dy = dy; }
    if (performance.now() - mv.lastAt >= 8) flushMove(); else scheduleMove();
  }
  const pointers = new Map();
  let pinch = null;
  canvas.addEventListener('contextmenu', (e) => e.preventDefault());
  canvas.addEventListener('pointerdown', (e) => {
    try { canvas.setPointerCapture(e.pointerId); } catch (_) {}
    pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
    pokeBar();
    if (pointers.size === 2) {
      const [a, b] = [...pointers.values()];
      pinch = { d: Math.hypot(a.x - b.x, a.y - b.y), zoom: S.zoom, midX: (a.x + b.x) / 2, midY: (a.y + b.y) / 2, panX: S.panX, panY: S.panY };
      return;
    }
    if (document.pointerLockElement === canvas) return;
    const p = normPos(e.clientX, e.clientY);
    mv.kind = 'abs'; mv.x = p.x; mv.y = p.y;
    flushMove();
    send({ t: 'button', btn: e.button === 2 ? 2 : e.button === 1 ? 1 : 0, down: true });
  });
  canvas.addEventListener('pointermove', (e) => {
    pokeBar();
    if (pointers.has(e.pointerId)) pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
    if (pinch && pointers.size === 2) {
      const [a, b] = [...pointers.values()];
      const d = Math.hypot(a.x - b.x, a.y - b.y);
      const midX = (a.x + b.x) / 2, midY = (a.y + b.y) / 2;
      S.zoom = Math.min(4, Math.max(1, pinch.zoom * (d / Math.max(1, pinch.d))));
      S.panX = pinch.panX + (midX - pinch.midX);
      S.panY = pinch.panY + (midY - pinch.midY);
      if (S.zoom === 1) { S.panX = 0; S.panY = 0; }
      applyZoom();
      return;
    }
    if (document.pointerLockElement === canvas) {
      queueRel(e.movementX || 0, e.movementY || 0);
      return;
    }
    const p = normPos(e.clientX, e.clientY);
    queueAbs(p.x, p.y);
  });
  const endPointer = (e) => {
    pointers.delete(e.pointerId);
    if (pointers.size < 2) pinch = null;
    if (document.pointerLockElement === canvas) return;
    flushMove();
    if (e.type === 'pointerup') send({ t: 'button', btn: e.button === 2 ? 2 : e.button === 1 ? 1 : 0, down: false });
  };
  canvas.addEventListener('pointerup', endPointer);
  canvas.addEventListener('pointercancel', endPointer);
  canvas.addEventListener('dblclick', () => { if (S.zoom > 1) resetZoom(); });
  canvas.addEventListener('wheel', (e) => {
    e.preventDefault();
    pokeBar();
    const steps = Math.max(-6, Math.min(6, Math.round(e.deltaY / 40) || Math.sign(e.deltaY)));
    flushMove();
    if (steps) send({ t: 'wheel', axis: e.deltaX ? 1 : 0, steps: e.deltaX ? steps : -steps });
  }, { passive: false });

  // ---------- teclado ----------
  const MOD_CODES = new Set(['AltLeft', 'AltRight', 'ControlLeft', 'ControlRight', 'ShiftLeft', 'ShiftRight', 'MetaLeft', 'MetaRight']);
  function sendKey(codeName, down) {
    const code = EVDEV[codeName];
    if (!code) return;
    if (down) S.pressed.add(code); else S.pressed.delete(code);
    send({ t: 'key', code, down });
  }
  function releaseAllKeys() {
    for (const code of S.pressed) send({ t: 'key', code, down: false });
    S.pressed.clear();
    S.metaSent = false;
  }
  addEventListener('blur', releaseAllKeys);
  document.addEventListener('visibilitychange', () => { if (document.hidden) releaseAllKeys(); });
  function metaAround(down, event) {
    if (!event.metaKey || MOD_CODES.has(event.code)) return;
    if (down && !S.metaSent) { sendKey('MetaLeft', true); S.metaSent = true; }
    if (!down && S.metaSent) { sendKey('MetaLeft', false); S.metaSent = false; }
  }
  addEventListener('keydown', (e) => {
    if (document.activeElement === kbd) return; // teclado movil (input events)
    if (e.code === 'F9') { // mostrar/ocultar barra sin enviar nada al remoto
      e.preventDefault();
      if (bar.classList.contains('hidden')) showBar(); else hideBar(true);
      return;
    }
    pokeBar();
    if (['Tab', 'Backspace', 'Space', 'ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight'].includes(e.code)) e.preventDefault();
    flushMove();
    metaAround(true, e);
    sendKey(e.code, true);
  });
  addEventListener('keyup', (e) => {
    if (document.activeElement === kbd) return;
    flushMove();
    sendKey(e.code, false);
    metaAround(false, e);
    if (e.code === 'MetaLeft' || e.code === 'MetaRight') S.metaSent = false;
  });
  // teclado movil: diferencia de texto del input oculto
  let lastKbdVal = '';
  kbd.addEventListener('input', () => {
    const v = kbd.value;
    if (v.length > lastKbdVal.length && v.startsWith(lastKbdVal)) {
      for (const ch of v.slice(lastKbdVal.length)) tapChar(ch);
    } else if (v.length < lastKbdVal.length) {
      const n = lastKbdVal.length - v.length;
      for (let i = 0; i < n; i++) tapChar('\b');
    }
    lastKbdVal = v;
  });
  function tapChar(ch) {
    if (ch === '\b') { sendKey('Backspace', true); sendKey('Backspace', false); return; }
    const upper = ch >= 'A' && ch <= 'Z';
    const codeName = CHAR_TO_CODE[upper ? ch.toLowerCase() : ch];
    if (!codeName) return;
    if (upper || '!@#$%^&*()_+?'.includes(ch)) sendKey('ShiftLeft', true);
    sendKey(codeName, true); sendKey(codeName, false);
    if (upper || '!@#$%^&*()_+?'.includes(ch)) sendKey('ShiftLeft', false);
  }

  // ---------- barra / botones ----------
  let barTimer = null;
  function showBar() {
    S.barManual = false;
    bar.classList.remove('hidden');
    pokeBar();
  }
  function hideBar(manual) {
    if (manual) S.barManual = true;
    bar.classList.add('hidden');
  }
  let pokeAt = 0;
  function pokeBar() {
    if (S.barManual) return; // oculta a mano: solo la pestaña LAB1 o F9 la devuelve
    const now = performance.now();
    if (!bar.classList.contains('hidden') && now - pokeAt < 250) return;
    pokeAt = now;
    bar.classList.remove('hidden');
    clearTimeout(barTimer);
    barTimer = setTimeout(() => bar.classList.add('hidden'), 3500);
  }
  addEventListener('pointermove', pokeBar, { passive: true });
  pokeBar();
  $('btnMin').addEventListener('click', () => hideBar(true));
  $('handle').addEventListener('click', () => {
    if (bar.classList.contains('hidden')) showBar(); else hideBar(true);
  });

  $('btnFull').addEventListener('click', () => {
    if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
    else document.documentElement.requestFullscreen().catch(() => {});
  });
  $('btnStats').addEventListener('click', (e) => {
    statsEl.classList.toggle('hidden');
    e.currentTarget.classList.toggle('active', !statsEl.classList.contains('hidden'));
  });
  $('btnPointerLock').addEventListener('click', () => {
    if (document.pointerLockElement === canvas) document.exitPointerLock();
    else canvas.requestPointerLock();
  });
  $('btnKbd').addEventListener('click', () => {
    if (document.activeElement === kbd) kbd.blur();
    else { kbd.focus({ preventScroll: true }); }
  });
  $('btnClip').addEventListener('click', async () => {
    try {
      const text = await navigator.clipboard.readText();
      if (text) send({ t: 'clip', text });
    } catch (_) {
      if (S.remoteClip && navigator.clipboard) navigator.clipboard.writeText(S.remoteClip).catch(() => {});
    }
  });
  document.addEventListener('paste', (e) => {
    const text = e.clipboardData && e.clipboardData.getData('text');
    if (text) send({ t: 'clip', text });
  });
  document.addEventListener('pointerlockchange', () => {
    $('btnPointerLock').classList.toggle('active', document.pointerLockElement === canvas);
  });
  document.addEventListener('visibilitychange', () => { if (!document.hidden) acquireWake(); });

  async function acquireWake() {
    try { if (navigator.wakeLock && !S.wakeLock) S.wakeLock = await navigator.wakeLock.request('screen'); } catch (_) {}
  }

  // ---------- arranque ----------
  fitCanvas();
  // Sin token en el fragmento tambien intentamos conectar: la cookie lab1_k
  // (fijada al abrir el enlace ?k=...) puede autenticar. Si tampoco vale,
  // el servidor responde auth_error y el hint lo explica sin bucle infinito.
  connect();
})();
