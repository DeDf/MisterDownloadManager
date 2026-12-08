/* Mister Download Manager's browser native messaging host, in C.
 *
 * Reads native messages (u32 LE length + JSON) from stdin, answers each with one,
 * hands downloads to the running app over mdm-ipc, and registers the host
 * manifests in the browsers' Windows registry keys. */
#include "browsers.h"
#include "capture.h"
#include "ipc.h"
#include "json.h"
#include "util.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include <fcntl.h>
#include <io.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VERSION "0.6.0-pre.1"

#define MAX_MESSAGE (1u << 20)

static const char *const UNPACKED_ID = "oogbclbbninliongijffeeggalppliok";
static const char *const STORE_ID = "ejoleppdfgjdndddcjoehopknmlglojp";
static const char *const FIREFOX_ID = "integration@misterdownloadmanager.com";
static const char *const STORE_UPDATE_URL = "https://clients2.google.com/service/update2/crx";
static const char *const CHROME_EXTERNAL_KEY = "Software\\Google\\Chrome\\Extensions";

#define PAGE_MAX 8192
#define PAC_MAX (256 * 1024)
#define TITLE_MAX 300
#define TOKEN_MAX 128
#define SEARCH_MAX 200
#define HAVE_MAX 512
#define KEY_MAX 40
#define RECENT_MAX 200

/* Every field a plain Command serializes: those skipped when unset are left out and added
 * only when they have a value, as serde's skip_serializing_if does. */
/* Every field a plain Command serializes: those skipped when unset (an Option's null, or an
 * empty list) are left out and added only when they have a value, as serde does. `links` and
 * `ids` are sent even when empty: their fields say so. */
static const char *const COMMAND_DEFAULTS =
    "{\"url\":null,\"dir\":null,\"name\":null,\"later\":false,\"silent\":false,"
    "\"start_queue\":false,\"referer\":null,\"cookies\":null,"
    "\"user_agent\":null,\"final_url\":null,\"size\":null,\"mime\":null,\"post\":null,"
    "\"post_type\":null,\"private\":false,\"proxy\":null,\"proxy_pac\":null,"
    "\"proxy_login\":false,\"query\":null,\"api\":null,\"action\":null,\"ids\":[],"
    "\"category\":null,\"queue\":null,\"pair\":false,\"exit\":false,\"startup\":false,"
    "\"hidden\":false,\"show\":null,\"video_page\":null,\"video_title\":null,"
    "\"video_lookup\":null,\"video_poll\":null,\"video_pick\":null,"
    "\"panel_hide_site\":null,\"panel_show_site\":null,\"video_direct\":false,"
    "\"show_download\":null,\"links\":[],\"exclude_site\":null,"
    "\"recent\":null,\"recent_act\":null}";

/* --- JSON access --------------------------------------------------------- */

static const char *mstr(const JVal *message, const char *key) {
    JVal *value = j_get(message, key);
    return value && value->type == J_STR ? value->string : NULL;
}

static const char *mstr_or(const JVal *message, const char *key, const char *fallback) {
    const char *text = mstr(message, key);
    return text ? text : fallback;
}

static int mbool(const JVal *message, const char *key) {
    return j_get_bool(message, key, 0);
}

static long long mint(const JVal *message, const char *key) {
    return j_get_int(message, key, 0);
}

static JVal *mobj(const JVal *message, const char *key) {
    JVal *value = j_get(message, key);
    return value && value->type == J_OBJ ? value : NULL;
}

static const char *mopt_trim(Arena *arena, const JVal *message, const char *key) {
    const char *text = mstr(message, key);
    if (!text) return NULL;
    const char *trimmed = trim(arena, text);
    return *trimmed ? trimmed : NULL;
}

static int alias_bool(const JVal *object, const char *name, const char *alias) {
    JVal *value = j_get(object, name);
    if (!value || value->type != J_BOOL) value = j_get(object, alias);
    return value && value->type == J_BOOL ? value->boolean : 0;
}

static JVal *alias_number(const JVal *object, const char *name, const char *alias) {
    JVal *value = j_get(object, name);
    if (!value || (value->type != J_INT && value->type != J_REAL))
        value = j_get(object, alias);
    return value && (value->type == J_INT || value->type == J_REAL) ? value : NULL;
}

/* --- replies ------------------------------------------------------------- */

static JVal *reply_ok(Arena *arena) {
    JVal *reply = j_object(arena);
    j_obj_set(arena, reply, "ok", j_bool(arena, 1));
    return reply;
}

static JVal *reply_failed(Arena *arena, const char *why, const char *error) {
    JVal *reply = j_object(arena);
    j_obj_set(arena, reply, "ok", j_bool(arena, 0));
    j_obj_set(arena, reply, "why", j_string(arena, why));
    j_obj_set(arena, reply, "error", j_string(arena, error ? error : ""));
    return reply;
}

static JVal *reply_state(Arena *arena, const char *state) {
    JVal *answer = j_object(arena);
    j_obj_set(arena, answer, "state", j_string(arena, state));
    JVal *reply = reply_ok(arena);
    j_obj_set(arena, reply, "lookup", answer);
    return reply;
}

/* --- text helpers -------------------------------------------------------- */

static const char *web_header(const char *value) {
    if (!value) return NULL;
    /* Trim as Rust's str::trim does for the ASCII cases that matter here. */
    size_t len = strlen(value);
    size_t a = 0, b = len;
    while (a < b && (unsigned char)value[a] <= ' ') a++;
    while (b > a && (unsigned char)value[b - 1] <= ' ') b--;
    if (b - a > 8192) return NULL;
    if (!((b - a >= 7 && strncmp(value + a, "http://", 7) == 0) ||
          (b - a >= 8 && strncmp(value + a, "https://", 8) == 0)))
        return NULL;
    for (size_t k = a; k < b; ++k)
        if ((unsigned char)value[k] <= ' ') return NULL;
    return value + a;
}

static const char *web_header_len(const char *value, size_t *length) {
    const char *text = web_header(value);
    if (!text) return NULL;
    size_t len = strlen(text);
    /* str::trim already took the end off above; keep the length for slicing. */
    while (len > 0 && (unsigned char)text[len - 1] <= ' ') len--;
    *length = len;
    return text;
}

static const char *web_header_copy(Arena *arena, const char *value) {
    size_t len = 0;
    const char *text = web_header_len(value, &len);
    return text ? arena_strndup(arena, text, len) : NULL;
}

static int starts_web(const char *text) {
    return text && (strncmp(text, "http://", 7) == 0 || strncmp(text, "https://", 8) == 0);
}

static const char *base_name(Arena *arena, const char *text) {
    (void)arena;
    if (!text) return NULL;
    const char *name = text;
    for (const char *at = text; *at; ++at)
        if (*at == '\\' || *at == '/') name = at + 1;
    return *name ? name : NULL;
}

static const char *file_name_of(Arena *arena, const JVal *message) {
    const char *from_browser = base_name(arena, mstr(message, "filename"));
    if (from_browser) return arena_strdup(arena, from_browser);
    const char *url = mstr_or(message, "url", "");
    size_t stop = strcspn(url, "?#");
    char *head = arena_strndup(arena, url, stop);
    const char *slash = strrchr(head, '/');
    return slash ? slash + 1 : head;
}

static StrList brands_of(Arena *arena, const JVal *message) {
    StrList list;
    list.items = NULL;
    list.count = 0;
    JVal *brands = j_get(message, "brands");
    if (!brands || brands->type != J_ARR || brands->count == 0) return list;
    list.items = (const char **)arena_alloc(arena, brands->count * sizeof(char *));
    for (size_t k = 0; k < brands->count; ++k) {
        if (brands->items[k]->type != J_STR) continue;
        list.items[list.count++] = brands->items[k]->string;
    }
    return list;
}

static const char *browser_of_message(Arena *arena, const JVal *message)
{
    StrList brands = brands_of(arena, message);
    const char *ua = mstr_or(message, "userAgent", "");
    return browser_named(arena, ua, &brands);
}

static int text_is(const char *text, const char *wanted) {
    if (!text) return 0;
    size_t len = strlen(text);
    while (len > 0 && (unsigned char)text[len - 1] <= ' ') len--;
    size_t want = strlen(wanted);
    return len == want && memcmp(text, wanted, want) == 0;
}

/* --- logging ------------------------------------------------------------- */

static void log_line(Arena *arena, const char *message) {
    const char *dir = data_dir();
    if (!*dir) return;
    const char *logs = path_join(arena, dir, "logs");
    if (!make_dirs(logs)) return;
    const char *path = path_join(arena, logs, "mdm.log");
    const char *line = arena_printf(arena, "%s  INFO nmhost mdm_nmhost: %s\n",
                                    now_iso8601_micro(arena), message);
    append_file(path, line, strlen(line));
}

static void log_left(Arena *arena, const char *browser, const char *site, const char *name,
                     const char *reason, int private) {
    const char *who = *browser ? browser : "a browser";
    const char *what;
    if (private) {
        what = "a download from a private window";
    } else {
        const char *clean_name = clean_text(arena, name ? name : "", 200);
        const char *clean_site = clean_text(arena, site ? site : "", 200);
        const char *trimmed_name = trim(arena, clean_name);
        const char *trimmed_site = trim(arena, clean_site);
        if (!*trimmed_name && !*trimmed_site)
            what = "a download";
        else if (!*trimmed_site)
            what = clean_name;
        else if (!*trimmed_name)
            what = arena_printf(arena, "a download from %s", clean_site);
        else
            what = arena_printf(arena, "%s from %s", clean_name, clean_site);
    }
    log_line(arena, arena_printf(arena, "browser integration: %s keeps %s: %s", who, what,
                                 reason));
}

