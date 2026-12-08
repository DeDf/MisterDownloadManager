#include "json.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- arena ---------------------------------------------------------------- */

typedef struct Block {
    struct Block *next;
    size_t used;
    size_t cap;
    unsigned char data[1];
} Block;

struct Arena {
    Block *head;
};

#define ARENA_BLOCK (16 * 1024)

Arena *arena_new(void) {
    Arena *arena = (Arena *)calloc(1, sizeof(Arena));
    if (!arena) abort();
    return arena;
}

static Block *block_new(size_t cap) {
    Block *block = (Block *)malloc(sizeof(Block) + cap);
    if (!block) abort();
    block->next = NULL;
    block->used = 0;
    block->cap = cap;
    return block;
}

void *arena_alloc(Arena *arena, size_t bytes) {
    if (bytes == 0) bytes = 1;
    bytes = (bytes + 15u) & ~(size_t)15u;
    if (!arena->head || arena->head->used + bytes > arena->head->cap) {
        Block *block = block_new(bytes > ARENA_BLOCK ? bytes : ARENA_BLOCK);
        block->next = arena->head;
        arena->head = block;
    }
    void *out = arena->head->data + arena->head->used;
    arena->head->used += bytes;
    return out;
}

void arena_free(Arena *arena) {
    if (!arena) return;
    Block *block = arena->head;
    while (block) {
        Block *next = block->next;
        free(block);
        block = next;
    }
    free(arena);
}

char *arena_strndup(Arena *arena, const char *text, size_t len) {
    char *out = (char *)arena_alloc(arena, len + 1);
    if (len) memcpy(out, text, len);
    out[len] = '\0';
    return out;
}

char *arena_strdup(Arena *arena, const char *text) {
    return arena_strndup(arena, text, text ? strlen(text) : 0);
}

char *arena_printf(Arena *arena, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) needed = 0;
    char *out = (char *)arena_alloc(arena, (size_t)needed + 1);
    vsnprintf(out, (size_t)needed + 1, fmt, args);
    va_end(args);
    return out;
}

/* --- buffer --------------------------------------------------------------- */

