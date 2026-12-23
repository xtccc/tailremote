#include "tr_host_internal.h"
#include "input/tr_input_alt.h"
#include "tr_json.h"

#include <ctype.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct xkb_context tr_xkb_context;
typedef struct xkb_keymap tr_xkb_keymap;
typedef uint32_t tr_xkb_keysym;
typedef uint32_t tr_xkb_keycode;

struct tr_xkb_rule_names {
    const char *rules;
    const char *model;
    const char *layout;
    const char *variant;
    const char *options;
};

typedef struct {
    void *dl;
    tr_xkb_context *(*context_new)(int flags);
    void (*context_unref)(tr_xkb_context *ctx);
    tr_xkb_keymap *(*keymap_new_from_names)(tr_xkb_context *ctx,
                                            const struct tr_xkb_rule_names *names,
                                            int flags);
    void (*keymap_unref)(tr_xkb_keymap *km);
    uint32_t (*keymap_num_levels_for_key)(tr_xkb_keymap *km, tr_xkb_keycode key, uint32_t layout);
    int (*keymap_key_get_syms_by_level)(tr_xkb_keymap *km, tr_xkb_keycode key,
                                        uint32_t layout, uint32_t level,
                                        const tr_xkb_keysym **syms_out);
    uint32_t (*keysym_to_utf32)(tr_xkb_keysym keysym);
} tr_keymap_xkb_api_t;

typedef struct {
    char utf8[8];
    char code[24];
    bool shift;
} tr_keymap_entry_t;

#define TR_KEYMAP_MAX_ENTRIES 256
#define TR_KEYMAP_MAX_TOKEN   48

static char *trim_in_place(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

static bool valid_layout_token(const char *s) {
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n >= TR_KEYMAP_MAX_TOKEN) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = isalnum(c) || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static bool kxkbrc_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        int n = snprintf(out, cap, "%s/kxkbrc", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return false;
    int n = snprintf(out, cap, "%s/.config/kxkbrc", home);
    return n > 0 && (size_t)n < cap;
}

static void read_kde_layout(char *layout, size_t layout_cap,
                            char *variant, size_t variant_cap) {
    snprintf(layout, layout_cap, "%s", "us");
    variant[0] = '\0';
    char path[PATH_MAX];
    if (!kxkbrc_path(path, sizeof(path))) return;
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[512];
    bool in_layout = false;
    char layout_val[TR_KEYMAP_MAX_TOKEN] = {0};
    char variant_val[TR_KEYMAP_MAX_TOKEN] = {0};
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim_in_place(line);
        if (!s[0]) continue;
        if (s[0] == '[') {
            in_layout = (strcmp(s, "[Layout]") == 0);
            continue;
        }
        if (!in_layout) continue;
        if (strncmp(s, "LayoutList=", 11) == 0) {
            char *v = s + 11;
            char *comma = strchr(v, ',');
            if (comma) *comma = '\0';
            v = trim_in_place(v);
            if (valid_layout_token(v)) snprintf(layout_val, sizeof(layout_val), "%s", v);
        } else if (strncmp(s, "VariantList=", 12) == 0) {
            char *v = s + 12;
            char *comma = strchr(v, ',');
            if (comma) *comma = '\0';
            v = trim_in_place(v);
            if (valid_layout_token(v)) snprintf(variant_val, sizeof(variant_val), "%s", v);
        }
    }
    fclose(fp);
    if (layout_val[0]) snprintf(layout, layout_cap, "%s", layout_val);
    if (variant_val[0]) snprintf(variant, variant_cap, "%s", variant_val);
}