static const char *debug_clean(Arena *arena, const char *text, size_t max) {
    const char *clean = clean_text(arena, text ? text : "", max);
    Buf buf;
    buf_init(&buf);
    quote_debug(&buf, clean);
    const char *out = arena_strndup(arena, buf.data ? buf.data : "", buf.len);
    buf_free(&buf);
    return out;
}

static const char *notice_reason(Arena *arena, const char *code) {
    Declined why;
    if (declined_from_code(code, &why)) return declined_reason(why);
    if (strcmp(code, "site-access") == 0)
        return "the browser doesn't let the extension read this site (its site access is "
               "limited)";
    return debug_clean(arena, code, 32);
}

static const char *lookup_line(Arena *arena, const char *browser, const char *address,
                               int private, const char *state) {
    const char *who = *browser ? browser : "a browser";
    const char *site = clean_text(arena, host_of(arena, address), 200);
    const char *trimmed = trim(arena, site);
    const char *what;
    if (private)
        what = "a video in a private window";
    else if (!*trimmed)
        what = "a video";
    else
        what = arena_printf(arena, "a video on %s", site);
    return arena_printf(arena, "browser integration: %s looked up the qualities of %s: %s", who,
                        what, clean_text(arena, state, 32));
}

/* --- commands ------------------------------------------------------------ */

static JVal *command_new(Arena *arena) {
    char error[128];
    JVal *command = j_parse(arena, COMMAND_DEFAULTS, strlen(COMMAND_DEFAULTS), error,
                            sizeof error);
    if (!command) abort();
    return command;
}

static void cmd_str(Arena *arena, JVal *command, const char *key, const char *value) {
    j_obj_set(arena, command, key, value ? j_string(arena, value) : j_null(arena));
}

static void cmd_bool(Arena *arena, JVal *command, const char *key, int value) {
    j_obj_set(arena, command, key, j_bool(arena, value));
}

static void cmd_int(Arena *arena, JVal *command, const char *key, long long value) {
    j_obj_set(arena, command, key, j_int(arena, value));
}

static JVal *cookies_command(Arena *arena, const JVal *message) {
    JVal *out = j_array(arena);
    JVal *jar = j_get(message, "cookieJar");
    if (!jar || jar->type != J_ARR) return out;
    for (size_t k = 0; k < jar->count; ++k) {
        JVal *cookie = jar->items[k];
        if (cookie->type != J_OBJ) continue;
        JVal *out_cookie = j_object(arena);
        j_obj_set(arena, out_cookie, "name",
                  j_string(arena, mstr_or(cookie, "name", "")));
        j_obj_set(arena, out_cookie, "value",
                  j_string(arena, mstr_or(cookie, "value", "")));
        j_obj_set(arena, out_cookie, "domain",
                  j_string(arena, mstr_or(cookie, "domain", "")));
        j_obj_set(arena, out_cookie, "host_only",
                  j_bool(arena, alias_bool(cookie, "host_only", "hostOnly")));
        j_obj_set(arena, out_cookie, "path", j_string(arena, mstr_or(cookie, "path", "")));
        j_obj_set(arena, out_cookie, "secure", j_bool(arena, j_get_bool(cookie, "secure", 0)));
        JVal *expires = alias_number(cookie, "expires", "expirationDate");
        if (expires)
            j_obj_set(arena, out_cookie, "expires",
                      j_real(arena, expires->type == J_INT ? (double)expires->integer
                                                           : expires->real));
        else
            j_obj_set(arena, out_cookie, "expires", j_null(arena));
        j_arr_add(arena, out, out_cookie);
    }
    return out;
}

static const char *sub_field(Arena *arena, const JVal *sub, const char *key, size_t max) {
    const char *text = mstr(sub, key);
    if (!text) return NULL;
    const char *trimmed = trim(arena, text);
    if (!*trimmed) return NULL;
    return clean_text(arena, trimmed, max);
}

static JVal *clean_subs(Arena *arena, const JVal *message, const char *page) {
    JVal *out = j_array(arena);
    JVal *subs = j_get(message, "subs");
    if (!subs || subs->type != J_ARR) return out;
    size_t taken = 0;
    for (size_t k = 0; k < subs->count && taken < 32; ++k) {
        JVal *sub = subs->items[k];
        if (sub->type != J_OBJ) continue;
        const char *url = web_header_copy(arena, mstr(sub, "url"));
        if (!url) continue;
        if (!web_target_allowed(url, page)) continue;
        JVal *item = j_object(arena);
        j_obj_set(arena, item, "url", j_string(arena, url));
        const char *lang = sub_field(arena, sub, "lang", 32);
        if (lang) j_obj_set(arena, item, "lang", j_string(arena, lang));
        const char *name = sub_field(arena, sub, "name", 120);
        if (name) j_obj_set(arena, item, "name", j_string(arena, name));
        const char *ext = sub_field(arena, sub, "ext", 12);
        if (ext) j_obj_set(arena, item, "ext", j_string(arena, lower_ascii(arena, ext)));
        const char *referer = web_header_copy(arena, mstr(sub, "referer"));
        if (referer) j_obj_set(arena, item, "referer", j_string(arena, referer));
        const char *origin = web_header_copy(arena, mstr(sub, "origin"));
        if (origin) j_obj_set(arena, item, "origin", j_string(arena, origin));
        j_arr_add(arena, out, item);
        taken++;
    }
    return out;
}

static long long alias_int(const JVal *object, const char *name, const char *alias) {
    JVal *value = j_get(object, name);
    if (!value || value->type != J_INT) value = j_get(object, alias);
    return value && value->type == J_INT ? value->integer : 0;
}

static JVal *google_account_out(Arena *arena, const JVal *account) {
    if (!account || account->type != J_OBJ) return NULL;
    long long auth_user = alias_int(account, "auth_user", "authUser");
    if (auth_user < 0) auth_user = 0;
    if (auth_user > 0xffffffffLL) auth_user = 0xffffffffLL;
    const char *page_id = NULL;
    JVal *page = j_get(account, "page_id");
    if (!page || page->type != J_STR) page = j_get(account, "pageId");
    if (page && page->type == J_STR) {
        const char *trimmed = trim(arena, page->string);
        if (*trimmed) page_id = trimmed;
    }
    if (page_id) {
        size_t len = strlen(page_id);
        if (len > 64) return NULL;
        for (size_t k = 0; k < len; ++k) {
            char c = page_id[k];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
                return NULL;
        }
    }
    int chosen = auth_user > 0 || page_id != NULL;
    if (!chosen || auth_user >= 100) return NULL;
    JVal *out = j_object(arena);
    j_obj_set(arena, out, "auth_user", j_int(arena, auth_user));
    if (page_id) j_obj_set(arena, out, "page_id", j_string(arena, page_id));
    return out;
}

