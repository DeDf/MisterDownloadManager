#include "util.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

wchar_t *u8_to_w(const char *text) {
    if (!text) text = "";
    int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (n <= 0) n = 1;
    wchar_t *out = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!out) abort();
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out, n);
    return out;
}

char *w_to_u8(Arena *arena, const wchar_t *text) {
    if (!text) text = L"";
    int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (n <= 0) n = 1;
    char *out = (char *)arena_alloc(arena, (size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out, n, NULL, NULL);
    return out;
}

const char *exe_path(Arena *arena) {
    DWORD cap = MAX_PATH;
    wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
    if (!buf) abort();
    for (;;) {
        DWORD n = GetModuleFileNameW(NULL, buf, cap);
        if (n == 0) {
            free(buf);
            return "";
        }
        if (n < cap) break;
        cap *= 2;
        wchar_t *bigger = (wchar_t *)realloc(buf, (size_t)cap * sizeof(wchar_t));
        if (!bigger) abort();
        buf = bigger;
    }
    const char *out = w_to_u8(arena, buf);
    free(buf);
    return out;
}

const char *exe_dir(Arena *arena) { return path_dir(arena, exe_path(arena)); }

const char *path_dir(Arena *arena, const char *path) {
    if (!path || !*path) return "";
    size_t len = strlen(path);
    char *copy = arena_strndup(arena, path, len);
    while (len > 1 && (copy[len - 1] == '\\' || copy[len - 1] == '/')) {
        if (len == 3 && copy[1] == ':') break; /* "C:\" */
        copy[--len] = '\0';
    }
    for (size_t at = len; at > 0; --at) {
        char c = copy[at - 1];
        if (c == '\\' || c == '/') {
            if (at - 1 == 0) return arena_strndup(arena, copy, 1);
            if (at - 1 == 2 && copy[1] == ':') return arena_strndup(arena, copy, 3);
            return arena_strndup(arena, copy, at - 1);
        }
    }
    return "";
}

const char *path_name(const char *path) {
    if (!path) return "";
    const char *name = path;
    for (const char *at = path; *at; ++at)
        if (*at == '\\' || *at == '/') name = at + 1;
    return name;
}

const char *path_join(Arena *arena, const char *dir, const char *name) {
    if (!name || !*name) return dir ? dir : "";
    if (strlen(name) >= 2 && name[1] == ':') return name;
    if (name[0] == '\\' || name[0] == '/') return name;
    if (!dir || !*dir) return name;
    size_t dlen = strlen(dir);
    char sep = (dir[dlen - 1] == '\\' || dir[dlen - 1] == '/') ? '\0' : '\\';
    if (sep)
        return arena_printf(arena, "%s%c%s", dir, sep, name);
    return arena_printf(arena, "%s%s", dir, name);
}

int is_dir(const char *path) {
    if (!path || !*path) return 0;
    wchar_t *wide = u8_to_w(path);
    DWORD attrs = GetFileAttributesW(wide);
    free(wide);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

int is_file(const char *path) {
    if (!path || !*path) return 0;
    wchar_t *wide = u8_to_w(path);
    DWORD attrs = GetFileAttributesW(wide);
    free(wide);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

int path_exists(const char *path) {
    if (!path || !*path) return 0;
    wchar_t *wide = u8_to_w(path);
    DWORD attrs = GetFileAttributesW(wide);
    free(wide);
    return attrs != INVALID_FILE_ATTRIBUTES;
}

int make_dirs(const char *path) {
    if (!path || !*path) return 0;
    if (is_dir(path)) return 1;
    wchar_t *wide = u8_to_w(path);
    DWORD full_len = GetFullPathNameW(wide, 0, NULL, NULL);
    if (full_len == 0) {
        free(wide);
        return 0;
    }
    wchar_t *full = (wchar_t *)malloc((size_t)full_len * sizeof(wchar_t));
    if (!full) abort();
    GetFullPathNameW(wide, full_len, full, NULL);
    free(wide);
    for (DWORD at = 1; at < full_len - 1; ++at) {
        if ((full[at] == L'\\' || full[at] == L'/') && full[at - 1] != L':') {
            wchar_t saved = full[at];
            full[at] = L'\0';
            CreateDirectoryW(full, NULL);
            full[at] = saved;
        }
    }
    BOOL ok = CreateDirectoryW(full, NULL);
    DWORD error = GetLastError();
    free(full);
    return ok || error == ERROR_ALREADY_EXISTS || is_dir(path);
}

int remove_file(const char *path) {
    wchar_t *wide = u8_to_w(path);
    int ok = DeleteFileW(wide) != 0;
    free(wide);
    return ok;
}

int slurp(Arena *arena, const char *path, const char **out) {
    wchar_t *wide = u8_to_w(path);
    HANDLE file = CreateFileW(wide, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    Buf buf;
    buf_init(&buf);
    char chunk[65536];
    int ok = 1;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file, chunk, sizeof chunk, &got, NULL)) {
            ok = 0;
            break;
        }
        if (got == 0) break;
        buf_putn(&buf, chunk, got);
    }
    CloseHandle(file);
    if (!ok) {
        buf_free(&buf);
        return 0;
    }
    *out = arena_strndup(arena, buf.data ? buf.data : "", buf.len);
    buf_free(&buf);
    return 1;
}

int write_file(const char *path, const char *bytes, size_t len) {
    wchar_t *wide = u8_to_w(path);
    HANDLE file = CreateFileW(wide, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    int ok = 1;
    size_t at = 0;
    while (at < len) {
        DWORD put = 0;
        DWORD want = (DWORD)((len - at) > 65536 ? 65536 : (len - at));
        if (!WriteFile(file, bytes + at, want, &put, NULL) || put == 0) {
            ok = 0;
            break;
        }
        at += put;
    }
    CloseHandle(file);
    return ok;
}

int append_file(const char *path, const char *bytes, size_t len) {
    wchar_t *wide = u8_to_w(path);
    HANDLE file = CreateFileW(wide, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    int ok = 1;
    size_t at = 0;
    while (at < len) {
        DWORD put = 0;
        DWORD want = (DWORD)((len - at) > 65536 ? 65536 : (len - at));
        if (!WriteFile(file, bytes + at, want, &put, NULL) || put == 0) {
            ok = 0;
            break;
        }
        at += put;
    }
    CloseHandle(file);
    return ok;
}

const char *full_path(Arena *arena, const char *path) {
    if (!path || !*path) return "";
    wchar_t *wide = u8_to_w(path);
    DWORD n = GetFullPathNameW(wide, 0, NULL, NULL);
    if (n == 0) {
        free(wide);
        return path;
    }
    wchar_t *buf = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!buf) abort();
    DWORD used = GetFullPathNameW(wide, n, buf, NULL);
    free(wide);
    if (used == 0) {
        free(buf);
        return path;
    }
    const char *out = w_to_u8(arena, buf);
    free(buf);
    return out;
}

const char *canonical_path(Arena *arena, const char *path) {
    if (!path || !*path) return "";
    wchar_t *wide = u8_to_w(path);
    HANDLE file = CreateFileW(wide, FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    free(wide);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD cap = MAX_PATH;
        wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
        if (!buf) abort();
        for (;;) {
            DWORD n = GetFinalPathNameByHandleW(file, buf, cap, 0);
            if (n == 0) break;
            if (n < cap) {
                buf[n] = L'\0';
                CloseHandle(file);
                const char *text = w_to_u8(arena, buf);
                free(buf);
                if (strncmp(text, "\\\\?\\UNC\\", 8) == 0)
                    return arena_printf(arena, "\\\\%s", text + 8);
                if (strncmp(text, "\\\\?\\", 4) == 0) return text + 4;
                return text;
            }
            cap = n + 1;
            wchar_t *bigger = (wchar_t *)realloc(buf, (size_t)cap * sizeof(wchar_t));
            if (!bigger) abort();
            buf = bigger;
        }
        CloseHandle(file);
        free(buf);
    }
    const char *full = full_path(arena, path);
    wchar_t *wide_full = u8_to_w(full);
    DWORD cap = MAX_PATH * 2;
    wchar_t *buf = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
    if (!buf) abort();
    DWORD n = GetLongPathNameW(wide_full, buf, cap);
    free(wide_full);
    if (n > 0 && n < cap) {
        buf[n] = L'\0';
        const char *text = w_to_u8(arena, buf);
        free(buf);
        if (strncmp(text, "\\\\?\\", 4) == 0) return text + 4;
        return text;
    }
    free(buf);
    return full;
}

int dir_writable(const char *path) {
    if (!make_dirs(path)) return 0;
    char probe[4096];
    snprintf(probe, sizeof probe, "%s\\.mdm-write-test-%lu", path, GetCurrentProcessId());
    wchar_t *wide = u8_to_w(probe);
    HANDLE file = CreateFileW(wide, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return 0;
    CloseHandle(file);
    return 1;
}

const char *get_env(Arena *arena, const char *name) {
    wchar_t *wide = u8_to_w(name);
    DWORD n = GetEnvironmentVariableW(wide, NULL, 0);
    if (n == 0) {
        free(wide);
        return "";
    }
    wchar_t *value = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!value) abort();
    DWORD used = GetEnvironmentVariableW(wide, value, n);
    free(wide);
    if (used == 0) {
        free(value);
        return "";
    }
    const char *out = w_to_u8(arena, value);
    free(value);
    return out;
}

const char *temp_dir(Arena *arena) {
    wchar_t buf[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    if (n == 0) return "";
    return w_to_u8(arena, buf);
}

static char *data_dir_cached = NULL;

static const char *data_dir_now(Arena *arena) {
    const char *override = get_env(arena, "MDM_DATA_DIR");
    if (*override) return full_path(arena, override);

    const char *portable = path_join(arena, exe_dir(arena), "data");
    if (is_dir(portable) && dir_writable(portable)) return portable;

    const char *base = get_env(arena, "APPDATA");
    if (!*base) {
        const char *profile = get_env(arena, "USERPROFILE");
        if (*profile)
            base = path_join(arena, path_join(arena, profile, "AppData"), "Roaming");
    }
    if (!*base) return "";
    const char *dir = path_join(arena, base, "misterdownloadmanager");
    const char *legacy = path_join(arena, base, "idmnext");
    if (!path_exists(dir) && is_dir(legacy)) {
        wchar_t *from = u8_to_w(legacy);
        wchar_t *to = u8_to_w(dir);
        MoveFileW(from, to);
        free(from);
        free(to);
    }
    return dir;
}

const char *data_dir(void) {
    if (!data_dir_cached) {
        Arena *arena = arena_new();
        const char *text = data_dir_now(arena);
        size_t len = strlen(text);
        data_dir_cached = (char *)malloc(len + 1);
        if (data_dir_cached) memcpy(data_dir_cached, text, len + 1);
        arena_free(arena);
    }
    return data_dir_cached ? data_dir_cached : "";
}

const char *trim(Arena *arena, const char *text) {
    if (!text) return "";
    size_t len = strlen(text);
    size_t a = 0, b = len;
    while (a < b && (unsigned char)text[a] <= ' ') a++;
    while (b > a && (unsigned char)text[b - 1] <= ' ') b--;
    return arena_strndup(arena, text + a, b - a);
}

const char *trim_end(Arena *arena, const char *text) {
    if (!text) return "";
    size_t b = strlen(text);
    while (b > 0 && (unsigned char)text[b - 1] <= ' ') b--;
    return arena_strndup(arena, text, b);
}

int starts_with(const char *text, const char *prefix) {
    size_t n = strlen(prefix);
    return strncmp(text, prefix, n) == 0;
}

int ends_with(const char *text, const char *suffix) {
    size_t n = strlen(suffix);
    size_t m = strlen(text);
    return m >= n && memcmp(text + m - n, suffix, n) == 0;
}

int iequals(const char *a, const char *b) {
    if (!a || !b) return a == b;
    while (*a && *b) {
        unsigned char x = (unsigned char)*a++;
        unsigned char y = (unsigned char)*b++;
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y - 'A' + 'a');
        if (x != y) return 0;
    }
    return *a == *b;
}

const char *lower_ascii(Arena *arena, const char *text) {
    if (!text) return "";
    size_t len = strlen(text);
    char *out = arena_strndup(arena, text, len);
    for (size_t k = 0; k < len; ++k)
        if (out[k] >= 'A' && out[k] <= 'Z') out[k] = (char)(out[k] - 'A' + 'a');
    return out;
}

const char *upper_ascii(Arena *arena, const char *text) {
    if (!text) return "";
    size_t len = strlen(text);
    char *out = arena_strndup(arena, text, len);
    for (size_t k = 0; k < len; ++k)
        if (out[k] >= 'a' && out[k] <= 'z') out[k] = (char)(out[k] - 'a' + 'A');
    return out;
}

StrList split_ws(Arena *arena, const char *text) {
    StrList list;
    list.items = NULL;
    list.count = 0;
    if (!text) return list;
    size_t cap = 0;
    size_t at = 0;
    size_t len = strlen(text);
    while (at < len) {
        while (at < len && (unsigned char)text[at] <= ' ') at++;
        size_t start = at;
        while (at < len && (unsigned char)text[at] > ' ') at++;
        if (at > start) {
            if (list.count == cap) {
                size_t next = cap ? cap * 2 : 8;
                const char **items = (const char **)arena_alloc(arena, next * sizeof(char *));
                if (list.count) memcpy(items, list.items, list.count * sizeof(char *));
                list.items = items;
                cap = next;
            }
            list.items[list.count++] = arena_strndup(arena, text + start, at - start);
        }
    }
    return list;
}

const char *join_ws(Arena *arena, const StrList *list) {
    Buf buf;
    buf_init(&buf);
    for (size_t k = 0; k < list->count; ++k) {
        if (k) buf_putc(&buf, ' ');
        buf_puts(&buf, list->items[k]);
    }
    const char *out = arena_strndup(arena, buf.data ? buf.data : "", buf.len);
    buf_free(&buf);
    return out;
}

static unsigned decode_utf8(const char *text, size_t *at) {
    unsigned char c = (unsigned char)text[*at];
    if (c < 0x80) {
        (*at)++;
        return c;
    }
    int extra = (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 0;
    if (extra == 0) {
        (*at)++;
        return c;
    }
    size_t len = strlen(text);
    if (*at + (size_t)extra >= len) {
        (*at)++;
        return c;
    }
    unsigned cp = c & (0x3fu >> extra);
    for (int k = 1; k <= extra; ++k) {
        unsigned char cc = (unsigned char)text[*at + (size_t)k];
        if ((cc & 0xc0) != 0x80) {
            (*at)++;
            return c;
        }
        cp = (cp << 6) | (cc & 0x3f);
    }
    *at += (size_t)extra + 1;
    return cp;
}

static void encode_utf8(Buf *buf, unsigned cp) {
    if (cp < 0x80) {
        buf_putc(buf, (char)cp);
    } else if (cp < 0x800) {
        buf_putc(buf, (char)(0xc0 | (cp >> 6)));
        buf_putc(buf, (char)(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        buf_putc(buf, (char)(0xe0 | (cp >> 12)));
        buf_putc(buf, (char)(0x80 | ((cp >> 6) & 0x3f)));
        buf_putc(buf, (char)(0x80 | (cp & 0x3f)));
    } else {
        buf_putc(buf, (char)(0xf0 | (cp >> 18)));
        buf_putc(buf, (char)(0x80 | ((cp >> 12) & 0x3f)));
        buf_putc(buf, (char)(0x80 | ((cp >> 6) & 0x3f)));
        buf_putc(buf, (char)(0x80 | (cp & 0x3f)));
    }
}

static int cp_is_control(unsigned cp) {
    return cp < 0x20 || (cp >= 0x7f && cp <= 0x9f);
}

const char *clean_text(Arena *arena, const char *text, size_t max) {
    if (!text) return "";
    Buf buf;
    buf_init(&buf);
    size_t at = 0, taken = 0;
    size_t len = strlen(text);
    while (at < len && taken < max) {
        unsigned cp = decode_utf8(text, &at);
        encode_utf8(&buf, cp_is_control(cp) ? ' ' : cp);
        taken++;
    }
    const char *out = arena_strndup(arena, buf.data ? buf.data : "", buf.len);
    buf_free(&buf);
    return out;
}

size_t char_count(const char *text) {
    if (!text) return 0;
    size_t at = 0, count = 0, len = strlen(text);
    while (at < len) {
        decode_utf8(text, &at);
        count++;
    }
    return count;
}

const char *take_chars(Arena *arena, const char *text, size_t max) {
    return clean_text(arena, text, max);
}

static int cp_is_space(unsigned cp) {
    return cp == ' ' || (cp >= 0x09 && cp <= 0x0d) || cp == 0x85 || cp == 0xa0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200a) || cp == 0x2028 || cp == 0x2029 || cp == 0x202f ||
           cp == 0x205f || cp == 0x3000;
}

int text_has_space_or_control(const char *text) {
    if (!text) return 0;
    size_t at = 0, len = strlen(text);
    while (at < len) {
        unsigned cp = decode_utf8(text, &at);
        if (cp_is_space(cp) || cp_is_control(cp)) return 1;
    }
    return 0;
}

static BOOL GetSystemTimePreciseAsFileTime_Win7(FILETIME *pft)
{
    LARGE_INTEGER freq, qpc;
    LARGE_INTEGER baseFileTime, baseQpc;
    SYSTEMTIME st;

    if (!QueryPerformanceFrequency(&freq))
        return FALSE;
    if (!QueryPerformanceCounter(&qpc))
        return FALSE;

    // 基准：当前壁钟时间
    GetSystemTime(&st);
    if (!SystemTimeToFileTime(&st, pft))
        return FALSE;

    baseFileTime.QuadPart = ((LARGE_INTEGER *)pft)->QuadPart;
    // 记录基准时刻的 QPC
    baseQpc = qpc;

    // 计算差值，换算成 100ns 单位
    LONGLONG deltaQpc = qpc.QuadPart - baseQpc.QuadPart;
    LONGLONG deltaHns = (deltaQpc * 10000000LL) / freq.QuadPart;

    baseFileTime.QuadPart += deltaHns;
    ((LARGE_INTEGER *)pft)->QuadPart = baseFileTime.QuadPart;
    return TRUE;
}

const char *now_iso8601_micro(Arena *arena) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime_Win7(&ft);
    ULARGE_INTEGER ticks;
    ticks.LowPart = ft.dwLowDateTime;
    ticks.HighPart = ft.dwHighDateTime;
    SYSTEMTIME st;
    FileTimeToSystemTime(&ft, &st);
    unsigned long long micros = (ticks.QuadPart % 10000000ULL) / 10ULL;
    return arena_printf(arena, "%04d-%02d-%02dT%02d:%02d:%02d.%06lluZ", st.wYear, st.wMonth, st.wDay,
                        st.wHour, st.wMinute, st.wSecond, micros);
}

void quote_debug(Buf *out, const char *text) {
    buf_putc(out, '"');
    size_t at = 0, len = strlen(text ? text : "");
    while (at < len) {
        size_t start = at;
        unsigned cp = decode_utf8(text, &at);
        switch (cp) {
            case '"': buf_puts(out, "\\\""); break;
            case '\\': buf_puts(out, "\\\\"); break;
            case '\n': buf_puts(out, "\\n"); break;
            case '\r': buf_puts(out, "\\r"); break;
            case '\t': buf_puts(out, "\\t"); break;
            case 0: buf_puts(out, "\\0"); break;
            default:
                if (cp_is_control(cp))
                    buf_printf(out, "\\u{%x}", cp);
                else
                    buf_putn(out, text + start, at - start);
        }
    }
    buf_putc(out, '"');
}

const char *last_error_text(Arena *arena, unsigned long code) {
    wchar_t *buffer = NULL;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, code, 0, (wchar_t *)&buffer, 0, NULL);
    const char *text = "";
    if (n && buffer) {
        text = trim(arena, w_to_u8(arena, buffer));
        LocalFree(buffer);
    }
    if (!*text) return arena_printf(arena, "error %lu", code);
    return text;
}
