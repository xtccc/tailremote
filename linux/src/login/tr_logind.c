#include "login/tr_logind.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef TAILREMOTE_HAS_LOGIND

#include <systemd/sd-bus.h>

#define TR_LOGIN1_SERVICE   "org.freedesktop.login1"
#define TR_LOGIN1_PATH      "/org/freedesktop/login1"
#define TR_LOGIN1_MANAGER   "org.freedesktop.login1.Manager"
#define TR_LOGIND_SESSION   "org.freedesktop.login1.Session"
#define TR_DBUS_PROPERTIES  "org.freedesktop.DBus.Properties"

static sd_bus *open_system_bus(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) < 0) return NULL;
    (void)sd_bus_set_method_call_timeout(bus, 1500000ULL);
    return bus;
}

static int get_session_path(sd_bus *bus, const char *candidate,
                            char *path_out, size_t path_cap,
                            char *id_out, size_t id_cap) {
    if (!bus || !candidate || !candidate[0] || !path_out || path_cap == 0) return -1;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, TR_LOGIN1_SERVICE, TR_LOGIN1_PATH, TR_LOGIN1_MANAGER,
                               "GetSession", &err, &reply, "s", candidate);
    if (r < 0) {
        sd_bus_error_free(&err);
        return -1;
    }
    const char *path = NULL;
    r = sd_bus_message_read(reply, "o", &path);
    if (r < 0 || !path || !path[0] || strlen(path) + 1 > path_cap) {
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        return -1;
    }
    snprintf(path_out, path_cap, "%s", path);
    sd_bus_message_unref(reply);

    if (id_out && id_cap > 0) {
        id_out[0] = '\0';
        reply = NULL;
        r = sd_bus_call_method(bus, TR_LOGIN1_SERVICE, path_out, TR_DBUS_PROPERTIES, "Get",
                               &err, &reply, "ss", TR_LOGIND_SESSION, "Id");
        if (r < 0) {
            sd_bus_error_free(&err);
            return -1;
        }
        const char *id = NULL;
        r = sd_bus_message_read(reply, "v", "s", &id);
        sd_bus_message_unref(reply);
        if (r < 0 || !id || !tr_logind_session_id_valid(id) || strlen(id) + 1 > id_cap) {
            sd_bus_error_free(&err);
            return -1;
        }
        snprintf(id_out, id_cap, "%s", id);
    }
    sd_bus_error_free(&err);
    return 0;
}

static int lookup_current_session(sd_bus *bus, char *path_out, size_t path_cap,
                                  char *id_out, size_t id_cap) {
    const char *env = getenv("XDG_SESSION_ID");
    if (env && tr_logind_session_id_valid(env) &&
        get_session_path(bus, env, path_out, path_cap, id_out, id_cap) == 0) {
        return 0;
    }
    if (get_session_path(bus, "auto", path_out, path_cap, id_out, id_cap) == 0) {
        return 0;
    }
    return -1;
}

static int get_locked_hint(sd_bus *bus, const char *path, bool *locked) {
    if (!bus || !path || !locked) return -1;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, TR_LOGIN1_SERVICE, path, TR_DBUS_PROPERTIES, "Get",
                               &err, &reply, "ss", TR_LOGIND_SESSION, "LockedHint");
    if (r < 0) {
        sd_bus_error_free(&err);
        return -1;
    }
    int value = 0;
    r = sd_bus_message_read(reply, "v", "b", &value);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    if (r < 0) return -1;
    *locked = value != 0;
    return 0;
}

#endif /* TAILREMOTE_HAS_LOGIND */

bool tr_logind_session_id_valid(const char *id) {
    if (!id || !id[0]) return false;
    size_t len = strnlen(id, 128);
    if (len == 0 || len >= 128) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

bool tr_logind_query(tr_logind_state_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
#ifdef TAILREMOTE_HAS_LOGIND
    sd_bus *bus = open_system_bus();
    if (!bus) return false;
    char path[256];
    char sid[sizeof(out->session_id)];
    path[0] = '\0';
    sid[0] = '\0';
    if (lookup_current_session(bus, path, sizeof(path), sid, sizeof(sid)) != 0) {
        sd_bus_flush_close_unref(bus);
        return false;
    }
    bool locked = false;
    if (get_locked_hint(bus, path, &locked) != 0) {
        sd_bus_flush_close_unref(bus);
        return false;
    }
    out->supported = true;
    out->locked = locked;
    snprintf(out->session_id, sizeof(out->session_id), "%s", sid);
    sd_bus_flush_close_unref(bus);
    return true;
#else
    return false;
#endif
}

int tr_logind_unlock(void) {
#ifdef TAILREMOTE_HAS_LOGIND
    sd_bus *bus = open_system_bus();
    if (!bus) return -1;
    char path[256];
    char sid[128];
    path[0] = '\0';
    sid[0] = '\0';
    if (lookup_current_session(bus, path, sizeof(path), sid, sizeof(sid)) != 0) {
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, TR_LOGIN1_SERVICE, TR_LOGIN1_PATH, TR_LOGIN1_MANAGER,
                               "UnlockSession", &err, &reply, "s", sid);
    if (r < 0) {
        fprintf(stderr, "[login] UnlockSession failed: %s\n",
                err.message ? err.message : "D-Bus error");
    }
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    if (r < 0) {
        sd_bus_flush_close_unref(bus);
        return -1;
    }
    for (int i = 0; i < 40; i++) {
        bool locked = true;
        if (get_locked_hint(bus, path, &locked) == 0 && !locked) {
            sd_bus_flush_close_unref(bus);
            return 0;
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000L };
        nanosleep(&ts, NULL);
    }
    fprintf(stderr, "[login] session did not report unlocked after UnlockSession\n");
    sd_bus_flush_close_unref(bus);
    return -1;
#else
    return -1;
#endif
}