static int equal_ci(const char *a, const char *b, size_t len) {
    for (size_t k = 0; k < len; ++k) {
        char x = a[k], y = b[k];
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return 1;
}

static int downloadable(const char *url) {
    const char *text = url ? url : "";
    const char *scheme = strstr(text, "://");
    if (!scheme) return 0;
    size_t len = (size_t)(scheme - text);
    static const char *const schemes[] = {"http", "https", "ftp", "ftps", "ftpes"};
    for (size_t k = 0; k < sizeof schemes / sizeof schemes[0]; ++k)
        if (strlen(schemes[k]) == len && equal_ci(text, schemes[k], len)) return 1;
    return 0;
}

static int is_magnet(const char *url) {
    if (!url || strlen(url) < 8) return 0;
    return equal_ci(url, "magnet:?", 8);
}

/* --- Windows process helpers --------------------------------------------- */

static void allow_foreground(unsigned pid) {
    if (pid) AllowSetForegroundWindow(pid);
}

static int start_detached(Arena *arena, const char *app, HANDLE *process, unsigned *pid,
                          char *why, size_t why_len) {
    const char *quoted = arena_printf(arena, "\"%s\" /fromhost", app);
    wchar_t *wide_app = u8_to_w(app);
    wchar_t *wide_cmd = u8_to_w(quoted);
    /* The browser's message pipes are this host's standard streams: never the app's. */
    SECURITY_ATTRIBUTES inherit;
    inherit.nLength = sizeof inherit;
    inherit.lpSecurityDescriptor = NULL;
    inherit.bInheritHandle = TRUE;
    HANDLE null_io = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = null_io;
    si.hStdOutput = null_io;
    si.hStdError = null_io;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    const DWORD base = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    int inherit_handles = null_io != INVALID_HANDLE_VALUE;
    BOOL ok = CreateProcessW(wide_app, wide_cmd, NULL, NULL, inherit_handles,
                             base | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL, &si, &pi);
    if (!ok) {
        /* CreateProcessW may rewrite the command line: copy it again. */
        free(wide_cmd);
        wide_cmd = u8_to_w(quoted);
        /* A job that doesn't allow leaving it refuses the flag: then without. */
        ok = CreateProcessW(wide_app, wide_cmd, NULL, NULL, inherit_handles, base, NULL, NULL,
                            &si, &pi);
    }
    if (null_io != INVALID_HANDLE_VALUE) CloseHandle(null_io);
    if (!ok) {
        Arena *tmp = arena_new();
        snprintf(why, why_len, "%s", last_error_text(tmp, GetLastError()));
        arena_free(tmp);
        free(wide_app);
        free(wide_cmd);
        return 0;
    }
    free(wide_app);
    free(wide_cmd);
    CloseHandle(pi.hThread);
    *process = pi.hProcess;
    *pid = pi.dwProcessId;
    return 1;
}

typedef struct {
    int not_running;
    const char *text;
} Undelivered;

static int deliver(Arena *arena, JVal *command, Undelivered *why) {
    unsigned running = 0;
    if (app_pid(&running)) allow_foreground(running);

    SendResult result;
    if (ipc_send(arena, command, &result)) return 1;
    if (result.kind == SEND_REFUSED) {
        why->not_running = 0;
        why->text = arena_strdup(arena, result.message);
        return 0;
    }

    const char *dir = exe_dir(arena);
    if (!*dir) {
        why->not_running = 1;
        why->text = "no exe dir";
        return 0;
    }
    const char *app_path_text = NULL;
    const char *app = path_join(arena, dir, "misterdownloadmanager.exe");
    if (slurp(arena, path_join(arena, dir, "app-path"), &app_path_text)) {
        const char *trimmed = trim(arena, app_path_text);
        if (*trimmed) app = trimmed;
    }

    HANDLE process = NULL;
    unsigned child = 0;
    char start_error[512];
    if (!start_detached(arena, app, &process, &child, start_error, sizeof start_error)) {
        why->not_running = 1;
        why->text = arena_printf(arena, "cannot start %s: %s", app, start_error);
        return 0;
    }
    allow_foreground(child);

    unsigned long long started = GetTickCount64();
    for (;;) {
        if (GetTickCount64() - started >= 20000) break;
        Sleep(100);
        if (ipc_send(arena, command, &result)) {
            CloseHandle(process);
            return 1;
        }
        if (result.kind == SEND_REFUSED) {
            why->not_running = 0;
            why->text = arena_strdup(arena, result.message);
            CloseHandle(process);
            return 0;
        }
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0 &&
            GetTickCount64() - started > 5000)
            break;
    }
    CloseHandle(process);
    why->not_running = 1;
    why->text = "Mister Download Manager did not start";
    return 0;
}

static JVal *delivered(Arena *arena, JVal *command) {
    Undelivered why;
    if (deliver(arena, command, &why)) return reply_ok(arena);
    if (why.not_running) return reply_failed(arena, "not-running", why.text);
    if (starts_with(why.text, "too-large")) return reply_failed(arena, "too-large", why.text);
    return reply_failed(arena, "refused", why.text);
}

/* --- links --------------------------------------------------------------- */

static int array_has(const JVal *array, const char *text) {
    if (!array || array->type != J_ARR) return 0;
    for (size_t k = 0; k < array->count; ++k)
        if (array->items[k]->type == J_STR && strcmp(array->items[k]->string, text) == 0) return 1;
    return 0;
}

static int links_part_valid(const JVal *part) {
    JVal *batch = j_get(part, "batch");
    JVal *index = j_get(part, "index");
    JVal *count = j_get(part, "count");
    if (!batch || batch->type != J_STR || !index || index->type != J_INT || !count ||
        count->type != J_INT)
        return 0;
    size_t len = strlen(batch->string);
    if (len < 1 || len > 64) return 0;
    for (size_t k = 0; k < len; ++k) {
        char c = batch->string[k];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              c == '-'))
            return 0;
    }
    if (count->integer < 1 || count->integer > 256) return 0;
    return index->integer >= 0 && index->integer < count->integer;
}

static int links_command(Arena *arena, const JVal *message, JVal **out, const char **error) {
    JVal *links = j_get(message, "links");
    JVal *part = j_get(message, "linksPart");
    int part_present = part && part->type != J_NULL;

    JVal *command = command_new(arena);
    JVal *downloadable_links = j_array(arena);
    if (links && links->type == J_ARR) {
        for (size_t k = 0; k < links->count; ++k) {
            if (links->items[k]->type != J_STR) continue;
            const char *link = links->items[k]->string;
            if (downloadable(link)) j_arr_add(arena, downloadable_links, j_string(arena, link));
        }
    }
    if (part_present && (part->type != J_OBJ || !links_part_valid(part))) {
        *error = "a part of a page's links that doesn't fit";
        return 0;
    }
    if (downloadable_links->count == 0 && !part_present) {
        *error = "no link MDM downloads";
        return 0;
    }

    JVal *images = j_array(arena);
    JVal *page_images = j_get(message, "pageImages");
    if (page_images && page_images->type == J_ARR) {
        for (size_t k = 0; k < page_images->count; ++k) {
            if (page_images->items[k]->type != J_STR) continue;
            const char *image = page_images->items[k]->string;
            if (!array_has(downloadable_links, image) || array_has(images, image)) continue;
            j_arr_add(arena, images, j_string(arena, image));
        }
    }

    j_obj_set(arena, command, "links", downloadable_links);
    if (part_present) {
        JVal *copy = j_object(arena);
        j_obj_set(arena, copy, "batch", j_string(arena, j_get_string(part, "batch", "")));
        j_obj_set(arena, copy, "index", j_int(arena, j_get_int(part, "index", 0)));
        j_obj_set(arena, copy, "count", j_int(arena, j_get_int(part, "count", 0)));
        j_obj_set(arena, command, "links_part", copy);
    }
    if (images->count) j_obj_set(arena, command, "page_images", images);
    const char *referer = mstr(message, "referrer");
    if (referer && *referer) cmd_str(arena, command, "referer", referer);
    const char *cookies = mstr(message, "cookies");
    if (cookies && *cookies) cmd_str(arena, command, "cookies", cookies);
    const char *ua = mstr(message, "userAgent");
    if (ua) cmd_str(arena, command, "user_agent", ua);
    cmd_bool(arena, command, "private", mbool(message, "private"));
    *out = command;
    return 1;
}

/* --- videos -------------------------------------------------------------- */

static JVal *fetched_with(const JVal *message) { return mobj(message, "fetchedWith"); }

static const char *fetched_referer(Arena *arena, const JVal *message, const char *src,
                                   const char *page) {
    if (!src) return NULL;
    const char *sent = web_header_copy(arena, mstr(fetched_with(message), "referer"));
    return sent ? sent : page;
}

static const char *fetched_origin(Arena *arena, const JVal *message, const char *src) {
    if (!src) return NULL;
    return web_header_copy(arena, mstr(fetched_with(message), "origin"));
}

static int video_command(Arena *arena, const JVal *message, const CaptureRules *rules,
                         const char *browser, JVal **out, const char **error,
                         const char **why) {
    const char *url = mstr_or(message, "url", "");
    if (!starts_web(url)) {
        *why = "refused";
        *error = "not an http(s) page";
        return 0;
    }
    if (!mbool(message, "explicit") &&
        !rules_panel_on(rules, url, mstr(message, "referrer"), browser)) {
        *why = "options";
        *error = "the video button is off here";
        return 0;
    }
    const char *src = mstr(message, "src");
    if (src && !starts_web(src)) src = NULL;
    const char *referer = fetched_referer(arena, message, src, url);
    if (!src) {
        const char *sent = mstr(message, "referrer");
        referer = sent && *sent ? sent : NULL;
    }
    const char *origin = fetched_origin(arena, message, src);
    int direct = mbool(message, "direct") && src != NULL;

    JVal *command = command_new(arena);
    cmd_bool(arena, command, "video_direct", direct);
    const char *mime = mstr(message, "mime");
    if (direct && mime && *trim(arena, mime)) cmd_str(arena, command, "mime", mime);
    cmd_str(arena, command, "video_page", src ? src : url);
    const char *title = mstr(message, "title");
    if (title && *trim(arena, title)) cmd_str(arena, command, "video_title", title);
    if (!direct) {
        JVal *part = j_get(message, "part");
        if (part && (part->type == J_INT || part->type == J_REAL))
            cmd_int(arena, command, "video_part_from",
                    part->type == J_INT ? part->integer : (long long)part->real);
    }
    cmd_str(arena, command, "referer", referer);
    cmd_str(arena, command, "origin", origin);
    const char *cookies = mstr(message, "cookies");
    if (cookies && *cookies) cmd_str(arena, command, "cookies", cookies);
    JVal *jar = cookies_command(arena, message);
    if (jar->count) j_obj_set(arena, command, "cookie_jar", jar);
    JVal *account = google_account_out(arena, mobj(message, "googleAccount"));
    if (account) j_obj_set(arena, command, "google_account", account);
    const char *ua = mstr(message, "userAgent");
    if (ua) cmd_str(arena, command, "user_agent", ua);
    cmd_bool(arena, command, "private", mbool(message, "private"));
    JVal *subs = clean_subs(arena, message, url);
    if (subs->count) j_obj_set(arena, command, "external_subs", subs);
    *out = command;
    return 1;
}

