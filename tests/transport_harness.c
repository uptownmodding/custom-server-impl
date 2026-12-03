/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Test-only stdin driver. Never linked into the game executable.
 */
#include "uptown_pg_transport.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *field(char **cursor) {
    char *begin = *cursor, *end;
    if (!begin) return NULL;
    end = strchr(begin, '\t');
    if (end) { *end = 0; *cursor = end + 1; }
    else *cursor = NULL;
    return begin;
}

int main(void) {
    char input[PG_BODY_CAP * 2], reply[PG_REPLY_CAP + 1];
    pg_config config;
    memset(&config, 0, sizeof(config));
    setvbuf(stdout, NULL, _IONBF, 0);
    while (fgets(input, sizeof(input), stdin)) {
        char *cursor, *command, *p;
        size_t length = strlen(input);
        int id;
        while (length && (input[length - 1] == '\n' || input[length - 1] == '\r')) input[--length] = 0;
        cursor = input;
        command = field(&cursor);
        if (!strcmp(command, "CONFIG")) {
            p = field(&cursor);
            if (!p || strlen(p) >= sizeof(config.host)) return 2;
            strcpy(config.host, p);
            p = field(&cursor);
            if (!p) return 2;
            config.port = atoi(p);
            p = field(&cursor);
            if (!p || strlen(p) >= sizeof(config.token)) return 2;
            strcpy(config.token, p);
            puts("CONFIGURED");
        } else if (!strcmp(command, "SUBMIT")) {
            char *op = field(&cursor), *guid = field(&cursor), *event = field(&cursor), *payload = field(&cursor);
            printf("%d\n", pg_transport_submit(&config, op, guid, event, payload));
        } else if (!strcmp(command, "STATUS")) {
            printf("%d\n", pg_transport_status(cursor ? atoi(cursor) : 0));
        } else if (!strcmp(command, "CANCEL")) {
            printf("%d\n", pg_transport_cancel(cursor ? atoi(cursor) : 0));
        } else if (!strcmp(command, "RESULT")) {
            id = cursor ? atoi(cursor) : 0;
            if (pg_transport_result(id, reply)) {
                /* Escape line separators to keep one stdout record per command. */
                for (p = reply; *p; ++p) {
                    if (*p == '\n') fputs("\\n", stdout);
                    else if (*p == '\r') fputs("\\r", stdout);
                    else putchar(*p);
                }
            }
            putchar('\n');
        } else if (!strcmp(command, "QUIT")) return 0;
        else return 2;
    }
    return 0;
}
