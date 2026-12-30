// Lab1 injector: puente stdin -> protocolos Wayland virtuales (wlr-virtual-pointer
// + zwp-virtual-keyboard). Sin root, sin uinput: usa los mismos protocolos que wayvnc.
// Comandos por stdin (una orden por línea):
//   M x y        mover puntero a posicion absoluta (px de la salida)
//   R dx dy      mover puntero en relativo (pointer lock)
//   B btn down   boton linux (272=izq 273=der 274=medio), down 0/1
//   W axis n     rueda discreta: axis 0=vertical 1=horizontal, n pasos (signo ok)
//   K evdev down tecla evdev (linux input code), down 0/1
//   Q            salir
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/mman.h>
#include <xkbcommon/xkbcommon.h>
#include <wayland-client.h>
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"

static struct wl_display *display;
static struct wl_seat *seat;
static struct wl_output *output;
static struct zwlr_virtual_pointer_manager_v1 *vp_manager;
static struct zwlr_virtual_pointer_v1 *vptr;
static struct zwp_virtual_keyboard_manager_v1 *vk_manager;
static struct zwp_virtual_keyboard_v1 *vkbd;
static uint32_t vp_manager_version;
static int out_w = 1920, out_h = 1080;

// Keymap capturado del seat real (lo reenvia al teclado virtual tal cual).
static char *keymap_data;
static size_t keymap_len;
static uint32_t keymap_format = 1; // WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1
static struct xkb_state *xkb_state; // estado xkb propio para el evento modifiers
static unsigned char pressed_keys[512]; // teclas actualmente abajo (para soltarlas todas)

static void send_modifiers(void) {
    if (!vkbd || !xkb_state) return;
    uint32_t dep = xkb_state_serialize_mods(xkb_state, XKB_STATE_MODS_DEPRESSED);
    uint32_t lat = xkb_state_serialize_mods(xkb_state, XKB_STATE_MODS_LATCHED);
    uint32_t lock = xkb_state_serialize_mods(xkb_state, XKB_STATE_MODS_LOCKED);
    uint32_t grp = xkb_state_serialize_layout(xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
    zwp_virtual_keyboard_v1_modifiers(vkbd, dep, lat, lock, grp);
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void apply_keymap(void) {
    if (!vkbd || !keymap_data || keymap_len == 0) return;
    int fd = memfd_create("lab1-keymap", MFD_CLOEXEC);
    if (fd < 0) return;
    size_t off = 0;
    while (off < keymap_len) {
        ssize_t n = write(fd, keymap_data + off, keymap_len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    lseek(fd, 0, SEEK_SET);
    zwp_virtual_keyboard_v1_keymap(vkbd, keymap_format, (uint32_t)fd, (uint32_t)keymap_len);
    close(fd);
}

static void keyboard_keymap(void *data, struct wl_keyboard *kb, uint32_t fmt, int fd, uint32_t size) {
    (void)data; (void)kb;
    keymap_format = fmt;
    free(keymap_data);
    keymap_data = malloc(size + 1);
    keymap_len = 0;
    if (keymap_data) {
        lseek(fd, 0, SEEK_SET);
        ssize_t n;
        while (keymap_len < size && (n = read(fd, keymap_data + keymap_len, size - keymap_len)) > 0)
            keymap_len += (size_t)n;
        keymap_data[keymap_len] = '\0';
    }
    close(fd);
    fprintf(stderr, "injector: keymap seat %zu bytes fmt=%u\n", keymap_len, fmt);
    if (keymap_data && keymap_len > 0) {
        struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        struct xkb_keymap *km = xkb_keymap_new_from_string(ctx, keymap_data, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (km) xkb_state = xkb_state_new(km);
        fprintf(stderr, "injector: xkb_state %s\n", xkb_state ? "OK" : "FAIL");
    }
    apply_keymap();
    send_modifiers();
}
static void keyboard_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *surf, struct wl_array *keys) { (void)d;(void)k;(void)serial;(void)surf;(void)keys; }
static void keyboard_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *surf) { (void)d;(void)k;(void)serial;(void)surf; }
static void keyboard_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t t, uint32_t key, uint32_t state) { (void)d;(void)k;(void)serial;(void)t;(void)key;(void)state; }
static void keyboard_modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) { (void)d;(void)k;(void)serial;(void)dep;(void)lat;(void)lock;(void)grp; }
static void keyboard_repeat_info(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) { (void)d;(void)k;(void)rate;(void)delay; }
static const struct wl_keyboard_listener kb_listener = {
    .keymap = keyboard_keymap, .enter = keyboard_enter, .leave = keyboard_leave,
    .key = keyboard_key, .modifiers = keyboard_modifiers, .repeat_info = keyboard_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *s, uint32_t caps) {
    (void)data;
    if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
        struct wl_keyboard *kb = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(kb, &kb_listener, NULL);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d;(void)s;(void)n; }
static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities, .name = seat_name,
};

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sub, const char *mk, const char *md, int32_t tr) { (void)d;(void)o;(void)x;(void)y;(void)pw;(void)ph;(void)sub;(void)mk;(void)md;(void)tr; }
static void output_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t r) {
    (void)d;(void)o;(void)r;
    if (flags & WL_OUTPUT_MODE_CURRENT && w > 0 && h > 0) { out_w = w; out_h = h; }
}
static void output_done(void *d, struct wl_output *o) { (void)d;(void)o; }
static void output_scale(void *d, struct wl_output *o, int32_t f) { (void)d;(void)o;(void)f; }
static void output_name(void *d, struct wl_output *o, const char *n) { (void)d;(void)o;(void)n; }
static void output_description(void *d, struct wl_output *o, const char *n) { (void)d;(void)o;(void)n; }
static const struct wl_output_listener output_listener = {
    .geometry = output_geometry, .mode = output_mode, .done = output_done,
    .scale = output_scale, .name = output_name, .description = output_description,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)data;
    if (strcmp(iface, wl_seat_interface.name) == 0) {
        uint32_t v = ver < 4 ? ver : 4;
        seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (strcmp(iface, wl_output_interface.name) == 0 && !output) {
        output = wl_registry_bind(reg, name, &wl_output_interface, ver < 2 ? ver : 2);
        wl_output_add_listener(output, &output_listener, NULL);
    } else if (strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
        vp_manager_version = ver;
        vp_manager = wl_registry_bind(reg, name, &zwlr_virtual_pointer_manager_v1_interface, ver < 2 ? ver : 2);
    } else if (strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        vk_manager = wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, ver);
    }
}
static void registry_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener registry_listener = {
    .global = registry_global, .global_remove = registry_remove,
};