/* --- quality menu -------------------------------------------------------- */

typedef enum { MENU_NONE, MENU_LOOKUP, MENU_POLL, MENU_PICK } MenuAsk;

static MenuAsk menu_ask(const JVal *message) {
    if (mobj(message, "videoLookup")) return MENU_LOOKUP;
    if (mobj(message, "videoPoll")) return MENU_POLL;
    if (mobj(message, "videoPick")) return MENU_PICK;
    return MENU_NONE;
}

static const char *menu_token(Arena *arena, const char *raw, const char *missing) {
    if (!raw) return missing;
    const char *trimmed = trim(arena, raw);
    if (!*trimmed || strlen(trimmed) > TOKEN_MAX) return missing;
    return trimmed;
}

static int menu_command(Arena *arena, MenuAsk ask, const JVal *message,
                        const CaptureRules *rules, const char *browser, JVal **out,
                        const char **state) {
    JVal *command = command_new(arena);
    if (ask == MENU_LOOKUP) {
        JVal *lookup = mobj(message, "videoLookup");
        if (!lookup) {
            *state = "use-window";
            return 0;
        }
        const char *page = j_get_string(lookup, "page", "");
        const char *referrer = mstr(lookup, "referrer");
        if (!starts_web(page)) {
            *state = "use-window";
            return 0;
        }
        if (!rules_panel_on(rules, page, referrer, browser)) {
            *state = "off";
            return 0;
        }
        const char *src = mstr(lookup, "src");
        if (src && !starts_web(src)) src = NULL;
        const char *referer = fetched_referer(arena, message, src, page);
        if (!src) referer = referrer && *referrer ? referrer : NULL;
        const char *origin = fetched_origin(arena, message, src);
        const char *title = mstr(lookup, "title");
        if (title) {
            const char *trimmed = trim(arena, title);
            title = *trimmed ? take_chars(arena, trimmed, TITLE_MAX) : NULL;
        }
        JVal *video = j_object(arena);
        j_obj_set(arena, video, "address", j_string(arena, src ? src : page));
        j_obj_set(arena, video, "title", title ? j_string(arena, title) : j_null(arena));
        const char *store = mstr(lookup, "storeId");
        j_obj_set(arena, video, "store_id",
                  store && *trim(arena, store) ? j_string(arena, store) : j_null(arena));
        j_obj_set(arena, command, "video_lookup", video);
        if (strlen(page) <= PAGE_MAX) cmd_str(arena, command, "page_url", page);
        cmd_str(arena, command, "referer", referer);
        cmd_str(arena, command, "origin", origin);
        const char *cookies = mstr(message, "cookies");
        if (cookies && *cookies) cmd_str(arena, command, "cookies", cookies);
        JVal *jar = cookies_command(arena, message);
        if (jar->count) j_obj_set(arena, command, "cookie_jar", jar);
        JVal *account = google_account_out(arena, mobj(message, "googleAccount"));
        if (account) j_obj_set(arena, command, "google_account", account);
        const char *ua = mstr(message, "userAgent");
        if (ua) cmd_str(arena, command, "user_agent", ua);
        cmd_bool(arena, command, "private", mbool(message, "private"));
        JVal *subs = clean_subs(arena, message, page);
        if (subs->count) j_obj_set(arena, command, "external_subs", subs);
    } else if (ask == MENU_POLL) {
        JVal *poll = mobj(message, "videoPoll");
        const char *token = menu_token(arena, poll ? mstr(poll, "token") : NULL, NULL);
        if (!token) {
            *state = "gone";
            return 0;
        }
        cmd_str(arena, command, "video_poll", token);
    } else if (ask == MENU_PICK) {
        JVal *pick = mobj(message, "videoPick");
        const char *token = menu_token(arena, pick ? mstr(pick, "token") : NULL, NULL);
        if (!token) {
            *state = "use-window";
            return 0;
        }
        JVal *video = j_object(arena);
        j_obj_set(arena, video, "token", j_string(arena, token));
        long long choice = pick ? j_get_int(pick, "choice", 0) : 0;
        if (choice < 0) choice = 0;
        j_obj_set(arena, video, "choice", j_int(arena, choice));
        const char *store = pick ? mstr(pick, "storeId") : NULL;
        j_obj_set(arena, video, "store_id",
                  store && *trim(arena, store) ? j_string(arena, store) : j_null(arena));
        const char *sub_lang = pick ? mstr(pick, "subLang") : NULL;
        if (sub_lang) {
            const char *trimmed = trim(arena, sub_lang);
            if (*trimmed && strlen(trimmed) <= 64)
                j_obj_set(arena, video, "sub_lang", j_string(arena, trimmed));
        }
        JVal *sub_auto = pick ? j_get(pick, "subAuto") : NULL;
        if (sub_auto && sub_auto->type == J_BOOL)
            j_obj_set(arena, video, "sub_auto", j_bool(arena, sub_auto->boolean));
        j_obj_set(arena, command, "video_pick", video);
        cmd_bool(arena, command, "private", mbool(message, "private"));
    }
    cmd_bool(arena, command, "startup", 1);
    *out = command;
    return 1;
}

static JVal *parse_answer(Arena *arena, const char *line) {
    if (!line) return NULL;
    char error[128];
    JVal *value = j_parse(arena, line, strlen(line), error, sizeof error);
    return value && value->type == J_OBJ ? value : NULL;
}

static JVal *menu_answer(Arena *arena, MenuAsk ask, const char *line, const SendResult *result,
                         const char *token) {
    JVal *answer = parse_answer(arena, line);
    if (answer) {
        JVal *state = j_get(answer, "state");
        if (state && state->type == J_STR && *state->string) return answer;
    }
    int timeout = line && text_is(line, "timeout");
    if (ask == MENU_POLL && timeout) {
        JVal *pending = j_object(arena);
        j_obj_set(arena, pending, "state", j_string(arena, "pending"));
        j_obj_set(arena, pending, "token", j_string(arena, token ? token : ""));
        return pending;
    }
    if (ask == MENU_POLL) return parse_answer(arena, "{\"state\":\"gone\"}");
    if (ask == MENU_PICK && timeout) return parse_answer(arena, "{\"state\":\"sent\"}");
    if (ask == MENU_LOOKUP && timeout) return parse_answer(arena, "{\"state\":\"busy\"}");
    (void)result;
    return parse_answer(arena, "{\"state\":\"use-window\"}");
}

static JVal *ask_menu_once(Arena *arena, JVal *command, MenuAsk ask, const char *token) {
    SendResult result;
    const char *line = ipc_request(arena, command, &result);
    return menu_answer(arena, ask, line, &result, token);
}

static JVal *quality_menu(Arena *arena, MenuAsk ask, const JVal *message,
                          const CaptureRules *rules, const char *browser) {
    JVal *command = NULL;
    const char *state = NULL;
    if (!menu_command(arena, ask, message, rules, browser, &command, &state))
        return reply_state(arena, state);

    if (ask == MENU_PICK) {
        unsigned pid = 0;
        if (app_pid(&pid)) allow_foreground(pid);
    }
    const char *token = j_get_string(command, "video_poll", "");
    JVal *answer;
    if (ask == MENU_POLL) {
        unsigned long long started = GetTickCount64();
        for (;;) {
            answer = ask_menu_once(arena, command, ask, token);
            const char *answer_state = j_get_string(answer, "state", "");
            if (strcmp(answer_state, "pending") != 0 ||
                GetTickCount64() - started + 100 > 1500)
                break;
            Sleep(100);
        }
    } else {
        answer = ask_menu_once(arena, command, ask, token);
    }

    JVal *lookup = j_get(command, "video_lookup");
    if (lookup && lookup->type == J_OBJ) {
        log_line(arena, lookup_line(arena, browser, j_get_string(lookup, "address", ""),
                                    mbool(message, "private"),
                                    j_get_string(answer, "state", "")));
    }
    JVal *reply = reply_ok(arena);
    j_obj_set(arena, reply, "lookup", answer);
    return reply;
}

/* --- the download list --------------------------------------------------- */

static const char *app_state_of(const char *line, const SendResult *result) {
    if (!line) return result->kind == SEND_NOT_RUNNING ? "off" : "old";
    if (text_is(line, "timeout")) return "busy";
    return "old";
}

static JVal *unanswered(Arena *arena, const char *state) {
    JVal *reply = j_object(arena);
    j_obj_set(arena, reply, "ok", j_bool(arena, 0));
    j_obj_set(arena, reply, "appState", j_string(arena, state));
    return reply;
}

static int recent_answer_valid(const JVal *answer) {
    JVal *downloads = j_get(answer, "downloads");
    if (downloads && downloads->type != J_ARR) return 0;
    JVal *counts = j_get(answer, "counts");
    if (counts && counts->type != J_OBJ) return 0;
    JVal *running = j_get(answer, "running");
    if (running && running->type != J_INT) return 0;
    JVal *speed = j_get(answer, "speed");
    if (speed && speed->type != J_INT) return 0;
    JVal *icons = j_get(answer, "icons");
    if (icons && icons->type != J_OBJ) return 0;
    JVal *share = j_get(answer, "share");
    if (share && share->type != J_BOOL) return 0;
    return 1;
}

