/* mdm_ipc::capture: the app's saved capture rules (downloads.json's `settings`),
 * the browser names, and site/type matching. */
#ifndef NMHOST_CAPTURE_H
#define NMHOST_CAPTURE_H

#include "json.h"
#include "util.h"

#include <stddef.h>

extern const char *const DEFAULT_AUTO_TYPES;
extern const char *const DEFAULT_EXCLUDED_SITES;

typedef enum {
    DECLINED_INTEGRATION_OFF,
    DECLINED_BROWSER,
    DECLINED_FILE_TYPE,
    DECLINED_SITE,
    DECLINED_ADDRESS,
    DECLINED_SMALL,
    DECLINED_TORRENTS,
} Declined;

typedef struct {
    const char *name;
    int on;
} BrowserCap;

typedef struct {
    int advanced_integration;
    BrowserCap *browsers;
    size_t browsers_count;
    const char *auto_types;
    const char *excluded_sites;
    const char **excluded_addresses;
    size_t excluded_addresses_count;
    int video_panel;
    const char *video_panel_sites;
    int video_panel_compact;
    int video_panel_full;
    unsigned short video_panel_scale;
    int capture_opened;
    unsigned long long capture_min_kb;
    int torrent_handler; /* -1: not decided, 0: off, 1: on */
    int torrent_save_file;
} CaptureRules;

void rules_default(CaptureRules *rules);
void rules_load(Arena *arena, CaptureRules *rules);

const char *declined_code(Declined why);
int declined_from_code(const char *code, Declined *why);
const char *declined_reason(Declined why);

int rules_takes_torrents(const CaptureRules *rules);
int rules_takes_magnets(const CaptureRules *rules);
int rules_too_small(const CaptureRules *rules, int known, unsigned long long size);
int rules_auto_type(const CaptureRules *rules, const char *name);
int rules_captures(const CaptureRules *rules, const char *browser);
int rules_capture_off(const CaptureRules *rules, const char *browser, Declined *why);
int rules_accepts(const CaptureRules *rules, const char *url, const char *file_name,
                  const char *browser, const char *page, Declined *why);
int rules_panel_on(const CaptureRules *rules, const char *page, const char *top,
                   const char *browser);
int rules_panel_hidden_on(const CaptureRules *rules, const char *page);

int site_listed(Arena *arena, const char *sites, const char *host);
unsigned short clean_video_panel_scale(unsigned short scale);
int is_torrent(const char *url, const char *name, const char *mime);
int type_listed(const char *types, const char *name);
const char *browser_named(Arena *arena, const char *user_agent, const StrList *brands);
const char *browser_of(Arena *arena, const char *user_agent);
const char *host_of(Arena *arena, const char *url);
int web_target_allowed(const char *target, const char *page);
int host_matches(Arena *arena, const char *host, const char *pattern);
int panel_site_matches(Arena *arena, const char *host, const char *pattern);
int address_matches(Arena *arena, const char *pattern, const char *url);
int is_web(const char *address);

#endif
