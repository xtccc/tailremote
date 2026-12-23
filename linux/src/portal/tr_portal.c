/* Adapted from haclark, gooob5/tailremote@ae5ad0c (AGPL-3.0). See docs/KDE.md. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "portal/tr_portal.h"

#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---------------- pure helpers ---------------- */

bool tr_portal_request_path(const char *unique_name, const char *token, char *out, size_t cap) {
    if (!unique_name || !token || !out || cap == 0) return false;
    const char *u = unique_name[0] == ':' ? unique_name + 1 : unique_name;
    char sender[128];
    size_t n = 0;
    for (; u[n] && n + 1 < sizeof(sender); n++) sender[n] = u[n] == '.' ? '_' : u[n];
    if (n == 0 || u[n]) return false;
    sender[n] = '\0';
    for (const char *t = token; *t; t++) {
        char c = *t;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    if (!token[0]) return false;
    int w = snprintf(out, cap, "/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
    return w > 0 && (size_t)w < cap;
}

bool tr_portal_token_valid(const char *tok) {
    if (!tok || !tok[0]) return false;
    size_t n = 0;
    for (; tok[n]; n++) {
        unsigned char c = (unsigned char)tok[n];
        if (c < 0x21 || c > 0x7e || n >= 256) return false;
    }
    return true;
}

#ifdef TAILREMOTE_HAS_PORTAL
#include <systemd/sd-bus.h>
#include "portal/tr_geometry.h"

#define P_BUS   "org.freedesktop.portal.Desktop"
#define P_PATH  "/org/freedesktop/portal/desktop"
#define P_RD    "org.freedesktop.portal.RemoteDesktop"
#define P_SC    "org.freedesktop.portal.ScreenCast"
#define P_REQ   "org.freedesktop.portal.Request"
#define P_SESS  "org.freedesktop.portal.Session"

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
/* Guarded by g_mu. g_bus belongs to the live session and is only used under g_mu. */
static sd_bus *g_bus;
static tr_geometry_t *g_geometry;
static char g_session[256];
static bool g_alive;
static bool g_opening;
static bool g_requested;
static int64_t g_idle_deadline;
static tr_portal_stream_t g_streams[TR_PORTAL_MAX_STREAMS];
static int g_nstreams;
static sd_bus_slot *g_closed_slot;
static _Atomic unsigned g_tok;
static unsigned g_gen; /* guarded by g_mu; invalidates abandoned open threads */

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---- restore token storage ---- */

static bool token_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    int n;
    if (xdg && xdg[0]) n = snprintf(out, cap, "%s/tailremote/portal-restore-token", xdg);
    else if (home && home[0]) n = snprintf(out, cap, "%s/.config/tailremote/portal-restore-token", home);
    else return false;
    return n > 0 && (size_t)n < cap;
}

static void token_load(char *out, size_t cap) {
    out[0] = '\0';
    char p[PATH_MAX];
    if (!token_path(p, sizeof(p))) return;
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) { out[0] = '\0'; return; }
    out[n] = '\0';
    char *nl = strpbrk(out, "\r\n");
    if (nl) *nl = '\0';
    if (!tr_portal_token_valid(out)) out[0] = '\0';
}

static void token_save(const char *tok) {
    char p[PATH_MAX], tmp[PATH_MAX + 16];
    if (!token_path(p, sizeof(p))) return;
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", p);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; (void)mkdir(dir, 0700); }
    if (!tok || !tr_portal_token_valid(tok)) { (void)unlink(p); return; }
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", p);
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return;
    size_t len = strlen(tok);
    bool ok = write(fd, tok, len) == (ssize_t)len;
    ok = fsync(fd) == 0 && ok;
    close(fd);
    if (ok && rename(tmp, p) == 0) return;
    (void)unlink(tmp);
}

/* ---- bus helpers ---- */

static void pump(sd_bus *bus) {
    if (!bus) return;
    while (sd_bus_process(bus, NULL) > 0) {}
}

