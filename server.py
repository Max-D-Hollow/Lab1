#!/usr/bin/env python3
"""Lab1 - escritorio remoto para navegador de la sesion Hyprland actual.

Captura: capturer propio (ext-image-copy-capture, rawvideo yuv420p) una sola
vez para todos los clientes; dentro lleva un encoder libx264 nativo por
cliente (H.264 Annex-B con AUD) o MJPEG fallback -> WebSocket unico por cliente.
Cliente: WebCodecs (VideoDecoder + OffscreenCanvas en worker, con fallback al
hilo principal) o JPEG si no hay WebCodecs.
Input: proceso injector (virtual pointer/keyboard Wayland), solo el cliente
controlador. Auth: token compartido en el enlace (#k=... -> ?k=... en el WS).
El endpoint admin /_/status.json solo responde en loopback con X-Lab1-Token.
"""
import asyncio
import collections
import glob
import hashlib
import json
import os
import re
import secrets
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

from aiohttp import web, WSMsgType

BASE = Path(__file__).resolve().parent
WWW = BASE / "www"
INJECTOR_BIN = BASE / "injector"
CAPTURE_BIN = BASE / "capturer"
CONFIG_DIR = Path.home() / ".config" / "lab1"
TOKEN_FILE = CONFIG_DIR / "token"
PORT = int(os.environ.get("LAB1_PORT", "6090"))
BUILD = "20261223c"  # version del cliente; si no coincide, el navegador recarga
# Protocolo de paquetes del capturer (stdout): cabecera de 24 bytes + payload.
#   client_id 0 + FLAG_RAW = frame crudo yuv420p (solo fallback JPEG)
#   client_id N            = AU H.264 Annex-B del encoder del cliente N
PKT_MAGIC = 0x4B50314C
PKT_HDR = struct.Struct("<IIIIQ")
FLAG_KEY = 1
FLAG_RAW = 2
OUT_QUEUE_MAX = 2  # cola minima: presupuesto de latencia, nunca encolar segundos
# Escalera ABR (solo H.264, siempre a 1080p): si el camino (p.ej. relay DERP)
# no da, se baja solo el bitrate antes que acumular latencia o congelar.
ABR_STEPS = [6000, 4000, 2500, 1500]

PRESETS = {
    "alta": {"w": 1920, "h": 1080, "vb": "6000k"},
}
BTN_MAP = {0: 272, 1: 274, 2: 273}  # boton JS -> BTN_LEFT/MIDDLE/RIGHT (evdev)


def log(*args):
    print(f"[lab1 {time.strftime('%H:%M:%S')}]", *args, flush=True)


def load_or_create_token() -> str:
    CONFIG_DIR.mkdir(parents=True, exist_ok=True)
    if TOKEN_FILE.exists():
        tok = TOKEN_FILE.read_text().strip()
        if tok:
            return tok
    tok = secrets.token_hex(24)
    TOKEN_FILE.write_text(tok + "\n")
    TOKEN_FILE.chmod(0o600)
    log("token creado en", TOKEN_FILE)
    return tok


def ensure_wayland_env() -> str:
    cur = os.environ.get("WAYLAND_DISPLAY")
    runtime = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    if cur and (Path(runtime) / cur).exists():
        return cur
    cands = [p for p in glob.glob(os.path.join(runtime, "wayland-*")) if not p.endswith("-lock")]
    cands.sort()
    if cands:
        name = os.path.basename(cands[0])
        os.environ["WAYLAND_DISPLAY"] = name
        return name
    return cur or ""


def detect_output():
    """(nombre, ancho, alto) de la salida principal via hyprctl -j."""
    try:
        out = subprocess.run(["hyprctl", "monitors", "-j"], capture_output=True, text=True, timeout=5)
        data = json.loads(out.stdout)
        for m in data:
            if m.get("focused") or data.index(m) == 0:
                return m.get("name", "Virtual-1"), int(m.get("width", 1920)), int(m.get("height", 1080))
    except Exception as e:
        log("hyprctl monitors fallo:", e)
    return "Virtual-1", 1920, 1080


def detect_tail_ip():
    try:
        out = subprocess.run(["ip", "-4", "-j", "addr", "show", "tailscale0"],
                               capture_output=True, text=True, timeout=5)
        data = json.loads(out.stdout)
        for ifc in data:
            for a in ifc.get("addr_info", []):
                if a.get("family") == "inet" and a.get("local"):
                    return a["local"]
    except Exception:
        pass
    cfg = CONFIG_DIR / "config.json"
    if cfg.exists():
        try:
            return json.loads(cfg.read_text()).get("tail_ip")
        except Exception:
            pass
    return None


def classify_ua(ua: str):
    u = ua or ""
    os_name = ("iPad" if "iPad" in u else "iPhone" if "iPhone" in u else
               "Android" if "Android" in u else "macOS" if "Macintosh" in u else
               "Windows" if "Windows" in u else "Linux" if "Linux" in u else "?")
    if "Helium" in u:
        br = "Helium"
    elif "Brave" in u:
        br = "Brave"
    elif "Edg" in u:
        br = "Edge"
    elif "CriOS" in u or "Chrome" in u:
        br = "Chrome"
    elif "FxiOS" in u or "Firefox" in u:
        br = "Firefox"
    elif "Safari" in u:
        br = "Safari"
    else:
        br = (u.split("/")[0] or "?")[:24]
    return br, os_name


# ------------------------- divisores de stream -------------------------

def find_starts(buf: bytearray):
    starts = []
    i = 0
    n = len(buf)
    while i + 3 < n:
        if buf[i] == 0 and buf[i + 1] == 0 and buf[i + 2] == 1:
            starts.append((i, 3)); i += 3
        elif buf[i] == 0 and buf[i + 1] == 0 and buf[i + 2] == 0 and buf[i + 3] == 1:
            starts.append((i, 4)); i += 4
        else:
            i += 1
    return starts


def au_is_keyframe(au: bytes) -> bool:
    for _, ln in find_starts(bytearray(au)):
        hdr_idx = au.find(b"\x00\x00\x01")  # aproximado, suficiente para IDR (0x65)
        break
    # busqueda directa de patron IDR con start codes de 3 y 4 bytes
    return b"\x00\x00\x00\x01\x65" in au or b"\x00\x00\x01\x65" in au


