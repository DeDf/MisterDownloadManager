/* UTF-8 strings over the Win32 API: paths, files, the app's data folder, text. */
#ifndef NMHOST_UTIL_H
#define NMHOST_UTIL_H

#include "json.h"

#include <stddef.h>

wchar_t *u8_to_w(const char *text);
char *w_to_u8(Arena *arena, const wchar_t *text);

const char *exe_path(Arena *arena);
const char *exe_dir(Arena *arena);
const char *path_dir(Arena *arena, const char *path);
const char *path_name(const char *path);
const char *path_join(Arena *arena, const char *dir, const char *name);

int is_dir(const char *path);
int is_file(const char *path);
int path_exists(const char *path);
int make_dirs(const char *path);
int remove_file(const char *path);
int slurp(Arena *arena, const char *path, const char **out);
int write_file(const char *path, const char *bytes, size_t len);
int append_file(const char *path, const char *bytes, size_t len);
const char *full_path(Arena *arena, const char *path);
const char *canonical_path(Arena *arena, const char *path);
int dir_writable(const char *path);

const char *get_env(Arena *arena, const char *name);
const char *temp_dir(Arena *arena);
const char *data_dir(void);

const char *trim(Arena *arena, const char *text);
const char *trim_end(Arena *arena, const char *text);
int starts_with(const char *text, const char *prefix);
int ends_with(const char *text, const char *suffix);
int iequals(const char *a, const char *b);
const char *lower_ascii(Arena *arena, const char *text);
const char *upper_ascii(Arena *arena, const char *text);

typedef struct {
    const char **items;
    size_t count;
} StrList;

StrList split_ws(Arena *arena, const char *text);
const char *join_ws(Arena *arena, const StrList *list);

const char *clean_text(Arena *arena, const char *text, size_t max);
size_t char_count(const char *text);
const char *take_chars(Arena *arena, const char *text, size_t max);
int text_has_space_or_control(const char *text);

const char *now_iso8601_micro(Arena *arena);
void quote_debug(Buf *out, const char *text);
const char *last_error_text(Arena *arena, unsigned long code);

#endif