static int kv_u(sd_bus_message *m, const char *k, uint32_t v) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(m, "s", k);
    if (r >= 0) r = sd_bus_message_append(m, "v", "u", v);
    if (r >= 0) r = sd_bus_message_close_container(m);
    return r;
}
static int kv_b(sd_bus_message *m, const char *k, int v) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(m, "s", k);
    if (r >= 0) r = sd_bus_message_append(m, "v", "b", v);
    if (r >= 0) r = sd_bus_message_close_container(m);
    return r;
}
static int kv_s(sd_bus_message *m, const char *k, const char *v) {
    int r = sd_bus_message_open_container(m, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(m, "s", k);
    if (r >= 0) r = sd_bus_message_append(m, "v", "s", v);
    if (r >= 0) r = sd_bus_message_close_container(m);
    return r;
}

typedef struct {
    bool done;
    uint32_t code;
    sd_bus_message *msg; /* positioned after the response code, at a{sv} */
} resp_t;

static int on_response(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)err;
    resp_t *r = (resp_t *)ud;
    if (r->done) return 0;
    uint32_t code = 2;
    if (sd_bus_message_read(m, "u", &code) < 0) code = 2;
    r->code = code;
    r->msg = sd_bus_message_ref(m);
    r->done = true;
    return 0;
}

/* `build` appends arguments before the options dict and leaves it open;
 * request() adds handle_token, closes it, subscribes to the Response first
 * (no race with a fast reply), calls, and waits up to timeout_ms. */
typedef int (*build_fn)(sd_bus_message *m, void *ctx);

typedef struct {
    const char *session;
    const char *restore;
} open_ctx_t;

static int request(sd_bus *bus, const char *iface, const char *method, build_fn build, void *ctx,
                   int timeout_ms, resp_t *out) {
    memset(out, 0, sizeof(*out));
    const char *uniq = NULL;
    if (sd_bus_get_unique_name(bus, &uniq) < 0) return -1;
    char tok[32], path[256];
    snprintf(tok, sizeof(tok), "tailremote%u_%d", ++g_tok, (int)(mono_ms() & 0xffff));
    if (!tr_portal_request_path(uniq, tok, path, sizeof(path))) return -1;

    sd_bus_slot *slot = NULL;
    if (sd_bus_match_signal(bus, &slot, P_BUS, path, P_REQ, "Response", on_response, out) < 0) return -1;

    sd_bus_message *m = NULL, *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_message_new_method_call(bus, &m, P_BUS, P_PATH, iface, method);
    if (r >= 0) r = build(m, ctx);
    if (r >= 0) r = kv_s(m, "handle_token", tok);
    if (r >= 0) r = sd_bus_message_close_container(m);
    if (r >= 0) r = sd_bus_call(bus, m, 10 * 1000 * 1000, &err, &reply);
    if (r < 0) {
        fprintf(stderr, "[portal] %s.%s failed: %s\n", iface, method, err.message ? err.message : strerror(-r));
    }
    sd_bus_error_free(&err);
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    if (r < 0) { sd_bus_slot_unref(slot); return -1; }

    int64_t deadline = mono_ms() + timeout_ms;
    while (!out->done) {
        int pr = sd_bus_process(bus, NULL);
        if (pr < 0) break;
        if (pr > 0) continue;
        int64_t left = deadline - mono_ms();
        if (left <= 0) break;
        sd_bus_wait(bus, (uint64_t)left * 1000);
    }
    sd_bus_slot_unref(slot);
    if (!out->done) {
        fprintf(stderr, "[portal] %s.%s: no response (consent dialog unanswered?)\n", iface, method);
        return -1;
    }
    if (out->code != 0) {
        fprintf(stderr, "[portal] %s.%s: response %u (%s)\n", iface, method, out->code,
                out->code == 1 ? "cancelled by user" : "failed");
        sd_bus_message_unref(out->msg);
        out->msg = NULL;
        return -1;
    }
    return 0;
}

typedef int (*kv_fn)(sd_bus_message *m, const char *key, void *ctx);
static int each_kv(sd_bus_message *m, kv_fn fn, void *ctx) {
    int r = sd_bus_message_enter_container(m, 'a', "{sv}");
    if (r <= 0) return r;
    while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
        const char *key = NULL;
        r = sd_bus_message_read(m, "s", &key);
        if (r < 0) return r;
        r = fn(m, key, ctx);
        if (r < 0) return r;
        if (r == 0) { r = sd_bus_message_skip(m, "v"); if (r < 0) return r; }
        r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
    }
    if (r < 0) return r;
    return sd_bus_message_exit_container(m);
}