def extract_codec(au: bytes):
    buf = bytearray(au)
    for idx, ln in find_starts(buf):
        if idx + ln < len(buf) and (buf[idx + ln] & 0x1F) == 7:  # SPS
            sps = bytes(buf[idx + ln: idx + ln + 4])
            if len(sps) >= 4:
                return "avc1.%02X%02X%02X" % (sps[1], sps[2], sps[3])
    return "avc1.42E01E"


class AnnexBSplitter:
    def __init__(self):
        self.buf = bytearray()

    def feed(self, chunk: bytes):
        self.buf.extend(chunk)
        aus = []
        while True:
            starts = find_starts(self.buf)
            if len(starts) < 2:
                break
            # Frontera de AU: NAL AUD (tipo 9, presente con aud=1) tras un slice,
            # o fallback: segundo slice si la AU no lleva AUD (multi-slice x264
            # emitiria varios slices por frame; por eso el AUD manda).
            boundary = None
            has_slice = False
            au_has_aud = False
            for pos, (idx, ln) in enumerate(starts):
                if idx + ln >= len(self.buf):
                    break
                nal = self.buf[idx + ln] & 0x1F
                if nal == 9:
                    if has_slice:
                        boundary = idx
                        break
                    if pos == 0 or not has_slice:
                        au_has_aud = True
                elif nal in (1, 5):
                    if has_slice and not au_has_aud:
                        boundary = idx
                        break
                    has_slice = True
            if boundary is None:
                break
            aus.append(bytes(self.buf[:boundary]))
            del self.buf[:boundary]
        return aus


class JpegSplitter:
    def __init__(self):
        self.buf = bytearray()

    def feed(self, chunk: bytes):
        self.buf.extend(chunk)
        frames = []
        while True:
            soi = self.buf.find(b"\xff\xd8")
            if soi < 0:
                self.buf.clear()
                break
            if soi > 0:
                del self.buf[:soi]
            eoi = self.buf.find(b"\xff\xd9", 2)
            if eoi < 0:
                break
            frames.append(bytes(self.buf[:eoi + 2]))
            del self.buf[:eoi + 2]
        return frames


# ------------------------- inyector -------------------------

class Injector:
    def __init__(self):
        self.proc = None
        self.lock = asyncio.Lock()
        self.ready = False

    async def ensure(self):
        if self.proc and self.proc.returncode is None and self.ready:
            return True
        self.ready = False
        try:
            self.proc = await asyncio.create_subprocess_exec(
                str(INJECTOR_BIN),
                stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
                env=dict(os.environ),
            )
        except Exception as e:
            log("injector: no se pudo arrancar:", e)
            return False
        asyncio.create_task(self._drain_stderr())
        try:
            line = await asyncio.wait_for(self.proc.stdout.readline(), timeout=6)
            log("injector:", line.decode(errors="replace").strip())
            self.ready = b"ready" in line
        except Exception as e:
            log("injector: sin ready:", e)
            self.ready = False
        return self.ready

    async def _drain_stderr(self):
        try:
            while True:
                line = await self.proc.stderr.readline()
                if not line:
                    break
                log("injector|", line.decode(errors="replace").rstrip())
        except Exception:
            pass
        self.ready = False

    async def send(self, cmd: str):
        # Camino rapido: con el injector ya listo, escribir y solo esperar
        # drain si el buffer de salida va cargado. A 120+ Hz de puntero no
        # hace falta lock ni drain por evento.
        proc = self.proc
        if proc is not None and proc.returncode is None and self.ready:
            try:
                proc.stdin.write((cmd + "\n").encode())
                tr = proc.stdin.transport
                if tr is not None and tr.get_write_buffer_size() > 32768:
                    await proc.stdin.drain()
                return
            except Exception as e:
                log("injector: error escribiendo:", e)
                self.ready = False
        async with self.lock:
            if not await self.ensure():
                return
            try:
                self.proc.stdin.write((cmd + "\n").encode())
                tr = self.proc.stdin.transport
                if tr is not None and tr.get_write_buffer_size() > 32768:
                    await self.proc.stdin.drain()
            except Exception as e:
                log("injector: error escribiendo:", e)
                self.ready = False

    async def close(self):
        if self.proc and self.proc.returncode is None:
            try:
                self.proc.stdin.write(b"Q\n")
                await self.proc.stdin.drain()
                await asyncio.wait_for(self.proc.wait(), timeout=2)
            except Exception:
                try:
                    self.proc.kill()
                except Exception:
                    pass


# ------------------------- captura compartida -------------------------

