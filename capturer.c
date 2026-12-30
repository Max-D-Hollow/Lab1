// capturer.c — captura de pantalla Wayland (ext-image-copy-capture) para Lab1.
//
// Sustituye a wf-recorder en el pipeline: mantiene SIEMPRE una peticion de
// captura en vuelo y delega la conversion BGRX->YUV420P y la escritura a
// stdout en un hilo aparte. Asi el bucle de Wayland no se bloquea copiando
// y el compositor puede entregar un frame por commit (hasta 60 fps a 1080p).
//
// Salida: frames rawvideo yuv420p (out_w * out_h * 3/2 bytes) por stdout.
// Solo pide frames cuando hay dano (el compositor espera al siguiente cambio).
//
// Compilar (ver README):
//   gcc -O2 -Wall -Ibuild -o capturer capturer.c
//       build/ext-image-copy-capture-v1-protocol.c
//       build/ext-image-capture-source-v1-protocol.c
//       -lwayland-client -lswscale -lavutil -lpthread

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/eventfd.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>

#include <libdrm/drm.h>
#include <libdrm/drm_fourcc.h>
#include <libdrm/virtgpu_drm.h>

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
#include <libyuv/convert_from_argb.h>
#include <x264.h>

// El codigo generado de ext-image-capture-source referencia esta interfaz
// (solo la usa create_source para toplevels, que aqui no empleamos).
const struct wl_interface ext_foreign_toplevel_handle_v1_interface = {
    "ext_foreign_toplevel_handle_v1", 1, 0, NULL, 0, NULL
};

#define NBUF 6
#define MAX_ENC 8
#define CMD_RING 64
#define KEYINT 300
#define LOG(...) do { fprintf(stderr, "capturer: " __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)

// Protocolo stdout: cabecera de 24 bytes + payload.
//   client_id 0 + FLAG_RAW = frame crudo yuv420p (fallback JPEG)
//   client_id N            = AU H.264 Annex-B del encoder del cliente N
#define PKT_MAGIC 0x4B50314Cu /* "L1PK" little-endian */
#define FLAG_KEY 1u
#define FLAG_RAW 2u

struct pkt_hdr {
    uint32_t magic;
    uint32_t client_id;
    uint32_t len;
    uint32_t flags;
    uint64_t ts_ns; /* CLOCK_MONOTONIC del momento de captura */
} __attribute__((packed));

struct enc {
    int id;
    int kbps;
    x264_t *x;
    x264_param_t param;
    x264_picture_t pic;
    int force_key;
    int64_t pts;
};

enum { ST_FREE = 0, ST_BUSY = 1, ST_READY = 2, ST_WRITING = 3 };

#define MAX_RECTS 12
#define MAX_FRAME_RECTS 64
#define MAX_PEND 48

struct rect { int x, y, w, h; };

struct buf {
    struct wl_buffer *wl;
    uint8_t *data;
    int state;
    int captured_before;       // ya se capturo alguna vez (si no: dano completo)
    int full_damage;           // el proximo attach pide dano completo
    uint64_t ready_ns;         // CLOCK_MONOTONIC cuando el compositor dio el frame
    struct rect rects[MAX_RECTS];
    int nrects;
    // dano acumulado desde la ultima captura de ESTE buffer: al reutilizarlo se
    // pide al compositor que solo refresque eso (en vez de los 8 MB enteros).
    struct rect pend[MAX_PEND];
    int npend;
    int pend_overflow;
};

static struct {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_output *output;
    char output_name[64];
    int output_name_seen;
    struct wl_shm *shm;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct wl_compositor *comp;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wl_surface *nudge_surf;
    struct zwlr_layer_surface_v1 *nudge_layer;
    struct wl_buffer *nudge_bufs[3];
    int nudge_nbufs;
    int nudge_next;
    int nudge_configured;
    int nudge_active;
    double nudge_last_commit;
    int dmabuf_fd;             // render node para blobs de virtio-gpu
    int have_dmabuf_fmt;
    uint32_t dmabuf_fmt;
    uint64_t dmabuf_mod;
    int force_dmabuf;          // --dmabuf
    int no_dmabuf;             // --shm
    int using_dmabuf;
    struct ext_output_image_capture_source_manager_v1 *src_mgr;
    struct ext_image_copy_capture_manager_v1 *cap_mgr;
    struct ext_image_capture_source_v1 *source;
    struct ext_image_copy_capture_session_v1 *session;
    struct ext_image_copy_capture_frame_v1 *frame;
    int frame_idx;

    uint32_t shm_formats[32];
    int n_shm_formats;
    int width, height;
    int have_size;
    int done_seen;
    int initialized;
    int format;
    int stride;
    int sws_fmt;
    struct buf bufs[NBUF];
    int nbufs;

    volatile sig_atomic_t stop;
    int wake_fd;
    pthread_t writer;
    int writer_started;
    pthread_mutex_t mu;
    pthread_cond_t cv;

    struct SwsContext *sws;
    uint8_t *yuv;
    int yuv_size;

    // dano del frame en curso (eventos damage antes de ready)
    struct rect cur_rects[MAX_FRAME_RECTS];
    int cur_nrects;
    int cur_overflow;

    // stats (opcional con --stats)
    int stats;
    int trace;
    unsigned long long nframes;
    int last_max_luma;          // maximo de luma muestreado del ultimo frame
    int nudge_phase;            // 0=vigilando 1=swaybg vivo 2=esperando resultado
    int nudge_tries;
    pid_t nudge_pid;
    double nudge_t0;
    double rtt_sum_ms;
    unsigned long long rtt_n;
    double conv_sum_ms;
    double write_sum_ms;
    unsigned long long conv_n;
    struct timespec t_start;
    struct timespec t_capture_sent;

    // x264 dentro del capturer: el frame I420 ya esta en memoria, sin pipes
    // ni ffmpeg por cliente. Los encoders son propiedad del hilo escritor; el
    // hilo principal solo encola comandos de texto (stdin).
    int raw_mode;
    int x264_threads;
    int conv_threads;
    struct enc *encs[MAX_ENC];
    int nencs;
    char *cmdq[CMD_RING];
    int cmdq_head;
    int cmdq_tail;
    uint8_t *pktbuf;
    size_t pktcap;
    double enc_work_sum_ms;
    unsigned long long enc_frames;
    int stdin_eof;
} G = { .frame_idx = -1, .wake_fd = -1, .x264_threads = 4, .conv_threads = 4 };

static double ts_ms(const struct timespec *t);