void buf_init(Buf *buf) {
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void buf_free(Buf *buf) {
    free(buf->data);
    buf_init(buf);
}

void buf_reserve(Buf *buf, size_t extra) {
    if (buf->len + extra + 1 <= buf->cap) return;
    size_t cap = buf->cap ? buf->cap : 256;
    while (cap < buf->len + extra + 1) cap *= 2;
    char *data = (char *)realloc(buf->data, cap);
    if (!data) abort();
    buf->data = data;
    buf->cap = cap;
}

void buf_putn(Buf *buf, const char *text, size_t len) {
    buf_reserve(buf, len);
    memcpy(buf->data + buf->len, text, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
}

void buf_puts(Buf *buf, const char *text) { buf_putn(buf, text, strlen(text)); }

void buf_putc(Buf *buf, char c) { buf_putn(buf, &c, 1); }

void buf_printf(Buf *buf, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed > 0) {
        buf_reserve(buf, (size_t)needed);
        vsnprintf(buf->data + buf->len, (size_t)needed + 1, fmt, args);
        buf->len += (size_t)needed;
    }
    va_end(args);
}

char *buf_take(Buf *buf) {
    if (!buf->data) {
        char *out = (char *)malloc(1);
        if (!out) abort();
        out[0] = '\0';
        return out;
    }
    char *out = buf->data;
    buf_init(buf);
    return out;
}

/* --- constructors --------------------------------------------------------- */

static JVal *value_new(Arena *arena, JType type) {
    JVal *value = (JVal *)arena_alloc(arena, sizeof(JVal));
    memset(value, 0, sizeof *value);
    value->type = type;
    return value;
}

JVal *j_null(Arena *arena) { return value_new(arena, J_NULL); }

JVal *j_bool(Arena *arena, int value) {
    JVal *out = value_new(arena, J_BOOL);
    out->boolean = value != 0;
    return out;
}

JVal *j_int(Arena *arena, long long value) {
    JVal *out = value_new(arena, J_INT);
    out->integer = value;
    return out;
}

JVal *j_real(Arena *arena, double value) {
    JVal *out = value_new(arena, J_REAL);
    out->real = value;
    return out;
}

JVal *j_string(Arena *arena, const char *value) {
    JVal *out = value_new(arena, J_STR);
    out->string = arena_strdup(arena, value ? value : "");
    return out;
}

JVal *j_array(Arena *arena) { return value_new(arena, J_ARR); }

JVal *j_object(Arena *arena) { return value_new(arena, J_OBJ); }

void j_arr_add(Arena *arena, JVal *array, JVal *item) {
    if (array->count == array->capacity) {
        size_t cap = array->capacity ? array->capacity * 2 : 8;
        JVal **items = (JVal **)arena_alloc(arena, cap * sizeof(JVal *));
        if (array->count) memcpy(items, array->items, array->count * sizeof(JVal *));
        array->items = items;
        array->capacity = cap;
    }
    array->items[array->count++] = item;
}

static void obj_grow(Arena *arena, JVal *object) {
    size_t cap = object->members_capacity ? object->members_capacity * 2 : 8;
    const char **keys = (const char **)arena_alloc(arena, cap * sizeof(char *));
    JVal **values = (JVal **)arena_alloc(arena, cap * sizeof(JVal *));
    if (object->members) {
        memcpy(keys, object->keys, object->members * sizeof(char *));
        memcpy(values, object->values, object->members * sizeof(JVal *));
    }
    object->keys = keys;
    object->values = values;
    object->members_capacity = cap;
}

void j_obj_set(Arena *arena, JVal *object, const char *key, JVal *value) {
    for (size_t k = 0; k < object->members; ++k) {
        if (strcmp(object->keys[k], key) == 0) {
            object->values[k] = value;
            return;
        }
    }
    if (object->members == object->members_capacity) obj_grow(arena, object);
    object->keys[object->members] = arena_strdup(arena, key);
    object->values[object->members] = value;
    object->members++;
}

JVal *j_get(const JVal *object, const char *key) {
    if (!object || object->type != J_OBJ) return NULL;
    for (size_t k = 0; k < object->members; ++k) {
        if (strcmp(object->keys[k], key) == 0) return object->values[k];
    }
    return NULL;
}

int j_len(const JVal *value) {
    if (!value) return 0;
    if (value->type == J_ARR) return (int)value->count;
    if (value->type == J_OBJ) return (int)value->members;
    return 0;
}

const char *j_get_string(const JVal *object, const char *key, const char *fallback) {
    JVal *value = j_get(object, key);
    return value && value->type == J_STR ? value->string : fallback;
}

int j_get_bool(const JVal *object, const char *key, int fallback) {
    JVal *value = j_get(object, key);
    return value && value->type == J_BOOL ? value->boolean : fallback;
}

long long j_get_int(const JVal *object, const char *key, long long fallback) {
    JVal *value = j_get(object, key);
    if (!value) return fallback;
    if (value->type == J_INT) return value->integer;
    if (value->type == J_REAL) return (long long)value->real;
    return fallback;
}

/* --- parser --------------------------------------------------------------- */

typedef struct {
    Arena *arena;
    const char *begin;
    const char *p;
    const char *end;
    char *error;
    size_t error_len;
    int failed;
} Parser;

static void fail(Parser *parser, const char *why) {
    if (parser->failed) return;
    parser->failed = 1;
    if (parser->error && parser->error_len) {
        size_t line = 1, column = 1;
        for (const char *at = parser->begin; at < parser->p && at < parser->end; ++at) {
            if (*at == '\n') {
                line++;
                column = 1;
            } else {
                column++;
            }
        }
        snprintf(parser->error, parser->error_len, "%s at line %zu column %zu", why, line, column);
    }
}

static void skip_ws(Parser *parser) {
    while (parser->p < parser->end) {
        char c = *parser->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            parser->p++;
        else
            break;
    }
}

static int parse_value(Parser *parser, JVal **out);

static int parse_literal(Parser *parser, const char *word) {
    size_t len = strlen(word);
    if ((size_t)(parser->end - parser->p) < len || memcmp(parser->p, word, len) != 0) {
        fail(parser, "expected value");
        return 0;
    }
    parser->p += len;
    return 1;
}

static int parse_hex4(Parser *parser, unsigned *out) {
    if (parser->end - parser->p < 4) {
        fail(parser, "invalid escape");
        return 0;
    }
    unsigned value = 0;
    for (int k = 0; k < 4; ++k) {
        char c = *parser->p++;
        value <<= 4;
        if (c >= '0' && c <= '9') value |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') value |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value |= (unsigned)(c - 'A' + 10);
        else {
            fail(parser, "invalid escape");
            return 0;
        }
    }
    *out = value;
    return 1;
}

static void put_utf8(Buf *buf, unsigned cp) {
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

static int parse_string(Parser *parser, const char **out) {
    parser->p++; /* " */
    Buf buf;
    buf_init(&buf);
    int closed = 0;
    while (parser->p < parser->end) {
        unsigned char c = (unsigned char)*parser->p++;
        if (c == '"') {
            closed = 1;
            break;
        }
        if (c == '\\') {
            if (parser->p >= parser->end) break;
            char escape = *parser->p++;
            switch (escape) {
                case '"': buf_putc(&buf, '"'); break;
                case '\\': buf_putc(&buf, '\\'); break;
                case '/': buf_putc(&buf, '/'); break;
                case 'b': buf_putc(&buf, '\b'); break;
                case 'f': buf_putc(&buf, '\f'); break;
                case 'n': buf_putc(&buf, '\n'); break;
                case 'r': buf_putc(&buf, '\r'); break;
                case 't': buf_putc(&buf, '\t'); break;
                case 'u': {
                    unsigned cp = 0;
                    if (!parse_hex4(parser, &cp)) goto bad;
                    if (cp >= 0xd800 && cp <= 0xdbff && parser->end - parser->p >= 6 &&
                        parser->p[0] == '\\' && parser->p[1] == 'u') {
                        parser->p += 2;
                        unsigned low = 0;
                        if (!parse_hex4(parser, &low)) goto bad;
                        if (low >= 0xdc00 && low <= 0xdfff)
                            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                        else
                            cp = 0xfffd;
                    }
                    put_utf8(&buf, cp);
                    break;
                }
                default: fail(parser, "invalid escape"); goto bad;
            }
        } else {
            buf_putc(&buf, (char)c);
        }
    }
    if (!closed) {
        fail(parser, "EOF while parsing a string");
        goto bad;
    }
    *out = arena_strndup(parser->arena, buf.data ? buf.data : "", buf.len);
    buf_free(&buf);
    return 1;
bad:
    buf_free(&buf);
    return 0;
}

static int parse_array(Parser *parser, JVal **out) {
    parser->p++; /* [ */
    JVal *array = j_array(parser->arena);
    skip_ws(parser);
    if (parser->p < parser->end && *parser->p == ']') {
        parser->p++;
        *out = array;
        return 1;
    }
    for (;;) {
        JVal *item = NULL;
        skip_ws(parser);
        if (!parse_value(parser, &item)) return 0;
        j_arr_add(parser->arena, array, item);
        skip_ws(parser);
        if (parser->p >= parser->end) {
            fail(parser, "EOF while parsing a list");
            return 0;
        }
        if (*parser->p == ',') {
            parser->p++;
            continue;
        }
        if (*parser->p == ']') {
            parser->p++;
            break;
        }
        fail(parser, "expected `,` or `]`");
        return 0;
    }
    *out = array;
    return 1;
}

static int parse_object(Parser *parser, JVal **out) {
    parser->p++; /* { */
    JVal *object = j_object(parser->arena);
    skip_ws(parser);
    if (parser->p < parser->end && *parser->p == '}') {
        parser->p++;
        *out = object;
        return 1;
    }
    for (;;) {
        skip_ws(parser);
        if (parser->p >= parser->end || *parser->p != '"') {
            fail(parser, "key must be a string");
            return 0;
        }
        const char *key = NULL;
        if (!parse_string(parser, &key)) return 0;
        skip_ws(parser);
        if (parser->p >= parser->end || *parser->p != ':') {
            fail(parser, "expected `:`");
            return 0;
        }
        parser->p++;
        skip_ws(parser);
        JVal *item = NULL;
        if (!parse_value(parser, &item)) return 0;
        j_obj_set(parser->arena, object, key, item);
        skip_ws(parser);
        if (parser->p >= parser->end) {
            fail(parser, "EOF while parsing an object");
            return 0;
        }
        if (*parser->p == ',') {
            parser->p++;
            continue;
        }
        if (*parser->p == '}') {
            parser->p++;
            break;
        }
        fail(parser, "expected `,` or `}`");
        return 0;
    }
    *out = object;
    return 1;
}

static int parse_number(Parser *parser, JVal **out) {
    const char *start = parser->p;
    if (parser->p < parser->end && (*parser->p == '-' || *parser->p == '+')) parser->p++;
    int real = 0;
    while (parser->p < parser->end) {
        char c = *parser->p;
        if (c >= '0' && c <= '9') {
            parser->p++;
        } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
            real = 1;
            parser->p++;
        } else {
            break;
        }
    }
    if (parser->p == start) {
        fail(parser, "expected value");
        return 0;
    }
    size_t len = (size_t)(parser->p - start);
    char *text = (char *)malloc(len + 1);
    if (!text) abort();
    memcpy(text, start, len);
    text[len] = '\0';
    if (!real) {
        errno = 0;
        char *stop = NULL;
        long long value = strtoll(text, &stop, 10);
        if (errno != ERANGE && stop && *stop == '\0') {
            free(text);
            *out = j_int(parser->arena, value);
            return 1;
        }
    }
    double value = strtod(text, NULL);
    free(text);
    *out = j_real(parser->arena, value);
    return 1;
}

static int parse_value(Parser *parser, JVal **out) {
    if (parser->p >= parser->end) {
        fail(parser, "EOF while parsing a value");
        return 0;
    }
    switch (*parser->p) {
        case 'n':
            if (!parse_literal(parser, "null")) return 0;
            *out = j_null(parser->arena);
            return 1;
        case 't':
            if (!parse_literal(parser, "true")) return 0;
            *out = j_bool(parser->arena, 1);
            return 1;
        case 'f':
            if (!parse_literal(parser, "false")) return 0;
            *out = j_bool(parser->arena, 0);
            return 1;
        case '"': {
            const char *text = NULL;
            if (!parse_string(parser, &text)) return 0;
            *out = j_string(parser->arena, text);
            return 1;
        }
        case '[': return parse_array(parser, out);
        case '{': return parse_object(parser, out);
        default: return parse_number(parser, out);
    }
}

JVal *j_parse(Arena *arena, const char *text, size_t len, char *error, size_t error_len) {
    Parser parser;
    memset(&parser, 0, sizeof parser);
    parser.arena = arena;
    parser.begin = text;
    parser.p = text;
    parser.end = text + len;
    parser.error = error;
    parser.error_len = error_len;
    if (error && error_len) error[0] = '\0';

    JVal *value = NULL;
    skip_ws(&parser);
    if (!parse_value(&parser, &value)) {
        if (error && error_len && !error[0]) snprintf(error, error_len, "invalid JSON");
        return NULL;
    }
    skip_ws(&parser);
    if (parser.p != parser.end) {
        fail(&parser, "trailing characters");
        return NULL;
    }
    return value;
}

/* --- serializer ----------------------------------------------------------- */

static void dump_string(const char *text, Buf *out) {
    buf_putc(out, '"');
    for (const unsigned char *at = (const unsigned char *)text; *at; ++at) {
        unsigned char c = *at;
        switch (c) {
            case '"': buf_puts(out, "\\\""); break;
            case '\\': buf_puts(out, "\\\\"); break;
            case '\b': buf_puts(out, "\\b"); break;
            case '\f': buf_puts(out, "\\f"); break;
            case '\n': buf_puts(out, "\\n"); break;
            case '\r': buf_puts(out, "\\r"); break;
            case '\t': buf_puts(out, "\\t"); break;
            default:
                if (c < 0x20)
                    buf_printf(out, "\\u%04x", c);
                else
                    buf_putc(out, (char)c);
        }
    }
    buf_putc(out, '"');
}

static void dump_value(const JVal *value, Buf *out, int pretty, int depth) {
    switch (value->type) {
        case J_NULL: buf_puts(out, "null"); break;
        case J_BOOL: buf_puts(out, value->boolean ? "true" : "false"); break;
        case J_INT: buf_printf(out, "%lld", value->integer); break;
        case J_REAL: {
            double d = value->real;
            if (!isfinite(d)) {
                buf_puts(out, "null");
                break;
            }
            char buf[64];
            int wrote = 0;
            for (int precision = 1; precision <= 17; ++precision) {
                snprintf(buf, sizeof buf, "%.*g", precision, d);
                if (strtod(buf, NULL) == d) {
                    wrote = 1;
                    break;
                }
            }
            if (!wrote) snprintf(buf, sizeof buf, "%.17g", d);
            if (!strpbrk(buf, ".eE") && strcmp(buf, "inf") != 0 && strcmp(buf, "nan") != 0)
                strncat(buf, ".0", sizeof buf - strlen(buf) - 1);
            buf_puts(out, buf);
            break;
        }
        case J_STR: dump_string(value->string, out); break;
        case J_ARR: {
            if (value->count == 0) {
                buf_puts(out, "[]");
                break;
            }
            buf_putc(out, '[');
            for (size_t k = 0; k < value->count; ++k) {
                if (k) buf_putc(out, ',');
                if (pretty) {
                    buf_putc(out, '\n');
                    for (int i = 0; i < (depth + 1) * 2; ++i) buf_putc(out, ' ');
                }
                dump_value(value->items[k], out, pretty, depth + 1);
            }
            if (pretty) {
                buf_putc(out, '\n');
                for (int i = 0; i < depth * 2; ++i) buf_putc(out, ' ');
            }
            buf_putc(out, ']');
            break;
        }
        case J_OBJ: {
            if (value->members == 0) {
                buf_puts(out, "{}");
                break;
            }
            buf_putc(out, '{');
            for (size_t k = 0; k < value->members; ++k) {
                if (k) buf_putc(out, ',');
                if (pretty) {
                    buf_putc(out, '\n');
                    for (int i = 0; i < (depth + 1) * 2; ++i) buf_putc(out, ' ');
                }
                dump_string(value->keys[k], out);
                buf_putc(out, ':');
                if (pretty) buf_putc(out, ' ');
                dump_value(value->values[k], out, pretty, depth + 1);
            }
            if (pretty) {
                buf_putc(out, '\n');
                for (int i = 0; i < depth * 2; ++i) buf_putc(out, ' ');
            }
            buf_putc(out, '}');
            break;
        }
    }
}

void j_dump(const JVal *value, Buf *out) { dump_value(value, out, 0, 0); }
void j_dump_pretty(const JVal *value, Buf *out) { dump_value(value, out, 1, 0); }

/* --- equality ------------------------------------------------------------- */

int j_equal(const JVal *a, const JVal *b) {
    if (a->type != b->type) return 0;
    switch (a->type) {
        case J_NULL: return 1;
        case J_BOOL: return a->boolean == b->boolean;
        case J_INT: return a->integer == b->integer;
        case J_REAL: return a->real == b->real;
        case J_STR: return strcmp(a->string, b->string) == 0;
        case J_ARR:
            if (a->count != b->count) return 0;
            for (size_t k = 0; k < a->count; ++k)
                if (!j_equal(a->items[k], b->items[k])) return 0;
            return 1;
        case J_OBJ:
            if (a->members != b->members) return 0;
            for (size_t k = 0; k < a->members; ++k) {
                JVal *other = j_get(b, a->keys[k]);
                if (!other || !j_equal(a->values[k], other)) return 0;
            }
            return 1;
    }
    return 0;
}