class SharedCapture:
    """Una sola captura de pantalla para todos los clientes.

    Antes cada cliente lanzaba su propio wf-recorder y con 2-3 dispositivos
    conectados se peleaban por la misma salida (cada uno bajaba a ~10-15 fps).
    Ahora un unico capturer lee la salida a maxima tasa y reparte cada frame
    crudo a los codificadores de cada cliente (cada uno con su bitrate/ABR).
    """

    def __init__(self, app: "Lab1"):
        self.app = app
        self.subs = set()
        self.proc = None
        self.tasks = []
        self.running = False
        self.lock = asyncio.Lock()
        self.cmd_lock = asyncio.Lock()
        self.started_evt = asyncio.Event()
        self.last_frame_at = 0.0
        self.last_frame = None

    def _cmd(self):
        if not CAPTURE_BIN.exists():
            log("captura: falta el binario", CAPTURE_BIN)
            return None
        cmd = [str(CAPTURE_BIN), "--output", self.app.out_name]
        capmode = os.environ.get("LAB1_CAPTURE")
        if capmode == "shm":
            cmd.append("--shm")
        elif capmode == "dmabuf":
            cmd.append("--dmabuf")
        if os.environ.get("LAB1_CAPTURE_STATS"):
            cmd.append("--stats")
        return cmd

    async def send_cmd(self, cmd: str):
        """Comando de texto al capturer (stdin): E/B/K/D id y R 0|1."""
        proc = self.proc
        if not proc or proc.returncode is not None:
            return
        async with self.cmd_lock:
            try:
                proc.stdin.write((cmd + "\n").encode())
                await proc.stdin.drain()
            except Exception as e:
                log("captura: error enviando comando:", e)

    async def _on_capture_started(self):
        # El capturer arranca limpio: resincronizar raw y encoders activos.
        any_jpeg = any(c.mode == "jpeg" and not c.dead for c in self.subs)
        await self.send_cmd("R 1" if any_jpeg else "R 0")
        for c in list(self.app.clients.values()):
            if c.mode == "h264" and not c.dead:
                await self.send_cmd(f"E {c.id} {c.target_kbps()}")

    async def add(self, client):
        async with self.lock:
            self.subs.add(client)
            # Un cliente JPEG nuevo ve imagen al instante aunque la pantalla
            # este quieta: reutiliza el ultimo frame crudo capturado.
            if self.running and self.last_frame is not None and client.mode == "jpeg":
                client.feed_raw(self.last_frame, None)
            if not self.running:
                self.running = True
                self.last_frame = None
                self.started_evt = asyncio.Event()
                self.tasks = [asyncio.create_task(self._run())]
                log("captura: iniciada (compartida)")
        try:
            await asyncio.wait_for(self.started_evt.wait(), timeout=4)
        except asyncio.TimeoutError:
            log("captura: el capturer no arranco a tiempo")
        if self.running and not client.dead:
            if client.mode == "h264":
                await self.send_cmd(f"E {client.id} {client.target_kbps()}")
            elif client.mode == "jpeg":
                await self.send_cmd("R 1")

    async def remove(self, client):
        async with self.lock:
            self.subs.discard(client)
            any_jpeg = any(c.mode == "jpeg" and c is not client and not c.dead for c in self.subs)
            if self.running and not any_jpeg:
                await self.send_cmd("R 0")
            if not self.subs and self.running:
                await self._stop_locked()

    async def stop(self):
        async with self.lock:
            if self.running or self.tasks or self.proc:
                await self._stop_locked()

    async def _stop_locked(self):
        self.running = False
        self.started_evt.clear()
        tasks = self.tasks
        self.tasks = []
        for t in tasks:
            t.cancel()
        if tasks:
            try:
                await asyncio.wait_for(
                    asyncio.gather(*tasks, return_exceptions=True), timeout=3)
            except Exception:
                pass
        await self._kill_proc()
        self.last_frame = None
        log("captura: detenida")

    async def _kill_proc(self):
        proc = self.proc
        self.proc = None
        if proc and proc.returncode is None:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except Exception:
                try:
                    proc.terminate()
                except Exception:
                    pass
            try:
                await asyncio.wait_for(proc.wait(), timeout=2)
            except Exception:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except Exception:
                    pass

    async def _drain_stderr(self, stream):
        try:
            while True:
                line = await stream.readline()
                if not line:
                    break
                log("capturer|", line.decode(errors="replace").rstrip())
        except Exception:
            pass

    async def _run(self):
        env = dict(os.environ)
        while self.subs and self.running:
            proc = None
            try:
                cmd = self._cmd()
                if not cmd:
                    raise RuntimeError("sin binario de captura")
                proc = await asyncio.create_subprocess_exec(
                    *cmd, stdin=asyncio.subprocess.PIPE,
                    stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.PIPE, env=env, start_new_session=True)
                self.proc = proc
                asyncio.create_task(self._drain_stderr(proc.stderr))
                self.started_evt.set()
                await self._on_capture_started()
                while self.subs and self.running:
                    hdr = await proc.stdout.readexactly(PKT_HDR.size)
                    magic, cid, ln, flags, ts_ns = PKT_HDR.unpack(hdr)
                    if magic != PKT_MAGIC:
                        log(f"captura: cabecera invalida 0x{magic:08x}; reiniciando")
                        break
                    payload = await proc.stdout.readexactly(ln) if ln else b""
                    ts = ts_ns / 1e9
                    self.last_frame_at = ts
                    if flags & FLAG_RAW:
                        # Frame crudo solo para el fallback JPEG (comando R 1).
                        self.last_frame = payload
                        for c in list(self.subs):
                            if c.mode == "jpeg" and not c.dead:
                                c.feed_raw(payload, ts)
                    else:
                        c = self.app.clients.get(cid)
                        if c is not None and c.mode == "h264" and not c.dead:
                            await self.app.deliver_encoded(c, payload, ts, bool(flags & FLAG_KEY))
            except asyncio.CancelledError:
                raise
            except asyncio.IncompleteReadError:
                if self.running:
                    log("captura: proceso termino; reiniciando")
            except Exception as e:
                if self.running:
                    log("captura: error:", e)
            finally:
                self.started_evt.clear()
                if proc is not None and self.proc is proc:
                    await self._kill_proc()
            if not self.subs or not self.running:
                break
            await asyncio.sleep(0.3)
        self.running = False


# ------------------------- clientes -------------------------

_next_id = 1


