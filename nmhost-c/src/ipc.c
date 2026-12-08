#include "ipc.h"

#include "util.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CONNECT_TIMEOUT_MS 500
#define SEND_WAIT_MS 2000
#define REQUEST_WAIT_MS 3000

void send_result_ok(SendResult *result) {
    result->kind = SEND_OK;
    result->message[0] = '\0';
}

void send_result_fail(SendResult *result, SendKind kind, const char *fmt, ...) {
    result->kind = kind;
    va_list args;
    va_start(args, fmt);
    vsnprintf(result->message, sizeof result->message, fmt, args);
    va_end(args);
}

static int socket_started = 0;

static int sockets_ready(void) {
    if (!socket_started) {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 0;
        socket_started = 1;
    }
    return 1;
}

int endpoint_load(Arena *arena, Endpoint *endpoint) {
    const char *dir = data_dir();
    if (!*dir) return 0;
    const char *text = NULL;
    if (!slurp(arena, path_join(arena, dir, "ipc.json"), &text)) return 0;
    char error[128];
    JVal *root = j_parse(arena, text, strlen(text), error, sizeof error);
    if (!root || root->type != J_OBJ) return 0;
    JVal *port = j_get(root, "port");
    JVal *token = j_get(root, "token");
    if (!port || port->type != J_INT || !token || token->type != J_STR) return 0;
    if (port->integer <= 0 || port->integer > 65535) return 0;
    endpoint->port = (unsigned short)port->integer;
    snprintf(endpoint->token, sizeof endpoint->token, "%s", token->string);
    endpoint->pid = (unsigned)(j_get_int(root, "pid", 0) & 0xffffffffu);
    return 1;
}

int app_pid(unsigned *pid) {
    Arena *arena = arena_new();
    Endpoint endpoint;
    int found = endpoint_load(arena, &endpoint) && endpoint.pid != 0;
    if (found && pid) *pid = endpoint.pid;
    arena_free(arena);
    return found;
}

void random_token(char out[65]) {
    unsigned char bytes[32];
    int filled = 0;
    typedef BOOLEAN(WINAPI * RtlGenRandomFn)(PVOID, ULONG);
    HMODULE advapi = LoadLibraryW(L"advapi32.dll");
    if (advapi) {
        RtlGenRandomFn generate = (RtlGenRandomFn)(void *)GetProcAddress(advapi, "SystemFunction036");
        if (generate && generate(bytes, (ULONG)sizeof bytes)) filled = 1;
        FreeLibrary(advapi);
    }
    if (!filled) {
        unsigned seed = (unsigned)time(NULL) ^ (unsigned)GetCurrentProcessId() ^ GetTickCount();
        for (size_t k = 0; k < sizeof bytes; ++k) {
            seed = seed * 1103515245u + 12345u;
            bytes[k] = (unsigned char)(seed >> 16);
        }
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t k = 0; k < sizeof bytes; ++k) {
        out[k * 2] = hex[bytes[k] >> 4];
        out[k * 2 + 1] = hex[bytes[k] & 0xf];
    }
    out[64] = '\0';
}

static void socket_error(char *out, size_t out_len, int code) {
    wchar_t *buffer = NULL;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, (DWORD)code, 0, (wchar_t *)&buffer, 0, NULL);
    if (n && buffer) {
        Arena *arena = arena_new();
        const char *text = trim(arena, w_to_u8(arena, buffer));
        snprintf(out, out_len, "%s", text);
        arena_free(arena);
        LocalFree(buffer);
        return;
    }
    snprintf(out, out_len, "winsock error %d", code);
}

static SOCKET connect_local(unsigned short port, char *error, size_t error_len) {
    if (!sockets_ready()) {
        snprintf(error, error_len, "no sockets");
        return INVALID_SOCKET;
    }
    SOCKET socket_handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket_handle == INVALID_SOCKET) {
        socket_error(error, error_len, WSAGetLastError());
        return INVALID_SOCKET;
    }
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    u_long nonblocking = 1;
    ioctlsocket(socket_handle, FIONBIO, &nonblocking);
    int rc = connect(socket_handle, (const struct sockaddr *)&address, sizeof address);
    if (rc == SOCKET_ERROR) {
        int code = WSAGetLastError();
        if (code != WSAEWOULDBLOCK && code != WSAEINPROGRESS) {
            socket_error(error, error_len, code);
            closesocket(socket_handle);
            return INVALID_SOCKET;
        }
        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(socket_handle, &writable);
        struct timeval timeout;
        timeout.tv_sec = CONNECT_TIMEOUT_MS / 1000;
        timeout.tv_usec = (CONNECT_TIMEOUT_MS % 1000) * 1000;
        int selected = select(0, NULL, &writable, NULL, &timeout);
        if (selected <= 0) {
            if (selected == 0)
                snprintf(error, error_len, "connection timed out");
            else
                socket_error(error, error_len, WSAGetLastError());
            closesocket(socket_handle);
            return INVALID_SOCKET;
        }
        int socket_status = 0;
        int status_len = (int)sizeof socket_status;
        if (getsockopt(socket_handle, SOL_SOCKET, SO_ERROR, (char *)&socket_status, &status_len) ==
                SOCKET_ERROR ||
            socket_status != 0) {
            socket_error(error, error_len, socket_status ? socket_status : WSAGetLastError());
            closesocket(socket_handle);
            return INVALID_SOCKET;
        }
    }
    nonblocking = 0;
    ioctlsocket(socket_handle, FIONBIO, &nonblocking);
    return socket_handle;
}