static int write_all(int fd, const void *buf, size_t len) {    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void wake_main(void) {
    if (G.wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(G.wake_fd, &one, sizeof(one));
        (void)r;
    }
}

// ------------------------- encoders x264 -------------------------

static void send_pkt(uint32_t cid, uint32_t flags, uint64_t ts_ns, const uint8_t *data, size_t len) {
    struct pkt_hdr h = { PKT_MAGIC, cid, (uint32_t)len, flags, ts_ns };
    if (write_all(STDOUT_FILENO, &h, sizeof h) != 0 ||
        (len && write_all(STDOUT_FILENO, data, len) != 0)) {
        G.stop = 1;
        wake_main();
    }
}

static struct enc *find_enc(int id) {
    for (int i = 0; i < G.nencs; i++)
        if (G.encs[i]->id == id) return G.encs[i];
    return NULL;
}

static void enc_reconfig(struct enc *e, int kbps) {
    if (e->kbps == kbps) return;
    e->kbps = kbps;
    e->param.rc.i_bitrate = kbps;
    e->param.rc.i_vbv_max_bitrate = kbps;
    e->param.rc.i_vbv_buffer_size = kbps / 2 > 500 ? kbps / 2 : 500;
    int r = x264_encoder_reconfig(e->x, &e->param);
    if (r < 0) LOG("reconfig #%d fallo (%d)", e->id, r);
    else LOG("encoder #%d bitrate %dkbps", e->id, kbps);
}

static void enc_destroy(struct enc *e) {
    for (int i = 0; i < G.nencs; i++) {
        if (G.encs[i] == e) {
            G.encs[i] = G.encs[G.nencs - 1];
            G.nencs--;
            break;
        }
    }
    if (e->x) x264_encoder_close(e->x);
    LOG("encoder #%d cerrado", e->id);
    free(e);
}

static struct enc *enc_create(int id, int kbps) {
    if (G.nencs >= MAX_ENC) { LOG("demasiados encoders; ignorando #%d", id); return NULL; }
    struct enc *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->id = id;
    e->kbps = kbps;
    x264_param_t *p = &e->param;
    if (x264_param_default_preset(p, "ultrafast", "zerolatency") < 0) { free(e); return NULL; }
    p->i_width = G.width;
    p->i_height = G.height;
    p->i_csp = X264_CSP_I420;
    p->i_fps_num = 60;
    p->i_fps_den = 1;
    p->i_timebase_num = 1;
    p->i_timebase_den = 60;
    p->i_threads = G.x264_threads > 0 ? G.x264_threads : 4;
    p->b_aud = 1;
    p->b_repeat_headers = 1;
    p->b_annexb = 1;
    p->i_keyint_max = KEYINT;
    p->rc.i_rc_method = X264_RC_ABR;
    p->rc.i_bitrate = kbps;
    p->rc.i_vbv_max_bitrate = kbps;
    // VBV de medio segundo: suaviza rafagas (IDR, movimiento brusco) sin
    // anadir latencia de buffer. Con 1s entero el stream subia a 9 Mbps.
    p->rc.i_vbv_buffer_size = kbps / 2 > 500 ? kbps / 2 : 500;
    p->i_log_level = X264_LOG_ERROR;
    e->x = x264_encoder_open(p);
    if (!e->x) { LOG("x264_encoder_open #%d fallo", id); free(e); return NULL; }
    x264_picture_init(&e->pic);
    e->pic.img.i_csp = X264_CSP_I420;
    e->pic.img.i_plane = 3;
    e->force_key = 1;
    G.encs[G.nencs++] = e;
    LOG("encoder #%d listo %dkbps threads=%d %dx%d", id, kbps, p->i_threads, G.width, G.height);
    return e;
}

static void enc_ensure(int id, int kbps, int force) {
    struct enc *e = find_enc(id);
    if (e) {
        enc_reconfig(e, kbps);
        if (force) e->force_key = 1;
        return;
    }
    enc_create(id, kbps);
}

static void enc_encode(struct enc *e, uint64_t ts_ns) {
    const size_t w = (size_t)G.width, h = (size_t)G.height;
    uint8_t *y = G.yuv;
    uint8_t *u = y + w * h;
    uint8_t *v = u + w * h / 4;
    e->pic.img.plane[0] = y;
    e->pic.img.plane[1] = u;
    e->pic.img.plane[2] = v;
    e->pic.img.i_stride[0] = (int)w;
    e->pic.img.i_stride[1] = (int)(w / 2);
    e->pic.img.i_stride[2] = (int)(w / 2);
    e->pic.i_pts = e->pts++;
    e->pic.i_type = e->force_key ? X264_TYPE_IDR : X264_TYPE_AUTO;
    e->force_key = 0;
    x264_nal_t *nal = NULL;
    int nnal = 0;
    x264_picture_t out;
    x264_picture_init(&out);
    int sz = x264_encoder_encode(e->x, &nal, &nnal, &e->pic, &out);
    if (sz < 0) { LOG("encode #%d error %d", e->id, sz); return; }
    if (sz == 0 || nnal <= 0 || !nal) return;
    size_t total = 0;
    for (int i = 0; i < nnal; i++) total += (size_t)nal[i].i_payload;
    if (total > G.pktcap) {
        size_t cap = total + 4096;
        uint8_t *nb = realloc(G.pktbuf, cap);
        if (!nb) return;
        G.pktbuf = nb;
        G.pktcap = cap;
    }
    size_t off = 0;
    for (int i = 0; i < nnal; i++) {
        memcpy(G.pktbuf + off, nal[i].p_payload, (size_t)nal[i].i_payload);
        off += (size_t)nal[i].i_payload;
    }
    send_pkt((uint32_t)e->id, out.b_keyframe ? FLAG_KEY : 0, ts_ns, G.pktbuf, total);
}

// ------------------------- comandos (stdin) -------------------------

static void enqueue_cmd(const char *line) {
    char *copy = strdup(line);
    if (!copy) return;
    pthread_mutex_lock(&G.mu);
    int next = (G.cmdq_tail + 1) % CMD_RING;
    if (next != G.cmdq_head) {
        G.cmdq[G.cmdq_tail] = copy;
        G.cmdq_tail = next;
    } else {
        free(copy);
    }
    pthread_cond_signal(&G.cv);
    pthread_mutex_unlock(&G.mu);
}

static void handle_cmd(char *line) {
    char c = line[0];
    int id = 0;
    long val = 0;
    if (c == 'E' && sscanf(line + 1, "%d %ld", &id, &val) == 2) {
        enc_ensure(id, (int)val, 1);
    } else if (c == 'B' && sscanf(line + 1, "%d %ld", &id, &val) == 2) {
        struct enc *e = find_enc(id);
        if (e) enc_reconfig(e, (int)val);
    } else if (c == 'K' && sscanf(line + 1, "%d", &id) == 1) {
        struct enc *e = find_enc(id);
        if (e) e->force_key = 1;
    } else if (c == 'D' && sscanf(line + 1, "%d", &id) == 1) {
        struct enc *e = find_enc(id);
        if (e) enc_destroy(e);
    } else if (c == 'R' && sscanf(line + 1, "%ld", &val) == 1) {
        G.raw_mode = val ? 1 : 0;
        LOG("modo raw %s", G.raw_mode ? "on" : "off");
    } else {
        LOG("comando desconocido: %s", line);
    }
}

static void process_pending_cmds(void) {
    char *cmds[CMD_RING];
    int n = 0;
    pthread_mutex_lock(&G.mu);
    while (G.cmdq_head != G.cmdq_tail) {
        cmds[n++] = G.cmdq[G.cmdq_head];
        G.cmdq[G.cmdq_head] = NULL;
        G.cmdq_head = (G.cmdq_head + 1) % CMD_RING;
    }
    pthread_mutex_unlock(&G.mu);
    for (int i = 0; i < n; i++) {
        handle_cmd(cmds[i]);
        free(cmds[i]);
    }
}

// ------------------------- conversion BGRX/BGRA -> I420 -------------------------
// ARGBToI420 a 1080p tarda ~6 ms en un hilo en esta VM; en 4 franjas baja a
// ~3 ms y deja al escritor margen para codificar dentro del frame de 16.7 ms.
struct conv_job {
    const uint8_t *src;
    int src_stride;
    uint8_t *y, *u, *v;
    int y_stride, uv_stride;
    int row0, rows;
    int use_sws;
    struct SwsContext *sws;
    int own_sws;
    int width;
};

static void *conv_stripe(void *arg) {
    struct conv_job *j = arg;
    if (j->use_sws) {
        const uint8_t *srcs[4] = { j->src + (size_t)j->row0 * j->src_stride, NULL, NULL, NULL };
        int src_stride[4] = { j->src_stride, 0, 0, 0 };
        uint8_t *dstp[4] = { j->y + (size_t)j->row0 * j->y_stride,
                             j->u + (size_t)(j->row0 / 2) * j->uv_stride,
                             j->v + (size_t)(j->row0 / 2) * j->uv_stride, NULL };
        int dst_stride[4] = { j->y_stride, j->uv_stride, j->uv_stride, 0 };
        sws_scale(j->sws, srcs, src_stride, 0, j->rows, dstp, dst_stride);
        if (j->own_sws) sws_freeContext(j->sws);
    } else {
        ARGBToI420(j->src + (size_t)j->row0 * j->src_stride, j->src_stride,
                   j->y + (size_t)j->row0 * j->y_stride, j->y_stride,
                   j->u + (size_t)(j->row0 / 2) * j->uv_stride, j->uv_stride,
                   j->v + (size_t)(j->row0 / 2) * j->uv_stride, j->uv_stride,
                   j->width, j->rows);
    }
    return NULL;
}

static void convert_frame_to_i420(const uint8_t *src, uint8_t *dst_y, uint8_t *dst_u, uint8_t *dst_v) {
    // libyuv solo aporta ARGBToI420 (memoria B,G,R,A); el resto (p.ej. RGB0,
    // que es lo que escribe Hyprland) va por swscale con un contexto por franja.
    int use_sws = !(G.sws_fmt == AV_PIX_FMT_BGR0 || G.sws_fmt == AV_PIX_FMT_BGRA);
    int n = G.conv_threads;
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    // con sws: un contexto por franja (no es thread-safe compartido)
    if (n == 1 || G.height < 64) {
        struct conv_job j = { 0 };
        j.src = src; j.src_stride = G.stride; j.y = dst_y; j.u = dst_u; j.v = dst_v;
        j.y_stride = G.width; j.uv_stride = G.width / 2; j.row0 = 0; j.rows = G.height;
        j.use_sws = use_sws; j.sws = G.sws; j.width = G.width;
        conv_stripe(&j);
        return;
    }
    pthread_t th[8];
    struct conv_job jobs[8];
    int base = (G.height / n) & ~1;
    int row = 0, made = 0;
    for (int i = 0; i < n; i++) {
        int rows = (i == n - 1) ? (G.height - row) : base;
        if (rows <= 0) break;
        struct conv_job *j = &jobs[made];
        memset(j, 0, sizeof *j);
        j->src = src; j->src_stride = G.stride;
        j->y = dst_y; j->u = dst_u; j->v = dst_v;
        j->y_stride = G.width; j->uv_stride = G.width / 2;
        j->row0 = row; j->rows = rows;
        j->use_sws = use_sws; j->width = G.width;
        if (use_sws) {
            j->sws = sws_getContext(G.width, G.height, G.sws_fmt, G.width, G.height,
                                    AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, NULL, NULL, NULL);
            j->own_sws = 1;
        } else {
            j->sws = G.sws;
        }
        if (pthread_create(&th[made], NULL, conv_stripe, j) == 0) {
            made++;
            row += rows;
        } else {
            // sin hilo: hacer esta franja en el hilo actual
            conv_stripe(j);
            row += rows;
        }
    }
    for (int i = 0; i < made; i++) pthread_join(th[i], NULL);
}

// ------------------------- nudge de capa (render continuo) -------------------------
// Hyprland suelta la textura espejo de la captura en cuanto la sesion deja de
// "compartir" (500 ms sin frames): con el escritorio quieto no hay renders y la
// captura queda vacia. Mientras hay sesion repintamos el fondo (la misma imagen
// del wallpaper, invisible) a 60 Hz: damage a pantalla completa continuo, el
// espejo se mantiene vivo y con el escritorio entero.
static int find_cmdline(const char *comm, char *out, size_t cap);
static const struct wl_buffer_listener buffer_listener;

static void nudge_layer_configure(void *d, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
    (void)d; (void)w; (void)h;
    zwlr_layer_surface_v1_ack_configure(l, serial);
    G.nudge_configured = 1;
}
static void nudge_layer_closed(void *d, struct zwlr_layer_surface_v1 *l) {
    (void)d; (void)l;
    G.nudge_active = 0;
}
static const struct zwlr_layer_surface_v1_listener nudge_layer_listener = {
    .configure = nudge_layer_configure,
    .closed = nudge_layer_closed,
};

// Devuelve el buffer BGRA del wallpaper decodificado con ffmpeg, o NULL.
static uint8_t *decode_wallpaper(int w, int h) {
    char cmd[512];
    if (!find_cmdline("swaybg", cmd, sizeof cmd)) return NULL;
    char *img = strstr(cmd, " -i ");
    if (!img) return NULL;
    img += 4;
    char *end = strchr(img, ' ');
    if (end) *end = 0;
    char line[1024];
    snprintf(line, sizeof line,
             "ffmpeg -v error -i '%s' -vf 'scale=%d:%d:force_original_aspect_ratio=increase,crop=%d:%d' "
             "-frames:v 1 -f rawvideo -pix_fmt bgra -", img, w, h, w, h);
    FILE *pp = popen(line, "r");
    if (!pp) return NULL;
    size_t need = (size_t)w * h * 4;
    uint8_t *buf = malloc(need);
    size_t got = buf ? fread(buf, 1, need, pp) : 0;
    pclose(pp);
    if (got != need) { free(buf); return NULL; }
    return buf;
}

static int nudge_layer_init(void) {
    if (!G.comp || !G.layer_shell || !G.output || !G.shm) return -1;
    int W = G.width, H = G.height;
    uint8_t *wall = decode_wallpaper(W, H);
    if (!wall) { LOG("nudge: no pude decodificar el wallpaper"); return -1; }
    int stride = W * 4, size = stride * H;
    int fd = memfd_create("lab1-nudge", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size * 3) < 0) { free(wall); return -1; }
    uint8_t *map = mmap(NULL, (size_t)size * 3, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { close(fd); free(wall); return -1; }
    for (int i = 0; i < 3; i++) memcpy(map + (size_t)i * size, wall, (size_t)size);
    free(wall);
    struct wl_shm_pool *pool = wl_shm_create_pool(G.shm, fd, size * 3);
    for (int i = 0; i < 3; i++) {
        G.nudge_bufs[i] = wl_shm_pool_create_buffer(pool, i * size, W, H, stride, WL_SHM_FORMAT_ARGB8888);
        wl_buffer_add_listener(G.nudge_bufs[i], &buffer_listener, NULL);
    }
    wl_shm_pool_destroy(pool);
    close(fd);
    G.nudge_nbufs = 3;
    G.nudge_surf = wl_compositor_create_surface(G.comp);
    struct wl_region *empty = wl_compositor_create_region(G.comp);
    wl_surface_set_input_region(G.nudge_surf, empty);
    wl_region_destroy(empty);
    G.nudge_layer = zwlr_layer_shell_v1_get_layer_surface(G.layer_shell, G.nudge_surf, G.output,
        ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "lab1-nudge");
    zwlr_layer_surface_v1_add_listener(G.nudge_layer, &nudge_layer_listener, NULL);
    zwlr_layer_surface_v1_set_anchor(G.nudge_layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(G.nudge_layer, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(G.nudge_layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(G.nudge_layer, 0);
    wl_surface_commit(G.nudge_surf);
    G.nudge_active = 1;
    LOG("nudge: capa de fondo creada (%dx%d)", W, H);
    return 0;
}

// Commit periodico (60 Hz) desde el bucle principal.
static void nudge_layer_step(double now_ms) {
    if (!G.nudge_active || !G.nudge_configured) return;
    if (now_ms - G.nudge_last_commit < 250.0) return; // 4 Hz basta para que la sesion siga "compartiendo" (corte a los 500 ms)
    G.nudge_last_commit = now_ms;
    struct wl_buffer *b = G.nudge_bufs[G.nudge_next];
    G.nudge_next = (G.nudge_next + 1) % G.nudge_nbufs;
    wl_surface_attach(G.nudge_surf, b, 0, 0);
    wl_surface_damage_buffer(G.nudge_surf, 0, 0, G.width, G.height);
    wl_surface_commit(G.nudge_surf);
    wl_display_flush(G.dpy);
}

// ------------------------- empujon de render completo -------------------------
// Hyprland 0.57.2 sobre virgl solo guarda la textura espejo que alimenta la
// captura durante renders normales, y el escritorio quieto no renderiza: al
// abrir una sesion nueva el espejo nace en negro y no se ve nada hasta que algo
// daña la pantalla entera. Una segunda instancia del mismo fondo (mismo
// wallpaper, invisible) a pantalla completa fuerza un render completo; al
// retirarla el espejo queda con el escritorio entero y los updates parciales
// lo mantienen al dia.
static int find_cmdline(const char *comm, char *out, size_t cap) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char path[300], name[64];
        snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char *r = fgets(name, sizeof name, f);
        fclose(f);
        if (!r) continue;
        name[strcspn(name, "\n")] = 0;
        if (strcmp(name, comm)) continue;
        snprintf(path, sizeof path, "/proc/%s/cmdline", e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, out, cap - 1);
        close(fd);
        if (n <= 0) continue;
        for (ssize_t i = 0; i < n; i++) if (!out[i]) out[i] = ' ';
        out[n] = 0;
        found = 1;
    }
    closedir(d);
    return found;
}

// Un paso del empujon; se llama desde el bucle principal. Devuelve sin
// bloquear: fase 0 espera a que el espejo este en negro, fase 1 deja vivir al
// swaybg de refuerzo, fase 2 espera al render de retirada y comprueba.
static void nudge_step(double now_ms) {
    if (G.nudge_tries >= 4) return;
    if (G.nudge_phase == 0) {
        pthread_mutex_lock(&G.mu);
        int mx = G.last_max_luma;
        pthread_mutex_unlock(&G.mu);
        if (G.nframes > 0 && mx >= 20) { G.nudge_tries = 4; LOG("empujon: espejo ya con contenido (max=%d); nada que hacer", mx); return; }
        char cmd[512];
        if (!find_cmdline("swaybg", cmd, sizeof cmd)) {
            G.nudge_tries = 4;
            LOG("empujon: no hay swaybg en marcha; omito");
            return;
        }
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        if (pid < 0) { G.nudge_tries = 4; return; }
        G.nudge_pid = pid;
        G.nudge_phase = 1;
        G.nudge_t0 = now_ms;
        LOG("empujon #%d: relanzo fondo (max luma=%d)", G.nudge_tries + 1, mx);
    } else if (G.nudge_phase == 1) {
        if (now_ms - G.nudge_t0 < 700) return;
        kill(-G.nudge_pid, SIGTERM);
        kill(G.nudge_pid, SIGTERM);
        int st = 0;
        waitpid(G.nudge_pid, &st, WNOHANG);
        G.nudge_pid = 0;
        G.nudge_phase = 2;
        G.nudge_t0 = now_ms;
    } else {
        if (now_ms - G.nudge_t0 < 900) return;
        pthread_mutex_lock(&G.mu);
        int mx = G.last_max_luma;
        pthread_mutex_unlock(&G.mu);
        LOG("empujon #%d: resultado max luma=%d", G.nudge_tries + 1, mx);
        G.nudge_tries++;
        G.nudge_phase = 0;
    }
}

// ------------------------- hilo escritor -------------------------

static void *writer_main(void *arg) {
    (void)arg;
    while (1) {
        process_pending_cmds();
        int idx = -1;
        pthread_mutex_lock(&G.mu);
        while (!G.stop) {
            if (G.cmdq_head != G.cmdq_tail) break;
            // Latencia primero: si hay varios frames listos, codificar SOLO el
            // mas reciente y liberar los viejos (no encolar atrasos).
            int best = -1;
            for (int i = 0; i < G.nbufs; i++) {
                if (G.bufs[i].state == ST_READY) {
                    if (best < 0 || G.bufs[i].ready_ns > G.bufs[best].ready_ns) best = i;
                }
            }
            if (best >= 0) {
                int freed = 0;
                for (int i = 0; i < G.nbufs; i++) {
                    if (i != best && G.bufs[i].state == ST_READY) { G.bufs[i].state = ST_FREE; freed++; }
                }
                if (freed) wake_main(); // que el compositor rellene ya mientras codificamos
                idx = best;
                break;
            }
            pthread_cond_wait(&G.cv, &G.mu);
        }
        if (G.stop) {
            pthread_mutex_unlock(&G.mu);
            break;
        }
        if (G.cmdq_head != G.cmdq_tail) {
            pthread_mutex_unlock(&G.mu);
            continue;
        }
        G.bufs[idx].state = ST_WRITING;
        uint64_t ts_ns = G.bufs[idx].ready_ns;
        pthread_mutex_unlock(&G.mu);

        // Un comando recien llegado se aplica antes de codificar este frame.
        process_pending_cmds();

        const uint8_t *src = G.bufs[idx].data;
        int werr = 0;
        if (G.nencs > 0 || G.raw_mode) {
            struct timespec tw0, tw1, tw2;
            if (G.stats) clock_gettime(CLOCK_MONOTONIC, &tw0);
            size_t plane = (size_t)G.width * (size_t)G.height;
            uint8_t *dst_y = G.yuv;
            uint8_t *dst_u = G.yuv + plane;
            uint8_t *dst_v = G.yuv + plane + plane / 4;
            // BGRX/BGRA -> I420 en franjas paralelas (o sws_scale si el formato
            // no es RGB directo). El I420 queda compartido por los encoders.
            convert_frame_to_i420(src, dst_y, dst_u, dst_v);
            if (G.stats) clock_gettime(CLOCK_MONOTONIC, &tw1);
            if (G.raw_mode) {
                // Fallback JPEG: frame crudo para que el servidor lo reenvie
                // solo a los clientes sin WebCodecs.
                send_pkt(0, FLAG_RAW, ts_ns, G.yuv, (size_t)G.yuv_size);
            }
            for (int e = 0; e < G.nencs; e++) enc_encode(G.encs[e], ts_ns);
            if (G.stats) {
                clock_gettime(CLOCK_MONOTONIC, &tw2);
                pthread_mutex_lock(&G.mu);
                G.conv_sum_ms += ts_ms(&tw1) - ts_ms(&tw0);
                G.enc_work_sum_ms += ts_ms(&tw2) - ts_ms(&tw1);
                G.conv_n++;
                G.enc_frames++;
                pthread_mutex_unlock(&G.mu);
            }
        }

        pthread_mutex_lock(&G.mu);
        G.bufs[idx].state = ST_FREE;
        pthread_mutex_unlock(&G.mu);
        G.nframes++;
        if (G.nudge_tries < 4) {
            int mx = 0;
            int step = G.yuv_size / 4096;
            if (step < 1) step = 1;
            for (int i = 0; i < G.yuv_size; i += step)
                if (G.yuv[i] > mx) mx = G.yuv[i];
            pthread_mutex_lock(&G.mu);
            G.last_max_luma = mx;
            pthread_mutex_unlock(&G.mu);
        }
        wake_main();
        if (werr != 0) {
            G.stop = 1;
            wake_main();
            break;
        }
    }
    for (int i = 0; i < G.nencs; i++) {
        if (G.encs[i]->x) x264_encoder_close(G.encs[i]->x);
        free(G.encs[i]);
    }
    G.nencs = 0;
    free(G.pktbuf);
    G.pktbuf = NULL;
    return NULL;
}

// ------------------------- protocolos -------------------------

static void try_start(void);

static void frame_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {
    (void)d; (void)f;
    if (t != WL_OUTPUT_TRANSFORM_NORMAL) LOG("aviso: transform=%u", t);
}
static void frame_damage(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)d; (void)f;
    if (w <= 0 || h <= 0) return;
    // recortar al buffer
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > G.width ? G.width : x + w;
    int y1 = y + h > G.height ? G.height : y + h;
    if (x1 <= x0 || y1 <= y0) return;
    if (G.cur_nrects >= MAX_FRAME_RECTS) { G.cur_overflow = 1; return; }
    G.cur_rects[G.cur_nrects].x = x0;
    G.cur_rects[G.cur_nrects].y = y0;
    G.cur_rects[G.cur_nrects].w = x1 - x0;
    G.cur_rects[G.cur_nrects].h = y1 - y0;
    G.cur_nrects++;
}
// Acumula el dano del frame en curso al pendiente de un buffer.
static void pend_add(struct buf *b, int overflow) {
    if (b->pend_overflow) return;
    if (overflow) { b->pend_overflow = 1; return; }
    for (int i = 0; i < G.cur_nrects; i++) {
        if (b->npend >= MAX_PEND) { b->pend_overflow = 1; return; }
        b->pend[b->npend++] = G.cur_rects[i];
    }
}

static void frame_presentation_time(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) {
    (void)d; (void)f; (void)a; (void)b; (void)c;
}
static double ts_ms(const struct timespec *t) {
    return (double)t->tv_sec * 1e3 + (double)t->tv_nsec / 1e6;
}

static void frame_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
    int idx = (int)(intptr_t)d;
    if (G.stats) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        G.rtt_sum_ms += ts_ms(&now) - ts_ms(&G.t_capture_sent);
        G.rtt_n++;
        if (G.trace) LOG("trace ready %.1f idx=%d rtt=%.1f", ts_ms(&now), idx, ts_ms(&now) - ts_ms(&G.t_capture_sent));
    }
    if (G.frame == f) {
        ext_image_copy_capture_frame_v1_destroy(G.frame);
        G.frame = NULL;
        G.frame_idx = -1;
    }
    if (idx >= 0 && idx < G.nbufs) {
        struct timespec rt;
        clock_gettime(CLOCK_MONOTONIC, &rt);
        pthread_mutex_lock(&G.mu);
        G.bufs[idx].ready_ns = (uint64_t)rt.tv_sec * 1000000000ull + (uint64_t)rt.tv_nsec;
        G.bufs[idx].state = ST_READY;
        // este buffer ya tiene el frame: su pendiente se vacia; el dano de este
        // frame queda pendiente en los demas hasta que se recapturen.
        G.bufs[idx].npend = 0;
        G.bufs[idx].pend_overflow = 0;
        for (int i = 0; i < G.nbufs; i++)
            if (i != idx) pend_add(&G.bufs[i], G.cur_overflow);
        pthread_cond_signal(&G.cv);
        pthread_mutex_unlock(&G.mu);
    }
    // Ya hay un buffer listo para el escritor; pedir el siguiente cuanto antes.
    try_start();
}
static void frame_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
    int idx = (int)(intptr_t)d;
    if (G.frame == f) {
        ext_image_copy_capture_frame_v1_destroy(G.frame);
        G.frame = NULL;
        G.frame_idx = -1;
    }
    if (idx >= 0 && idx < G.nbufs) {
        pthread_mutex_lock(&G.mu);
        G.bufs[idx].state = ST_FREE;
        pthread_mutex_unlock(&G.mu);
    }
    if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS) {
        LOG("failed: buffer_constraints; reiniciando captura");
        G.stop = 1;
    } else if (reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_STOPPED) {
        LOG("failed: stopped");
        G.stop = 1;
    } else {
        LOG("failed: reason=%u", reason);
        struct timespec ts = { 0, 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    wake_main();
}

static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
    .transform = frame_transform,
    .damage = frame_damage,
    .presentation_time = frame_presentation_time,
    .ready = frame_ready,
    .failed = frame_failed,
};