static int kv_session_handle(sd_bus_message *m, const char *key, void *ctx) {
    if (strcmp(key, "session_handle") != 0) return 0;
    char type = 0;
    const char *contents = NULL;
    sd_bus_message_peek_type(m, &type, &contents);
    const char *s = NULL;
    int r = contents && contents[0] == 'o' ? sd_bus_message_read(m, "v", "o", &s)
                                           : sd_bus_message_read(m, "v", "s", &s);
    if (r < 0 || !s) return r < 0 ? r : 1;
    snprintf((char *)ctx, 256, "%s", s);
    return 1;
}

typedef struct {
    char token[300];
    tr_portal_stream_t streams[TR_PORTAL_MAX_STREAMS];
    int n;
} start_ctx_t;

static int parse_stream_props(sd_bus_message *m, const char *key, void *ctx) {
    tr_portal_stream_t *st = (tr_portal_stream_t *)ctx;
    int *a = NULL, *b = NULL;
    if (strcmp(key, "position") == 0) { a = &st->x; b = &st->y; }
    else if (strcmp(key, "size") == 0) { a = &st->width; b = &st->height; }
    else return 0;
    int r = sd_bus_message_enter_container(m, 'v', "(ii)");
    if (r < 0) return r;
    r = sd_bus_message_read(m, "(ii)", a, b);
    if (r < 0) return r;
    r = sd_bus_message_exit_container(m);
    return r < 0 ? r : 1;
}

static int kv_start(sd_bus_message *m, const char *key, void *ctx) {
    start_ctx_t *sc = (start_ctx_t *)ctx;
    if (strcmp(key, "restore_token") == 0) {
        const char *t = NULL;
        int r = sd_bus_message_read(m, "v", "s", &t);
        if (r >= 0 && t) snprintf(sc->token, sizeof(sc->token), "%s", t);
        return r < 0 ? r : 1;
    }
    if (strcmp(key, "streams") != 0) return 0;
    int r = sd_bus_message_enter_container(m, 'v', "a(ua{sv})");
    if (r < 0) return r;
    r = sd_bus_message_enter_container(m, 'a', "(ua{sv})");
    if (r < 0) return r;
    while ((r = sd_bus_message_enter_container(m, 'r', "ua{sv}")) > 0) {
        tr_portal_stream_t st;
        memset(&st, 0, sizeof(st));
        r = sd_bus_message_read(m, "u", &st.node_id);
        if (r < 0) return r;
        r = each_kv(m, parse_stream_props, &st);
        if (r < 0) return r;
        r = sd_bus_message_exit_container(m);
        if (r < 0) return r;
        if (sc->n < TR_PORTAL_MAX_STREAMS) {
            snprintf(st.id, sizeof(st.id), "PORTAL-%d", sc->n);
            sc->streams[sc->n++] = st;
        }
    }
    if (r < 0) return r;
    r = sd_bus_message_exit_container(m);
    if (r < 0) return r;
    r = sd_bus_message_exit_container(m);
    return r < 0 ? r : 1;
}

static int b_create(sd_bus_message *m, void *ctx) {
    (void)ctx;
    int r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = kv_s(m, "session_handle_token", "tailremote");
    return r;
}

static int b_select_devices(sd_bus_message *m, void *ctx) {
    open_ctx_t *c = (open_ctx_t *)ctx;
    int r = sd_bus_message_append(m, "o", c->session);
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = kv_u(m, "types", 3);        /* keyboard | pointer */
    if (r >= 0) r = kv_u(m, "persist_mode", 2); /* until revoked */
    if (r >= 0 && c->restore && c->restore[0]) r = kv_s(m, "restore_token", c->restore);
    return r;
}

static int b_select_sources(sd_bus_message *m, void *ctx) {
    open_ctx_t *c = (open_ctx_t *)ctx;
    int r = sd_bus_message_append(m, "o", c->session);
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    if (r >= 0) r = kv_u(m, "types", 1);         /* monitors */
    if (r >= 0) r = kv_b(m, "multiple", 1);
    if (r >= 0) r = kv_u(m, "cursor_mode", 1 /* viewer draws the pointer */);
    return r;
}

