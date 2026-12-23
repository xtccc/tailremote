#include "tr_host_internal.h"
#include "capture/tr_capture_alt.h"
#include "login/tr_logind.h"
#include "login/tr_pam.h"
#include "portal/tr_portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TR_UNLOCK_MAX_FAILS   5
#define TR_UNLOCK_WINDOW_MS   60000ULL

static pthread_mutex_t g_unlock_mu = PTHREAD_MUTEX_INITIALIZER;

static bool portal_backend_active(void) {
#ifdef TAILREMOTE_HAS_PORTAL
    return tr_display_alt_active() != NULL;
#else
    return false;
#endif
}

void tr_host_query_lock_state(tr_host_t *host, bool *locked, bool *supported) {
    if (locked) *locked = false;
    if (supported) *supported = false;
    if (!host) return;

    tr_logind_state_t st;
    bool ok = tr_logind_query(&st);
    bool locked_now = ok && st.locked;
    bool supported_now = ok && portal_backend_active() && tr_pam_available();

    bool reset_portal = false;
    pthread_mutex_lock(&host->mu);
    if (ok) {
        if (host->lock_known && host->lock_locked && !st.locked) {
            reset_portal = true;
        }
        host->lock_known = true;
        host->lock_locked = st.locked;
    }
    pthread_mutex_unlock(&host->mu);
    if (reset_portal) tr_portal_reset_for_reconnect();

    if (locked) *locked = locked_now;
    if (supported) *supported = supported_now;
}

static void unlock_prune_fails_locked(tr_host_t *host, uint64_t now) {
    int keep = 0;
    for (int i = 0; i < host->unlock_fail_count; i++) {
        if (now - host->unlock_fails[i] < TR_UNLOCK_WINDOW_MS) {
            host->unlock_fails[keep++] = host->unlock_fails[i];
        }
    }
    host->unlock_fail_count = keep;
}

static int unlock_retry_after(tr_host_t *host, uint64_t now) {
    pthread_mutex_lock(&host->mu);
    unlock_prune_fails_locked(host, now);
    int retry = 0;
    if (host->unlock_fail_count >= TR_UNLOCK_MAX_FAILS) {
        uint64_t elapsed = now - host->unlock_fails[0];
        uint64_t rem = (elapsed < TR_UNLOCK_WINDOW_MS) ? (TR_UNLOCK_WINDOW_MS - elapsed) : 1000ULL;
        retry = (int)((rem + 999ULL) / 1000ULL);
        if (retry < 1) retry = 1;
        if (retry > 60) retry = 60;
    }
    pthread_mutex_unlock(&host->mu);
    return retry;
}

static void unlock_record_failure(tr_host_t *host, uint64_t now) {
    pthread_mutex_lock(&host->mu);
    unlock_prune_fails_locked(host, now);
    if (host->unlock_fail_count < TR_UNLOCK_MAX_FAILS) {
        host->unlock_fails[host->unlock_fail_count++] = now;
    } else {
        for (int i = 1; i < TR_UNLOCK_MAX_FAILS; i++) host->unlock_fails[i - 1] = host->unlock_fails[i];
        host->unlock_fails[TR_UNLOCK_MAX_FAILS - 1] = now;
    }
    pthread_mutex_unlock(&host->mu);
}

static void unlock_clear_failures(tr_host_t *host) {
    pthread_mutex_lock(&host->mu);
    host->unlock_fail_count = 0;
    pthread_mutex_unlock(&host->mu);
}

static void send_rate_limited(tailhttp_conn_t *conn, int retry_after, const char *code) {
    if (retry_after < 1) retry_after = 1;
    char cfg[64];
    snprintf(cfg, sizeof(cfg), "Retry-After: %d\r\n", retry_after);
    tr_jb_t jb;
    tr_jb_init(&jb, 192);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "error", "Too many attempts. Try again later.");
    tr_jb_kv_str(&jb, "code", code);
    tr_jb_obj_end(&jb);
    size_t len = 0;
    char *json = tr_jb_take(&jb, &len);
    tailhttp_send_json(conn, 429, json ? json : "{\"error\":\"Too many attempts.\"}", len, cfg);
    free(json);
}

static void handle_unlock(tr_host_t *host, tailhttp_conn_t *conn,
                          const tailhttp_req_t *req, bool is_direct_req) {
    (void)is_direct_req;

    tr_logind_state_t st;
    if (!tr_logind_query(&st) || !st.supported ||
        !portal_backend_active() || !tr_pam_available()) {
        tailhttp_send_error(conn, 404, "Remote unlock is unavailable on this host.",
                            "unlock-unavailable", false);
        return;
    }
    if (!st.locked) {
        static const char unlocked[] = "{\"ok\":true,\"locked\":false}";
        tailhttp_send_json(conn, 200, unlocked, sizeof(unlocked) - 1, NULL);
        return;
    }

    uint64_t now = tr_host_now_ms();
    int retry = unlock_retry_after(host, now);
    if (retry > 0) {
        send_rate_limited(conn, retry, "unlock-rate-limited");
        return;
    }

    tr_jv_t *body = tr_json_parse(req->body ? req->body : "", req->body_len);
    const tr_jv_t *pwv = tr_jv_get(body, "password");
    if (!body || !tr_jv_is_obj(body) || !pwv || !tr_jv_is_str(pwv)) {
        tr_json_free(body);
        tailhttp_send_error(conn, 400, "Password required.", "unlock-bad-password", false);
        return;
    }
    size_t plen = pwv->u.str.len;
    const char *psrc = pwv->u.str.s ? pwv->u.str.s : "";
    if (plen == 0 || plen > TR_PAM_MAX_PASSWORD_BYTES || strnlen(psrc, plen + 1) != plen) {
        memset(pwv->u.str.s, 0, plen);
        tr_json_free(body);
        unlock_record_failure(host, tr_host_now_ms());
        tailhttp_send_error(conn, 401, "Incorrect password.", "unlock-bad-password", false);
        return;
    }
    char password[TR_PAM_MAX_PASSWORD_BYTES + 1];
    memcpy(password, psrc, plen);
    password[plen] = '\0';
    memset(pwv->u.str.s, 0, plen);
    tr_json_free(body);

    int pr = tr_pam_authenticate_current(password);
    memset(password, 0, sizeof(password));

    if (pr == TR_PAM_DENIED) {
        unlock_record_failure(host, tr_host_now_ms());
        tailhttp_send_error(conn, 401, "Incorrect password.", "unlock-bad-password", false);
        return;
    }
    if (pr != TR_PAM_OK) {
        unlock_record_failure(host, tr_host_now_ms());
        tailhttp_send_error(conn, 500, "Could not verify the password.", "unlock-failed", false);
        return;
    }

    if (tr_logind_unlock() != 0) {
        tailhttp_send_error(conn, 500, "Could not unlock the desktop.", "unlock-failed", false);
        return;
    }

    unlock_clear_failures(host);
    pthread_mutex_lock(&host->mu);
    host->lock_known = true;
    host->lock_locked = false;
    pthread_mutex_unlock(&host->mu);
    tr_portal_reset_for_reconnect();

    static const char ok[] = "{\"ok\":true,\"locked\":false}";
    tailhttp_send_json(conn, 200, ok, sizeof(ok) - 1, NULL);
}

void tr_host_handle_unlock(tr_host_t *host, tailhttp_conn_t *conn,
                           const tailhttp_req_t *req, bool is_direct_req) {
    if (!host) return;
    pthread_mutex_lock(&g_unlock_mu);
    handle_unlock(host, conn, req, is_direct_req);
    pthread_mutex_unlock(&g_unlock_mu);
}
