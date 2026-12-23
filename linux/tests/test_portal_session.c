#include "portal/tr_geometry.h"
#include "portal/tr_portal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

/* Only run inside a private dbus-run-session. Reply with portal code 1
 * (user cancelled) before any capture or input devices are selected. */
static int cancel_request(sd_bus_message *m, void *userdata, sd_bus_error *error) {
    (void)error;
    const char *token = NULL;
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0) return -1;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *key = NULL, *value = NULL;
        if (sd_bus_message_read(m, "sv", &key, "s", &value) <= 0) return -1;
        if (!strcmp(key, "handle_token")) token = value;
        sd_bus_message_exit_container(m);
    }
    char path[256];
    if (!tr_portal_request_path(sd_bus_message_get_sender(m), token, path, sizeof(path))) return -1;
    if (sd_bus_reply_method_return(m, "o", path) < 0) return -1;
    if (sd_bus_emit_signal(sd_bus_message_get_bus(m), path, "org.freedesktop.portal.Request",
                           "Response", "ua{sv}", 1u, 0) < 0) return -1;
    ++*(int *)userdata;
    return 1;
}

static int setup_cancel_portal(sd_bus **bus_out, int *requests, sd_bus_slot **slot_out) {
    sd_bus *bus = NULL;
    CHECK(sd_bus_open_user(&bus) >= 0);
    CHECK(sd_bus_request_name(bus, "org.freedesktop.portal.Desktop", 0) >= 0);
    static const sd_bus_vtable methods[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("CreateSession", "a{sv}", "o", cancel_request, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END
    };
    CHECK(sd_bus_add_object_vtable(bus, slot_out, "/org/freedesktop/portal/desktop",
                                  "org.freedesktop.portal.RemoteDesktop", methods, requests) >= 0);
    *bus_out = bus;
    return 0;
}

static int test_cancel(void) {
    sd_bus *bus = NULL;
    sd_bus_slot *slot = NULL;
    int requests = 0;
    CHECK(setup_cancel_portal(&bus, &requests, &slot) == 0);
    tr_portal_request_async();
    for (int i = 0; i < 200 && tr_portal_pending(); i++) {
        if (sd_bus_process(bus, NULL) == 0) sd_bus_wait(bus, 10000);
    }
    CHECK(requests == 1 && !tr_portal_pending() && !tr_portal_session_alive());
    tr_portal_reap_idle(false);
    tr_portal_request_async();
    CHECK(!tr_portal_pending());
    CHECK(tr_portal_pointer_button(1, true) < 0);
    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(bus);
    return 0;
}

static int test_reset(void) {
    sd_bus *bus = NULL;
    sd_bus_slot *slot = NULL;
    int requests = 0;
    CHECK(setup_cancel_portal(&bus, &requests, &slot) == 0);
    tr_portal_request_async();
    for (int i = 0; i < 200 && tr_portal_pending(); i++) {
        if (sd_bus_process(bus, NULL) == 0) sd_bus_wait(bus, 10000);
    }
    CHECK(requests == 1 && !tr_portal_pending() && !tr_portal_session_alive());
    /* A desktop-closed session stays latched for status/capture retries. */
    tr_portal_request_async();
    CHECK(requests == 1 && !tr_portal_pending());
    /* An explicit viewer screen-share request may retry it. */
    tr_portal_request_explicit();
    for (int i = 0; i < 200 && tr_portal_pending(); i++) {
        if (sd_bus_process(bus, NULL) == 0) sd_bus_wait(bus, 10000);
    }
    CHECK(requests == 2 && !tr_portal_pending());
    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(bus);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--mock-cancel")) return test_cancel();
    if (argc == 2 && !strcmp(argv[1], "--mock-reset")) return test_reset();
    tr_portal_stream_t initial = { .width = 1324, .height = 745 };
    CHECK(tr_geometry_matches(&initial, 0, 0, 1325, 745));
    CHECK(!tr_geometry_matches(&initial, 0, 0, 1536, 864));
    CHECK(!tr_geometry_matches(&initial, 0, 0, 1324, 828));
    CHECK(!tr_geometry_matches(&initial, 1920, 0, 1324, 745));
    char path[256];
    CHECK(tr_portal_request_path(":1.23", "req_4", path, sizeof(path)));
    CHECK(!strcmp(path, "/org/freedesktop/portal/desktop/request/1_23/req_4"));
    CHECK(!tr_portal_request_path(":1.23", "req_4", path, 12));
    CHECK(!tr_portal_request_path(":1.23", "bad/token", path, sizeof(path)));
    CHECK(!tr_portal_request_path(":", "req_4", path, sizeof(path)));
    CHECK(!tr_portal_token_valid("a\nb"));
    CHECK(!tr_portal_token_valid(""));
    CHECK(tr_portal_token_valid("abc-123"));
    /* Never contact a real desktop, even if the test runs in a KDE session. */
    CHECK(setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/dev/null", 1) == 0);
    tr_portal_request_async();
    for (int i = 0; i < 1000 && tr_portal_pending(); i++) usleep(1000);
    CHECK(!tr_portal_pending() && !tr_portal_session_alive());
    tr_portal_reap_idle(false);
    tr_portal_request_async();
    CHECK(!tr_portal_pending());
    CHECK(tr_portal_open_pipewire_remote() == -1);
    CHECK(tr_portal_pointer_button(1, true) < 0);
    CHECK(tr_portal_key_keycode(30, true) < 0);
    return 0;
}