static void try_start(void) {
    if (G.stop || !G.initialized || G.frame) return;
    int idx = -1;
    pthread_mutex_lock(&G.mu);
    for (int i = 0; i < G.nbufs; i++) {
        if (G.bufs[i].state == ST_FREE) { idx = i; G.bufs[i].state = ST_BUSY; break; }
    }
    pthread_mutex_unlock(&G.mu);
    if (idx < 0) return; // todos ocupados: el escritor avisara con wake_fd
    struct ext_image_copy_capture_frame_v1 *f =
        ext_image_copy_capture_session_v1_create_frame(G.session);
    if (!f) {
        pthread_mutex_lock(&G.mu);
        G.bufs[idx].state = ST_FREE;
        pthread_mutex_unlock(&G.mu);
        return;
    }
    G.frame = f;
    G.frame_idx = idx;
    G.cur_nrects = 0;
    G.cur_overflow = 0;
    ext_image_copy_capture_frame_v1_add_listener(f, &frame_listener, (void *)(intptr_t)idx);
    ext_image_copy_capture_frame_v1_attach_buffer(f, G.bufs[idx].wl);
    if (!G.bufs[idx].captured_before || G.bufs[idx].pend_overflow) {
        ext_image_copy_capture_frame_v1_damage_buffer(f, 0, 0, G.width, G.height);
    } else {
        for (int r = 0; r < G.bufs[idx].npend; r++)
            ext_image_copy_capture_frame_v1_damage_buffer(f, G.bufs[idx].pend[r].x,
                G.bufs[idx].pend[r].y, G.bufs[idx].pend[r].w, G.bufs[idx].pend[r].h);
    }
    G.bufs[idx].captured_before = 1;
    G.bufs[idx].npend = 0;
    G.bufs[idx].pend_overflow = 0;
    ext_image_copy_capture_frame_v1_capture(f);
    if (G.stats) {
        clock_gettime(CLOCK_MONOTONIC, &G.t_capture_sent);
        if (G.trace) LOG("trace sent %.1f idx=%d", ts_ms(&G.t_capture_sent), idx);
    }
}