class Client:
    def __init__(self, ws, ip, ua):
        global _next_id
        self.id = _next_id
        _next_id += 1
        self.ws = ws
        self.ip = ip
        self.ua = ua or ""
        self.browser, self.device_os = classify_ua(ua)
        self.connected_at = time.monotonic()
        self.controller = False
        self.mode = "h264"
        self.quality = "alta"  # siempre maxima calidad 1080p
        self.out_q = asyncio.Queue(maxsize=OUT_QUEUE_MAX)
        self.raw_q = asyncio.Queue(maxsize=1)   # solo el frame mas reciente: minima latencia
        self.enc_proc = None     # ffmpeg solo codifica (la captura es compartida)
        self.procs = []          # proceso(s) del encoder actual
        self.tasks = []
        self.config_codec = None
        self.pipeline_frames = 0
        self.last_key_req = 0.0
        self.frames_sent = 0
        self.bytes_sent = 0
        self.dropped = 0
        self.dropped_raw = 0
        self.net_drops = 0
        self.need_key = False    # tras descartar, esperar al siguiente keyframe
        self.frame_log = collections.deque()   # (ts, bytes)
        self.last_input_at = 0.0
        self.dead = False
        self.abr_idx = 0
        self.abr_last = 0.0
        self.dropped_last = 0
        self.vb_override = None  # kbps int o None
        self.restart_task = None
        self.raw_ts = collections.deque(maxlen=240)  # ts de captura (solo JPEG)
        self.enc_lat_sum = 0.0
        self.enc_lat_n = 0
        self.enc_lat_max = 0.0
        self.rtt_ms = None
        self.app_rtt_ms = None
        self.ping_sent = None
        self.send_lat_sum = 0.0
        self.send_lat_n = 0
        self.send_lat_max = 0.0
        self.last_key_cmd = 0.0

    def target_kbps(self):
        if self.vb_override:
            return int(self.vb_override)
        return int(str(PRESETS[self.quality]["vb"]).rstrip("k"))

    @property
    def label(self):
        return f"{self.browser} · {self.device_os}"

    def stats(self):
        now = time.monotonic()
        while self.frame_log and self.frame_log[0][0] < now - 2.0:
            self.frame_log.popleft()
        n = len(self.frame_log)
        b = sum(x[1] for x in self.frame_log)
        return {
            "id": self.id,
            "ip": self.ip,
            "browser": self.browser,
            "device": self.device_os,
            "label": self.label,
            "ua": self.ua[:110],
            "connected_s": int(now - self.connected_at),
            "controller": self.controller,
            "mode": self.mode,
            "quality": self.quality,
            "fps": round(n / 2.0, 1),
            "kbps": int(b * 8 / 2.0 / 1000),
            "frames": self.frames_sent,
            "dropped": self.dropped,
            "dropped_raw": self.dropped_raw,
            "net_drops": self.net_drops,
            "lat_ms": round(self.enc_lat_sum / self.enc_lat_n, 1) if self.enc_lat_n else None,
            "lat_max_ms": round(self.enc_lat_max, 1) if self.enc_lat_n else None,
            "rtt_ms": round(self.rtt_ms, 1) if self.rtt_ms is not None else None,
            "app_rtt_ms": round(self.app_rtt_ms, 1) if self.app_rtt_ms is not None else None,
            "send_ms": round(self.send_lat_sum / self.send_lat_n, 1) if self.send_lat_n else None,
            "send_max_ms": round(self.send_lat_max, 1) if self.send_lat_n else None,
            "last_input_s": int(now - self.last_input_at) if self.last_input_at else None,
        }

    def feed_raw(self, data, ts=None):
        """Recibe un frame crudo de la captura compartida (sin bloquear)."""
        if self.dead:
            return
        try:
            self.raw_q.put_nowait((data, ts))
        except asyncio.QueueFull:
            # El codificador va tarde: tirar el mas viejo y quedarse con el nuevo.
            try:
                self.raw_q.get_nowait()
            except asyncio.QueueEmpty:
                pass
            self.dropped_raw += 1
            self.dropped += 1
            try:
                self.raw_q.put_nowait((data, ts))
            except asyncio.QueueFull:
                self.dropped_raw += 1
                self.dropped += 1


