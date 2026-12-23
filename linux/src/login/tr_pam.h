#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TR_PAM_OK = 0,
    TR_PAM_DENIED = 1,
    TR_PAM_ERROR = -1,
} tr_pam_result_t;

#define TR_PAM_MAX_PASSWORD_BYTES 512

bool tr_pam_available(void);
/* Authenticate the current user's password with the desktop's PAM stack. */
int tr_pam_authenticate_current(const char *password);
/* Pure input validation helper. */
bool tr_pam_password_shape_ok(const char *password);

#ifdef __cplusplus
}
#endif
