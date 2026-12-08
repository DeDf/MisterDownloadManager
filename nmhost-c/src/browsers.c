#include "browsers.h"

#include "util.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *const HOST_NAME = "com.misterdownloadmanager.host";

const HostKey WINDOWS_HOST_KEYS[5] = {
    {"Software\\Google\\Chrome\\NativeMessagingHosts", FAMILY_CHROMIUM},
    {"Software\\Chromium\\NativeMessagingHosts", FAMILY_CHROMIUM},
    {"Software\\Microsoft\\Edge\\NativeMessagingHosts", FAMILY_CHROMIUM},
    {"Software\\BraveSoftware\\Brave-Browser\\NativeMessagingHosts", FAMILY_CHROMIUM},
    {"Software\\Mozilla\\NativeMessagingHosts", FAMILY_GECKO},
};

static const char *const TEST_REGISTRY_PREFIX = "Software\\MisterDownloadManager-tests\\";

const char *reg_shown(Arena *arena, RegView view, const char *key) {
    if (view == VIEW_USER) return arena_printf(arena, "HKCU\\%s", key);
    if (view == VIEW_MACHINE64) return arena_printf(arena, "HKLM\\%s", key);
    const char *slash = strchr(key, '\\');
    if (!slash) return arena_printf(arena, "HKLM\\WOW6432Node\\%s", key);
    return arena_printf(arena, "HKLM\\%.*s\\WOW6432Node\\%s", (int)(slash - key), key, slash + 1);
}

const char *test_registry(Arena *arena) {
    const char *raw = trim(arena, get_env(arena, "MDM_TEST_REGISTRY"));
    size_t len = strlen(raw);
    size_t a = 0, b = len;
    while (a < b && raw[a] == '\\') a++;
    while (b > a && raw[b - 1] == '\\') b--;
    const char *key = arena_strndup(arena, raw + a, b - a);
    size_t prefix_len = strlen(TEST_REGISTRY_PREFIX);
    if (strlen(key) <= prefix_len) return NULL;
    if (!iequals(arena_strndup(arena, key, prefix_len), TEST_REGISTRY_PREFIX)) return NULL;
    size_t from = 0;
    for (;;) {
        const char *slash = strchr(key + from, '\\');
        size_t part_len = slash ? (size_t)(slash - (key + from)) : strlen(key + from);
        if (part_len == 0) return NULL;
        if (part_len == 2 && key[from] == '.' && key[from + 1] == '.') return NULL;
        if (!slash) break;
        from = (size_t)(slash - key) + 1;
    }
    return key;
}

RegPlace reg_place(Arena *arena, RegView view, const char *key) {
    RegPlace place;
    const char *test = test_registry(arena);
    if (test) {
        const char *sub = view == VIEW_USER ? "user" : view == VIEW_MACHINE32 ? "machine32" : "machine64";
        place.machine = 0;
        place.key = arena_printf(arena, "%s\\%s\\%s", test, sub, key);
        place.view = 0;
        return place;
    }
    place.machine = view != VIEW_USER;
    place.key = key;
    place.view = view == VIEW_USER ? 0 : view == VIEW_MACHINE32 ? 1 : 2;
    return place;
}

static HKEY root_of(const RegPlace *place) {
    return place->machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
}

static REGSAM sam_view(int view) {
    if (view == 1) return KEY_WOW64_32KEY;
    if (view == 2) return KEY_WOW64_64KEY;
    return 0;
}

static DWORD flags_view(int view) {
    if (view == 1) return RRF_SUBKEY_WOW6432KEY;
    if (view == 2) return RRF_SUBKEY_WOW6464KEY;
    return 0;
}

int reg_string(Arena *arena, const RegPlace *place, const char **out) {
    wchar_t *key = u8_to_w(place->key);
    wchar_t buffer[4096];
    DWORD bytes = (DWORD)sizeof buffer;
    LSTATUS rc = RegGetValueW(root_of(place), key, NULL, RRF_RT_REG_SZ | flags_view(place->view),
                              NULL, buffer, &bytes);
    free(key);
    if (rc != ERROR_SUCCESS) return 0;
    size_t len = bytes / sizeof(wchar_t);
    if (len && buffer[len - 1] == L'\0') len--;
    wchar_t saved = buffer[len];
    buffer[len] = L'\0';
    *out = w_to_u8(arena, buffer);
    buffer[len] = saved;
    return 1;
}

int reg_set_string(Arena *arena, const RegPlace *place, const char *value, char *error,
                   size_t error_len) {
    return reg_set_named(arena, place, NULL, value, error, error_len);
}

int reg_set_named(Arena *arena, const RegPlace *place, const char *name, const char *value,
                  char *error, size_t error_len) {
    wchar_t *key = u8_to_w(place->key);
    HKEY handle = NULL;
    LSTATUS rc = RegCreateKeyExW(root_of(place), key, 0, NULL, 0,
                                 KEY_SET_VALUE | sam_view(place->view), NULL, &handle, NULL);
    free(key);
    if (rc != ERROR_SUCCESS) {
        snprintf(error, error_len, "%s", last_error_text(arena, (unsigned long)rc));
        return 0;
    }
    wchar_t *wide_name = name ? u8_to_w(name) : NULL;
    wchar_t *wide = u8_to_w(value);
    rc = RegSetValueExW(handle, wide_name, 0, REG_SZ, (const BYTE *)wide,
                        (DWORD)((wcslen(wide) + 1) * sizeof(wchar_t)));
    free(wide);
    free(wide_name);
    RegCloseKey(handle);
    if (rc != ERROR_SUCCESS) {
        snprintf(error, error_len, "%s", last_error_text(arena, (unsigned long)rc));
        return 0;
    }
    return 1;
}