class Lab1:
    def __init__(self, token, out_name, out_w, out_h, tail_ip):
        self.token = token
        self.out_name = out_name
        self.out_w = out_w
        self.out_h = out_h
        self.tail_ip = tail_ip
        self.clients = {}   # id -> Client
        self.rejected = collections.deque(maxlen=20)
        self.injector = Injector()
        self.capture = SharedCapture(self)
        self.started_at = time.monotonic()
        self.last_clip = None
        self.last_clip_set_by_us = None
        self._pressed = set()       # espejo de teclas abajo (watchdog anti-pegado)
        self._last_key_at = 0.0

    # ---------- registro ----------
    def register(self, client: Client):
        # Sin rol de lectura: quien abre el enlace con token, controla.
        client.controller = True
        self.clients[client.id] = client
        log(f"cliente #{client.id} conectado {client.ip} {client.label} controller={client.controller}")

    async def unregister(self, client: Client):
        self.clients.pop(client.id, None)
        if client.restart_task:
            client.restart_task.cancel()
            client.restart_task = None
        await self.stop_pipeline(client)
        await self.capture.remove(client)
        log(f"cliente #{client.id} desconectado ({client.label} {client.ip})")
        if client.controller:
            await self.injector.send("U")  # nunca dejar teclas pegadas en el escritorio
        if not client.controller:
            return
        # promociona al cliente mas antiguo restante
        if self.clients:
            nxt = min(self.clients.values(), key=lambda c: c.connected_at)
            nxt.controller = True
            log(f"cliente #{nxt.id} pasa a ser controlador")
            await self.send_json(nxt, {"t": "role", "controller": True})

    async def make_controller(self, client: Client):
        if client.controller:
            return
        await self.injector.send("U")  # soltar lo que el controlador anterior tuviera pulsado
        for c in self.clients.values():
            if c.controller:
                c.controller = False
                await self.send_json(c, {"t": "role", "controller": False})
        client.controller = True
        await self.send_json(client, {"t": "role", "controller": True})
        log(f"cliente #{client.id} toma el control")

    async def send_json(self, client: Client, obj):
        try:
            await client.ws.send_str(json.dumps(obj))
        except Exception:
            pass

    # ---------- pipeline ----------
    def preset_dims(self, client: Client):
        # Calidad maxima siempre: nada de 720p/540p. Solo el bitrate baja
        # por ABR si el camino no da; la resolucion y el GOP no cambian.
        p = dict(PRESETS["alta"])
        if client.vb_override:
            p["vb"] = f"{client.vb_override}k"
        w = self.out_w - (self.out_w % 2)
        h = self.out_h - (self.out_h % 2)
        return p, w, h

    async def start_pipeline(self, client: Client):
        if client.dead:
            return
        await self.stop_pipeline(client)
        client.config_codec = None if client.mode == "jpeg" else "avc1.42C02A"
        client.pipeline_frames = 0
        client.need_key = False
        p, w, h = self.preset_dims(client)
        vb_kbps = int(str(p["vb"]).rstrip("k")) if str(p["vb"]).rstrip("k").isdigit() else None
        if client.mode == "jpeg":
            # Fallback sin WebCodecs: ffmpeg MJPEG a 20 fps desde los frames
            # crudos que el capturer sigue entregando (R 1).
            env = dict(os.environ)
            ff_cmd = ["ffmpeg", "-hide_banner", "-loglevel", "error",
                      "-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{self.out_w}x{self.out_h}", "-r", "60",
                      "-i", "pipe:0",
                      "-vf", "fps=20",
                      "-c:v", "mjpeg", "-q:v", "6", "-f", "mjpeg", "pipe:1"]
            try:
                ff = await asyncio.create_subprocess_exec(
                    *ff_cmd, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.PIPE, env=env, start_new_session=True)
            except Exception as e:
                log(f"cliente #{client.id}: error lanzando MJPEG:", e)
                return
            client.enc_proc = ff
            client.procs = [ff]
            client.tasks = [
                asyncio.create_task(self._raw_writer(client, ff.stdin)),
                asyncio.create_task(self._reader(client, ff.stdout, w, h, vb_kbps)),
                asyncio.create_task(self._sender(client)),
                asyncio.create_task(self._drain_ff_stderr(client, ff.stderr)),
                asyncio.create_task(self._ensure_first_frame(client)),
            ]
        else:
            # H.264 nativo con libx264 dentro del capturer: el frame I420 ya
            # esta en memoria, cero pipes, cero ffmpeg, latencia de ~1 frame.
            client.tasks = [
                asyncio.create_task(self._sender(client)),
                asyncio.create_task(self._ensure_first_frame(client)),
            ]
        # config primero: el cliente debe conocer el codec antes del primer AU.
        await self.send_json(client, {
            "t": "config", "mode": client.mode, "codec": client.config_codec,
            "w": w, "h": h, "quality": "alta", "vb": vb_kbps})
        await self.capture.add(client)
        log(f"cliente #{client.id}: pipeline {client.mode} {w}x{h} {p['vb']}")

    def request_restart(self, client: Client, reason: str):
        """Reinicia el pipeline en segundo plano: nunca bloquea el bucle del
        WebSocket (input y ping deben seguir respondiendo al instante)."""
        if client.dead:
            return
        if client.restart_task and not client.restart_task.done():
            return
        async def run():
            try:
                log(f"cliente #{client.id}: {reason}, reiniciando pipeline")
                await self.start_pipeline(client)
            except Exception as e:
                log(f"cliente #{client.id}: restart fallo: {e}")
        client.restart_task = asyncio.create_task(run())

    async def stop_pipeline(self, client: Client):
        for t in client.tasks:
            t.cancel()
        client.tasks = []
        client.enc_proc = None
        if client.mode == "h264":
            # Destruir el encoder nativo del capturer (si sigue vivo).
            await self.capture.send_cmd(f"D {client.id}")
        for proc in client.procs:
            if proc and proc.returncode is None:
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except Exception:
                    try:
                        proc.kill()
                    except Exception:
                        pass
        if client.procs:
            try:
                await asyncio.wait_for(
                    asyncio.gather(*[p.wait() for p in client.procs if p], return_exceptions=True),
                    timeout=1)
            except Exception:
                pass
        client.procs = []
        client.raw_ts.clear()
        client.enc_lat_sum = 0.0
        client.enc_lat_n = 0
        client.enc_lat_max = 0.0
        # Vaciar colas: frames viejos no deben entrar en un pipeline nuevo.
        for q in (client.raw_q, client.out_q):
            while True:
                try:
                    q.get_nowait()
                except asyncio.QueueEmpty:
                    break

    async def _raw_writer(self, client: Client, stdin):
        try:
            while True:
                data, ts = await client.raw_q.get()
                if client.dead:
                    break
                stdin.write(data)
                if ts is not None:
                    client.raw_ts.append(ts)
                await stdin.drain()
        except asyncio.CancelledError:
            raise
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:
            log(f"cliente #{client.id}: raw writer:", e)

    async def _drain_ff_stderr(self, client, stream):
        try:
            while True:
                line = await stream.readline()
                if not line:
                    break
                log(f"cliente #{client.id} ffmpeg|", line.decode(errors="replace").rstrip())
        except Exception:
            pass

    async def _reader(self, client: Client, stdout, w, h, vb_kbps=None):
        """Solo fallback JPEG: parte el stream MJPEG de ffmpeg en frames."""
        splitter = JpegSplitter()
        try:
            while True:
                chunk = await stdout.read(65536)
                if not chunk:
                    break
                for frame in splitter.feed(chunk):
                    if client.raw_ts:
                        ts = client.raw_ts.popleft()
                        lat = (time.monotonic() - ts) * 1000.0
                        client.enc_lat_sum += lat
                        client.enc_lat_n += 1
                        if lat > client.enc_lat_max:
                            client.enc_lat_max = lat
                    client.pipeline_frames += 1
                    try:
                        client.out_q.put_nowait(frame)
                    except asyncio.QueueFull:
                        # Latencia primero: tirar el viejo y quedarse con el nuevo.
                        try:
                            client.out_q.get_nowait()
                            client.dropped += 1
                        except asyncio.QueueEmpty:
                            pass
                        try:
                            client.out_q.put_nowait(frame)
                        except asyncio.QueueFull:
                            client.dropped += 1
        except asyncio.CancelledError:
            raise
        except Exception as e:
            log(f"cliente #{client.id}: reader error:", e)

    async def deliver_encoded(self, client: Client, frame: bytes, ts: float, is_key: bool):
        """AU H.264 del encoder nativo: medir latencia y encolarla al cliente."""
        if client.dead or client.mode != "h264":
            return
        lat = (time.monotonic() - ts) * 1000.0
        client.enc_lat_sum += lat
        client.enc_lat_n += 1
        if lat > client.enc_lat_max:
            client.enc_lat_max = lat
        # Tras una pausa larga (p.ej. la VM despierta tarde) no mandar una
        # rafaga de deltas viejos: tirarlos y pedir un IDR fresco. El keyframe
        # se acepta siempre para no dejar la pantalla congelada.
        if lat > 200.0 and client.pipeline_frames > 0 and not is_key:
            if not client.need_key:
                client.need_key = True
                client.dropped += 1
                now = time.monotonic()
                if now - client.last_key_cmd > 0.2:
                    client.last_key_cmd = now
                    asyncio.create_task(self.capture.send_cmd(f"K {client.id}"))
            return
        if client.pipeline_frames == 0:
            codec = extract_codec(frame)
            if codec and codec != client.config_codec:
                client.config_codec = codec
                await self.send_json(client, {
                    "t": "config", "mode": "h264", "codec": codec,
                    "w": self.out_w, "h": self.out_h, "quality": "alta",
                    "vb": client.target_kbps()})
        client.pipeline_frames += 1
        if client.need_key:
            if not is_key:
                client.dropped += 1
                return
            # Llego el keyframe: descartar lo viejo y reenganchar.
            while True:
                try:
                    client.out_q.get_nowait()
                    client.dropped += 1
                except asyncio.QueueEmpty:
                    break
            client.need_key = False
        try:
            client.out_q.put_nowait(frame)
        except asyncio.QueueFull:
            if is_key:
                # Latencia primero: vaciar lo encolado y quedarse con el
                # keyframe fresco (recuperacion inmediata).
                while True:
                    try:
                        client.out_q.get_nowait()
                        client.dropped += 1
                    except asyncio.QueueEmpty:
                        break
                try:
                    client.out_q.put_nowait(frame)
                except asyncio.QueueFull:
                    client.dropped += 1
            else:
                # Nunca enviar deltas sin su referencia: pedir un IDR al
                # capturer ya mismo (K id) en vez de esperar al keyframe
                # natural del GOP.
                client.need_key = True
                client.dropped += 1
                now = time.monotonic()
                if now - client.last_key_cmd > 0.2:
                    client.last_key_cmd = now
                    asyncio.create_task(self.capture.send_cmd(f"K {client.id}"))

    async def _sender(self, client: Client):
        try:
            while True:
                frame = await client.out_q.get()
                t0 = time.monotonic()
                await client.ws.send_bytes(frame)
                dt = (time.monotonic() - t0) * 1000.0
                client.send_lat_sum += dt
                client.send_lat_n += 1
                if dt > client.send_lat_max:
                    client.send_lat_max = dt
                client.frames_sent += 1
                client.bytes_sent += len(frame)
                client.frame_log.append((time.monotonic(), len(frame)))
        except asyncio.CancelledError:
            raise
        except Exception as e:
            client.dead = True
            log(f"cliente #{client.id}: sender cerrado ({type(e).__name__}: {e})")

    async def _stats_push(self, client: Client):
        try:
            while True:
                await asyncio.sleep(2)
                st = client.stats()
                lat = st["lat_ms"]
                # RTT de red con ping/pong del propio WebSocket (lo responde
                # el stack del navegador, no JS) y RTT de aplicacion (sping).
                client.ping_sent = time.monotonic()
                try:
                    await client.ws.ping(str(client.ping_sent).encode())
                except Exception:
                    pass
                sping_ts = time.monotonic()
                await self.send_json(client, {"t": "sping", "ts": sping_ts})
                await self.send_json(client, {"t": "stats", "fps": st["fps"], "kbps": st["kbps"],
                                              "lat": lat, "rtt": st["rtt_ms"],
                                              "dropped": st["dropped"],
                                              "controller": client.controller})
                send_ms = (client.send_lat_sum / client.send_lat_n) if client.send_lat_n else 0.0
                send_max = client.send_lat_max
                send_n = client.send_lat_n
                if os.environ.get("LAB1_LAT_STATS") and (client.enc_lat_n or send_n):
                    log(f"cliente #{client.id}: latencia captura->encode media={st['lat_ms']}ms "
                        f"max={st['lat_max_ms']}ms n={client.enc_lat_n} "
                        f"envio={send_ms:.1f}ms max={send_max:.1f}ms "
                        f"rtt={st['rtt_ms']} app_rtt={st['app_rtt_ms']} fps={st['fps']} kbps={st['kbps']} "
                        f"cola_drop={client.dropped} net_drop={client.net_drops}")
                client.enc_lat_sum = 0.0
                client.enc_lat_n = 0
                client.enc_lat_max = 0.0
                client.send_lat_sum = 0.0
                client.send_lat_n = 0
                client.send_lat_max = 0.0
                # ABR: descartes, envio bloqueado o RTT disparado = el camino
                # no da para este bitrate (tipico relay DERP/congestion).
                # Bajar el bitrate en caliente (x264_encoder_reconfig) y
                # forzar IDR: sin cortar el stream ni tocar la resolucion.
                if client.mode == "h264":
                    drops = client.dropped - client.dropped_last
                    client.dropped_last = client.dropped
                    now = time.monotonic()
                    rtt_now = st["rtt_ms"] or 0
                    congested = drops > 20 or (send_n and send_ms > 60.0) or (rtt_now > 350 and drops > 3)
                    if congested and now - client.abr_last > 4 and client.abr_idx < len(ABR_STEPS) - 1:
                        client.abr_idx += 1
                        client.abr_last = now
                        vb = ABR_STEPS[client.abr_idx]
                        client.vb_override = vb
                        log(f"cliente #{client.id}: ABR baja bitrate a {vb}k "
                            f"(descartes={drops}/2s envio={send_ms:.0f}ms rtt={rtt_now:.0f}ms)")
                        await self.capture.send_cmd(f"B {client.id} {vb}")
                        await self.capture.send_cmd(f"K {client.id}")
                        await self.send_json(client, {"t": "abr", "quality": "alta", "vb": vb})
        except asyncio.CancelledError:
            raise
        except Exception:
            pass

    async def jiggle_cursor(self):
        """Genera dano minimo (1px ida y vuelta) para que el compositor
        entregue un frame aunque el escritorio este completamente quieto.
        Relativo: siempre provoca movimiento, este donde este el puntero."""
        await self.injector.send("R 1 0")
        await asyncio.sleep(0.03)
        await self.injector.send("R -1 0")

    async def _ensure_first_frame(self, client: Client):
        # Con captura por dano, un escritorio quieto no emite frames hasta
        # que algo cambia. Si el pipeline nuevo no ha producido ninguno,
        # un micro-movimiento del puntero lo fuerza de inmediato.
        try:
            for i in range(16):
                await asyncio.sleep(0.15 if i == 0 else 0.25)
                if client.pipeline_frames > 0 or client.dead or not client.tasks:
                    return
                if i in (0, 4, 8):
                    log(f"cliente #{client.id}: sin primer frame, jiggle de puntero (#{i // 4 + 1})")
                await self.jiggle_cursor()
        except asyncio.CancelledError:
            raise
        except Exception:
            pass

    async def key_watchdog(self):
        # Si un keyup se pierde (pestana en segundo plano, corte de red),
        # la tecla/modificador quedaria pegado en el teclado virtual y
        # envenenaria el estado xkb de TODO el seat (sintoma: CSI-u en
        # cada tecla, tambien en el teclado fisico). Soltar a los 4s.
        while True:
            await asyncio.sleep(1)
            if self._pressed and time.monotonic() - self._last_key_at > 4:
                log("watchdog: liberando teclas sin soltar:", sorted(self._pressed))
                self._pressed.clear()
                await self.injector.send("U")

    # ---------- clipboard ----------
    async def clip_watcher(self):
        while True:
            if not self.clients:
                await asyncio.sleep(1.0)
                continue
            proc = None
            try:
                proc = await asyncio.create_subprocess_exec(
                    "wl-paste", "--no-newline",
                    stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL)
                out, _ = await asyncio.wait_for(proc.communicate(), timeout=3)
                text = out.decode(errors="replace")
                if text and text != self.last_clip and text != self.last_clip_set_by_us and len(text) <= 65536:
                    self.last_clip = text
                    for c in list(self.clients.values()):
                        await self.send_json(c, {"t": "clip", "text": text})
            except Exception:
                if proc is not None and proc.returncode is None:
                    try: proc.kill()
                    except Exception: pass
            await asyncio.sleep(1.0)

    async def set_remote_clip(self, text: str):
        if len(text) > 65536:
            text = text[:65536]
        self.last_clip_set_by_us = text
        self.last_clip = text
        try:
            proc = await asyncio.create_subprocess_exec(
                "wl-copy", stdin=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.DEVNULL)
            await proc.communicate(text.encode())
        except Exception as e:
            log("wl-copy error:", e)

    # ---------- input ----------
    async def handle_input(self, client: Client, obj):
        client.last_input_at = time.monotonic()
        t = obj.get("t")
        inj = self.injector
        if t == "pointer":
            try:
                x = int(float(obj["x"]) * self.out_w)
                y = int(float(obj["y"]) * self.out_h)
            except Exception:
                return
            await inj.send(f"M {x} {y}")
        elif t == "rel":
            try:
                await inj.send(f"R {float(obj.get('dx',0)):.1f} {float(obj.get('dy',0)):.1f}")
            except Exception:
                pass
        elif t == "button":
            btn = BTN_MAP.get(obj.get("btn", 0))
            if btn:
                await inj.send(f"B {btn} {1 if obj.get('down') else 0}")
        elif t == "wheel":
            steps = int(obj.get("steps", 0))
            axis = int(obj.get("axis", 0))
            if steps:
                await inj.send(f"W {axis} {steps}")
        elif t == "key":
            code = int(obj.get("code", 0))
            if code > 0:
                if obj.get("down"):
                    self._pressed.add(code)
                else:
                    self._pressed.discard(code)
                self._last_key_at = time.monotonic()
                await inj.send(f"K {code} {1 if obj.get('down') else 0}")