static void session_buffer_size(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) {
    (void)d; (void)s;
    G.width = (int)w;
    G.height = (int)h;
    G.have_size = 1;
}
static void session_shm_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt) {
    (void)d; (void)s;
    if (G.n_shm_formats < 32) G.shm_formats[G.n_shm_formats++] = fmt;
}
static void session_dmabuf_device(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *dev) {
    (void)d; (void)s; (void)dev;
}
static void session_dmabuf_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t fmt, struct wl_array *mods) {
    (void)d; (void)s;
    if (fmt != DRM_FORMAT_XRGB8888 && fmt != DRM_FORMAT_ARGB8888) return;
    uint64_t *m = (uint64_t *)mods->data;
    int n = (int)(mods->size / sizeof(uint64_t));
    for (int i = 0; i < n; i++) {
        // Preferimos linear (los blobs de virtio-gpu son lineales); si no hay,
        // probamos el primer modificador que anuncie el compositor.
        if (m[i] == DRM_FORMAT_MOD_LINEAR) {
            G.have_dmabuf_fmt = 1; G.dmabuf_fmt = fmt; G.dmabuf_mod = m[i];
            return;
        }
        if (!G.have_dmabuf_fmt) {
            G.have_dmabuf_fmt = 1; G.dmabuf_fmt = fmt; G.dmabuf_mod = m[i];
        }
    }
}
static void session_done(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)d; (void)s;
    G.done_seen = 1;
}
static void session_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
    (void)d; (void)s;
    LOG("sesion detenida por el compositor");
    G.stop = 1;
    wake_main();
}

