/* mdm_ipc: the app's command channel (ipc.json, one JSON line per command over
 * loopback TCP). */
#ifndef NMHOST_IPC_H
#define NMHOST_IPC_H

#include "json.h"

#include <stddef.h>

typedef struct {
    unsigned short port;
    char token[256];
    unsigned pid;
} Endpoint;

typedef enum { SEND_OK, SEND_NOT_RUNNING, SEND_REFUSED } SendKind;

typedef struct {
    SendKind kind;
    char message[1024];
} SendResult;

void send_result_ok(SendResult *result);
void send_result_fail(SendResult *result, SendKind kind, const char *fmt, ...);

int endpoint_load(Arena *arena, Endpoint *endpoint);
int app_pid(unsigned *pid);
void random_token(char out[65]);

/* Hand `command` over, once, with its own id: SEND_OK when the app said "ok". */
int ipc_send(Arena *arena, JVal *command, SendResult *result);
/* Ask the app `command`; the one-line answer (in `arena`) or NULL with `result` set. */
const char *ipc_request(Arena *arena, JVal *command, SendResult *result);

/* What a command wants answered rather than "ok" (mdm_ipc::Command::wants_reply). */
int command_wants_reply(const JVal *command);

#endif