LAB1: Lab1 = None  # type: ignore


# ------------------------- HTTP/WS -------------------------

def client_ip(request):
    peer = request.transport.get_extra_info("peername")
    ip = peer[0] if peer else "?"
    xff = request.headers.get("X-Forwarded-For", "")
    if xff and ip in ("127.0.0.1", "::1"):
        return xff.split(",")[0].strip()
    return ip


def is_loopback(request):
    peer = request.transport.get_extra_info("peername")
    ip = peer[0] if peer else ""
    return ip in ("127.0.0.1", "::1")


async def index(request):
    if not is_loopback(request) or request.headers.get("X-Forwarded-For"):
        log(f"GET / de {client_ip(request)} {request.headers.get('User-Agent', '')[:60]}")
    resp = web.FileResponse(WWW / "index.html")
    # Enlace ?k=TOKEN: fija cookie para que visitas futuras (marcadores,
    # recargas, apps que pierden el fragmento #k=) autentiquen solas.
    k = request.query.get("k", "")
    if k and secrets.compare_digest(k, LAB1.token):
        secure = request.scheme == "https" or request.headers.get("X-Forwarded-Proto") == "https"
        resp.set_cookie("lab1_k", k, max_age=31536000, path="/",
                        samesite="Lax", secure=secure, httponly=True)
    return resp


