<div align="center">
  <img src="www/logo.svg" width="112" height="112" alt="Lab1">
  <h1>Lab1</h1>
  <p><strong>Escritorio remoto en el navegador</strong><br>
  Tu sesión Hyprland real servida con fluidez de vídeo (H.264/WebCodecs),
  sin VNC clásico.</p>
  <p><sub>Developed by Max.D.Hollow</sub></p>
</div>

![Vista previa: remotelab on y la sesión abierta en el navegador](docs/preview.gif)

[Vídeo completo en MP4](docs/preview.mp4)

## Qué es

Lab1 comparte la sesión de **Hyprland** de una máquina Linux con cualquier
navegador moderno de tu red Tailscale (portátil, iPad, iPhone, otro PC…).
La pantalla se codifica en H.264 y se decodifica con **WebCodecs** en el
navegador; si no hay soporte, cae automáticamente a JPEG. El teclado, el
ratón, la rueda, el portapapeles y el pinch-zoom funcionan directamente sobre
el escritorio remoto.

Es ligero: un solo capturador Wayland (`ext-image-copy-capture`) reparte los
frames entre todos los clientes, y cada cliente lleva su propio encoder
libx264 nativo con bitrate adaptativo.

## Vista previa

```bash
remotelab on
```

Arranca Lab1, muestra el enlace HTTPS del tailnet y, al abrirlo en el
navegador, aparece la sesión de Hyprland lista para usar.

## Requisitos

- Linux con **Hyprland** (Wayland) y los protocolos `ext-image-copy-capture`,
  `wlr-virtual-pointer` y `virtual-keyboard`.
- **Python 3** con `aiohttp`.
- **ffmpeg** (solo para el fallback MJPEG sin WebCodecs).
- **Tailscale** con HTTPS Serve para el enlace seguro; en local
  `http://127.0.0.1:6090` también es contexto seguro.
- **wl-clipboard** (`wl-paste` / `wl-copy`) para sincronizar el portapapeles.
- Para compilar: `gcc`, `pkg-config`, `wayland`, `wayland-protocols`,
  `libx264`, `libdrm`, `libswscale` y `libavutil` (ffmpeg), `libyuv`,
  `libxkbcommon` y `wayland-scanner`.
- Opcional: `wayvnc` + `noVNC/websockify` como fallback clásico.

En Arch Linux, por ejemplo:

```bash
sudo pacman -S --needed base-devel wayland wayland-protocols libx264 libdrm \
  ffmpeg libyuv libxkbcommon python-aiohttp wl-clipboard tailscale
```

## Instalación

```bash
git clone https://github.com/Max-D-Hollow/Lab1.git ~/lab1
cd ~/lab1
```

Compila el capturador y el inyector (los binarios y `build/` quedan fuera de
git):

```bash
mkdir -p build && cd build
# protocolos de captura
wayland-scanner client-header ../protocols/ext-image-copy-capture-v1.xml ext-image-copy-capture-v1-client-protocol.h
wayland-scanner private-code  ../protocols/ext-image-copy-capture-v1.xml ext-image-copy-capture-v1-protocol.c
wayland-scanner client-header ../protocols/ext-image-capture-source-v1.xml ext-image-capture-source-v1-client-protocol.h
wayland-scanner private-code  ../protocols/ext-image-capture-source-v1.xml ext-image-capture-source-v1-protocol.c
# linux-dmabuf (captura por dmabuf)
wayland-scanner client-header /usr/share/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml linux-dmabuf-v1-client-protocol.h
wayland-scanner private-code  /usr/share/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml linux-dmabuf-v1-protocol.c
gcc -O2 -Wall -I. -o ../capturer ../capturer.c \
  ext-image-copy-capture-v1-protocol.c ext-image-capture-source-v1-protocol.c \
  linux-dmabuf-v1-protocol.c \
  $(pkg-config --cflags --libs libswscale libavutil x264 libdrm) -lyuv -lwayland-client -lpthread
# inyector
wayland-scanner client-header ../protocols/wlr-virtual-pointer-unstable-v1.xml wlr-virtual-pointer-unstable-v1-client-protocol.h
wayland-scanner private-code  ../protocols/wlr-virtual-pointer-unstable-v1.xml wlr-virtual-pointer-unstable-v1-protocol.c
wayland-scanner client-header ../protocols/virtual-keyboard-unstable-v1.xml virtual-keyboard-unstable-v1-client-protocol.h
wayland-scanner private-code  ../protocols/virtual-keyboard-unstable-v1.xml virtual-keyboard-unstable-v1-protocol.c
gcc -O2 -Wall -I. -o ../injector ../injector.c \
  wlr-virtual-pointer-unstable-v1-protocol.c virtual-keyboard-unstable-v1-protocol.c \
  -lwayland-client -lxkbcommon
```