static const struct ext_image_copy_capture_session_v1_listener session_listener = {
    .buffer_size = session_buffer_size,
    .shm_format = session_shm_format,
    .dmabuf_device = session_dmabuf_device,
    .dmabuf_format = session_dmabuf_format,
    .done = session_done,
    .stopped = session_stopped,
};

static void buffer_release(void *d, struct wl_buffer *b) { (void)d; (void)b; }
static const struct wl_buffer_listener buffer_listener = { .release = buffer_release };

static int pick_format(int *sws_fmt) {
    // Hyprland vuelca el frame con glReadPixels(GL_RGBA): la memoria queda
    // R,G,B,? aunque anuncie XRGB8888/ARGB8888. Por eso se interpreta como RGBA.
    static const struct { int fmt; int av; } prefs[] = {
        { WL_SHM_FORMAT_XRGB8888, AV_PIX_FMT_RGB0 },
        { WL_SHM_FORMAT_ARGB8888, AV_PIX_FMT_RGBA },
        { WL_SHM_FORMAT_XBGR8888, AV_PIX_FMT_BGR0 },
        { WL_SHM_FORMAT_ABGR8888, AV_PIX_FMT_BGRA },
    };
    for (size_t p = 0; p < sizeof(prefs) / sizeof(prefs[0]); p++) {
        for (int i = 0; i < G.n_shm_formats; i++) {
            if ((uint32_t)prefs[p].fmt == G.shm_formats[i]) {
                *sws_fmt = prefs[p].av;
                return prefs[p].fmt;
            }
        }
    }
    return -1;
}

