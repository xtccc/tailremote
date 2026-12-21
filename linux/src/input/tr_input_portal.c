/* Adapted from haclark, gooob5/tailremote@ae5ad0c (AGPL-3.0). See docs/KDE.md. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/*
 * xdg-desktop-portal RemoteDesktop input backend (KDE Plasma Wayland, ...).
 * Absolute pointer motion is addressed to the target monitor's PipeWire
 * stream in its logical coordinates; keys go as evdev keycodes.
 */

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tr_input.h"
#include "input/tr_input_alt.h"

#ifndef TAILREMOTE_HAS_PORTAL

const tr_input_alt_ops_t *tr_input_portal_ops(void) { return NULL; }

#else

#include <linux/input-event-codes.h>

static int32_t button_code(uint32_t idx) {
    static const int32_t buttons[] = { BTN_LEFT, BTN_MIDDLE, BTN_RIGHT, BTN_SIDE, BTN_EXTRA };
    return idx < sizeof(buttons) / sizeof(buttons[0]) ? buttons[idx] : -1;
}
#include "portal/tr_portal.h"


enum {
    K_LEFTCTRL = 29, K_LEFTSHIFT = 42, K_RIGHTSHIFT = 54, K_LEFTALT = 56,
    K_RIGHTCTRL = 97, K_RIGHTALT = 100, K_LEFTMETA = 125, K_RIGHTMETA = 126,
};

typedef struct {
    pthread_mutex_t mu;
    char     display_id[64];
    uint64_t pressed[4];
    uint64_t synth[4];
    uint32_t held_buttons;
} pin_t;

static bool bit_get(const uint64_t b[4], uint32_t k) { return k < 256 && (b[k >> 6] >> (k & 63)) & 1u; }
static void bit_set(uint64_t b[4], uint32_t k, bool on) {
    if (k >= 256) return;
    if (on) b[k >> 6] |= 1ull << (k & 63);
    else b[k >> 6] &= ~(1ull << (k & 63));
}
static bool is_mod(uint32_t k) {
    return k == K_LEFTCTRL || k == K_RIGHTCTRL || k == K_LEFTSHIFT || k == K_RIGHTSHIFT ||
           k == K_LEFTALT || k == K_RIGHTALT || k == K_LEFTMETA || k == K_RIGHTMETA;
}

static void *p_create(const char *display_id) {
    pin_t *p = (pin_t *)calloc(1, sizeof(*p));
    if (!p) return NULL;
    pthread_mutex_init(&p->mu, NULL);
    if (display_id) snprintf(p->display_id, sizeof(p->display_id), "%s", display_id);
    return p;
}

static void p_set_output(void *impl, const char *display_id) {
    pin_t *p = (pin_t *)impl;
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    snprintf(p->display_id, sizeof(p->display_id), "%s", display_id ? display_id : "");
    pthread_mutex_unlock(&p->mu);
}

static void p_move(void *impl, double nx, double ny) {
    pin_t *p = (pin_t *)impl;
    if (!p) return;
    if (!isfinite(nx) || !isfinite(ny)) return;
    nx = nx < 0 ? 0 : nx > 1 ? 1 : nx;
    ny = ny < 0 ? 0 : ny > 1 ? 1 : ny;
    char id[64];
    pthread_mutex_lock(&p->mu);
    snprintf(id, sizeof(id), "%s", p->display_id);
    pthread_mutex_unlock(&p->mu);
    tr_portal_stream_t st;
    if (!tr_portal_find_stream(id, &st)) return;
    if (st.width <= 0 || st.height <= 0) return;
    double x = nx * st.width, y = ny * st.height;
    if (x > st.width - 0.5) x = st.width - 0.5;
    if (y > st.height - 0.5) y = st.height - 0.5;
    tr_portal_pointer_abs(st.node_id, x, y);
}

static void p_button(void *impl, uint32_t idx, bool down) {
    pin_t *p = (pin_t *)impl;
    if (!p) return;
    int32_t code = button_code(idx);
    if (code < 0) return;
    pthread_mutex_lock(&p->mu);
    if (down) p->held_buttons |= 1u << idx;
    else p->held_buttons &= ~(1u << idx);
    tr_portal_pointer_button(code, down);
    pthread_mutex_unlock(&p->mu);
}

