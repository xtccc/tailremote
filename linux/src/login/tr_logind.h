#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool supported;
    bool locked;
    char session_id[128];
} tr_logind_state_t;

/* Query the current desktop session's LockedHint from systemd-logind.
 * Returns false when logind is unavailable or the session cannot be found. */
bool tr_logind_query(tr_logind_state_t *out);

/* Ask the current session's screen locker to unlock (logind Unlock signal).
 * Returns 0 once LockedHint clears, -1 on error or timeout. */
int tr_logind_unlock(void);

/* Pure helper used by tests. */
bool tr_logind_session_id_valid(const char *id);

#ifdef __cplusplus
}
#endif
