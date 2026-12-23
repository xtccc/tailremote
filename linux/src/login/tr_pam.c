#include "login/tr_pam.h"

#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef TAILREMOTE_HAS_PAM

#include <security/pam_appl.h>

typedef struct {
    const char *username;
    const char *password;
} tr_pam_conv_ctx_t;

static int tr_pam_conv(int num_msg, const struct pam_message **msg,
                       struct pam_response **resp, void *appdata_ptr) {
    if (num_msg <= 0 || !msg || !resp || !appdata_ptr) return PAM_CONV_ERR;
    const tr_pam_conv_ctx_t *ctx = (const tr_pam_conv_ctx_t *)appdata_ptr;
    struct pam_response *out = (struct pam_response *)calloc((size_t)num_msg, sizeof(*out));
    if (!out) return PAM_BUF_ERR;
    for (int i = 0; i < num_msg; i++) {
        const char *reply = NULL;
        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
            reply = ctx->password;
            break;
        case PAM_PROMPT_ECHO_ON:
            reply = ctx->username;
            break;
        case PAM_ERROR_MSG:
        case PAM_TEXT_INFO:
            break;
        default:
            for (int j = 0; j < i; j++) free(out[j].resp);
            free(out);
            return PAM_CONV_ERR;
        }
        if (reply) {
            out[i].resp = strdup(reply);
            if (!out[i].resp) {
                for (int j = 0; j < i; j++) free(out[j].resp);
                free(out);
                return PAM_BUF_ERR;
            }
        }
    }
    *resp = out;
    return PAM_SUCCESS;
}

#endif /* TAILREMOTE_HAS_PAM */

bool tr_pam_password_shape_ok(const char *password) {
    if (!password) return false;
    size_t len = strnlen(password, TR_PAM_MAX_PASSWORD_BYTES + 1);
    return len > 0 && len <= TR_PAM_MAX_PASSWORD_BYTES;
}

bool tr_pam_available(void) {
#ifdef TAILREMOTE_HAS_PAM
    return true;
#else
    return false;
#endif
}

int tr_pam_authenticate_current(const char *password) {
#ifdef TAILREMOTE_HAS_PAM
    if (!tr_pam_password_shape_ok(password)) return TR_PAM_DENIED;
    struct passwd *pw = getpwuid(getuid());
    if (!pw || !pw->pw_name || !pw->pw_name[0]) return TR_PAM_ERROR;
    char username[256];
    int n = snprintf(username, sizeof(username), "%s", pw->pw_name);
    if (n <= 0 || (size_t)n >= sizeof(username)) return TR_PAM_ERROR;

    tr_pam_conv_ctx_t ctx = { .username = username, .password = password };
    struct pam_conv conv = { .conv = tr_pam_conv, .appdata_ptr = &ctx };
    pam_handle_t *pamh = NULL;
    int rc = pam_start("kde", username, &conv, &pamh);
    if (rc != PAM_SUCCESS) {
        if (pamh) (void)pam_end(pamh, rc);
        return TR_PAM_ERROR;
    }
    rc = pam_authenticate(pamh, PAM_SILENT);
    if (rc != PAM_SUCCESS) {
        fprintf(stderr, "[unlock] PAM authentication failed (%d: %s)\n", rc, pam_strerror(pamh, rc));
    }
    (void)pam_end(pamh, rc);
    if (rc == PAM_SUCCESS) return TR_PAM_OK;
    if (rc == PAM_AUTH_ERR || rc == PAM_CRED_INSUFFICIENT || rc == PAM_MAXTRIES ||
        rc == PAM_USER_UNKNOWN || rc == PAM_AUTHTOK_ERR || rc == PAM_NEW_AUTHTOK_REQD) {
        return TR_PAM_DENIED;
    }
    return TR_PAM_ERROR;
#else
    (void)password;
    return TR_PAM_ERROR;
#endif
}