// Crea NBUF buffers dmabuf respaldados por blobs de virtio-gpu (memoria de
// invitado, mapeable en CPU). El compositor renderiza directo a ellos por GPU
// en vez de hacer glReadPixels a memoria compartida, que en virgl cuesta
// decenas de ms por frame y hunde los fps de todo el escritorio.
static int init_buffers_dmabuf(void) {
    if (!G.dmabuf) { LOG("dmabuf: sin zwp_linux_dmabuf_v1"); return -1; }
    G.stride = G.width * 4;
    size_t size = (size_t)G.stride * (size_t)G.height;
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) { LOG("dmabuf: open renderD128: %s", strerror(errno)); return -1; }
    for (int i = 0; i < NBUF; i++) {
        struct drm_virtgpu_resource_create_blob cb = { 0 };
        cb.blob_mem = VIRTGPU_BLOB_MEM_HOST3D_GUEST;
        cb.blob_flags = VIRTGPU_BLOB_FLAG_USE_MAPPABLE;
        cb.size = size;
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &cb) < 0) {
            LOG("dmabuf: create_blob: %s", strerror(errno)); close(fd); return -1;
        }
        struct drm_virtgpu_map mp = { .handle = cb.bo_handle };
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &mp) < 0) {
            LOG("dmabuf: map: %s", strerror(errno)); close(fd); return -1;
        }
        uint8_t *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mp.offset);
        if (p == MAP_FAILED) { LOG("dmabuf: mmap: %s", strerror(errno)); close(fd); return -1; }
        memset(p, 0, size); // prefault: la primera lectura no paga page faults
        struct drm_prime_handle ph = { .handle = cb.bo_handle, .flags = DRM_CLOEXEC | DRM_RDWR };
        if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) < 0) {
            LOG("dmabuf: prime fd: %s", strerror(errno)); close(fd); return -1;
        }
        struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(G.dmabuf);
        zwp_linux_buffer_params_v1_add(params, ph.fd, 0, 0, (uint32_t)G.stride,
                                       (uint32_t)(G.dmabuf_mod >> 32), (uint32_t)(G.dmabuf_mod & 0xffffffffu));
        struct wl_buffer *wl = zwp_linux_buffer_params_v1_create_immed(params, G.width, G.height, G.dmabuf_fmt, 0);
        zwp_linux_buffer_params_v1_destroy(params);
        close(ph.fd);
        if (!wl) { LOG("dmabuf: create_immed fallo"); close(fd); return -1; }
        G.bufs[i].data = p;
        G.bufs[i].wl = wl;
        G.bufs[i].state = ST_FREE;
        wl_buffer_add_listener(wl, &buffer_listener, NULL);
    }
    G.dmabuf_fd = fd;
    G.nbufs = NBUF;
    G.format = (int)G.dmabuf_fmt;
    G.sws_fmt = (G.dmabuf_fmt == DRM_FORMAT_XRGB8888) ? AV_PIX_FMT_RGB0 : AV_PIX_FMT_RGBA;
    if (G.sws) sws_freeContext(G.sws);
    G.sws = sws_getContext(G.width, G.height, G.sws_fmt, G.width, G.height,
                           AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, NULL, NULL, NULL);
    if (!G.sws) { LOG("sws_getContext fallo"); return -1; }
    G.yuv_size = G.width * G.height * 3 / 2;
    free(G.yuv);
    G.yuv = malloc((size_t)G.yuv_size);
    if (!G.yuv) return -1;
    G.initialized = 1;
    G.using_dmabuf = 1;
    LOG("buffers dmabuf listos %dx%d fmt=0x%x mod=0x%llx (%d buffers)", G.width, G.height, G.dmabuf_fmt,
        (unsigned long long)G.dmabuf_mod, NBUF);
    return 0;
}