Enlaza la unidad systemd y el CLI:

```bash
ln -sf ~/lab1/lab1.service ~/.config/systemd/user/lab1.service
ln -sf ~/lab1/remotelab ~/.local/bin/remotelab
systemctl --user daemon-reload
```

El enlace HTTPS lo publica Tailscale Serve:

```bash
sudo tailscale serve --bg http://127.0.0.1:6090
```

`remotelab on` intenta hacerlo solo con `sudo -n`; si tu usuario no tiene
`NOPASSWD` para `tailscale`, deja el Serve configurado a mano como arriba.
El hostname del tailnet se detecta automáticamente; si quieres fijarlo (o
fijar la IP del tailnet que escucha `server.py`), crea
`~/.config/lab1/config.json`:

```json
{
  "ts_host": "mi-maquina.tailXXXX.ts.net",
  "tail_ip": "100.x.y.z"
}
```

El token del enlace se genera solo en `~/.config/lab1/token` (permisos 0600)
la primera vez que arranca el servidor. No hay credenciales en el repositorio.

## Uso

```bash
remotelab on        # arranca Lab1 + fallback noVNC + Tailscale Serve
remotelab off       # apaga todo (incluido el HTTPS)
remotelab restart   # reinicia todo
remotelab status    # estado, enlaces y sesiones/dispositivos conectados
remotelab clients   # solo sesiones abiertas e intentos no autorizados
remotelab kick <id> # expulsa una sesión de navegador
remotelab url       # imprime el enlace de Lab1
```

El enlace principal tiene esta forma:

```
https://<tu-tailnet>.ts.net/?k=<token>
```

Sin el token no hay sesión: el servidor rechaza el WebSocket y registra el
intento (IP + navegador) en `remotelab status`. Es un enlace-credencial: no
lo compartas fuera de tu tailnet.

`wayvnc` + `noVNC` (5900/6080) pueden seguir activos como fallback interno,
pero Lab1 no anuncia ningún enlace VNC.

Al iniciar la sesión gráfica, `lab1.service` (systemd `--user`) arranca solo y
publica el Serve; `remotelab off` lo deja apagado hasta el próximo `on` o
login.

## Arquitectura

```
Hyprland (salida principal, p. ej. 1920x1080)
  ├─ capturer (C, ext-image-copy-capture → dmabuf si se puede, si no shm;
  │    I420 en memoria)  ← 1 sola sesión compartida
  │    └─ por cliente: libx264 nativo (ultrafast/zerolatency, H.264 Annex-B
  │         con AUD, ABR en caliente) o MJPEG vía ffmpeg si no hay WebCodecs
  ├─ injector (C, protocolos) ── virtual pointer + virtual keyboard (layout ES)
  └─ wayvnc + websockify/noVNC  (fallback clásico, interno)
        │
   server.py (aiohttp, 127.0.0.1:6090 + IP tailnet:6090)
        │  un WebSocket por cliente: frames binarios + JSON de control
   Tailscale Serve https://<tu-tailnet>.ts.net -> 127.0.0.1:6090
        │
   Navegador: VideoDecoder (WebCodecs) en Worker + OffscreenCanvas si el
              navegador lo permite, si no en el hilo principal; AVCC -> canvas
              (o JPEG -> canvas si no hay H.264)
```