static int error_answer(const JVal *answer) {
    JVal *error = j_get(answer, "error");
    return error && error->type == J_STR;
}

static JVal *recent_reply(Arena *arena, const char *line, const SendResult *result) {
    if (line && line[0] == '{') {
        JVal *answer = parse_answer(arena, line);
        if (answer && !error_answer(answer) && recent_answer_valid(answer)) {
            JVal *reply = reply_ok(arena);
            j_obj_set(arena, reply, "recent", answer);
            return reply;
        }
    }
    return unanswered(arena, app_state_of(line, result));
}

static JVal *recent_command(Arena *arena, const JVal *ask) {
    JVal *have = j_array(arena);
    JVal *asked = j_get(ask, "have");
    if (asked && asked->type == J_ARR) {
        for (size_t k = 0; k < asked->count && have->count < HAVE_MAX; ++k) {
            if (asked->items[k]->type != J_STR) continue;
            const char *key = asked->items[k]->string;
            if (!*key || strlen(key) > KEY_MAX) continue;
            j_arr_add(arena, have, j_string(arena, key));
        }
    }
    const char *filter = j_get_string(ask, "filter", "all");
    static const char *const filters[] = {"all", "running", "done", "failed"};
    int known = 0;
    for (size_t k = 0; k < sizeof filters / sizeof filters[0]; ++k)
        if (strcmp(filter, filters[k]) == 0) known = 1;
    if (!known) filter = "all";

    const char *search = j_get_string(ask, "search", "");
    const char *trimmed = trim(arena, search);
    const char *search_out = clean_text(arena, trimmed, SEARCH_MAX);

    long long limit = j_get_int(ask, "limit", 0);
    if (limit < 0) limit = 0;
    if (limit > RECENT_MAX) limit = RECENT_MAX;
    long long px = j_get_int(ask, "px", 16);
    if (px < 16) px = 16;
    if (px > 64) px = 64;

    JVal *recent = j_object(arena);
    j_obj_set(arena, recent, "filter", j_string(arena, filter));
    j_obj_set(arena, recent, "search", j_string(arena, search_out));
    j_obj_set(arena, recent, "limit", j_int(arena, limit));
    j_obj_set(arena, recent, "have", have);
    j_obj_set(arena, recent, "px", j_int(arena, px));

    JVal *command = command_new(arena);
    j_obj_set(arena, command, "recent", recent);
    cmd_bool(arena, command, "startup", 1);
    return command;
}

static JVal *recent_list(Arena *arena, const JVal *ask) {
    JVal *command = recent_command(arena, ask);
    SendResult result;
    const char *line = ipc_request(arena, command, &result);
    return recent_reply(arena, line, &result);
}

static int act_answer_valid(const JVal *answer) {
    JVal *done = j_get(answer, "done");
    if (done && done->type != J_BOOL) return 0;
    JVal *why = j_get(answer, "why");
    if (why && why->type != J_STR && why->type != J_NULL) return 0;
    return 1;
}

static JVal *act_reply(Arena *arena, const char *line, const SendResult *result) {
    if (line && line[0] == '{') {
        JVal *answer = parse_answer(arena, line);
        if (answer && !error_answer(answer) && act_answer_valid(answer)) {
            JVal *reply = j_object(arena);
            j_obj_set(arena, reply, "ok", j_bool(arena, j_get_bool(answer, "done", 0)));
            j_obj_set(arena, reply, "act", answer);
            return reply;
        }
    }
    return unanswered(arena, app_state_of(line, result));
}

static const char *const RECENT_ACTS[] = {"open",      "folder", "copy-file", "share",
                                          "pause",     "resume", "redownload", "remove",
                                          "delete",    "clear-done"};

static int act_known(const char *act) {
    for (size_t k = 0; k < sizeof RECENT_ACTS / sizeof RECENT_ACTS[0]; ++k)
        if (strcmp(act, RECENT_ACTS[k]) == 0) return 1;
    return 0;
}

static JVal *recent_act(Arena *arena, const JVal *act, const char *browser) {
    const char *name = j_get_string(act, "act", "");
    if (!act_known(name))
        return reply_failed(arena, "refused",
                            arena_printf(arena, "unknown action %s",
                                         debug_clean(arena, name, 32)));
    if (strcmp(name, "open") == 0 || strcmp(name, "folder") == 0 ||
        strcmp(name, "share") == 0 || strcmp(name, "redownload") == 0) {
        unsigned pid = 0;
        if (app_pid(&pid)) allow_foreground(pid);
    }
    JVal *command = command_new(arena);
    JVal *copy = j_object(arena);
    j_obj_set(arena, copy, "act", j_string(arena, name));
    j_obj_set(arena, copy, "id", j_int(arena, j_get_int(act, "id", 0)));
    j_obj_set(arena, command, "recent_act", copy);
    cmd_bool(arena, command, "startup", 1);

    SendResult result;
    const char *line = ipc_request(arena, command, &result);
    JVal *reply = act_reply(arena, line, &result);

    const char *how;
    JVal *answered = j_get(reply, "act");
    if (answered && answered->type == J_OBJ) {
        if (j_get_bool(answered, "done", 0))
            how = "done";
        else
            how = arena_printf(arena, "not done (%s)",
                               j_get_string(answered, "why", "?"));
    } else {
        how = arena_printf(arena, "unanswered (%s)", j_get_string(reply, "appState", "?"));
    }
    const char *who = *browser ? browser : "a browser";
    log_line(arena, arena_printf(arena,
                                 "browser integration: %s's download list: %s download %lld: %s",
                                 who, name, j_get_int(act, "id", 0), how));
    return reply;
}

/* --- to_command ---------------------------------------------------------- */

static const char *browser_proxy(Arena *arena, const char *raw) {
    if (!raw) return NULL;
    const char *text = trim(arena, raw);
    const char *mark = strstr(text, "://");
    if (!mark) return NULL;
    size_t scheme_len = (size_t)(mark - text);
    const char *scheme = arena_strndup(arena, text, scheme_len);
    if (strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0 &&
        strcmp(scheme, "socks4") != 0 && strcmp(scheme, "socks5") != 0 &&
        strcmp(scheme, "socks5h") != 0)
        return NULL;
    const char *rest = mark + 3;
    const char *colon = strrchr(rest, ':');
    if (!colon || colon == rest) return NULL;
    const char *host_end = colon;
    const char *port_text = colon + 1;
    size_t port_len = strlen(port_text);
    if (port_len == 0 || port_len > 5) return NULL;
    unsigned long port = 0;
    for (size_t k = 0; k < port_len; ++k) {
        if (port_text[k] < '0' || port_text[k] > '9') return NULL;
        port = port * 10 + (unsigned long)(port_text[k] - '0');
    }
    if (port == 0 || port > 65535) return NULL;
    size_t host_len = (size_t)(host_end - rest);
    if (host_len == 0) return NULL;
    int ok = 0;
    if (rest[0] == '[') {
        if (host_len >= 2 && rest[host_len - 1] == ']' && host_len > 2) {
            ok = 1;
            for (size_t k = 1; k + 1 < host_len; ++k) {
                char c = rest[k];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
                      c == ':' || c == '.')) {
                    ok = 0;
                    break;
                }
            }
        }
    } else if (host_len <= 253) {
        ok = 1;
        for (size_t k = 0; k < host_len; ++k) {
            char c = rest[k];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '.' || c == '-')) {
                ok = 0;
                break;
            }
        }
    }
    if (!ok) return NULL;
    return arena_printf(arena, "%s://%.*s:%lu", scheme, (int)host_len, rest, port);
}

static JVal *to_command(Arena *arena, const JVal *message) {
    JVal *command = command_new(arena);
    const char *url = mstr_or(message, "url", "");
    const char *final_url = mstr(message, "finalUrl");
    if (final_url && *final_url && strcmp(final_url, url) != 0)
        cmd_str(arena, command, "final_url", final_url);
    cmd_str(arena, command, "url", url);

    const char *filename = mstr(message, "filename");
    if (filename && *filename && !mbool(message, "nameGuessed")) {
        const char *name = base_name(arena, filename);
        if (name) cmd_str(arena, command, "name", name);
    }
    const char *referer = mstr(message, "referrer");
    if (referer && *referer) cmd_str(arena, command, "referer", referer);
    const char *page_url = mstr(message, "pageUrl");
    if (page_url && starts_web(page_url) && strlen(page_url) <= PAGE_MAX)
        cmd_str(arena, command, "page_url", page_url);
    const char *cookies = mstr(message, "cookies");
    if (cookies && *cookies) cmd_str(arena, command, "cookies", cookies);
    JVal *jar = cookies_command(arena, message);
    if (jar->count) j_obj_set(arena, command, "cookie_jar", jar);
    const char *ua = mstr(message, "userAgent");
    if (ua) cmd_str(arena, command, "user_agent", ua);
    long long size = mint(message, "size");
    if (size > 0) cmd_int(arena, command, "size", size);
    const char *mime = mstr(message, "mime");
    if (mime && *mime) cmd_str(arena, command, "mime", mime);
    const char *title = mstr(message, "title");
    if (title) {
        const char *trimmed = trim(arena, title);
        if (*trimmed) cmd_str(arena, command, "video_title", take_chars(arena, trimmed, TITLE_MAX));
    }
    const char *post = mstr(message, "post");
    if (post) {
        const char *post_type = mstr(message, "postType");
        if (post_type && *post_type) cmd_str(arena, command, "post_type", post_type);
        cmd_str(arena, command, "post", post);
    }
    cmd_bool(arena, command, "private", mbool(message, "private"));
    if (!mbool(message, "explicit")) cmd_bool(arena, command, "browser_handoff", 1);
    const char *proxy = browser_proxy(arena, mstr(message, "proxy"));
    if (proxy) cmd_str(arena, command, "proxy", proxy);
    const char *pac = mstr(message, "proxyPac");
    if (pac && strlen(pac) <= PAC_MAX && strstr(pac, "FindProxyForURL"))
        cmd_str(arena, command, "proxy_pac", pac);
    cmd_bool(arena, command, "proxy_login", mbool(message, "proxyLogin"));
    return command;
}

