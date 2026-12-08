/* A small JSON DOM and a bump arena, mirroring what serde_json does in MDM's
 * native messaging host. Everything a message needs lives in one arena and is
 * released at once when the message is answered. */
#ifndef NMHOST_JSON_H
#define NMHOST_JSON_H

#include <stddef.h>

/* --- arena ---------------------------------------------------------------- */

typedef struct Arena Arena;

Arena *arena_new(void);
void arena_free(Arena *arena);
void *arena_alloc(Arena *arena, size_t bytes);
char *arena_strndup(Arena *arena, const char *text, size_t len);
char *arena_strdup(Arena *arena, const char *text);
char *arena_printf(Arena *arena, const char *fmt, ...);

/* --- growable string buffer ---------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

void buf_init(Buf *buf);
void buf_free(Buf *buf);
void buf_reserve(Buf *buf, size_t extra);
void buf_putn(Buf *buf, const char *text, size_t len);
void buf_puts(Buf *buf, const char *text);
void buf_putc(Buf *buf, char c);
void buf_printf(Buf *buf, const char *fmt, ...);
/* NUL-terminate and hand over the contents (free with free()). */
char *buf_take(Buf *buf);

/* --- JSON ----------------------------------------------------------------- */

typedef enum { J_NULL, J_BOOL, J_INT, J_REAL, J_STR, J_ARR, J_OBJ } JType;

typedef struct JVal JVal;

struct JVal {
    JType type;
    int boolean;
    long long integer;
    double real;
    const char *string;
    /* array */
    JVal **items;
    size_t count;
    size_t capacity;
    /* object */
    const char **keys;
    JVal **values;
    size_t members;
    size_t members_capacity;
};

JVal *j_null(Arena *arena);
JVal *j_bool(Arena *arena, int value);
JVal *j_int(Arena *arena, long long value);
JVal *j_real(Arena *arena, double value);
JVal *j_string(Arena *arena, const char *value);
JVal *j_array(Arena *arena);
JVal *j_object(Arena *arena);

void j_arr_add(Arena *arena, JVal *array, JVal *item);
void j_obj_set(Arena *arena, JVal *object, const char *key, JVal *value);
JVal *j_get(const JVal *object, const char *key);
int j_len(const JVal *value);

const char *j_get_string(const JVal *object, const char *key, const char *fallback);
int j_get_bool(const JVal *object, const char *key, int fallback);
long long j_get_int(const JVal *object, const char *key, long long fallback);

/* Parse `text`; NULL and a message in `error` on failure. */
JVal *j_parse(Arena *arena, const char *text, size_t len, char *error, size_t error_len);

void j_dump(const JVal *value, Buf *out);
void j_dump_pretty(const JVal *value, Buf *out);

int j_equal(const JVal *a, const JVal *b);

#endif
