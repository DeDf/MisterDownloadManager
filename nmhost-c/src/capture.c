#include "capture.h"

#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

static int rules_site_excluded(Arena *arena, const CaptureRules *rules, const char *address);

const char *const DEFAULT_AUTO_TYPES =
    "00* 3DM 3DS 3GP 3MF 7Z AAB AAC ABC ACE AFDESIGN AFPHOTO AI AIF AIFF APE APK APKM APKS "
    "APPIMAGE APPX APPXBUNDLE ARJ ARROW ARW ASF AU AVI AVRO AZW AZW3 BAK BAM BIN BLEND BZ BZ2 C4D "
    "CAB CAF CBR CBZ CCD CHD CKPT CPIO CR2 CR3 CRAM CSO DAE DAT DCM DDS DEB DFF DIVX DJVU DMG DNG "
    "DOC DOCX DSF DWG DXF EPS EPUB EXE EXR F3D F4V FASTA FASTQ FB2 FBX FEATHER FIG FITS FLAC "
    "FLATPAK FQ GCODE GCZ GEM GGML GGUF GLB GLTF GPKG GRIB GRIB2 GZ GZIP H5 HDF5 HDR IGES IGS IMG "
    "INDD IPA ISO ISZ JAR JOBLIB JSONL KERAS KRA LAS LAZ LLAMAFILE LWO LZ LZ4 LZH LZMA M2T M2TS "
    "M2V M4A M4B M4V MA MAT MAX MB MBTILES MDF MDS MID MIDI MKA MKV MLMODEL MOBI MOV MP3 MP4 MPA "
    "MPE MPEG MPG MSI MSIX MSIXBUNDLE MSP MSU MTS MXF NC NDJSON NEF NEMO NII NPY NPZ NRG NSP NSZ "
    "NUPKG OBJ ODP ODS ODT OGG OGM OGV ONNX OPUS ORC ORF OTF OVA OVF PAK PARQUET PB PBF PDF "
    "PICKLE PK3 PK4 PKG PKL PLJ PLY POTX PPS PPSX PPT PPTX PSB PSD PT PTH QCOW QCOW2 QT R0* R1* "
    "R2* R3* R4* R5* R6* R7* R8* R9* RA RAF RAR RDS RM RMVB RPM RTF RUN RVZ RW2 SAFETENSORS SEA "
    "SF2 SFZ SHP SIT SITX SKETCH SKP SLDASM SLDPRT SNAP SQLITE SQLITE3 STEP STL STP TAR TBZ TBZ2 "
    "TFLITE TGA TGZ TIF TIFF TLZ TORRENT TTA TTC TTF TXZ TZST UNITYPACKAGE USD USDA USDC USDZ VDB "
    "VDI VHD VHDX VMDK VOB VPK VSIX WAV WBFS WEBM WHL WIM WMA WMV WRL WTV WUA WV X3D XAPK XCF XCI "
    "XLS XLSB XLSM XLSX XZ Z Z0* ZIP ZIPX ZPR ZST ZTL";

const char *const DEFAULT_EXCLUDED_SITES =
    "*.update.microsoft.com download.windowsupdate.com *.download.windowsupdate.com "
    "siteseal.thawte.com ecom.cimetz.com *.voice2page.com";

static const char *const EARLIER_AUTO_TYPES[3] = {
    "3GP 7Z AAC ACE AIF APK ARJ ASF AVI BIN BZ2 EXE GZ GZIP IMG ISO LZH M4A M4V MKV MOV MP3 MP4 "
    "MPA MPE MPEG MPG MSI MSU OGG OGV PDF PLJ PPS PPT QT R0* R1* RA RAR RM RMVB SEA SIT SITX TAR "
    "TIF TIFF WAV WMA WMV Z ZIP",
    "3GP 7Z AAC ACE AIF APK ARJ ASF AVI BIN BZ2 EXE GZ GZIP IMG ISO LZH M4A M4V MKV MOV MP3 MP4 "
    "MPA MPE MPEG MPG MSI MSU OGG OGV PDF PLJ PPS PPT QT R0* R1* RA RAR RM RMVB SEA SIT SITX TAR "
    "TIF TIFF TORRENT WAV WMA WMV Z ZIP",
    "3GP 7Z AAC ACE AIF APK APPIMAGE APPX APPXBUNDLE ARJ ASF AVI BIN BZ2 CAB DEB DMG EXE FLAC GZ "
    "GZIP IMG ISO JAR LZH M4A M4V MKV MOV MP3 MP4 MPA MPE MPEG MPG MSI MSIX MSU OGG OGV OPUS PDF "
    "PKG PLJ PPS PPT QT R0* R1* RA RAR RM RMVB RPM SEA SIT SITX TAR TGZ TIF TIFF TORRENT TXZ WAV "
    "WEBM WMA WMV XZ Z ZIP ZST",
};