static int b_start(sd_bus_message *m, void *ctx) {
    open_ctx_t *c = (open_ctx_t *)ctx;
    int r = sd_bus_message_append(m, "os", c->session, "");
    if (r >= 0) r = sd_bus_message_open_container(m, 'a', "{sv}");
    return r;
}

static int on_session_closed(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)m; (void)ud; (void)err;
    fprintf(stderr, "[portal] session closed by the desktop\n");
    g_alive = false; /* dispatched from pump(), which runs under g_mu */
    return 0;
}

/* Tie this connection to tailremote.desktop, so the desktop's permission
 * store (e.g. KDE "kde-authorized"/"remote-desktop") can name us. Must be
 * the first portal call on the connection; failure is not fatal. */
static void register_host_app(sd_bus *bus) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    if (sd_bus_call_method(bus, P_BUS, P_PATH, "org.freedesktop.host.portal.Registry", "Register",
                           &err, NULL, "sa{sv}", "tailremote", 0) < 0) {
        fprintf(stderr, "[portal] app id registration skipped: %s\n", err.message ? err.message : "error");
    }
    sd_bus_error_free(&err);
}

/* Full handshake on a private connection, without g_mu held (the consent
 * dialog may take minutes). On success the caller installs the results. */
static int open_session(sd_bus *bus, int timeout_ms,
                        char session_out[256], start_ctx_t *sc) {
    register_host_app(bus);
    resp_t rs;
    session_out[0] = '\0';
    if (request(bus, P_RD, "CreateSession", b_create, NULL, 10000, &rs) != 0) return -1;
    each_kv(rs.msg, kv_session_handle, session_out);
    sd_bus_message_unref(rs.msg);
    if (!session_out[0]) { fprintf(stderr, "[portal] CreateSession: no session handle\n"); return -1; }

    char restore[300];
    token_load(restore, sizeof(restore));
    open_ctx_t oc = { session_out, restore };
    bool ok = request(bus, P_RD, "SelectDevices", b_select_devices, &oc, 10000, &rs) == 0;
    if (ok) sd_bus_message_unref(rs.msg);
    ok = ok && request(bus, P_SC, "SelectSources", b_select_sources, &oc, 10000, &rs) == 0;
    if (ok) sd_bus_message_unref(rs.msg);
    if (ok && !restore[0]) {
        fprintf(stderr, "[portal] waiting for the user to allow remote desktop on this computer...\n");
    }
    if (ok && request(bus, P_RD, "Start", b_start, &oc, timeout_ms, &rs) != 0) {
        /* A stale token can make Start fail; forget it so the next try asks. */
        if (restore[0]) token_save(NULL);
        ok = false;
    }
    if (!ok) {
        sd_bus_call_method(bus, P_BUS, session_out, P_SESS, "Close", NULL, NULL, "");
        return -1;
    }
    memset(sc, 0, sizeof(*sc));
    each_kv(rs.msg, kv_start, sc);
    sd_bus_message_unref(rs.msg);
    if (sc->token[0]) token_save(sc->token);
    if (sc->n == 0) {
        fprintf(stderr, "[portal] Start returned no streams\n");
        sd_bus_call_method(bus, P_BUS, session_out, P_SESS, "Close", NULL, NULL, "");
        return -1;
    }
    return 0;
}

/* A denied or revoked session must never
 * be recreated by status polling or a reconnecting capture thread.
 * An explicit reconnect (after unlocking the desktop) resets the latch. */
typedef struct {
    unsigned gen;
} open_arg_t;

