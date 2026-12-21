/* Fake portal endpoints check the coordinates and events sent over D-Bus. */
#include "input/tr_input_alt.h"
#include "portal/tr_portal.h"
#include "tr_input.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); return 1; } } while (0)

static unsigned motions, buttons, keys, keysyms;
static double x, y;
static uint32_t node;
static int32_t button, key, last_keysym;

bool tr_portal_find_stream(const char *id, tr_portal_stream_t *stream) {
    if (!id || strcmp(id, "PORTAL-1")) return false;
    /* 2880x1800 at 145% on the second output. Input is local to the node. */
    *stream = (tr_portal_stream_t){.node_id = 31, .x = 1920, .width = 1987, .height = 1242};
    return true;
}

int tr_portal_pointer_abs(uint32_t id, double nx, double ny) {
    node = id; x = nx; y = ny; motions++;
    return 0;
}

int tr_portal_pointer_button(int32_t code, bool down) {
    button = down ? code : -code;
    buttons++;
    return 0;
}

int tr_portal_pointer_axis(double dx, double dy) {
    x = dx; y = dy;
    return 0;
}

uint32_t tr_input_dom_code_to_evdev(const char *code) {
    return strcmp(code, "KeyA") == 0 ? KEY_A : 0;
}

int tr_portal_key_keycode(int32_t code, bool down) {
    key = down ? code : -code;
    keys++;
    return 0;
}

int tr_portal_key_keysym(int32_t code, bool down) {
    last_keysym = down ? code : -code;
    keysyms++;
    return 0;
}

int tr_clipboard_write(const char *mime, const uint8_t *data, size_t len) {
    (void)mime; (void)data; (void)len;
    return 0;
}

int main(void) {
    const tr_input_alt_ops_t *ops = tr_input_portal_ops();
    CHECK(ops);
    void *in = ops->create("PORTAL-1");
    CHECK(in);
    ops->mouse_move(in, .5, .5);
    CHECK(motions == 1 && node == 31 && x == 993.5 && y == 621);
    ops->mouse_move(in, -1, 2);
    CHECK(motions == 2 && x == 0 && y == 1241.5);
    ops->mouse_move(in, NAN, 0);
    ops->set_output(in, "missing");
    ops->mouse_move(in, 0, 0);
    CHECK(motions == 2);
    ops->set_output(in, "PORTAL-1");
    ops->mouse_wheel(in, 12, 24);
    CHECK(x == 12 && y == -24);
    ops->mouse_button(in, 99, true);
    ops->mouse_button(in, 2, true);
    CHECK(buttons == 1 && button == BTN_RIGHT);
    ops->key(in, "KeyA", true, TR_MOD_SHIFT);
    CHECK(keys == 2 && key == KEY_A);
    ops->text(in, "A\xE4\xBD\xA0");
    CHECK(keysyms == 2 && last_keysym == -'v' && keys == 4);
    ops->release_all(in);
    CHECK(keys == 6 && key == -KEY_LEFTSHIFT && buttons == 2 && button == -BTN_RIGHT);
    ops->destroy(in);
    CHECK(keys == 6 && buttons == 2);
    return 0;
}