int reg_delete(const RegPlace *place, char *error, size_t error_len) {
    (void)error;
    (void)error_len;
    wchar_t *key = u8_to_w(place->key);
    LSTATUS rc = RegDeleteKeyExW(root_of(place), key, sam_view(place->view), 0);
    free(key);
    return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND || rc == ERROR_PATH_NOT_FOUND;
}

const char *registered_manifest(Arena *arena, const char *value) {
    const char *text = value ? value : "";
    size_t len = strlen(text);
    size_t a = 0, b = len;
    while (a < b && (unsigned char)text[a] <= ' ') a++;
    while (b > a && (unsigned char)text[b - 1] <= ' ') b--;
    while (a < b && text[a] == '"') a++;
    while (b > a && text[b - 1] == '"') b--;
    return arena_strndup(arena, text + a, b - a);
}

int names_manifest(const char *value, const char *manifest) {
    Arena *arena = arena_new();
    int same = iequals(registered_manifest(arena, value), manifest);
    arena_free(arena);
    return same;
}

static int is_absolute_windows(const char *path) {
    if (!path || !*path) return 0;
    if (path[0] == '\\' || path[0] == '/') return 1;
    return strlen(path) >= 3 && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
}

Holder holder_of(Arena *arena, const char *manifest) {
    const char *text = NULL;
    Holder holder;
    holder.path = manifest;
    holder.kind = HOLDER_MANIFEST_GONE;
    if (!slurp(arena, manifest, &text)) return holder;
    char error[128];
    JVal *root = j_parse(arena, text, strlen(text), error, sizeof error);
    JVal *path = j_get(root, "path");
    if (!path || path->type != J_STR) return holder;
    const char *program = trim(arena, path->string);
    if (!*program) return holder;
    if (!is_absolute_windows(program)) {
        const char *dir = path_dir(arena, manifest);
        if (*dir) program = path_join(arena, dir, program);
    }
    if (!is_file(program)) {
        holder.kind = HOLDER_PROGRAM_GONE;
        holder.path = program;
        return holder;
    }
    holder.kind = HOLDER_ALIVE;
    holder.path = program;
    return holder;
}

Repair windows_repair(const Holder *user, const Holder *machine) {
    if (user && user->kind == HOLDER_ALIVE) return REPAIR_KEEP;
    if (user && machine && machine->kind == HOLDER_ALIVE) return REPAIR_CLEAR;
    if (user) return REPAIR_TAKE;
    if (machine && machine->kind != HOLDER_ALIVE) return REPAIR_TAKE;
    return REPAIR_KEEP;
}

static int archive_folder(const char *name) {
    char *lower = (char *)malloc(strlen(name) + 1);
    if (!lower) abort();
    strcpy(lower, name);
    for (char *at = lower; *at; ++at)
        if (*at >= 'A' && *at <= 'Z') *at = (char)(*at - 'A' + 'a');
    int archive = 0;
    if (strncmp(lower, "rar$", 4) == 0) {
        archive = 1;
    } else if (strncmp(lower, "7z", 2) == 0) {
        const char *rest = lower + 2;
        if (strlen(rest) >= 5 && (rest[0] == 'o' || rest[0] == 'e' || rest[0] == 's')) {
            archive = 1;
            for (const char *at = rest + 1; *at; ++at)
                if (!((*at >= '0' && *at <= '9') || (*at >= 'a' && *at <= 'f'))) archive = 0;
        }
    } else if (strncmp(lower, "temp", 4) == 0) {
        const char *rest = lower + 4;
        if (ends_with(rest, ".zip")) {
            const char *underscore = strchr(rest, '_');
            if (underscore && underscore > rest) {
                archive = 1;
                for (const char *at = rest; at < underscore; ++at)
                    if (*at < '0' || *at > '9') archive = 0;
            }
        }
    }
    free(lower);
    return archive;
}

int in_temporary_folder(Arena *arena, const char *program) {
    const char *temps[8];
    size_t count = 0;
    const char *tmp = temp_dir(arena);
    if (*tmp) temps[count++] = tmp;
    const char *names[3] = {"TMP", "TEMP", "TMPDIR"};
    for (int k = 0; k < 3; ++k) {
        const char *value = get_env(arena, names[k]);
        if (*value && count < 6) temps[count++] = value;
    }
    const char *root = get_env(arena, "SystemRoot");
    if (*root && count < 7) temps[count++] = path_join(arena, root, "Temp");

    const char *full = canonical_path(arena, program);
    const char *lower = lower_ascii(arena, full);
    for (size_t k = 0; k < count; ++k) {
        if (!is_absolute_windows(temps[k])) continue;
        const char *dir = lower_ascii(arena, canonical_path(arena, temps[k]));
        size_t len = strlen(dir);
        if (len == 0 || strncmp(lower, dir, len) != 0) continue;
        char next = lower[len];
        if (next == '\0' || next == '\\' || next == '/') return 1;
    }

    const char *parent = path_dir(arena, full);
    const char *at = parent;
    while (*at) {
        const char *slash = strpbrk(at, "\\/");
        size_t len = slash ? (size_t)(slash - at) : strlen(at);
        if (len) {
            char *part = arena_strndup(arena, at, len);
            if (archive_folder(part)) return 1;
        }
        if (!slash) break;
        at = slash + 1;
    }
    return 0;
}