static int init_buffers(void) {
    if (!G.have_size || G.width <= 0 || G.height <= 0) return -1;
    int sws_fmt = 0;
    int fmt = pick_format(&sws_fmt);
    if (fmt < 0) { LOG("ningun shm_format soportado"); return -1; }
    if (G.initialized) { try_start(); return 0; }
    // dmabuf solo bajo --dmabuf: en esta VM (virtio-gpu/virgl sobre ARM) el
    // compositor escribe por GPU en el blob y la CPU lee cache viejo -> negro.
    if (G.force_dmabuf && !G.no_dmabuf && G.dmabuf && G.have_dmabuf_fmt) {
        if (init_buffers_dmabuf() == 0) return 0;
        LOG("dmabuf no utilizable; vuelvo a shm");
    } else if (G.force_dmabuf) {
        LOG("dmabuf pedido pero no disponible (dmabuf=%d fmt=%d)", !!G.dmabuf, G.have_dmabuf_fmt);
    }
    int stride = G.width * 4;
    int one = stride * G.height;
    int total = one * NBUF;
    int fd = memfd_create("lab1-capturer", MFD_CLOEXEC);
    if (fd < 0) { LOG("memfd_create: %s", strerror(errno)); return -1; }
    if (ftruncate(fd, total) < 0) { LOG("ftruncate: %s", strerror(errno)); close(fd); return -1; }
    uint8_t *map = mmap(NULL, (size_t)total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { LOG("mmap: %s", strerror(errno)); close(fd); return -1; }
    struct wl_shm_pool *pool = wl_shm_create_pool(G.shm, fd, total);
    if (!pool) { LOG("wl_shm_create_pool fallo"); munmap(map, (size_t)total); close(fd); return -1; }
    for (int i = 0; i < NBUF; i++) {
        G.bufs[i].data = map + (size_t)i * one;
        G.bufs[i].wl = wl_shm_pool_create_buffer(pool, i * one, G.width, G.height, stride, fmt);
        G.bufs[i].state = ST_FREE;
        if (!G.bufs[i].wl) { LOG("wl_shm_pool_create_buffer fallo"); return -1; }
        wl_buffer_add_listener(G.bufs[i].wl, &buffer_listener, NULL);
    }
    wl_shm_pool_destroy(pool);
    close(fd);
    G.nbufs = NBUF;
    G.format = fmt;
    G.stride = stride;
    G.sws_fmt = sws_fmt;

    if (G.sws) sws_freeContext(G.sws);
    G.sws = sws_getContext(G.width, G.height, sws_fmt, G.width, G.height,
                           AV_PIX_FMT_YUV420P, SWS_FAST_BILINEAR, NULL, NULL, NULL);
    if (!G.sws) { LOG("sws_getContext fallo"); return -1; }
    G.yuv_size = G.width * G.height * 3 / 2;
    free(G.yuv);
    G.yuv = malloc((size_t)G.yuv_size);
    if (!G.yuv) { LOG("sin memoria para yuv"); return -1; }
    G.initialized = 1;
    LOG("buffers listos %dx%d fmt=0x%x (%d buffers)", G.width, G.height, fmt, NBUF);
    return 0;
}

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub, const char *mk, const char *model, int32_t tr) {
    (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sub; (void)mk; (void)model; (void)tr;
}
static void output_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {
    (void)d; (void)o; (void)f; (void)w; (void)h; (void)r;
}
static void output_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void output_scale(void *d, struct wl_output *o, int32_t s) { (void)d; (void)o; (void)s; }
static void output_name(void *d, struct wl_output *o, const char *name) {
    (void)d; (void)o;
    snprintf(G.output_name, sizeof(G.output_name), "%s", name ? name : "");
    G.output_name_seen = 1;
}
static void output_description(void *d, struct wl_output *o, const char *desc) { (void)d; (void)o; (void)desc; }

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, wl_output_interface.name) && !G.output) {
        G.output = wl_registry_bind(r, name, &wl_output_interface, ver < 4 ? ver : 4);
        if (G.output) wl_output_add_listener(G.output, &output_listener, NULL);
    } else if (!strcmp(iface, wl_shm_interface.name) && !G.shm) {
        G.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, wl_compositor_interface.name) && !G.comp) {
        G.comp = wl_registry_bind(r, name, &wl_compositor_interface, 4);
    } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name) && !G.layer_shell) {
        G.layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, 1);
    } else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name) && !G.dmabuf) {
        G.dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, ver < 3 ? ver : 3);
    } else if (!strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name) && !G.src_mgr) {
        G.src_mgr = wl_registry_bind(r, name, &ext_output_image_capture_source_manager_v1_interface, 1);
    } else if (!strcmp(iface, ext_image_copy_capture_manager_v1_interface.name) && !G.cap_mgr) {
        G.cap_mgr = wl_registry_bind(r, name, &ext_image_copy_capture_manager_v1_interface, 1);
    }
}
static void reg_global_remove(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static void on_signal(int sig) {
    (void)sig;
    G.stop = 1;
    wake_main();
}

static double elapsed_s(const struct timespec *a, const struct timespec *b) {
    return (double)(b->tv_sec - a->tv_sec) + (double)(b->tv_nsec - a->tv_nsec) / 1e9;
}

static char g_stdin_buf[1024];
static size_t g_stdin_len = 0;

static void read_stdin_cmds(void) {
    char tmp[512];
    ssize_t n = read(STDIN_FILENO, tmp, sizeof tmp);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
        G.stdin_eof = 1;
        return;
    }
    if (n == 0) {
        G.stdin_eof = 1;
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        char c = tmp[i];
        if (c == '\n' || c == '\r') {
            if (g_stdin_len > 0) {
                g_stdin_buf[g_stdin_len] = 0;
                enqueue_cmd(g_stdin_buf);
                g_stdin_len = 0;
            }
        } else if (g_stdin_len < sizeof(g_stdin_buf) - 1) {
            g_stdin_buf[g_stdin_len++] = c;
        }
    }
}

