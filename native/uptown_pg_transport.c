/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Bounded, engine-independent loopback HTTP transport. No engine HTTP globals,
 * DNS, callbacks, retries, or engine allocators are used on worker threads.
 */
#include "uptown_platform.h"
#ifndef _WIN32
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#endif
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "uptown_pg_transport.h"

#define PG_WORKERS 2
#define PG_HEADER_CAP 8192

enum { SLOT_FREE, SLOT_QUEUED, SLOT_RUNNING, SLOT_DONE };
typedef struct {
    int id, state;
    uint32_t finished;
    pg_config config;
    unsigned long address;
    size_t body_len;
    char body[PG_BODY_CAP + 1];
    char reply[PG_REPLY_CAP + 1];
} pg_slot;

static struct {
#ifdef _WIN32
    CRITICAL_SECTION lock;
    HANDLE ready;
#else
    pthread_mutex_t lock;
    sem_t ready;
#endif
    pg_slot *slots;
    unsigned int next_id;
    int initialized; /* Accessed exclusively by the engine thread. */
} pg;

static void wipe(void *data, size_t size)
{
    volatile unsigned char *cursor = data;
    while (size--) *cursor++ = 0;
}

#ifdef _WIN32
static void lock_queue(void) { EnterCriticalSection(&pg.lock); }
static void unlock_queue(void) { LeaveCriticalSection(&pg.lock); }
static int wait_for_job(void) { return WaitForSingleObject(pg.ready, 1000) == WAIT_OBJECT_0; }
static int notify_worker(void) { return ReleaseSemaphore(pg.ready, 1, NULL) != 0; }
#else
static void lock_queue(void) { pthread_mutex_lock(&pg.lock); }
static void unlock_queue(void) { pthread_mutex_unlock(&pg.lock); }
static int wait_for_job(void)
{
    struct timespec deadline;
    int result;
    clock_gettime(CLOCK_REALTIME, &deadline);
    ++deadline.tv_sec;
    do {
        result = sem_timedwait(&pg.ready, &deadline);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}
static int notify_worker(void) { return sem_post(&pg.ready) == 0; }
#endif

static int ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }
static int ascii_alpha(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int valid_config(const pg_config *c, unsigned long *address) {
    const unsigned char *p;
    unsigned int octets[4], i, n;
    size_t length;
    int padding = 0;
    if (!c || !memchr(c->host, 0, sizeof(c->host)) ||
        !memchr(c->token, 0, sizeof(c->token)) || c->port < 1 || c->port > 65535)
        return 0;
    p = (const unsigned char *)c->host;
    for (i = 0; i < 4; ++i) {
        n = 0;
        if (!ascii_digit(*p)) return 0;
        /* No octal, hex, abbreviated addresses, hostnames or URL syntax. */
        if (*p == '0' && ascii_digit(p[1])) return 0;
        while (ascii_digit(*p)) {
            n = n * 10 + (*p++ - '0');
            if (n > 255) return 0;
        }
        octets[i] = n;
        if (i < 3 && *p++ != '.') return 0;
    }
    if (*p || octets[0] != 127) return 0;
    *address = htonl((octets[0] << 24) | (octets[1] << 16) |
                     (octets[2] << 8) | octets[3]);
    length = strlen(c->token);
    if (!length || length > PG_TOKEN_CAP) return 0;
    for (p = (const unsigned char *)c->token; *p; ++p) {
        if (*p == '=') { padding = 1; continue; }
        if (padding || !(ascii_alpha(*p) || ascii_digit(*p) ||
            strchr("-._~+/", *p))) return 0;
    }
    return c->token[0] != '=';
}

static int append(char *out, size_t *used, const char *text) {
    size_t n = strlen(text);
    if (n > PG_BODY_CAP - *used) return 0;
    memcpy(out + *used, text, n);
    *used += n;
    out[*used] = 0;
    return 1;
}

static int encode(char *out, size_t *used, const char *value) {
    static const char hex[] = "0123456789ABCDEF";
    const unsigned char *p = (const unsigned char *)value;
    if (!value) return 0;
    for (; *p; ++p) {
        int plain = ascii_alpha(*p) || ascii_digit(*p) || strchr("-._~", *p);
        size_t n = plain ? 1 : 3;
        if (n > PG_BODY_CAP - *used) return 0;
        if (plain) out[(*used)++] = (char)*p;
        else {
            out[(*used)++] = '%';
            out[(*used)++] = hex[*p >> 4];
            out[(*used)++] = hex[*p & 15];
        }
    }
    out[*used] = 0;
    return 1;
}

static void collect(uint32_t now) {
    int i;
    for (i = 0; i < PG_QUEUE_CAP; ++i) {
        pg_slot *s = &pg.slots[i];
        if (s->state == SLOT_DONE && now - s->finished >= PG_DONE_TTL_MS) {
            wipe(s, sizeof(*s));
        }
    }
}

/* All socket operations are nonblocking and share one total deadline.
 * A peer cannot extend the five seconds by trickling bytes.
 */
static int wait_socket(uptown_socket_t fd, int writing, uint32_t started) {
    uint32_t elapsed = uptown_ticks() - started;
    if (elapsed >= PG_TIMEOUT_MS) return 0;
#ifdef _WIN32
    fd_set active, errors;
    uint32_t remaining = PG_TIMEOUT_MS - elapsed;
    struct timeval timeout = { remaining / 1000, (remaining % 1000) * 1000 };
    int result;
    FD_ZERO(&active); FD_SET(fd, &active);
    FD_ZERO(&errors); FD_SET(fd, &errors);
    result = select(0, writing ? NULL : &active, writing ? &active : NULL,
                    &errors, &timeout);
    return result > 0 && !FD_ISSET(fd, &errors) && FD_ISSET(fd, &active);
#else
    struct pollfd activity = { fd, writing ? POLLOUT : POLLIN, 0 };
    int result;
    do {
        result = poll(&activity, 1, (int)(PG_TIMEOUT_MS - elapsed));
        elapsed = uptown_ticks() - started;
    } while (result < 0 && errno == EINTR && elapsed < PG_TIMEOUT_MS);
    return result > 0 && !(activity.revents & POLLNVAL);
#endif
}

static int send_all(uptown_socket_t fd, const char *data, size_t size, uint32_t started) {
    while (size) {
        int n;
        if (!wait_socket(fd, 1, started)) return 0;
        n = send(fd, data, (int)size, UPTOWN_SEND_FLAGS);
        if (n < 0 && uptown_socket_retry()) continue;
        if (n <= 0) return 0;
        data += n;
        size -= n;
    }
    return 1;
}

static int header_name(const char *s, size_t n, const char *expected) {
    size_t i;
    if (n != strlen(expected)) return 0;
    for (i = 0; i < n; ++i)
        if (tolower((unsigned char)s[i]) != (unsigned char)expected[i]) return 0;
    return 1;
}

/* Header input is NUL-free, complete and bounded. No redirects or chunked
 * transfer coding: the local service must send Content-Length or close.
 */
static int parse_headers(char *header, int *status, int *content_length) {
    char *line, *end, *colon, *value, *value_end;
    unsigned char *p;
    int seen_length = 0;
    if (strncmp(header, "HTTP/1.0 ", 9) && strncmp(header, "HTTP/1.1 ", 9)) return 0;
    if (strlen(header) < 14 || !ascii_digit(header[9]) ||
        !ascii_digit(header[10]) || !ascii_digit(header[11]) || header[12] != ' ')
        return 0;
    *status = (header[9] - '0') * 100 + (header[10] - '0') * 10 + header[11] - '0';
    *content_length = -1;
    for (p = (unsigned char *)header; *p; ++p)
        if ((*p < 32 && *p != '\r' && *p != '\n' && *p != '\t') || *p > 126) return 0;
    line = strstr(header, "\r\n");
    if (!line) return 0;
    line += 2;
    while (*line) {
        size_t n;
        unsigned int length = 0;
        end = strstr(line, "\r\n");
        if (!end) return 0;
        if (end == line) return 1;
        colon = memchr(line, ':', (size_t)(end - line));
        if (!colon || colon == line) return 0;
        for (p = (unsigned char *)line; p < (unsigned char *)colon; ++p)
            if (!(ascii_alpha(*p) || ascii_digit(*p) || strchr("!#$%&'*+-.^_`|~", *p))) return 0;
        n = (size_t)(colon - line);
        value = colon + 1;
        while (value < end && (*value == ' ' || *value == '\t')) ++value;
        value_end = end;
        while (value_end > value && (value_end[-1] == ' ' || value_end[-1] == '\t')) --value_end;
        if (header_name(line, n, "transfer-encoding")) return 0;
        if (header_name(line, n, "content-length")) {
            if (seen_length++ || value == value_end) return 0;
            for (; value < value_end; ++value) {
                if (!ascii_digit(*value)) return 0;
                length = length * 10 + (*value - '0');
                if (length > PG_REPLY_CAP) return 0;
            }
            *content_length = (int)length;
        }
        line = end + 2;
    }
    return 0;
}

static int valid_lines(const char *body, size_t size) {
    size_t i, line = 0, lines = 0;
    if (size < 4 || (strncmp(body, "OK|", 3) && strncmp(body, "ERR|", 4))) return 0;
    for (i = 0; i < size; ++i) {
        unsigned char c = (unsigned char)body[i];
        if (c == '\r') {
            if (i + 1 >= size || body[i + 1] != '\n') return 0;
            continue;
        }
        if (c == '\n') {
            if (!line || ++lines > PG_LINES_CAP) return 0;
            line = 0;
        } else {
            if (c < 32 || c == 127 || ++line > PG_LINE_CAP) return 0;
        }
    }
    if (line && ++lines > PG_LINES_CAP) return 0;
    return lines != 0;
}

static void request(pg_slot *s) {
    uptown_socket_t fd = UPTOWN_INVALID_SOCKET;
    struct sockaddr_in target;
    uint32_t started = uptown_ticks();
    char request_header[1024];
    char wire[PG_HEADER_CAP + PG_REPLY_CAP + 1];
    size_t used = 0, header_size = 0, body_size;
    int length, status = 0, content_length = -1, socket_error;
    uptown_socklen_t socket_error_len;
    const char *error = "ERR|transport";
    int n;
    length = snprintf(request_header, sizeof(request_header),
        "POST /rpc HTTP/1.1\r\nHost: %s:%d\r\nAuthorization: Bearer %s\r\n"
        "Content-Type: application/x-www-form-urlencoded\r\n"
        "Accept: text/plain\r\nConnection: close\r\nContent-Length: %u\r\n\r\n",
        s->config.host, s->config.port, s->config.token, (unsigned int)s->body_len);
    if (length <= 0 || (size_t)length >= sizeof(request_header)) goto done;
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == UPTOWN_INVALID_SOCKET || !uptown_nonblocking(fd)) goto done;
    memset(&target, 0, sizeof(target));
    target.sin_family = AF_INET;
    target.sin_addr.s_addr = s->address;
    target.sin_port = htons((u_short)s->config.port);
    n = connect(fd, (struct sockaddr *)&target, sizeof(target));
    if (n < 0) {
        if (!uptown_connect_pending()) goto done;
        if (!wait_socket(fd, 1, started)) goto done;
        socket_error = 0; socket_error_len = sizeof(socket_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&socket_error, &socket_error_len) || socket_error)
            goto done;
    }
    if (!send_all(fd, request_header, (size_t)length, started) ||
        !send_all(fd, s->body, s->body_len, started)) goto done;
    for (;;) {
        size_t capacity;
        if (header_size && content_length >= 0 && used - header_size == (size_t)content_length) break;
        if (!wait_socket(fd, 0, started)) goto done;
        capacity = header_size ? header_size + PG_REPLY_CAP - used : PG_HEADER_CAP - used;
        /* At the exact close-delimited body cap, probe one extra byte so an
         * oversized reply cannot be mistaken for a valid truncated response. */
        n = recv(fd, wire + used, (int)(capacity ? capacity : 1), 0);
        if (n < 0 && uptown_socket_retry()) continue;
        if (n < 0) goto done;
        if (!n) {
            if (!header_size || (content_length >= 0 && used - header_size != (size_t)content_length)) {
                error = "ERR|http_framing"; goto done;
            }
            break;
        }
        if (!capacity) { error = "ERR|reply_too_large"; goto done; }
        if (memchr(wire + used, 0, (size_t)n)) { error = "ERR|http_framing"; goto done; }
        used += (size_t)n;
        wire[used] = 0;
        if (!header_size) {
            char *end = strstr(wire, "\r\n\r\n");
            if (end) {
                char saved;
                header_size = (size_t)(end - wire) + 4;
                saved = wire[header_size]; wire[header_size] = 0;
                n = parse_headers(wire, &status, &content_length);
                wire[header_size] = saved;
                if (!n) { error = "ERR|http_framing"; goto done; }
            } else if (used == PG_HEADER_CAP) { error = "ERR|http_headers"; goto done; }
        }
        if (header_size && content_length >= 0 && used - header_size > (size_t)content_length) {
            error = "ERR|http_framing"; goto done;
        }
    }
    body_size = used - header_size;
    if (!valid_lines(wire + header_size, body_size)) { error = "ERR|reply_format"; goto done; }
    if (status != 200 && strncmp(wire + header_size, "ERR|", 4)) {
        error = "ERR|http_status"; goto done;
    }
    memcpy(s->reply, wire + header_size, body_size);
    s->reply[body_size] = 0;
    error = NULL;