static void *async_main(void *arg) {
    open_arg_t *oa = (open_arg_t *)arg;
    unsigned gen = oa ? oa->gen : 0;
    free(oa);
    sd_bus *bus = NULL;
    char sess[256];
    start_ctx_t *sc = (start_ctx_t *)calloc(1, sizeof(*sc));
    int rc = -1;
    if (sc && sd_bus_open_user(&bus) >= 0) {
        rc = open_session(bus, 180000, sess, sc);
    }

    tr_geometry_t *geometry = rc == 0 ? tr_geometry_create() : NULL;
    if (rc == 0 && !tr_geometry_valid(geometry, sc->streams, sc->n)) {
        fprintf(stderr, "[portal] cannot verify authorized monitor geometry; restart the host after display changes\n");
        tr_geometry_destroy(geometry);
        geometry = NULL;
        rc = -1;
    }
    bool stale = false;
    pthread_mutex_lock(&g_mu);
    stale = (gen != g_gen);
    if (rc == 0 && !stale) {
        g_geometry = geometry;
        g_bus = bus;
        bus = NULL;
        snprintf(g_session, sizeof(g_session), "%s", sess);
        g_nstreams = sc->n;
        memcpy(g_streams, sc->streams, sizeof(g_streams));
        /* The name expires with this portal connection, including on crash.
         * Plasma already displays its own Remote Control item while sharing. */
        (void)sd_bus_request_name(g_bus, "org.tailremote.ScreenSharing", 0);
        g_alive = true;
        g_idle_deadline = mono_ms() + 20000; /* allow the initial offer */
        sd_bus_match_signal(g_bus, &g_closed_slot, P_BUS, g_session, P_SESS, "Closed", on_session_closed, NULL);
        g_opening = false;
        fprintf(stderr, "[portal] session started: %d stream(s), restore token %s\n", g_nstreams,
                sc->token[0] ? "saved" : "not provided");
    } else if (!stale) {
        g_opening = false;
    }
    pthread_mutex_unlock(&g_mu);
    if (rc == 0 && stale) {
        if (bus) sd_bus_call_method(bus, P_BUS, sess, P_SESS, "Close", NULL, NULL, "");
        tr_geometry_destroy(geometry);
    }
    if (bus) sd_bus_flush_close_unref(bus);
    free(sc);
    return NULL;
}