async def admin_guard(request):
    return is_loopback(request) and request.headers.get("X-Lab1-Token", "") == LAB1.token


async def status_json(request):
    if not await admin_guard(request):
        return web.json_response({"error": "forbidden"}, status=403)
    now = time.monotonic()
    data = {
        "started_s": int(now - LAB1.started_at),
        "output": {"name": LAB1.out_name, "w": LAB1.out_w, "h": LAB1.out_h},
        "injector": LAB1.injector.ready,
        "clients": [c.stats() for c in sorted(LAB1.clients.values(), key=lambda c: c.id)],
        "rejected": list(LAB1.rejected),
    }
    return web.json_response(data)


async def kick(request):
    if not await admin_guard(request):
        return web.json_response({"error": "forbidden"}, status=403)
    body = await request.json()
    cid = int(body.get("id", -1))
    c = LAB1.clients.get(cid)
    if not c:
        return web.json_response({"error": "no existe"}, status=404)
    log(f"admin: expulsando cliente #{cid}")
    await c.ws.close(code=4408, message=b"kicked")
    return web.json_response({"ok": True})


async def ws_handler(request):
    ua = request.headers.get("User-Agent", "")
    ip = client_ip(request)
    ws = web.WebSocketResponse(heartbeat=20, compress=False, autoping=False)
    try:
        await ws.prepare(request)
    except Exception as e:
        log(f"WS prepare fallo de {ip}: {type(e).__name__}: {e}")
        raise
    try:  # sin Nagle: cada AU_WS es un frame de video, no texto en lote
        sock = ws.transport.get_extra_info("socket")
        if sock is not None:
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except Exception:
        pass
    token_q = request.query.get("k", "") or request.cookies.get("lab1_k", "")
    if not secrets.compare_digest(token_q, LAB1.token):
        LAB1.rejected.append({
            "time": time.strftime("%H:%M:%S"), "ip": ip, "ua": ua[:110],
            "reason": "token ausente/incorrecto"})
        fp = hashlib.sha256(token_q.encode()).hexdigest()[:6] if token_q else "-"
        log(f"rechazado WS de {ip} {classify_ua(ua)} (token invalido k_len={len(token_q)} k_fp={fp} cookie_len={len(request.cookies.get('lab1_k', ''))})")
        try:
            await ws.send_str(json.dumps({"t": "auth_error"}))
        except Exception:
            pass
        await ws.close(code=4401)
        return ws
    client = Client(ws, ip, ua)
    LAB1.register(client)
    stats_task = None
    try:
        # hello con timeout corto
        try:
            msg = await asyncio.wait_for(ws.receive(), timeout=10)
        except Exception:
            msg = None
        if msg is not None and msg.type == WSMsgType.TEXT:
            try:
                hello = json.loads(msg.data)
            except Exception:
                hello = {}
            if hello.get("mode") in ("h264", "jpeg"):
                client.mode = hello["mode"]
            if hello.get("v") != BUILD:
                # Cliente de una version anterior: pedir recarga (los viejos
                # ignoran el mensaje). Evita quedarse con JS obsoleto.
                await LAB1.send_json(client, {"t": "reload"})
        await LAB1.send_json(client, {"t": "role", "controller": client.controller})
        await LAB1.start_pipeline(client)
        stats_task = asyncio.create_task(LAB1._stats_push(client))
        async for msg in ws:
            if msg.type == WSMsgType.TEXT:
                try:
                    obj = json.loads(msg.data)
                except Exception:
                    continue
                t = obj.get("t")
                if t == "take":
                    await LAB1.make_controller(client)
                elif t == "ping":
                    await LAB1.send_json(client, {"t": "pong", "ts": obj.get("ts")})
                elif t == "spong":
                    ts = obj.get("ts")
                    if isinstance(ts, (int, float)):
                        rtt = (time.monotonic() - ts) * 1000.0
                        client.app_rtt_ms = rtt if client.app_rtt_ms is None else client.app_rtt_ms * 0.7 + rtt * 0.3
                elif t == "clip":
                    if client.controller and isinstance(obj.get("text"), str):
                        await LAB1.set_remote_clip(obj["text"])
                elif t == "cstat":
                    # Metricas del navegador real (fps de pintado, latencia de
                    # decodificacion, cola, modo, worker) para diagnosticar
                    # desde el journal sin consola en el dispositivo.
                    try:
                        log(f"cliente #{client.id}: navegador fps={obj.get('fps')} dec={obj.get('dec')}ms "
                            f"cola={obj.get('q')} modo={obj.get('mode')} worker={1 if obj.get('worker') else 0} "
                            f"vista={obj.get('vw')}x{obj.get('vh')}@{obj.get('dpr')}")
                    except Exception:
                        pass
                elif t == "needkey":
                    # El decoder del cliente pide un keyframe fresco. Ahora el
                    # capturer puede forzar un IDR al vuelo (K id): llega en el
                    # siguiente frame sin reiniciar nada. Si la pantalla esta
                    # quieta (sin dano), un micro-movimiento lo provoca.
                    now = time.monotonic()
                    if now - client.last_key_req > 0.25 and not client.dead:
                        client.last_key_req = now
                        if client.mode == "h264":
                            await LAB1.capture.send_cmd(f"K {client.id}")
                            recent = bool(client.frame_log) and client.frame_log[-1][0] > now - 0.7
                            if not recent:
                                log(f"cliente #{client.id}: keyframe pedido (pantalla quieta)")
                                asyncio.create_task(LAB1.jiggle_cursor())
                        else:
                            LAB1.request_restart(client, "keyframe pedido en JPEG")
                elif t in ("pointer", "rel", "button", "wheel", "key"):
                    await LAB1.handle_input(client, obj)
            elif msg.type == WSMsgType.PING:
                try:
                    await ws.pong(msg.data)
                except Exception:
                    pass
            elif msg.type == WSMsgType.PONG:
                if client.ping_sent is not None:
                    try:
                        sent = float(msg.data.decode())
                    except Exception:
                        sent = client.ping_sent
                    rtt = (time.monotonic() - sent) * 1000.0
                    client.rtt_ms = rtt if client.rtt_ms is None else client.rtt_ms * 0.7 + rtt * 0.3
            elif msg.type in (WSMsgType.CLOSED, WSMsgType.ERROR):
                break
    except Exception as e:
        log(f"cliente #{client.id}: error de sesion:", e)
    finally:
        if stats_task:
            stats_task.cancel()
        client.dead = True
        if ws.close_code not in (None, 1000, 1001):
            log(f"cliente #{client.id}: ws cerrado code={ws.close_code} {ws.exception() or ''}")
        await LAB1.unregister(client)
    return ws