/* --- verdict ------------------------------------------------------------- */

static const char *declined_debug_name(Declined why) {
    switch (why) {
        case DECLINED_INTEGRATION_OFF: return "IntegrationOff";
        case DECLINED_BROWSER: return "Browser";
        case DECLINED_FILE_TYPE: return "FileType";
        case DECLINED_SITE: return "Site";
        case DECLINED_ADDRESS: return "Address";
        case DECLINED_SMALL: return "Small";
        case DECLINED_TORRENTS: return "Torrents";
    }
    return "";
}

static int verdict(const JVal *message, const CaptureRules *rules, Declined *why) {
    if (mbool(message, "explicit")) return 1;
    const char *url = mstr_or(message, "url", "");
    Arena *arena = arena_new();
    const char *name = arena_strdup(arena, file_name_of(arena, message));
    const char *browser = arena_strdup(arena, browser_of_message(arena, message));
    const char *page = mstr(message, "referrer");
    int ok = 1;
    if (!rules_accepts(rules, url, name, browser, page, why)) {
        ok = 0;
    } else if (!rules_takes_torrents(rules) &&
               is_torrent(url, name, mstr(message, "mime"))) {
        *why = DECLINED_TORRENTS;
        ok = 0;
    } else {
        JVal *size_value = j_get(message, "size");
        int known = size_value && (size_value->type == J_INT || size_value->type == J_REAL);
        unsigned long long size = known ? (unsigned long long)mint(message, "size") : 0;
        if (rules_too_small(rules, known, size)) {
            *why = DECLINED_SMALL;
            ok = 0;
        } else {
            const char *final_url = mstr(message, "finalUrl");
            if (final_url && *final_url && strcmp(final_url, url) != 0 &&
                !rules_accepts(rules, final_url, name, browser, page, why))
                ok = 0;
        }
    }
    arena_free(arena);
    return ok;
}

/* --- answer -------------------------------------------------------------- */

static JVal *rules_reply(Arena *arena, const CaptureRules *rules, const char *browser)
{
    JVal *reply = reply_ok(arena);
    j_obj_set(arena, reply, "version", j_string(arena, VERSION));
    j_obj_set(arena, reply, "types", j_string(arena, rules->auto_types));
    j_obj_set(arena, reply, "capture", j_bool(arena, rules_captures(rules, browser)));
    j_obj_set(arena, reply, "excludedSites", j_string(arena, rules->excluded_sites));
    JVal *addresses = j_array(arena);
    for (size_t k = 0; k < rules->excluded_addresses_count; ++k)
        j_arr_add(arena, addresses, j_string(arena, rules->excluded_addresses[k]));
    j_obj_set(arena, reply, "excludedAddresses", addresses);
    j_obj_set(arena, reply, "opened", j_bool(arena, rules->capture_opened));
    j_obj_set(arena, reply, "minKb", j_int(arena, (long long)rules->capture_min_kb));
    Declined off;
    if (rules_capture_off(rules, browser, &off))
        j_obj_set(arena, reply, "captureOff", j_string(arena, declined_code(off)));
    j_obj_set(arena, reply, "torrents", j_bool(arena, rules_takes_torrents(rules)));
    j_obj_set(arena, reply, "magnets", j_bool(arena, rules_takes_magnets(rules)));
    j_obj_set(arena, reply, "videoLookup", j_bool(arena, 1));
    return reply;
}

static JVal *answer(Arena *arena, const JVal *message, const CaptureRules *rules)
{
    const char *browser = browser_of_message(arena, message);
    if (mbool(message, "rules") || mbool(message, "hello"))
        return rules_reply(arena, rules, browser);

    JVal *declined = mobj(message, "declined");
    if (declined) {
        const char *why = j_get_string(declined, "why", "");
        log_left(arena, browser, j_get_string(declined, "site", ""),
                 j_get_string(declined, "name", ""), notice_reason(arena, why),
                 mbool(message, "private"));
        return reply_ok(arena);
    }
    JVal *recent = mobj(message, "recent");
    if (recent) return recent_list(arena, recent);
    JVal *act = mobj(message, "downloadAct");
    if (act) return recent_act(arena, act, browser);
    MenuAsk ask = menu_ask(message);
    if (ask != MENU_NONE) return quality_menu(arena, ask, message, rules, browser);

    if (mbool(message, "panel")) {
        const char *url = mstr_or(message, "url", "");
        int ok = rules_panel_on(rules, url, mstr(message, "referrer"), browser);
        unsigned short scale = clean_video_panel_scale(rules->video_panel_scale);
        JVal *reply = j_object(arena);
        j_obj_set(arena, reply, "ok", j_bool(arena, ok));
        if (ok) {
            j_obj_set(arena, reply, "compact", j_bool(arena, rules->video_panel_compact));
            j_obj_set(arena, reply, "full", j_bool(arena, rules->video_panel_full));
            if (scale != 100) j_obj_set(arena, reply, "scale", j_int(arena, scale));
        }
        return reply;
    }

    const char *hide = mopt_trim(arena, message, "hideSite");
    const char *show_site = mopt_trim(arena, message, "showSite");
    const char *show_download = mopt_trim(arena, message, "showDownload");
    if (show_download && !starts_web(show_download)) show_download = NULL;

    JVal *command = NULL;
    if (hide) {
        command = command_new(arena);
        cmd_str(arena, command, "panel_hide_site", hide);
    } else if (show_site) {
        command = command_new(arena);
        cmd_str(arena, command, "panel_show_site", show_site);
    } else if (show_download) {
        command = command_new(arena);
        cmd_str(arena, command, "show_download", show_download);
    } else if (mbool(message, "openOptions")) {
        const char *page = mstr(message, "page");
        command = command_new(arena);
        cmd_str(arena, command, "show",
                page && strcmp(page, "general") == 0 ? "options:general" : "options:panels");
    } else if (mbool(message, "open")) {
        command = command_new(arena);
    } else if ((show_download = mopt_trim(arena, message, "excludeSite")) != NULL) {
        command = command_new(arena);
        cmd_str(arena, command, "exclude_site", show_download);
    } else if ((show_download = mopt_trim(arena, message, "includeSite")) != NULL) {
        command = command_new(arena);
        cmd_str(arena, command, "include_site", show_download);
    } else {
        JVal *links = j_get(message, "links");
        int has_links = links && links->type == J_ARR && links->count > 0;
        JVal *part = j_get(message, "linksPart");
        int has_part = part && part->type != J_NULL;
        if (has_links || has_part) {
            const char *error = NULL;
            if (!links_command(arena, message, &command, &error))
                return reply_failed(arena, "refused", error);
        } else if (mbool(message, "video")) {
            const char *error = NULL;
            const char *why = NULL;
            if (!video_command(arena, message, rules, browser, &command, &error, &why))
                return reply_failed(arena, why, error);
        }
    }
    if (command) return delivered(arena, command);

    const char *url = mstr_or(message, "url", "");
    if (!downloadable(url) && !(mbool(message, "explicit") && is_magnet(url)))
        return reply_failed(arena, "refused", "not an http(s) or ftp(s) URL");
    Declined why;
    if (!verdict(message, rules, &why)) {
        const char *site = host_of(arena, url);
        log_left(arena, browser, site, file_name_of(arena, message), declined_reason(why),
                 mbool(message, "private"));
        JVal *reply = reply_failed(
            arena, "options",
            arena_printf(arena, "left to the browser by Options (%s)",
                         declined_debug_name(why)));
        j_obj_set(arena, reply, "declined", j_string(arena, declined_code(why)));
        return reply;
    }
    return delivered(arena, to_command(arena, message));
}

/* --- mark_seen ----------------------------------------------------------- */

typedef struct {
    const char *browser;
    const char *version;
} SeenEntry;