static void p_wheel(void *impl, double dx, double dy) {
    (void)impl;
    if (!isfinite(dx)) dx = 0;
    if (!isfinite(dy)) dy = 0;
    if (dx == 0 && dy == 0) return;
    if (dx < -10000) dx = -10000;
    if (dx > 10000) dx = 10000;
    if (dy < -10000) dy = -10000;
    if (dy > 10000) dy = 10000;
    /* Plasma reverses vertical NotifyPointerAxis deltas relative to wl_pointer. */
    tr_portal_pointer_axis(dx, -dy);
}

static void send_key(pin_t *p, uint32_t k, bool down) {
    bit_set(p->pressed, k, down);
    tr_portal_key_keycode((int32_t)k, down);
}

static void p_key(void *impl, const char *dom_code, bool down, uint8_t mods) {
    pin_t *p = (pin_t *)impl;
    if (!p || !dom_code) return;
    uint32_t k = tr_input_dom_code_to_evdev(dom_code);
    if (k == 0 || k >= 256) return;
    pthread_mutex_lock(&p->mu);
    if (!is_mod(k) && down) {
        static const struct { uint8_t bit; uint32_t l, r; } mm[] = {
            { TR_MOD_SHIFT, K_LEFTSHIFT, K_RIGHTSHIFT },
            { TR_MOD_CTRL,  K_LEFTCTRL,  K_RIGHTCTRL },
            { TR_MOD_ALT,   K_LEFTALT,   K_RIGHTALT },
            { TR_MOD_META,  K_LEFTMETA,  K_RIGHTMETA },
        };
        for (size_t i = 0; i < sizeof(mm) / sizeof(mm[0]); i++) {
            bool want = (mods & mm[i].bit) != 0;
            bool have = bit_get(p->pressed, mm[i].l) || bit_get(p->pressed, mm[i].r);
            if (want && !have) {
                send_key(p, mm[i].l, true);
                bit_set(p->synth, mm[i].l, true);
            } else if (!want && have && bit_get(p->synth, mm[i].l)) {
                send_key(p, mm[i].l, false);
                bit_set(p->synth, mm[i].l, false);
            }
        }
    }
    if (is_mod(k)) bit_set(p->synth, k, false);
    send_key(p, k, down);
    if (!is_mod(k) && !down) {
        for (uint32_t m = 0; m < 256; m++) {
            if (bit_get(p->synth, m)) {
                send_key(p, m, false);
                bit_set(p->synth, m, false);
            }
        }
    }
    pthread_mutex_unlock(&p->mu);
}


static void p_text(void *impl, const char *utf8) {
    pin_t *p = (pin_t *)impl;
    if (!utf8 || !utf8[0]) return;
    size_t len = strnlen(utf8, 4096);
    if (len == 0) return;
    /* KDE 6.8's EIS text-keysym path mishandles uppercase/Unicode keysyms,
     * so put committed text on the host clipboard and paste it. */
    if (tr_clipboard_write("text/plain;charset=utf-8", (const uint8_t *)utf8, len) != 0) return;
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 80 * 1000 * 1000 };
    nanosleep(&nap, NULL);
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    tr_portal_key_keycode(K_LEFTCTRL, true);
    tr_portal_key_keysym('v', true);
    tr_portal_key_keysym('v', false);
    tr_portal_key_keycode(K_LEFTCTRL, false);
    pthread_mutex_unlock(&p->mu);
}

static void p_release(void *impl) {
    pin_t *p = (pin_t *)impl;
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    for (uint32_t i = 0; i < 5; i++) {
        if (p->held_buttons & (1u << i)) tr_portal_pointer_button(button_code(i), false);
    }
    for (uint32_t k = 0; k < 256; k++) {
        if (bit_get(p->pressed, k)) tr_portal_key_keycode((int32_t)k, false);
    }
    p->held_buttons = 0;
    memset(p->pressed, 0, sizeof(p->pressed));
    memset(p->synth, 0, sizeof(p->synth));
    pthread_mutex_unlock(&p->mu);
}

static void p_destroy(void *impl) {
    pin_t *p = (pin_t *)impl;
    if (!p) return;
    p_release(p);
    pthread_mutex_destroy(&p->mu);
    free(p);
}


static const tr_input_alt_ops_t k_portal_input = {
    "portal", p_create, p_set_output, p_move, p_button, p_wheel, p_key, p_text, p_release, p_destroy,
};

const tr_input_alt_ops_t *tr_input_portal_ops(void) { return &k_portal_input; }

#endif