def build_app():
    @web.middleware
    async def no_cache_static(request, handler):
        resp = await handler(request)
        if request.path == "/" or request.path.startswith("/static/"):
            resp.headers["Cache-Control"] = "no-cache"
        return resp

    app = web.Application(middlewares=[no_cache_static])
    app.router.add_get("/", index)
    app.router.add_get("/index.html", index)
    app.router.add_static("/static/", WWW)
    app.router.add_get("/_/status.json", status_json)
    app.router.add_post("/_/kick", kick)
    app.router.add_get("/ws", ws_handler)
    app.router.add_get("/favicon.ico", lambda r: web.Response(status=204))
    return app


async def main():
    global LAB1
    token = load_or_create_token()
    wl = ensure_wayland_env()
    log("WAYLAND_DISPLAY =", wl or "(sin socket)")
    out_name, out_w, out_h = detect_output()
    tail_ip = detect_tail_ip()
    LAB1 = Lab1(token, out_name, out_w, out_h, tail_ip)
    log(f"salida {out_name} {out_w}x{out_h} tail_ip={tail_ip}")
    asyncio.create_task(LAB1.injector.ensure())
    asyncio.create_task(LAB1.clip_watcher())
    asyncio.create_task(LAB1.key_watchdog())

    app = build_app()
    runner = web.AppRunner(app, access_log=None, shutdown_timeout=2.0)
    await runner.setup()
    sites = [web.TCPSite(runner, "127.0.0.1", PORT)]
    if tail_ip:
        sites.append(web.TCPSite(runner, tail_ip, PORT))
    for s in sites:
        await s.start()
    log(f"escuchando en 127.0.0.1:{PORT}" + (f" y {tail_ip}:{PORT}" if tail_ip else ""))
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, stop.set)
        except NotImplementedError:
            pass
    await stop.wait()
    log("apagando...")
    for c in list(LAB1.clients.values()):
        try:
            await c.ws.close(code=1012, message=b"reinicio")
        except Exception:
            pass
        await LAB1.stop_pipeline(c)
    await LAB1.capture.stop()
    await LAB1.injector.close()
    await runner.cleanup()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