static bool keymap_xkb_load(tr_keymap_xkb_api_t *api) {
    memset(api, 0, sizeof(*api));
    void *dl = dlopen("libxkbcommon.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return false;
    api->context_new = (tr_xkb_context *(*)(int))dlsym(dl, "xkb_context_new");
    api->context_unref = (void (*)(tr_xkb_context *))dlsym(dl, "xkb_context_unref");
    api->keymap_new_from_names = (tr_xkb_keymap *(*)(tr_xkb_context *, const struct tr_xkb_rule_names *, int))
        dlsym(dl, "xkb_keymap_new_from_names");
    api->keymap_unref = (void (*)(tr_xkb_keymap *))dlsym(dl, "xkb_keymap_unref");
    api->keymap_num_levels_for_key = (uint32_t (*)(tr_xkb_keymap *, tr_xkb_keycode, uint32_t))
        dlsym(dl, "xkb_keymap_num_levels_for_key");
    api->keymap_key_get_syms_by_level = (int (*)(tr_xkb_keymap *, tr_xkb_keycode, uint32_t, uint32_t, const tr_xkb_keysym **))
        dlsym(dl, "xkb_keymap_key_get_syms_by_level");
    api->keysym_to_utf32 = (uint32_t (*)(tr_xkb_keysym))dlsym(dl, "xkb_keysym_to_utf32");
    if (!api->context_new || !api->context_unref || !api->keymap_new_from_names ||
        !api->keymap_unref || !api->keymap_num_levels_for_key ||
        !api->keymap_key_get_syms_by_level || !api->keysym_to_utf32) {
        dlclose(dl);
        memset(api, 0, sizeof(*api));
        return false;
    }
    api->dl = dl;
    return true;
}

static void keymap_xkb_unload(tr_keymap_xkb_api_t *api) {
    if (api->dl) dlclose(api->dl);
    memset(api, 0, sizeof(*api));
}

static size_t encode_utf8(uint32_t cp, char out[8]) {
    if (cp < 0x20u || cp == 0x7fu || cp > 0x10ffffu) return 0;
    if (cp >= 0xd800u && cp <= 0xdfffu) return 0;
    if (cp <= 0x7fu) {
        out[0] = (char)cp;
        out[1] = '\0';
        return 1;
    }
    if (cp <= 0x7ffu) {
        out[0] = (char)(0xc0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3fu));
        out[2] = '\0';
        return 2;
    }
    if (cp <= 0xffffu) {
        out[0] = (char)(0xe0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3fu));
        out[2] = (char)(0x80u | (cp & 0x3fu));
        out[3] = '\0';
        return 3;
    }
    out[0] = (char)(0xf0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3fu));
    out[3] = (char)(0x80u | (cp & 0x3fu));
    out[4] = '\0';
    return 4;
}

static bool keymap_entry_exists(const tr_keymap_entry_t *entries, size_t count, const char *utf8) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(entries[i].utf8, utf8) == 0) return true;
    }
    return false;
}

static void add_level_entry(tr_keymap_entry_t *entries, size_t *count, size_t max,
                            const tr_keymap_xkb_api_t *api, tr_xkb_keymap *km,
                            tr_xkb_keycode keycode, const char *dom_code,
                            uint32_t level, uint32_t num_levels) {
    if (level >= num_levels || *count >= max) return;
    const tr_xkb_keysym *syms = NULL;
    int nsyms = api->keymap_key_get_syms_by_level(km, keycode, 0, level, &syms);
    if (nsyms <= 0 || !syms) return;
    uint32_t cp = api->keysym_to_utf32(syms[0]);
    char utf8[8];
    if (encode_utf8(cp, utf8) == 0) return;
    if (keymap_entry_exists(entries, *count, utf8)) return;
    tr_keymap_entry_t *e = &entries[(*count)++];
    snprintf(e->utf8, sizeof(e->utf8), "%s", utf8);
    snprintf(e->code, sizeof(e->code), "%s", dom_code);
    e->shift = level == 1;
}