static SeenEntry *parse_seen(Arena *arena, const char *text, size_t *count) {
    *count = 0;
    if (!text) return NULL;
    size_t cap = 0;
    SeenEntry *entries = NULL;
    const char *line = text;
    while (*line) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        /* str::lines() drops a trailing CR. */
        if (len > 0 && line[len - 1] == '\r') len--;
        const char *trimmed = arena_strndup(arena, line, len);
        const char *trim_check = trim(arena, trimmed);
        if (*trim_check) {
            const char *tab = memchr(line, '\t', len);
            if (*count == cap) {
                size_t next = cap ? cap * 2 : 8;
                SeenEntry *grown = (SeenEntry *)arena_alloc(arena, next * sizeof(SeenEntry));
                if (*count) memcpy(grown, entries, *count * sizeof(SeenEntry));
                entries = grown;
                cap = next;
            }
            if (tab) {
                size_t browser_len = (size_t)(tab - line);
                entries[*count].browser = arena_strndup(arena, line, browser_len);
                entries[*count].version = arena_strndup(arena, tab + 1, len - browser_len - 1);
            } else {
                entries[*count].browser = trimmed;
                entries[*count].version = "";
            }
            (*count)++;
        }
        if (!end) break;
        line = end + 1;
    }
    return entries;
}

static void mark_seen(Arena *arena, const char *browser, const char *version) {
    const char *dir = data_dir();
    if (!*dir) return;
    const char *file = path_join(arena, dir, "extension-seen");
    const char *known_text = NULL;
    int known = slurp(arena, file, &known_text);
    size_t count = 0;
    SeenEntry *entries = parse_seen(arena, known_text, &count);
    if (known) {
        if (!*browser) return;
        for (size_t k = 0; k < count; ++k)
            if (strcmp(entries[k].browser, browser) == 0 &&
                strcmp(entries[k].version, version) == 0)
                return;
    }
    Buf out;
    buf_init(&out);
    for (size_t k = 0; k < count; ++k) {
        if (strcmp(entries[k].browser, browser) == 0) continue;
        buf_printf(&out, "%s\t%s\n", entries[k].browser, entries[k].version);
    }
    buf_printf(&out, "%s\t%s\n", browser, version);
    make_dirs(dir);
    write_file(file, out.data ? out.data : "", out.len);
    buf_free(&out);
}

/* --- serve --------------------------------------------------------------- */

static int read_exact(FILE *input, void *buffer, size_t len) {
    return fread(buffer, 1, len, input) == len;
}

static int read_native_message(FILE *input, Arena *arena, const char **body, size_t *length,
                               unsigned *too_large) {
    unsigned char header[4];
    size_t got = fread(header, 1, 4, input);
    if (got == 0) return 0;
    if (got != 4) return 0;
    uint32_t size = (uint32_t)header[0] | ((uint32_t)header[1] << 8) |
                    ((uint32_t)header[2] << 16) | ((uint32_t)header[3] << 24);
    if (size > MAX_MESSAGE) {
        char discard[65536];
        uint32_t left = size;
        while (left > 0) {
            size_t want = left > sizeof discard ? sizeof discard : left;
            if (fread(discard, 1, want, input) != want) return 0;
            left -= (uint32_t)want;
        }
        *too_large = size;
        return 2;
    }

    char *buffer = (char *)arena_alloc(arena, (size_t)size + 1);
    if (!read_exact(input, buffer, size)) return 0;
    buffer[size] = '\0';

    //OutputDebugStringA(buffer);

    *body = buffer;
    *length = size;
    return 1;
}

static int write_native_message(FILE *output, const char *json, size_t length)
{
    unsigned char header[4];
    header[0] = (unsigned char)(length & 0xff);
    header[1] = (unsigned char)((length >> 8) & 0xff);
    header[2] = (unsigned char)((length >> 16) & 0xff);
    header[3] = (unsigned char)((length >> 24) & 0xff);
    if (fwrite(header, 1, 4, output) != 4) return 0;
    if (fwrite(json, 1, length, output) != length) return 0;
    //OutputDebugStringA(json);

    return fflush(output) == 0;
}

static int serve(void) {
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    for (;;) {
        Arena *arena = arena_new();
        const char *body = NULL;
        size_t length = 0;
        unsigned too_large = 0;
        int got = read_native_message(stdin, arena, &body, &length, &too_large);
        if (got == 0) {
            arena_free(arena);
            break;
        }
        JVal *reply;
        if (got == 2) {
            reply = reply_failed(arena, "too-large",
                                 arena_printf(arena, "a message of %u bytes", too_large));
        } else {
            char error[256];
            JVal *message = j_parse(arena, body, length, error, sizeof error);
            if (!message || message->type != J_OBJ) {
                reply = reply_failed(arena, "refused",
                                     message ? "a message must be a JSON object" : error);
            } else {
                const char *browser = browser_of_message(arena, message);
                mark_seen(arena, browser, mstr_or(message, "v", ""));
                CaptureRules rules;
                if (mobj(message, "recent") || mobj(message, "downloadAct"))
                    rules_default(&rules);
                else
                    rules_load(arena, &rules);
                reply = answer(arena, message, &rules);
            }
        }
        Buf body_out;
        buf_init(&body_out);
        j_dump(reply, &body_out);
        write_native_message(stdout, body_out.data ? body_out.data : "", body_out.len);
        buf_free(&body_out);
        arena_free(arena);
    }
    return 1;
}

/* --- manifests and registration ------------------------------------------ */

static int store_id_valid(void) {
    size_t len = strlen(STORE_ID);
    if (len != 32) return 0;
    for (size_t k = 0; k < len; ++k)
        if (STORE_ID[k] < 'a' || STORE_ID[k] > 'p') return 0;
    return 1;
}

static JVal *chromium_manifest(Arena *arena, const char *program) {
    JVal *manifest = j_object(arena);
    j_obj_set(arena, manifest, "name", j_string(arena, HOST_NAME));
    j_obj_set(arena, manifest, "description", j_string(arena, "Mister Download Manager"));
    j_obj_set(arena, manifest, "path", j_string(arena, program));
    j_obj_set(arena, manifest, "type", j_string(arena, "stdio"));
    JVal *origins = j_array(arena);
    j_arr_add(arena, origins,
              j_string(arena, arena_printf(arena, "chrome-extension://%s/", UNPACKED_ID)));
    if (store_id_valid())
        j_arr_add(arena, origins,
                  j_string(arena, arena_printf(arena, "chrome-extension://%s/", STORE_ID)));
    j_obj_set(arena, manifest, "allowed_origins", origins);
    return manifest;
}

static JVal *firefox_manifest(Arena *arena, const char *program) {
    JVal *manifest = j_object(arena);
    j_obj_set(arena, manifest, "name", j_string(arena, HOST_NAME));
    j_obj_set(arena, manifest, "description", j_string(arena, "Mister Download Manager"));
    j_obj_set(arena, manifest, "path", j_string(arena, program));
    j_obj_set(arena, manifest, "type", j_string(arena, "stdio"));
    JVal *extensions = j_array(arena);
    j_arr_add(arena, extensions, j_string(arena, FIREFOX_ID));
    j_obj_set(arena, manifest, "allowed_extensions", extensions);
    return manifest;
}

static const char *write_json(Arena *arena, const char *path, JVal *value) {
    Buf out;
    buf_init(&out);
    j_dump_pretty(value, &out);
    int ok = write_file(path, out.data ? out.data : "", out.len);
    buf_free(&out);
    if (!ok) return arena_printf(arena, "%s: cannot write", path);
    return NULL;
}

static const char *own_manifest(Arena *arena, Family family, char *error, size_t error_len) {
    const char *program = exe_path(arena);
    const char *name = family == FAMILY_CHROMIUM
                           ? arena_printf(arena, "%s.json", HOST_NAME)
                           : arena_printf(arena, "%s.firefox.json", HOST_NAME);
    JVal *value = family == FAMILY_CHROMIUM ? chromium_manifest(arena, program)
                                            : firefox_manifest(arena, program);
    const char *path = path_join(arena, exe_dir(arena), name);
    const char *current_text = NULL;
    JVal *current = NULL;
    if (slurp(arena, path, &current_text)) {
        char parse_error[128];
        current = j_parse(arena, current_text, strlen(current_text), parse_error,
                          sizeof parse_error);
    }
    if (!current || !j_equal(current, value)) {
        const char *failure = write_json(arena, path, value);
        if (failure) {
            snprintf(error, error_len, "%s", failure);
            return NULL;
        }
    }
    return path;
}

static int portable_mode(Arena *arena) {
    const char *dir = path_join(arena, exe_dir(arena), "data");
    return is_dir(dir) && dir_writable(dir);
}

static const char *portable_refused(Arena *arena) {
    if (portable_mode(arena))
        return "portable mode: browser integration is not registered (nothing is written outside "
               "its folder); install Mister Download Manager to use it";
    return NULL;
}

static const char *temporary_refused(Arena *arena) {
    const char *program = exe_path(arena);
    if (in_temporary_folder(arena, program)) {
        return arena_printf(arena,
                            "%s is a temporary folder, deleted once it quits (an archive run "
                            "without extracting it first): browser integration is not "
                            "registered. Extract Mister Download Manager to a folder of its own "
                            "and run it from there",
                            path_dir(arena, program));
    }
    return NULL;
}

static int reg_point(Arena *arena, RegView view, const char *key, const char *manifest,
                     char *error, size_t error_len) {
    const char *entry = arena_printf(arena, "%s\\%s", key, HOST_NAME);
    RegPlace place = reg_place(arena, view, entry);
    return reg_set_string(arena, &place, manifest, error, error_len);
}

static const char *reg_value_of(Arena *arena, RegView view, const char *key) {
    const char *entry = arena_printf(arena, "%s\\%s", key, HOST_NAME);
    RegPlace place = reg_place(arena, view, entry);
    const char *value = NULL;
    if (!reg_string(arena, &place, &value)) return NULL;
    return registered_manifest(arena, value);
}

