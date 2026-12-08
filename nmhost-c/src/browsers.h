/* mdm_ipc::browsers, Windows half: the registry keys browsers read the host
 * manifest from, the views, what an entry leads to, and the repair rule. */
#ifndef NMHOST_BROWSERS_H
#define NMHOST_BROWSERS_H

#include "json.h"

#include <stddef.h>

#ifndef RRF_SUBKEY_WOW6464KEY
#define RRF_SUBKEY_WOW6464KEY 0x00010000
#endif
#ifndef RRF_SUBKEY_WOW6432KEY
#define RRF_SUBKEY_WOW6432KEY 0x00020000
#endif

extern const char *const HOST_NAME;

typedef enum { FAMILY_CHROMIUM, FAMILY_GECKO } Family;
typedef enum { VIEW_USER, VIEW_MACHINE32, VIEW_MACHINE64 } RegView;

typedef struct {
    const char *key;
    Family family;
} HostKey;

extern const HostKey WINDOWS_HOST_KEYS[5];

typedef struct {
    int machine;
    const char *key;
    /* 0: the one key there is; 1: the 32-bit view; 2: the 64-bit view. */
    int view;
} RegPlace;

RegPlace reg_place(Arena *arena, RegView view, const char *key);
const char *reg_shown(Arena *arena, RegView view, const char *key);
const char *test_registry(Arena *arena);

int reg_string(Arena *arena, const RegPlace *place, const char **out);
int reg_set_string(Arena *arena, const RegPlace *place, const char *value, char *error,
                   size_t error_len);
int reg_set_named(Arena *arena, const RegPlace *place, const char *name, const char *value,
                  char *error, size_t error_len);
int reg_delete(const RegPlace *place, char *error, size_t error_len);

const char *registered_manifest(Arena *arena, const char *value);
int names_manifest(const char *value, const char *manifest);

typedef enum { HOLDER_ALIVE, HOLDER_MANIFEST_GONE, HOLDER_PROGRAM_GONE } HolderKind;

typedef struct {
    HolderKind kind;
    const char *path;
} Holder;

Holder holder_of(Arena *arena, const char *manifest);

typedef enum { REPAIR_KEEP, REPAIR_TAKE, REPAIR_CLEAR } Repair;

Repair windows_repair(const Holder *user, const Holder *machine);

int in_temporary_folder(Arena *arena, const char *program);

#endif