static int setup(void) {
    display = wl_display_connect(NULL);
    if (!display) { fprintf(stderr, "injector: no hay display Wayland (WAYLAND_DISPLAY=%s)\n", getenv("WAYLAND_DISPLAY") ? : "(null)"); return -1; }
    struct wl_registry *reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if (!seat) { fprintf(stderr, "injector: sin wl_seat\n"); return -1; }
    if (!vp_manager) { fprintf(stderr, "injector: el compositor no expone zwlr_virtual_pointer_manager_v1\n"); return -1; }
    if (!vk_manager) { fprintf(stderr, "injector: el compositor no expone zwp_virtual_keyboard_manager_v1\n"); return -1; }
    // Como wayvnc: puntero virtual de seat sin output asociado; motion_absolute
    // lleva los extents de la salida explicitamente.
    (void)vp_manager_version; (void)output;
    vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vp_manager, seat);
    vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(vk_manager, seat);
    wl_display_roundtrip(display);
    apply_keymap();
    wl_display_flush(display);
    printf("ready %dx%d\n", out_w, out_h);
    fflush(stdout);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stdin, NULL, _IOLBF, 0);
    if (setup() != 0) return 1;
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        char cmd = line[0];
        if (cmd == 'Q' || cmd == 'q') break;
        uint32_t t = now_ms();
        if (cmd == 'M') {
            int x, y;
            if (sscanf(line + 1, "%d %d", &x, &y) == 2) {
                if (x < 0) x = 0; if (y < 0) y = 0;
                if (x >= out_w) x = out_w - 1; if (y >= out_h) y = out_h - 1;
                zwlr_virtual_pointer_v1_motion_absolute(vptr, t, (uint32_t)x, (uint32_t)y, (uint32_t)out_w, (uint32_t)out_h);
                zwlr_virtual_pointer_v1_frame(vptr);
            }
        } else if (cmd == 'R') {
            double dx, dy;
            if (sscanf(line + 1, "%lf %lf", &dx, &dy) == 2) {
                zwlr_virtual_pointer_v1_motion(vptr, t, wl_fixed_from_double(dx), wl_fixed_from_double(dy));
                zwlr_virtual_pointer_v1_frame(vptr);
            }
        } else if (cmd == 'B') {
            int btn, down;
            if (sscanf(line + 1, "%d %d", &btn, &down) == 2) {
                zwlr_virtual_pointer_v1_button(vptr, t, (uint32_t)btn, down ? 1 : 0);
                zwlr_virtual_pointer_v1_frame(vptr);
            }
        } else if (cmd == 'W') {
            int axis, steps;
            if (sscanf(line + 1, "%d %d", &axis, &steps) == 2 && steps != 0) {
                zwlr_virtual_pointer_v1_axis_discrete(vptr, t, (uint32_t)axis, wl_fixed_from_double(steps * 10.0), steps);
                zwlr_virtual_pointer_v1_frame(vptr);
            }
        } else if (cmd == 'K') {
            int code, down;
            if (sscanf(line + 1, "%d %d", &code, &down) == 2) {
                if (xkb_state) xkb_state_update_key(xkb_state, code + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
                zwp_virtual_keyboard_v1_key(vkbd, t, (uint32_t)code, down ? 1 : 0);
                send_modifiers();
                if (code >= 0 && code < 512) pressed_keys[code] = down ? 1 : 0;
            }
        } else if (cmd == 'U') {
            // Soltar todas las teclas pulsadas (una desconexion puede perder un keyup).
            for (int code = 0; code < 512; code++) {
                if (!pressed_keys[code]) continue;
                pressed_keys[code] = 0;
                if (xkb_state) xkb_state_update_key(xkb_state, code + 8, XKB_KEY_UP);
                zwp_virtual_keyboard_v1_key(vkbd, t, (uint32_t)code, 0);
            }
            send_modifiers();
        }
        wl_display_dispatch_pending(display);
        wl_display_flush(display);
    }
    return 0;
}
