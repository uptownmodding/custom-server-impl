/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_PG_TRANSPORT_H
#define UPTOWN_PG_TRANSPORT_H

#define PG_QUEUE_CAP 256
#define PG_BODY_CAP 16384
#define PG_REPLY_CAP 32768
#define PG_LINE_CAP 900
#define PG_LINES_CAP 1024
#define PG_TOKEN_CAP 512
#define PG_TIMEOUT_MS 5000
#define PG_DONE_TTL_MS 60000

typedef struct {
    char host[16];                 /* Strict dotted-decimal IPv4, 127/8 only. */
    int port;
    char token[PG_TOKEN_CAP + 1];   /* RFC 6750 b64token characters only. */
} pg_config;

/* Called only on the engine thread. No engine dependencies in this module.
 * A positive handle is never reused during this process, even after collection.
 * Workers live until process exit; this is executable code, not an unloadable DLL.
 */
int pg_transport_submit(const pg_config *config, const char *operation,
                        const char *guid, const char *event_id, const char *payload);
int pg_transport_status(int id);
/* Returns 1 and consumes only a completed result. Otherwise returns 0. */
int pg_transport_result(int id, char output[PG_REPLY_CAP + 1]);
/* Only completed results can be discarded. Pending work is never interrupted. */
int pg_transport_cancel(int id);

#endif