done:
    if (fd != UPTOWN_INVALID_SOCKET) uptown_close_socket(fd);
    if (error) {
        if (uptown_ticks() - started >= PG_TIMEOUT_MS) error = "ERR|timeout";
        strcpy(s->reply, error);
    }
    wipe(request_header, sizeof(request_header));
    wipe(wire, sizeof(wire));
    wipe(&s->config, sizeof(s->config));
    wipe(s->body, sizeof(s->body));
}

#ifdef _WIN32
static DWORD WINAPI worker(void *unused) {
#else
static void *worker(void *unused) {
#endif
    (void)unused;
    for (;;) {
        int i;
        pg_slot *s = NULL;
        int ready = wait_for_job();
        lock_queue();
        collect(uptown_ticks());
        if (ready) {
            for (i = 0; i < PG_QUEUE_CAP; ++i)
                if (pg.slots[i].state == SLOT_QUEUED &&
                    (!s || pg.slots[i].id < s->id)) s = &pg.slots[i];
            if (s) s->state = SLOT_RUNNING;
        }
        unlock_queue();
        if (!s) continue;
        request(s);
        lock_queue();
        s->finished = uptown_ticks();
        s->state = SLOT_DONE;
        unlock_queue();
    }
    return 0;
}

static int start_workers(void) {
    int i, workers = 0;
#ifdef _WIN32
    InitializeCriticalSection(&pg.lock);
    pg.ready = CreateSemaphore(NULL, 0, PG_QUEUE_CAP, NULL);
    if (pg.ready) {
        for (i = 0; i < PG_WORKERS; ++i) {
            HANDLE thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);
            if (thread) { ++workers; CloseHandle(thread); }
        }
    }
    if (!workers) {
        if (pg.ready) CloseHandle(pg.ready);
        DeleteCriticalSection(&pg.lock);
    }
#else
    if (pthread_mutex_init(&pg.lock, NULL)) return 0;
    if (sem_init(&pg.ready, 0, 0)) {
        pthread_mutex_destroy(&pg.lock);
        return 0;
    }
    for (i = 0; i < PG_WORKERS; ++i) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, worker, NULL) == 0) {
            ++workers;
            pthread_detach(thread);
        }
    }
    if (!workers) {
        sem_destroy(&pg.ready);
        pthread_mutex_destroy(&pg.lock);
    }