- La captura es **compartida** entre todos los clientes (un solo `capturer`):
  cada cliente solo tiene su encoder, así varios dispositivos no se pelean por
  la pantalla. Los encoders corren dentro del capturer con libx264 sobre el
  mismo frame I420 (~5-8 ms captura→AU, sin pipe ni ffmpeg por cliente); el
  ABR se aplica con `x264_encoder_reconfig` sin cortar el stream.
- Captura por **dmabuf** cuando el compositor lo ofrece: evita el readback
  GL→shm, que cuesta 40-130 ms por frame; con dmabuf la conversión cuesta
  ~2-3 ms. Los blobs se crean con `/dev/dri/renderD128` y se publican por
  `zwp_linux_dmabuf_v1`. `--shm` fuerza la ruta clásica; `--dmabuf` la exige.
- Calidad **siempre** a la resolución nativa de la salida (sin selector ni
  presets 720p/540p). Si el enlace no da, el ABR baja solo el bitrate
  (6→4→2.5→1.5 Mbps) manteniendo la resolución y el GOP de 30 frames.
- El H.264 viaja en Annex-B y el cliente lo convierte a AVCC con el `avcC`
  como `description`: Chrome acepta Annex-B, pero WebKit (iPad/iPhone/Safari)
  exige ese formato de MP4. Si WebKit acepta el config pero no decodifica
  ningún frame en 5 s, el cliente cambia una sola vez a JPEG.
- Cualquier cliente autenticado controla directamente (sin roles de solo
  lectura). El watchdog suelta teclas si se pierde un keyup.
- `remotelab status` muestra quién está conectado (navegador, sistema, IP del
  tailnet, fps/kbps) y los intentos sin token. Todo vía admin solo-loopback
  (`/_/status.json`, `/_/kick`) protegido con el mismo token.
- Sin WebCodecs (p. ej. WebKit antiguos), el cliente pide modo JPEG solo:
  menos fluido, pero funciona en cualquier navegador. En HTTP directo por IP
  (sin contexto seguro) también cae a JPEG; el enlace bueno es el HTTPS.

## Archivos

| Ruta | Qué es |
|---|---|
| `server.py` | Servidor aiohttp: HTTP, WS, captura compartida, encoders, registro, clipboard |
| `capturer.c` + `build/` | Capturador Wayland `ext-image-copy-capture` + encoders libx264 por cliente |
| `injector.c` + `build/` | Inyector Wayland (puntero/teclado virtuales) |
| `protocols/` | XML de wlr-virtual-pointer, virtual-keyboard y ext-image-copy-capture |
| `www/` | Cliente: `index.html`, `app.js`, `worker.js` (WebCodecs en Worker) y `logo.svg` |
| `lab1.service` | Unidad systemd `--user` |
| `remotelab` | Control on/off/restart/status/clients/kick |
| `docs/` | Vídeo de vista previa |
| `~/.config/lab1/token` | Token del enlace (secreto, fuera del repo a propósito) |

El código vive en `~/lab1`; la unidad systemd y el CLI `remotelab` se enlazan
fuera (`~/.config/systemd/user/lab1.service` y `~/.local/bin/remotelab`), así
que editar en `~/lab1` es la única fuente de verdad: tras tocar
`lab1.service`, `systemctl --user daemon-reload`.

## Reconstruir capturer e inyector

Los comandos están en [Instalación](#instalación); el resultado son los
binarios `~/lab1/capturer` y `~/lab1/injector`.

## Notas

- Audio: no incluido en v1. Fase posterior posible: monitor PipeWire → Opus
  por el mismo WebSocket.
- La salida es la nativa de la sesión; el cliente escala con CSS y soporta
  pinch-zoom, pantalla completa y bloqueo de puntero relativo.
- Logs: `journalctl --user -u lab1.service`.