void tr_portal_request_async(void) {
    pthread_mutex_lock(&g_mu);
    if (g_alive) g_idle_deadline = mono_ms() + 20000;
    if (!g_requested) {
        open_arg_t *oa = (open_arg_t *)calloc(1, sizeof(*oa));
        pthread_t thread;
        if (oa) {
            oa->gen = g_gen;
            g_opening = true;
            if (pthread_create(&thread, NULL, async_main, oa) == 0) {
                g_requested = true;
                pthread_detach(thread);
            } else {
                free(oa);
                g_opening = false;
                fprintf(stderr, "[portal] could not start session thread\n");
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
}

void tr_portal_request_explicit(void) {
    pthread_mutex_lock(&g_mu);
    bool stale = !g_alive && !g_opening;
    pthread_mutex_unlock(&g_mu);
    if (stale) tr_portal_reset_for_reconnect();
    tr_portal_request_async();
}

void tr_portal_reset_for_reconnect(void) {
    pthread_mutex_lock(&g_mu);
    g_gen++;
    g_opening = false;
    g_requested = false;
    g_alive = false;
    g_closed_slot = sd_bus_slot_unref(g_closed_slot);
    if (g_bus) g_bus = sd_bus_flush_close_unref(g_bus);
    tr_geometry_destroy(g_geometry);
    g_geometry = NULL;
    g_nstreams = 0;
    g_session[0] = '\0';
    pthread_mutex_unlock(&g_mu);
}

bool tr_portal_pending(void) {
    pthread_mutex_lock(&g_mu);
    bool pending = g_opening;
    pthread_mutex_unlock(&g_mu);
    return pending;
}

/* KWin keeps the input bounds from Start. After a scale or size change,
 * updating coordinates alone can make it reject motion and apply a click at
 * the previous location. Stop sharing before accepting any more input. */
static void check_session_locked(void) {
    if (!g_bus) return;
    pump(g_bus);
    if (g_alive && tr_geometry_valid(g_geometry, g_streams, g_nstreams)) return;
    if (g_alive) fprintf(stderr, "[portal] display geometry changed; restart the host to reshare\n");
    g_alive = false;
    g_closed_slot = sd_bus_slot_unref(g_closed_slot);
    g_bus = sd_bus_flush_close_unref(g_bus);
    tr_geometry_destroy(g_geometry);
    g_geometry = NULL;
}

void tr_portal_reap_idle(bool active) {
    pthread_mutex_lock(&g_mu);
    if (active) {
        g_idle_deadline = 0;
    } else if (g_alive) {
        check_session_locked();
        if (!g_idle_deadline) g_idle_deadline = mono_ms() + 1500;
        if (g_alive && mono_ms() >= g_idle_deadline) {
            /* Only our own idle close permits another request. A desktop
             * revocation or a geometry change keeps g_requested latched. */
            g_alive = false;
            g_requested = false;
            check_session_locked();
        }
    }
    pthread_mutex_unlock(&g_mu);
}

int tr_portal_streams(tr_portal_stream_t *out, int max_out) {
    pthread_mutex_lock(&g_mu);
    check_session_locked();
    int n = g_alive ? g_nstreams : 0;
    if (n > max_out) n = max_out;
    for (int i = 0; i < n; i++) out[i] = g_streams[i];
    pthread_mutex_unlock(&g_mu);
    return n;
}

bool tr_portal_find_stream(const char *id, tr_portal_stream_t *out) {
    tr_portal_stream_t s[TR_PORTAL_MAX_STREAMS];
    int n = tr_portal_streams(s, TR_PORTAL_MAX_STREAMS);
    for (int i = 0; i < n; i++) {
        if (!id || !id[0] || strcmp(id, s[i].id) == 0) { *out = s[i]; return true; }
    }
    return false;
}

int tr_portal_open_pipewire_remote(void) {
    pthread_mutex_lock(&g_mu);
    int fd = -1;
    if (g_alive && g_bus) {
        sd_bus_message *reply = NULL;
        sd_bus_error err = SD_BUS_ERROR_NULL;
        if (sd_bus_call_method(g_bus, P_BUS, P_PATH, P_SC, "OpenPipeWireRemote", &err, &reply,
                               "oa{sv}", g_session, 0) >= 0) {
            int f = -1;
            if (sd_bus_message_read(reply, "h", &f) >= 0 && f >= 0) fd = fcntl(f, F_DUPFD_CLOEXEC, 3);
        } else {
            fprintf(stderr, "[portal] OpenPipeWireRemote: %s\n", err.message ? err.message : "error");
        }
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
    }
    pthread_mutex_unlock(&g_mu);
    return fd;
}

bool tr_portal_session_alive(void) {
    pthread_mutex_lock(&g_mu);
    check_session_locked();
    bool a = g_alive;
    pthread_mutex_unlock(&g_mu);
    return a;
}

/* Input notification on the session, in order. */
static int notify(const char *member, const char *sig, ...) {
    pthread_mutex_lock(&g_mu);
    check_session_locked();
    if (!g_alive || !g_bus) { pthread_mutex_unlock(&g_mu); return -1; }
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(g_bus, &m, P_BUS, P_PATH, P_RD, member);
    if (r >= 0) r = sd_bus_message_append(m, "o", g_session);
    if (r >= 0) r = sd_bus_message_append(m, "a{sv}", 0);
    if (r >= 0) {
        va_list ap;
        va_start(ap, sig);
        r = sd_bus_message_appendv(m, sig, ap);
        va_end(ap);
    }
    /* Wait for each reply: fire-and-forget calls were reordered on the way
     * to the compositor (a key release overtaken by the next press got
     * dropped, leaving the key stuck). Local round trips are sub-ms. */
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (r >= 0) r = sd_bus_call(g_bus, m, 1000 * 1000, &err, &reply);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    sd_bus_message_unref(m);
    check_session_locked();
    pthread_mutex_unlock(&g_mu);
    return r < 0 ? -1 : 0;
}

int tr_portal_pointer_abs(uint32_t node_id, double x, double y) {
    return notify("NotifyPointerMotionAbsolute", "udd", node_id, x, y);
}
int tr_portal_pointer_button(int32_t b, bool down) {
    return notify("NotifyPointerButton", "iu", b, (uint32_t)(down ? 1 : 0));
}
int tr_portal_pointer_axis(double dx, double dy) {
    return notify("NotifyPointerAxis", "dd", dx, dy);
}
int tr_portal_pointer_motion(double dx, double dy) {
    return notify("NotifyPointerMotion", "dd", dx, dy);
}
int tr_portal_key_keycode(int32_t k, bool down) {
    return notify("NotifyKeyboardKeycode", "iu", k, (uint32_t)(down ? 1 : 0));
}
int tr_portal_key_keysym(int32_t k, bool down) {
    return notify("NotifyKeyboardKeysym", "iu", k, (uint32_t)(down ? 1 : 0));
}

#endif