#endif
    return workers > 0;
}

static int initialize(void) {
    if (pg.initialized) return pg.initialized > 0;
    pg.initialized = -1;
    if (!uptown_net_init()) return 0;
    pg.slots = calloc(PG_QUEUE_CAP, sizeof(pg_slot));
    if (!pg.slots || !start_workers()) {
        free(pg.slots); pg.slots = NULL;
        uptown_net_cleanup();
        return 0;
    }
    pg.next_id = 1;
    pg.initialized = 1;
    return 1;
}

int pg_transport_submit(const pg_config *config, const char *operation,
                        const char *guid, const char *event_id, const char *payload) {
    char body[PG_BODY_CAP + 1];
    size_t size = 0;
    unsigned long address;
    int i, id = 0;
    if (!valid_config(config, &address) || !operation || !*operation || !guid || !event_id || !payload)
        return 0;
    if (!append(body, &size, "op=") || !encode(body, &size, operation) ||
        !append(body, &size, "&guid=") || !encode(body, &size, guid) ||
        !append(body, &size, "&event_id=") || !encode(body, &size, event_id) ||
        !append(body, &size, "&payload=") || !encode(body, &size, payload)) return 0;
    if (!initialize()) return 0;
    lock_queue();
    collect(uptown_ticks());
    /* Exhaust handles instead of wrapping: a stale GSC integer can never alias
     * a newer request, including after the original result has expired. */
    if (pg.next_id <= INT_MAX) {
        for (i = 0; i < PG_QUEUE_CAP; ++i) {
            pg_slot *s = &pg.slots[i];
            if (s->state != SLOT_FREE) continue;
            id = (int)pg.next_id++;
            s->id = id;
            s->config = *config;
            s->address = address;
            s->body_len = size;
            memcpy(s->body, body, size + 1);
            s->state = SLOT_QUEUED;
            if (!notify_worker()) {
                wipe(s, sizeof(*s)); id = 0;
            }
            break;
        }
    }
    unlock_queue();
    wipe(body, sizeof(body));
    return id;
}