static size_t build_key_entries(const char *layout, const char *variant,
                                tr_keymap_entry_t *entries, size_t max) {
    tr_keymap_xkb_api_t api;
    if (!keymap_xkb_load(&api)) return 0;
    tr_xkb_context *ctx = api.context_new(0);
    if (!ctx) {
        keymap_xkb_unload(&api);
        return 0;
    }
    struct tr_xkb_rule_names names = {
        .rules = "evdev",
        .model = "pc105",
        .layout = layout,
        .variant = variant && variant[0] ? variant : NULL,
        .options = NULL,
    };
    tr_xkb_keymap *km = api.keymap_new_from_names(ctx, &names, 0);
    if (!km && names.variant) {
        names.variant = NULL;
        km = api.keymap_new_from_names(ctx, &names, 0);
    }
    size_t count = 0;
    if (km) {
        static const char *const k_punct[] = {
            "Minus", "Equal", "BracketLeft", "BracketRight", "Backslash",
            "Semicolon", "Quote", "Backquote", "Comma", "Period", "Slash",
            "Space", "IntlBackslash",
        };
        char dom[16];
        for (char c = 'A'; c <= 'Z' && count < max; c++) {
            snprintf(dom, sizeof(dom), "Key%c", c);
            uint32_t ev = tr_input_dom_code_to_evdev(dom);
            if (ev > 0) {
                uint32_t kc = ev + 8u;
                uint32_t levels = api.keymap_num_levels_for_key(km, kc, 0);
                add_level_entry(entries, &count, max, &api, km, kc, dom, 0, levels);
                add_level_entry(entries, &count, max, &api, km, kc, dom, 1, levels);
            }
        }
        for (char c = '0'; c <= '9' && count < max; c++) {
            snprintf(dom, sizeof(dom), "Digit%c", c);
            uint32_t ev = tr_input_dom_code_to_evdev(dom);
            if (ev > 0) {
                uint32_t kc = ev + 8u;
                uint32_t levels = api.keymap_num_levels_for_key(km, kc, 0);
                add_level_entry(entries, &count, max, &api, km, kc, dom, 0, levels);
                add_level_entry(entries, &count, max, &api, km, kc, dom, 1, levels);
            }
        }
        for (size_t i = 0; i < sizeof(k_punct) / sizeof(k_punct[0]) && count < max; i++) {
            uint32_t ev = tr_input_dom_code_to_evdev(k_punct[i]);
            if (ev == 0) continue;
            uint32_t kc = ev + 8u;
            uint32_t levels = api.keymap_num_levels_for_key(km, kc, 0);
            add_level_entry(entries, &count, max, &api, km, kc, k_punct[i], 0, levels);
            add_level_entry(entries, &count, max, &api, km, kc, k_punct[i], 1, levels);
        }
        api.keymap_unref(km);
    }
    api.context_unref(ctx);
    keymap_xkb_unload(&api);
    return count;
}

void tr_host_handle_keymap(tr_host_t *host, tailhttp_conn_t *conn,
                           const tailhttp_req_t *req, bool is_direct_req) {
    (void)host;
    (void)req;
    (void)is_direct_req;
    char layout[TR_KEYMAP_MAX_TOKEN];
    char variant[TR_KEYMAP_MAX_TOKEN];
    read_kde_layout(layout, sizeof(layout), variant, sizeof(variant));
    tr_keymap_entry_t entries[TR_KEYMAP_MAX_ENTRIES];
    size_t count = build_key_entries(layout, variant, entries, TR_KEYMAP_MAX_ENTRIES);

    tr_jb_t jb;
    tr_jb_init(&jb, 2048);
    tr_jb_obj_begin(&jb);
    tr_jb_kv_str(&jb, "layout", layout);
    if (variant[0]) tr_jb_kv_str(&jb, "variant", variant);
    tr_jb_kv_obj_begin(&jb, "keys");
    for (size_t i = 0; i < count; i++) {
        tr_jb_key(&jb, entries[i].utf8);
        tr_jb_arr_begin(&jb);
        tr_jb_str(&jb, entries[i].code);
        tr_jb_bool(&jb, entries[i].shift);
        tr_jb_arr_end(&jb);
    }
    tr_jb_obj_end(&jb);
    tr_jb_obj_end(&jb);
    size_t len = 0;
    char *json = tr_jb_take(&jb, &len);
    if (!json) {
        tailhttp_send_error(conn, 500, "Could not build keymap.", NULL, false);
        return;
    }
    tailhttp_send_json(conn, 200, json, len, NULL);
    free(json);
}