static int send_all(SOCKET socket_handle, const char *bytes, size_t len) {
    size_t at = 0;
    while (at < len) {
        int chunk = (int)((len - at) > 32768 ? 32768 : (len - at));
        int put = send(socket_handle, bytes + at, chunk, 0);
        if (put <= 0) return 0;
        at += (size_t)put;
    }
    return 1;
}

/* One line back, without its end of line. */
static const char *read_line(Arena *arena, SOCKET socket_handle, int wait_ms, char *error,
                             size_t error_len) {
    DWORD timeout = (DWORD)wait_ms;
    setsockopt(socket_handle, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof timeout);
    Buf line;
    buf_init(&line);
    char chunk[16384];
    for (;;) {
        int got = recv(socket_handle, chunk, (int)sizeof chunk, 0);
        if (got == 0) break;
        if (got < 0) {
            int code = WSAGetLastError();
            if (code == WSAETIMEDOUT || code == WSAEWOULDBLOCK) {
                socket_error(error, error_len, code);
                buf_free(&line);
                return NULL;
            }
            socket_error(error, error_len, code);
            buf_free(&line);
            return NULL;
        }
        int newline = -1;
        for (int k = 0; k < got; ++k) {
            if (chunk[k] == '\n') {
                newline = k;
                break;
            }
        }
        if (newline >= 0) {
            buf_putn(&line, chunk, (size_t)newline);
            break;
        }
        buf_putn(&line, chunk, (size_t)got);
    }
    size_t length = line.len;
    while (length > 0 && (unsigned char)line.data[length - 1] <= ' ') length--;
    const char *out = arena_strndup(arena, line.data ? line.data : "", length);
    buf_free(&line);
    return out;
}

static const char *exchange(Arena *arena, JVal *command, int with_id, int wait_ms,
                            SendResult *result) {
    Endpoint endpoint;
    if (!endpoint_load(arena, &endpoint)) {
        send_result_fail(result, SEND_NOT_RUNNING, "no command channel");
        return NULL;
    }
    char connect_error[512];
    SOCKET socket_handle = connect_local(endpoint.port, connect_error, sizeof connect_error);
    if (socket_handle == INVALID_SOCKET) {
        send_result_fail(result, SEND_NOT_RUNNING, "%s", connect_error);
        return NULL;
    }

    JVal *envelope = j_object(arena);
    j_obj_set(arena, envelope, "token", j_string(arena, endpoint.token));
    if (with_id) {
        char id[65];
        random_token(id);
        j_obj_set(arena, envelope, "id", j_string(arena, id));
    }
    if (command && command->type == J_OBJ) {
        for (size_t k = 0; k < command->members; ++k)
            j_obj_set(arena, envelope, command->keys[k], command->values[k]);
    }
    Buf body;
    buf_init(&body);
    j_dump(envelope, &body);
    buf_putc(&body, '\n');
    int sent = send_all(socket_handle, body.data, body.len);
    buf_free(&body);
    if (!sent) {
        char error[512];
        socket_error(error, sizeof error, WSAGetLastError());
        send_result_fail(result, SEND_REFUSED, "%s", error);
        closesocket(socket_handle);
        return NULL;
    }
    char read_error[512];
    const char *line = read_line(arena, socket_handle, wait_ms, read_error, sizeof read_error);
    closesocket(socket_handle);
    if (!line) {
        send_result_fail(result, SEND_REFUSED, "%s", read_error);
        return NULL;
    }
    return line;
}

int ipc_send(Arena *arena, JVal *command, SendResult *result) {
    const char *answer = exchange(arena, command, 1, SEND_WAIT_MS, result);
    if (!answer) return 0;
    const char *text = trim(arena, answer);
    if (strcmp(text, "ok") == 0) {
        send_result_ok(result);
        return 1;
    }
    send_result_fail(result, SEND_REFUSED, "%s", *text ? text : "no answer");
    return 0;
}

const char *ipc_request(Arena *arena, JVal *command, SendResult *result) {
    const char *answer = exchange(arena, command, 0, REQUEST_WAIT_MS, result);
    if (!answer) return NULL;
    send_result_ok(result);
    return answer;
}

int command_wants_reply(const JVal *command) {
    static const char *const asks[] = {"query",     "api",        "action",   "pair",
                                       "send_to",   "video_lookup", "video_poll", "video_pick",
                                       "recent",    "recent_act"};
    for (size_t k = 0; k < sizeof asks / sizeof asks[0]; ++k) {
        JVal *value = j_get(command, asks[k]);
        if (value && value->type != J_NULL) return 1;
    }
    JVal *url = j_get(command, "url");
    JVal *checksum = j_get(command, "checksum");
    return url && url->type != J_NULL && checksum && checksum->type != J_NULL;
}