void rules_default(CaptureRules *rules) {
    memset(rules, 0, sizeof *rules);
    rules->advanced_integration = 1;
    rules->auto_types = DEFAULT_AUTO_TYPES;
    rules->excluded_sites = DEFAULT_EXCLUDED_SITES;
    rules->video_panel = 1;
    rules->video_panel_scale = 100;
    rules->capture_opened = 1;
    rules->torrent_handler = -1;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int same_type_set(Arena *arena, const char *a, const char *b) {
    StrList left = split_ws(arena, a);
    StrList right = split_ws(arena, b);
    const char **la = (const char **)malloc((left.count ? left.count : 1) * sizeof(char *));
    const char **lb = (const char **)malloc((right.count ? right.count : 1) * sizeof(char *));
    if (!la || !lb) abort();
    size_t na = 0, nb = 0;
    for (size_t k = 0; k < left.count; ++k) la[na++] = upper_ascii(arena, left.items[k]);
    for (size_t k = 0; k < right.count; ++k) lb[nb++] = upper_ascii(arena, right.items[k]);
    qsort(la, na, sizeof(char *), cmp_str);
    qsort(lb, nb, sizeof(char *), cmp_str);
    /* str::dedup: a list saved twice over is still the same list. */
    size_t ua = 0, ub = 0;
    for (size_t k = 0; k < na; ++k)
        if (ua == 0 || strcmp(la[k], la[ua - 1]) != 0) la[ua++] = la[k];
    for (size_t k = 0; k < nb; ++k)
        if (ub == 0 || strcmp(lb[k], lb[ub - 1]) != 0) lb[ub++] = lb[k];
    int same = ua == ub;
    for (size_t k = 0; same && k < ua; ++k)
        if (strcmp(la[k], lb[k]) != 0) same = 0;
    free(la);
    free(lb);
    return same;
}

void rules_load(Arena *arena, CaptureRules *rules) {
    rules_default(rules);
    const char *text = NULL;
    if (!slurp(arena, path_join(arena, data_dir(), "downloads.json"), &text)) return;
    char error[128];
    JVal *root = j_parse(arena, text, strlen(text), error, sizeof error);
    if (!root) return;
    JVal *settings = j_get(root, "settings");
    if (!settings || settings->type != J_OBJ) return;

    rules->advanced_integration = j_get_bool(settings, "advanced_integration", 1);
    rules->auto_types = j_get_string(settings, "auto_types", DEFAULT_AUTO_TYPES);
    rules->excluded_sites = j_get_string(settings, "excluded_sites", DEFAULT_EXCLUDED_SITES);
    rules->video_panel = j_get_bool(settings, "video_panel", 1);
    rules->video_panel_sites = j_get_string(settings, "video_panel_sites", "");
    rules->video_panel_compact = j_get_bool(settings, "video_panel_compact", 0);
    rules->video_panel_full = j_get_bool(settings, "video_panel_full", 0);
    long long scale = j_get_int(settings, "video_panel_scale", 100);
    rules->video_panel_scale = (unsigned short)(scale < 0 ? 0 : scale > 65535 ? 65535 : scale);
    rules->capture_opened = j_get_bool(settings, "capture_opened", 1);
    long long min_kb = j_get_int(settings, "capture_min_kb", 0);
    rules->capture_min_kb = (unsigned long long)(min_kb < 0 ? 0 : min_kb);
    rules->torrent_save_file = j_get_bool(settings, "torrent_save_file", 0);

    JVal *handler = j_get(settings, "torrent_handler");
    if (handler && handler->type == J_BOOL) rules->torrent_handler = handler->boolean;

    JVal *browsers = j_get(settings, "browsers");
    if (browsers && browsers->type == J_ARR) {
        rules->browsers = (BrowserCap *)arena_alloc(arena, browsers->count * sizeof(BrowserCap));
        for (size_t k = 0; k < browsers->count; ++k) {
            JVal *item = browsers->items[k];
            if (item->type != J_ARR || item->count < 2) continue;
            if (item->items[0]->type != J_STR || item->items[1]->type != J_BOOL) continue;
            rules->browsers[rules->browsers_count].name = item->items[0]->string;
            rules->browsers[rules->browsers_count].on = item->items[1]->boolean;
            rules->browsers_count++;
        }
    }

    JVal *addresses = j_get(settings, "excluded_addresses");
    if (addresses && addresses->type == J_ARR) {
        rules->excluded_addresses =
            (const char **)arena_alloc(arena, addresses->count * sizeof(char *));
        for (size_t k = 0; k < addresses->count; ++k) {
            if (addresses->items[k]->type != J_STR) continue;
            rules->excluded_addresses[rules->excluded_addresses_count++] =
                addresses->items[k]->string;
        }
    }

    for (size_t k = 0; k < 3; ++k) {
        if (same_type_set(arena, rules->auto_types, EARLIER_AUTO_TYPES[k])) {
            rules->auto_types = DEFAULT_AUTO_TYPES;
            break;
        }
    }
}

const char *declined_code(Declined why) {
    switch (why) {
        case DECLINED_INTEGRATION_OFF: return "integration-off";
        case DECLINED_BROWSER: return "browser";
        case DECLINED_FILE_TYPE: return "file-type";
        case DECLINED_SITE: return "site";
        case DECLINED_ADDRESS: return "address";
        case DECLINED_SMALL: return "small";
        case DECLINED_TORRENTS: return "torrents";
    }
    return "";
}

int declined_from_code(const char *code, Declined *why) {
    static const Declined all[] = {DECLINED_INTEGRATION_OFF, DECLINED_BROWSER, DECLINED_FILE_TYPE,
                                   DECLINED_SITE, DECLINED_ADDRESS, DECLINED_SMALL,
                                   DECLINED_TORRENTS};
    for (size_t k = 0; k < sizeof all / sizeof all[0]; ++k) {
        if (strcmp(code, declined_code(all[k])) == 0) {
            *why = all[k];
            return 1;
        }
    }
    return 0;
}

const char *declined_reason(Declined why) {
    switch (why) {
        case DECLINED_INTEGRATION_OFF:
            return "Options > General > Use advanced browser integration is off";
        case DECLINED_BROWSER:
            return "the browser is unticked in Options > General > Capture downloads from the "
                   "following browsers";
        case DECLINED_FILE_TYPE:
            return "its type isn't in Options > File types";
        case DECLINED_SITE:
            return "its site, or the page it came from, is in Options > File types > Don't start "
                   "downloading automatically from the following sites";
        case DECLINED_ADDRESS:
            return "its address is in Options > File types > Edit list (addresses left to the "
                   "browser)";
        case DECLINED_SMALL:
            return "it is smaller than Options > File types > Don't take files smaller than";
        case DECLINED_TORRENTS:
            return "it is a .torrent and Tasks > Torrent settings > Open magnet links and .torrent "
                   "files with Mister Download Manager is off";
    }
    return "";
}

int rules_takes_torrents(const CaptureRules *rules) {
    return rules->torrent_handler != 0 || rules->torrent_save_file;
}

int rules_takes_magnets(const CaptureRules *rules) { return rules->torrent_handler != 0; }

int rules_too_small(const CaptureRules *rules, int known, unsigned long long size) {
    if (!known || size == 0) return 0;
    unsigned long long limit =
        rules->capture_min_kb > 0xffffffffffffffffULL / 1024 ? 0xffffffffffffffffULL
                                                            : rules->capture_min_kb * 1024;
    return size < limit;
}

int rules_auto_type(const CaptureRules *rules, const char *name) {
    return type_listed(rules->auto_types, name);
}

int rules_capture_off(const CaptureRules *rules, const char *browser, Declined *why) {
    if (!rules->advanced_integration) {
        if (why) *why = DECLINED_INTEGRATION_OFF;
        return 1;
    }
    for (size_t k = 0; k < rules->browsers_count; ++k) {
        if (strcmp(rules->browsers[k].name, browser) == 0 && !rules->browsers[k].on) {
            if (why) *why = DECLINED_BROWSER;
            return 1;
        }
    }
    return 0;
}

int rules_captures(const CaptureRules *rules, const char *browser) {
    return !rules_capture_off(rules, browser, NULL);
}

int rules_accepts(const CaptureRules *rules, const char *url, const char *file_name,
                  const char *browser, const char *page, Declined *why) {
    Declined off;
    if (rules_capture_off(rules, browser, &off)) {
        if (why) *why = off;
        return 0;
    }
    if (!rules_auto_type(rules, file_name)) {
        if (why) *why = DECLINED_FILE_TYPE;
        return 0;
    }
    if (!rules_takes_torrents(rules) && is_torrent(url, file_name, NULL)) {
        if (why) *why = DECLINED_TORRENTS;
        return 0;
    }
    Arena *arena = arena_new();
    int excluded = 0;
    if (rules_site_excluded(arena, rules, url)) {
        excluded = 1;
    } else if (page && *page && is_web(page) && rules_site_excluded(arena, rules, page)) {
        excluded = 1;
    }
    if (excluded) {
        arena_free(arena);
        if (why) *why = DECLINED_SITE;
        return 0;
    }
    for (size_t k = 0; k < rules->excluded_addresses_count; ++k) {
        if (address_matches(arena, rules->excluded_addresses[k], url)) {
            arena_free(arena);
            if (why) *why = DECLINED_ADDRESS;
            return 0;
        }
    }
    arena_free(arena);
    return 1;
}

int rules_panel_on(const CaptureRules *rules, const char *page, const char *top,
                   const char *browser) {
    return rules_captures(rules, browser) && rules->video_panel &&
           !rules_panel_hidden_on(rules, page) &&
           !(top && *top && rules_panel_hidden_on(rules, top));
}

int rules_panel_hidden_on(const CaptureRules *rules, const char *page) {
    Arena *arena = arena_new();
    int hidden = site_listed(arena, rules->video_panel_sites, host_of(arena, page));
    arena_free(arena);
    return hidden;
}

/* --- matching -------------------------------------------------------------- */

int is_web(const char *address) {
    if (!address) return 0;
    while (*address == ' ' || *address == '\t' || *address == '\n' || *address == '\r') address++;
    char head[8];
    size_t len = strlen(address);
    if (len > 8) len = 8;
    for (size_t k = 0; k < len; ++k) {
        char c = address[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        head[k] = c;
    }
    if (len < 7) return 0;
    if (strncmp(head, "http://", 7) == 0) return 1;
    return len >= 8 && strncmp(head, "https://", 8) == 0;
}

static int ends_with_ci(const char *text, const char *suffix) {
    size_t n = strlen(suffix), m = strlen(text);
    if (m < n) return 0;
    for (size_t k = 0; k < n; ++k) {
        char a = text[m - n + k], b = suffix[k];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

int is_torrent(const char *url, const char *name, const char *mime) {
    if (name && ends_with_ci(name, ".torrent")) return 1;
    const char *rest = url ? url : "";
    const char *scheme = strstr(rest, "://");
    if (scheme) rest = scheme + 3;
    size_t path_len = strcspn(rest, "?#");
    char *path = (char *)malloc(path_len + 1);
    if (!path) abort();
    memcpy(path, rest, path_len);
    path[path_len] = '\0';
    char *slash = strchr(path, '/');
    int torrent = slash && ends_with_ci(slash + 1, ".torrent");
    free(path);
    if (torrent) return 1;
    if (mime) {
        size_t base_len = strcspn(mime, ";");
        char *base = (char *)malloc(base_len + 1);
        if (!base) abort();
        memcpy(base, mime, base_len);
        base[base_len] = '\0';
        size_t a = 0, b = strlen(base);
        while (a < b && (unsigned char)base[a] <= ' ') a++;
        while (b > a && (unsigned char)base[b - 1] <= ' ') b--;
        base[b] = '\0';
        torrent = iequals(base + a, "application/x-bittorrent");
        free(base);
    }
    return torrent;
}

int type_listed(const char *types, const char *name) {
    const char *dot = strrchr(name ? name : "", '.');
    if (!dot) return 0;
    Arena *arena = arena_new();
    const char *ext = upper_ascii(arena, dot + 1);
    StrList list = split_ws(arena, types ? types : "");
    int found = 0;
    for (size_t k = 0; k < list.count; ++k) {
        const char *type = upper_ascii(arena, list.items[k]);
        size_t len = strlen(type);
        if (len && type[len - 1] == '*') {
            if (strncmp(ext, type, len - 1) == 0) {
                found = 1;
                break;
            }
        } else if (strcmp(ext, type) == 0) {
            found = 1;
            break;
        }
    }
    arena_free(arena);
    return found;
}

const char *browser_of(Arena *arena, const char *user_agent)
{
    (void)arena;
    const char *ua = user_agent ? user_agent : "";
    if (strstr(ua, "Edg/")) return "Microsoft Edge";
    if (strstr(ua, "OPR/") || strstr(ua, "Opera")) return "Opera";
    if (strstr(ua, "Firefox/")) return "Mozilla Firefox";
    if (strstr(ua, "Chrome/")) return "Google Chrome";
    if (strstr(ua, "Safari/")) return "Apple Safari";
    return "";
}

const char *browser_named(Arena *arena, const char *user_agent, const StrList *brands)
{
    for (size_t k = 0; brands && k < brands->count; ++k)
    {
        const char *b = brands->items[k];
        if (strcmp(b, "Zen") == 0) return "Zen Browser";
        if (strcmp(b, "LibreWolf") == 0) return "LibreWolf";
        if (strcmp(b, "Floorp") == 0) return "Floorp";
        if (strcmp(b, "Waterfox") == 0) return "Waterfox";
        if (strcmp(b, "Brave") == 0) return "Brave Browser";
        if (strcmp(b, "Opera") == 0 || strcmp(b, "Opera GX") == 0) return "Opera";
        if (strcmp(b, "Microsoft Edge") == 0) return "Microsoft Edge";
    }
    return browser_of(arena, user_agent);
}

const char *host_of(Arena *arena, const char *url) {
    const char *rest = url ? url : "";
    const char *scheme = strstr(rest, "://");
    if (scheme) rest = scheme + 3;
    size_t stop = strcspn(rest, "/?#");
    char *authority = arena_strndup(arena, rest, stop);
    char *at = strrchr(authority, '@');
    if (at) authority = at + 1;
    char *host;
    if (authority[0] == '[') {
        char *close = strchr(authority, ']');
        host = close ? arena_strndup(arena, authority + 1, (size_t)(close - authority - 1))
                     : arena_strdup(arena, authority + 1);
    } else {
        char *colon = strchr(authority, ':');
        host = colon ? arena_strndup(arena, authority, (size_t)(colon - authority))
                     : arena_strdup(arena, authority);
    }
    size_t len = strlen(host);
    while (len && host[len - 1] == '.') host[--len] = '\0';
    return lower_ascii(arena, host);
}

int host_matches(Arena *arena, const char *host, const char *pattern_in) {
    const char *pattern = lower_ascii(arena, trim(arena, pattern_in ? pattern_in : ""));
    const char *scheme = strstr(pattern, "://");
    if (scheme) pattern = scheme + 3;
    size_t slash = strcspn(pattern, "/");
    char *base = arena_strndup(arena, pattern, slash);
    if (strncmp(base, "*.", 2) == 0) {
        const char *domain = base + 2;
        if (strcmp(host, domain) == 0) return 1;
        size_t hl = strlen(host), dl = strlen(domain);
        return hl > dl && strcmp(host + hl - dl, domain) == 0 && host[hl - dl - 1] == '.';
    }
    return *base && strcmp(host, base) == 0;
}

static int wildcard_impl(const char *pattern, const char *text) {
    /* Split on '*' and walk the text like mdm_ipc::capture::wildcard. */
    size_t stars = 0;
    for (const char *at = pattern; *at; ++at)
        if (*at == '*') stars++;
    if (stars == 0) return strcmp(pattern, text) == 0;

    const char *segment = pattern;
    const char *rest = text;
    size_t index = 0;
    for (;;) {
        const char *star = strchr(segment, '*');
        if (!star) {
            return ends_with(rest, segment);
        }
        size_t len = (size_t)(star - segment);
        if (index == 0) {
            if (strncmp(rest, segment, len) != 0) return 0;
            rest += len;
        } else {
            const char *found = NULL;
            for (const char *at = rest; *at; ++at) {
                if (strncmp(at, segment, len) == 0) {
                    found = at;
                    break;
                }
            }
            if (!found) return 0;
            rest = found + len;
        }
        if (!star[1]) {
            /* Last part is empty: anything left matches. */
            return 1;
        }
        /* Whether this is the final part depends on there being no further '*'. */
        if (!strchr(star + 1, '*')) return ends_with(rest, star + 1);
        segment = star + 1;
        index++;
    }
}

int panel_site_matches(Arena *arena, const char *host, const char *pattern_in) {
    const char *pattern = lower_ascii(arena, trim(arena, pattern_in ? pattern_in : ""));
    const char *scheme = strstr(pattern, "://");
    if (scheme) pattern = scheme + 3;
    size_t slash = strcspn(pattern, "/");
    char *base = arena_strndup(arena, pattern, slash);
    size_t len = strlen(base);
    while (len && base[len - 1] == '.') base[--len] = '\0';
    if (!*base) return 0;
    if (strncmp(base, "*.", 2) == 0)
        return wildcard_impl(base + 2, host) || wildcard_impl(base, host);
    return wildcard_impl(base, host);
}

int site_listed(Arena *arena, const char *sites, const char *host) {
    StrList list = split_ws(arena, sites ? sites : "");
    for (size_t k = 0; k < list.count; ++k) {
        const char *pattern = list.items[k];
        if (panel_site_matches(arena, host, pattern)) return 1;
        if (pattern[0] != '*' &&
            panel_site_matches(arena, host, arena_printf(arena, "*.%s", pattern)))
            return 1;
    }
    return 0;
}

int address_matches(Arena *arena, const char *pattern_in, const char *url_in) {
    const char *pattern = lower_ascii(arena, trim(arena, pattern_in ? pattern_in : ""));
    const char *url = lower_ascii(arena, url_in ? url_in : "");
    if (!*pattern) return 0;
    const char *text = url;
    if (!strstr(pattern, "://")) {
        const char *scheme = strstr(url, "://");
        if (scheme) text = scheme + 3;
    }
    return wildcard_impl(pattern, text);
}

static int rules_site_excluded(Arena *arena, const CaptureRules *rules, const char *address) {
    const char *host = host_of(arena, address);
    return *host && site_listed(arena, rules->excluded_sites, host);
}

unsigned short clean_video_panel_scale(unsigned short scale) {
    return scale == 80 || scale == 100 || scale == 120 ? scale : 100;
}

typedef struct {
    char host[512];
    int has_host;
} ParsedUrl;

static int parse_url(const char *text, ParsedUrl *out) {
    memset(out, 0, sizeof *out);
    const char *scheme = strstr(text ? text : "", "://");
    if (!scheme) return 0;
    size_t scheme_len = (size_t)(scheme - text);
    if (scheme_len != 4 && scheme_len != 5) return 0;
    char scheme_buf[8];
    for (size_t k = 0; k < scheme_len; ++k) {
        char c = text[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        scheme_buf[k] = c;
    }
    scheme_buf[scheme_len] = '\0';
    if (strcmp(scheme_buf, "http") != 0 && strcmp(scheme_buf, "https") != 0) return 0;
    const char *rest = scheme + 3;
    size_t stop = strcspn(rest, "/?#");
    const char *authority = rest;
    const char *authority_end = rest + stop;
    for (const char *at = authority_end; at > authority; --at) {
        if (at[-1] == '@') {
            authority = at;
            break;
        }
    }
    if (authority < authority_end && *authority == '[') {
        const char *close = memchr(authority, ']', (size_t)(authority_end - authority));
        const char *start = authority + 1;
        const char *end = close ? close : authority_end;
        size_t len = (size_t)(end - start);
        if (len >= sizeof out->host) len = sizeof out->host - 1;
        memcpy(out->host, start, len);
        out->host[len] = '\0';
    } else {
        const char *colon = memchr(authority, ':', (size_t)(authority_end - authority));
        const char *end = colon ? colon : authority_end;
        size_t len = (size_t)(end - authority);
        if (len >= sizeof out->host) len = sizeof out->host - 1;
        memcpy(out->host, authority, len);
        out->host[len] = '\0';
    }
    out->has_host = out->host[0] != '\0';
    return 1;
}

static int parse_ipv4(const char *text, unsigned long *out) {
    unsigned long value = 0;
    int parts = 0;
    const char *at = text;
    for (;;) {
        const char *dot = strchr(at, '.');
        size_t len = dot ? (size_t)(dot - at) : strlen(at);
        if (len == 0 || len > 3) return 0;
        int number = 0;
        for (size_t k = 0; k < len; ++k) {
            if (at[k] < '0' || at[k] > '9') return 0;
            number = number * 10 + (at[k] - '0');
        }
        if (number > 255) return 0;
        value = (value << 8) | (unsigned long)number;
        parts++;
        if (!dot) break;
        at = dot + 1;
    }
    if (parts != 4) return 0;
    *out = value;
    return 1;
}

static int is_local_host(const char *host) {
    if (!*host) return 0;
    Arena *arena = arena_new();
    char *name = arena_strdup(arena, host);
    size_t len = strlen(name);
    while (len && name[len - 1] == '.') name[--len] = '\0';
    for (char *at = name; *at; ++at)
        if (*at >= 'A' && *at <= 'Z') *at = (char)(*at - 'A' + 'a');
    int local = 0;
    if (strcmp(name, "localhost") == 0 || ends_with(name, ".localhost")) {
        local = 1;
    } else if (strchr(name, ':')) {
        struct in6_addr addr;
        if (inet_pton(AF_INET6, name, &addr) == 1) {
            if (IN6_IS_ADDR_V4MAPPED(&addr)) {
                unsigned long v4 = ((unsigned long)addr.s6_addr[12] << 24) |
                                   ((unsigned long)addr.s6_addr[13] << 16) |
                                   ((unsigned long)addr.s6_addr[14] << 8) | addr.s6_addr[15];
                unsigned long a = (v4 >> 24) & 0xff, b = (v4 >> 16) & 0xff;
                local = a == 127 || a == 10 || (a == 172 && b >= 16 && b <= 31) ||
                        (a == 192 && b == 168) || (a == 169 && b == 254) || v4 == 0;            } else if (IN6_IS_ADDR_LOOPBACK(&addr) || IN6_IS_ADDR_UNSPECIFIED(&addr)) {
                local = 1;
            } else {
                unsigned first = ((unsigned)addr.s6_addr[0] << 8) | addr.s6_addr[1];
                local = (first & 0xfe00) == 0xfc00 || (first & 0xffc0) == 0xfe80;
            }
        }
    } else {
        unsigned long v4 = 0;
        if (parse_ipv4(name, &v4)) {
            unsigned long a = (v4 >> 24) & 0xff, b = (v4 >> 16) & 0xff;
            local = a == 127 || a == 10 || (a == 172 && b >= 16 && b <= 31) ||
                    (a == 192 && b == 168) || (a == 169 && b == 254) || v4 == 0;
        }
    }
    arena_free(arena);
    return local;
}

int web_target_allowed(const char *target, const char *page) {
    ParsedUrl target_url;
    if (!parse_url(target, &target_url)) return 0;
    ParsedUrl page_url;
    int have_page = parse_url(page, &page_url);
    return !is_local_host(target_url.host) || (have_page && is_local_host(page_url.host));
}
