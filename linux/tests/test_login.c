#include "login/tr_logind.h"
#include "login/tr_pam.h"

#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
    CHECK(tr_logind_session_id_valid("7"));
    CHECK(tr_logind_session_id_valid("c12"));
    CHECK(tr_logind_session_id_valid("session-7.scope"));
    CHECK(!tr_logind_session_id_valid(""));
    CHECK(!tr_logind_session_id_valid("7/../1"));
    CHECK(!tr_logind_session_id_valid("bad id"));
    CHECK(!tr_logind_session_id_valid("a\nb"));
    CHECK(!tr_logind_session_id_valid(NULL));

    CHECK(tr_pam_password_shape_ok("secret"));
    char maxpw[TR_PAM_MAX_PASSWORD_BYTES + 2];
    memset(maxpw, 'x', sizeof(maxpw));
    maxpw[TR_PAM_MAX_PASSWORD_BYTES] = '\0';
    CHECK(tr_pam_password_shape_ok(maxpw));
    maxpw[TR_PAM_MAX_PASSWORD_BYTES] = 'x';
    maxpw[TR_PAM_MAX_PASSWORD_BYTES + 1] = '\0';
    CHECK(!tr_pam_password_shape_ok(maxpw));
    CHECK(!tr_pam_password_shape_ok(""));
    CHECK(!tr_pam_password_shape_ok(NULL));
#ifdef TAILREMOTE_HAS_PAM
    CHECK(tr_pam_authenticate_current("") == TR_PAM_DENIED);
#endif
    return 0;
}