static int reg_delete_at(Arena *arena, RegView view, const char *entry, char *error,
                         size_t error_len) {
    RegPlace place = reg_place(arena, view, entry);
    return reg_delete(&place, error, error_len);
}

static const char *clear_32_bit(Arena *arena, const char *key, const char *manifest) {
    const char *value = reg_value_of(arena, VIEW_MACHINE32, key);
    if (!value) return NULL;
    if (names_manifest(value, manifest)) return NULL;
    const char *entry = arena_printf(arena, "%s\\%s", key, HOST_NAME);
    char error[512];
    if (!reg_delete_at(arena, VIEW_MACHINE32, entry, error, sizeof error))
        return arena_strdup(arena, error);
    printf("%s: %s, removed (the browsers read it before %s)\n",
           reg_shown(arena, VIEW_MACHINE32, entry), value,
           reg_shown(arena, VIEW_MACHINE64, entry));
    return NULL;
}

static const char *cmd_register(Arena *arena, int all_users) {
    const char *refusal = portable_refused(arena);
    if (refusal) return refusal;
    refusal = temporary_refused(arena);
    if (refusal) return refusal;

    RegView view = all_users ? VIEW_MACHINE64 : VIEW_USER;
    for (size_t k = 0; k < 5; ++k) {
        char error[512];
        const char *manifest = own_manifest(arena, WINDOWS_HOST_KEYS[k].family, error, sizeof error);
        if (!manifest) return arena_strdup(arena, error);
        if (!reg_point(arena, view, WINDOWS_HOST_KEYS[k].key, manifest, error, sizeof error))
            return arena_strdup(arena, error);
        if (all_users) {
            const char *failure = clear_32_bit(arena, WINDOWS_HOST_KEYS[k].key, manifest);
            if (failure) return failure;
        }
    }
    if (store_id_valid()) {
        RegView external = all_users ? VIEW_MACHINE32 : VIEW_USER;
        const char *entry = arena_printf(arena, "%s\\%s", CHROME_EXTERNAL_KEY, STORE_ID);
        char error[512];
        RegPlace place = reg_place(arena, external, entry);
        if (!reg_set_named(arena, &place, "update_url", STORE_UPDATE_URL, error, sizeof error))
            return arena_strdup(arena, error);
    }
    char chromium_error[512];
    char firefox_error[512];
    const char *chromium = own_manifest(arena, FAMILY_CHROMIUM, chromium_error, sizeof chromium_error);
    const char *firefox = own_manifest(arena, FAMILY_GECKO, firefox_error, sizeof firefox_error);
    if (!chromium) return arena_strdup(arena, chromium_error);
    if (!firefox) return arena_strdup(arena, firefox_error);
    printf("registered %s for Chrome, Edge, Brave, Helium and the other Chromium browsers (%s), "
           "and for Firefox, Zen and its other forks (%s)\n",
           HOST_NAME, chromium, firefox);
    return NULL;
}

static Holder *holder_at(Arena *arena, RegView view, const char *key, Holder *out) {
    const char *value = reg_value_of(arena, view, key);
    if (!value) return NULL;
    *out = holder_of(arena, value);
    return out;
}

static const char *cmd_repair(Arena *arena) {
    const char *refusal = portable_refused(arena);
    if (refusal) return refusal;
    refusal = temporary_refused(arena);
    if (refusal) return refusal;

    int repaired = 0;
    for (size_t k = 0; k < 5; ++k) {
        const char *key = WINDOWS_HOST_KEYS[k].key;
        Holder user_holder, machine32_holder, machine64_holder;
        Holder *user = holder_at(arena, VIEW_USER, key, &user_holder);
        Holder *machine32 = holder_at(arena, VIEW_MACHINE32, key, &machine32_holder);
        Holder *machine64 = holder_at(arena, VIEW_MACHINE64, key, &machine64_holder);
        Holder *machine = machine32 ? machine32 : machine64;
        const char *entry = arena_printf(arena, "%s\\%s", key, HOST_NAME);
        Repair repair = windows_repair(user, machine);
        if (repair == REPAIR_KEEP) continue;
        if (repair == REPAIR_CLEAR) {
            char error[512];
            if (!reg_delete_at(arena, VIEW_USER, entry, error, sizeof error))
                return arena_strdup(arena, error);
            printf("HKCU\\%s: removed (the computer's works)\n", entry);
        } else {
            char error[512];
            const char *manifest =
                own_manifest(arena, WINDOWS_HOST_KEYS[k].family, error, sizeof error);
            if (!manifest) return arena_strdup(arena, error);
            if (!reg_point(arena, VIEW_USER, key, manifest, error, sizeof error))
                return arena_strdup(arena, error);
            printf("HKCU\\%s: now %s\n", entry, manifest);
        }
        repaired++;
    }
    if (repaired == 0) printf("%s: nothing to repair\n", HOST_NAME);
    return NULL;
}

static const char *cmd_unregister(Arena *arena, int all_users) {
    RegView view = all_users ? VIEW_MACHINE64 : VIEW_USER;
    const char *dir = exe_dir(arena);
    for (size_t k = 0; k < 5; ++k) {
        const char *key = WINDOWS_HOST_KEYS[k].key;
        const char *entry = arena_printf(arena, "%s\\%s", key, HOST_NAME);
        char error[512];
        reg_delete_at(arena, view, entry, error, sizeof error);
        const char *name = WINDOWS_HOST_KEYS[k].family == FAMILY_CHROMIUM
                               ? arena_printf(arena, "%s.json", HOST_NAME)
                               : arena_printf(arena, "%s.firefox.json", HOST_NAME);
        const char *manifest = path_join(arena, dir, name);
        if (all_users) {
            const char *value = reg_value_of(arena, VIEW_MACHINE32, key);
            if (value && names_manifest(value, manifest))
                reg_delete_at(arena, VIEW_MACHINE32, entry, error, sizeof error);
        }
    }
    RegView external = all_users ? VIEW_MACHINE32 : VIEW_USER;
    const char *external_entry = arena_printf(arena, "%s\\%s", CHROME_EXTERNAL_KEY, STORE_ID);
    char error[512];
    reg_delete_at(arena, external, external_entry, error, sizeof error);
    remove_file(path_join(arena, dir, arena_printf(arena, "%s.json", HOST_NAME)));
    remove_file(path_join(arena, dir, arena_printf(arena, "%s.firefox.json", HOST_NAME)));
    printf("unregistered %s\n", HOST_NAME);
    return NULL;
}

/* --- main ---------------------------------------------------------------- */

int main(void)
{
    int wide_count = 0;
    wchar_t **wide_args = CommandLineToArgvW(GetCommandLineW(), &wide_count);
    Arena *arena = arena_new();
    int count = wide_count > 1 ? wide_count - 1 : 0;
    char **args = (char **)arena_alloc(arena, (size_t)(count ? count : 1) * sizeof(char *));
    for (int k = 0; k < count; ++k)
        args[k] = w_to_u8(arena, wide_args[k + 1]);
    if (wide_args) LocalFree(wide_args);

    int all_users = 0;
    for (int k = 0; k < count; ++k)
        if (strcmp(args[k], "--all-users") == 0) all_users = 1;

    const char *error = NULL;
    int serving = 0;
    if (count > 0 && strcmp(args[0], "--register") == 0)
        error = cmd_register(arena, all_users);
    else if (count > 0 && strcmp(args[0], "--unregister") == 0)
        error = cmd_unregister(arena, all_users);
    else if (count > 0 && strcmp(args[0], "--repair") == 0)
        error = cmd_repair(arena);
    else if (count > 0 && strcmp(args[0], "--package-manifests") == 0)
        error = "--package-manifests: the .deb and .rpm are Linux's";
    else if (count > 0 && strcmp(args[0], "--safari") == 0)
        serving = 1;
    else {
        int ours = 0;
        if (count >= 1) {
            if (strcmp(args[0], arena_printf(arena, "chrome-extension://%s/", UNPACKED_ID)) == 0)
                ours = 1;
            else if (store_id_valid() &&
                     strcmp(args[0],
                            arena_printf(arena, "chrome-extension://%s/", STORE_ID)) == 0)
                ours = 1;
        }
        if (!ours && count >= 2 && strcmp(args[1], FIREFOX_ID) == 0) ours = 1;
        if (ours) {
            serving = 1;
        } else {
            Buf shown;
            buf_init(&shown);
            buf_putc(&shown, '[');
            for (int k = 0; k < count; ++k) {
                if (k) buf_puts(&shown, ", ");
                quote_debug(&shown, args[k]);
            }
            buf_putc(&shown, ']');
            error = arena_printf(arena, "refusing caller %s: not the Mister Download Manager "
                                          "extension",
                                 shown.data ? shown.data : "[]");
            buf_free(&shown);
        }
    }

    if (serving && !error) {
        if (!serve()) error = "cannot serve";
    }
    if (error) {
        fprintf(stderr, "misterdownloadmanager-nmhost: %s\n", error);
        fflush(stderr);
        arena_free(arena);
        return 1;
    }
    arena_free(arena);
    return 0;
}