int main(int argc, char **argv) {
    const char *want_output = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dmabuf")) G.force_dmabuf = 1;
        else if (!strcmp(argv[i], "--shm")) G.no_dmabuf = 1;
        else if (!strcmp(argv[i], "--stats")) G.stats = 1;
        else if (!strcmp(argv[i], "--trace")) { G.stats = 1; G.trace = 1; }
        else if (!strcmp(argv[i], "--output") && i + 1 < argc) want_output = argv[++i];
    }
    const char *th_env = getenv("LAB1_X264_THREADS");
    if (th_env && atoi(th_env) > 0) G.x264_threads = atoi(th_env);
    const char *cv_env = getenv("LAB1_CONV_THREADS");
    if (cv_env && atoi(cv_env) > 0) G.conv_threads = atoi(cv_env);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    pthread_mutex_init(&G.mu, NULL);
    pthread_cond_init(&G.cv, NULL);
    G.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (G.wake_fd < 0) { LOG("eventfd: %s", strerror(errno)); return 1; }

    G.dpy = wl_display_connect(NULL);
    if (!G.dpy) { LOG("no se pudo conectar a Wayland (WAYLAND_DISPLAY=%s)", getenv("WAYLAND_DISPLAY") ?: "?"); return 1; }
    G.reg = wl_display_get_registry(G.dpy);
    wl_registry_add_listener(G.reg, &reg_listener, NULL);
    wl_display_roundtrip(G.dpy); // globals
    wl_display_roundtrip(G.dpy); // output name

    if (!G.output || !G.shm || !G.src_mgr || !G.cap_mgr) {
        LOG("faltan globals de Wayland (output=%d shm=%d src_mgr=%d cap_mgr=%d)",
            !!G.output, !!G.shm, !!G.src_mgr, !!G.cap_mgr);
        return 1;
    }
    if (want_output && G.output_name_seen && strcmp(want_output, G.output_name) != 0) {
        LOG("aviso: se pidio '%s' pero el output es '%s'", want_output, G.output_name);
    } else if (G.output_name_seen) {
        LOG("output %s", G.output_name);
    }

    G.source = ext_output_image_capture_source_manager_v1_create_source(G.src_mgr, G.output);
    G.session = ext_image_copy_capture_manager_v1_create_session(
        G.cap_mgr, G.source, EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS);
    if (!G.session) { LOG("create_session fallo"); return 1; }
    ext_image_copy_capture_session_v1_add_listener(G.session, &session_listener, NULL);

    while (!G.done_seen && !G.stop) {
        if (wl_display_roundtrip(G.dpy) < 0) { LOG("wayland roundtrip fallo"); return 1; }
    }
    if (G.stop) return 0;
    if (init_buffers() != 0) return 1;
    if (pthread_create(&G.writer, NULL, writer_main, NULL) != 0) { LOG("pthread_create fallo"); return 1; }
    G.writer_started = 1;
    nudge_layer_init();

    try_start();
    wl_display_flush(G.dpy);

    clock_gettime(CLOCK_MONOTONIC, &G.t_start);
    struct timespec t_stat = G.t_start;
    unsigned long long last_n = 0;

    while (!G.stop) {
        while (wl_display_prepare_read(G.dpy) != 0) {
            if (wl_display_dispatch_pending(G.dpy) < 0) { G.stop = 1; break; }
        }
        if (G.stop) { wl_display_cancel_read(G.dpy); break; }
        wl_display_flush(G.dpy);
        struct pollfd fds[3] = {
            { .fd = wl_display_get_fd(G.dpy), .events = POLLIN },
            { .fd = G.wake_fd, .events = POLLIN },
            { .fd = STDIN_FILENO, .events = POLLIN },
        };
        int nfds = G.stdin_eof ? 2 : 3;
        int pr = poll(fds, nfds, G.nudge_active ? 250 : 1000);
        if (pr > 0 && (fds[0].revents & POLLIN)) {
            if (wl_display_read_events(G.dpy) < 0) G.stop = 1;
        } else {
            wl_display_cancel_read(G.dpy);
        }
        if (wl_display_dispatch_pending(G.dpy) < 0) G.stop = 1;
        if (pr > 0 && (fds[1].revents & POLLIN)) {
            uint64_t v;
            while (read(G.wake_fd, &v, sizeof(v)) > 0) {}
        }
        if (pr > 0 && nfds == 3 && (fds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            read_stdin_cmds();
        }
        try_start();
        {
            struct timespec now2;
            clock_gettime(CLOCK_MONOTONIC, &now2);
            nudge_step(ts_ms(&now2));
            nudge_layer_step(ts_ms(&now2));
        }
        if (G.stats) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double dt = elapsed_s(&t_stat, &now);
            if (dt >= 2.0) {
                pthread_mutex_lock(&G.mu);
                double conv = G.conv_n ? G.conv_sum_ms / (double)G.conv_n : 0.0;
                double enc = G.enc_frames ? G.enc_work_sum_ms / (double)G.enc_frames : 0.0;
                G.conv_sum_ms = 0; G.enc_work_sum_ms = 0; G.conv_n = 0; G.enc_frames = 0;
                pthread_mutex_unlock(&G.mu);
                LOG("stats fps=%.1f frames=%llu rtt=%.1fms conv=%.1fms enc=%.1fms nenc=%d %s",
                    (double)(G.nframes - last_n) / dt, G.nframes,
                    G.rtt_n ? G.rtt_sum_ms / (double)G.rtt_n : 0.0,
                    conv, enc, G.nencs, G.using_dmabuf ? "dmabuf" : "shm");
                G.rtt_sum_ms = 0; G.rtt_n = 0;
                t_stat = now;
                last_n = G.nframes;
            }
        }
    }

    G.stop = 1;
    pthread_mutex_lock(&G.mu);
    pthread_cond_broadcast(&G.cv);
    pthread_mutex_unlock(&G.mu);
    wake_main();
    if (G.writer_started) pthread_join(G.writer, NULL);
    if (G.frame) ext_image_copy_capture_frame_v1_destroy(G.frame);
    if (G.session) ext_image_copy_capture_session_v1_destroy(G.session);
    if (G.source) ext_image_capture_source_v1_destroy(G.source);
    if (G.reg) wl_registry_destroy(G.reg);
    if (G.dpy) wl_display_disconnect(G.dpy);
    if (G.sws) sws_freeContext(G.sws);
    free(G.yuv);
    if (G.nudge_layer) zwlr_layer_surface_v1_destroy(G.nudge_layer);
    if (G.nudge_surf) wl_surface_destroy(G.nudge_surf);
    for (int i = 0; i < G.nudge_nbufs; i++)
        if (G.nudge_bufs[i]) wl_buffer_destroy(G.nudge_bufs[i]);
    if (G.wake_fd >= 0) close(G.wake_fd);
    return 0;
}