static pg_slot *lookup(int id) {
    int i;
    if (id <= 0) return NULL;
    for (i = 0; i < PG_QUEUE_CAP; ++i)
        if (pg.slots[i].state != SLOT_FREE && pg.slots[i].id == id) return &pg.slots[i];
    return NULL;
}

int pg_transport_status(int id) {
    pg_slot *s;
    int status = -1;
    if (pg.initialized <= 0) return -1;
    lock_queue();
    collect(uptown_ticks());
    s = lookup(id);
    if (s) status = s->state == SLOT_DONE ? 1 : 0;
    unlock_queue();
    return status;
}

int pg_transport_result(int id, char output[PG_REPLY_CAP + 1]) {
    pg_slot *s;
    int found = 0;
    output[0] = 0;
    if (pg.initialized <= 0) return 0;
    lock_queue();
    collect(uptown_ticks());
    s = lookup(id);
    if (s && s->state == SLOT_DONE) {
        strcpy(output, s->reply);
        wipe(s, sizeof(*s));
        found = 1;
    }
    unlock_queue();
    return found;
}

int pg_transport_cancel(int id) {
    char ignored[PG_REPLY_CAP + 1];
    int result = pg_transport_result(id, ignored);
    wipe(ignored, sizeof(ignored));
    return result;
}
