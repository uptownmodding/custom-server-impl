/* SPDX-License-Identifier: AGPL-3.0-or-later
 * This file is engine-thread-only. Workers only see copied plain C data.
 */
#include "q_shared.h"
#include "scr_vm.h"
#include "cvar.h"
#include "server.h"
#include "uptown_admin.h"
#include "uptown_pg_gsc.h"
#include "uptown_pg_transport.h"
#include <string.h>

static int copy_config(char *out, size_t capacity, const char *name) {
    const char *value = Cvar_GetVariantString(name);
    size_t length = strlen(value);
    if (length >= capacity) return 0;
    memcpy(out, value, length + 1);
    return 1;
}

static void PG_Submit(void) {
    pg_config config;
    int i, id = 0;
    memset(&config, 0, sizeof(config));
    if (Scr_GetNumParam() != 4) { Scr_AddInt(0); return; }
    for (i = 0; i < 4; ++i)
        if (Scr_GetType(i) != VAR_STRING) { Scr_AddInt(0); return; }
    /* Copy each dvar before asking for another: displayable-value helpers may
     * use transient engine storage. Never expose the token in script errors. */
    if (copy_config(config.host, sizeof(config.host), "dr_db_host") &&
        copy_config(config.token, sizeof(config.token), "dr_db_token")) {
        config.port = Cvar_VariableIntegerValue("dr_db_port");
        id = pg_transport_submit(&config, Scr_GetString(0), Scr_GetString(1),
                                 Scr_GetString(2), Scr_GetString(3));
    }
    /* Volatile wipe also on the main thread; do not retain the bearer token. */
    {
        volatile unsigned char *p = (volatile unsigned char *)&config;
        size_t n = sizeof(config);
        while (n--) *p++ = 0;
    }
    Scr_AddInt(id);
}

static int request_id(void) {
    if (Scr_GetNumParam() != 1 || Scr_GetType(0) != VAR_INTEGER) return 0;
    return Scr_GetInt(0);
}

static void PG_Status(void) { Scr_AddInt(pg_transport_status(request_id())); }

static void PG_Result(void) {
    char result[PG_REPLY_CAP + 1];
    int found = pg_transport_result(request_id(), result);
    char *line = result, *end;
    Scr_MakeArray();
    /* Invalid/pending results return [] and do not consume a pending job. */
    if (!found) return;
    while (*line) {
        end = strchr(line, '\n');
        if (end) *end = 0;
        {
            size_t size = strlen(line);
            if (size && line[size - 1] == '\r') line[size - 1] = 0;
        }
        Scr_AddString(line);
        Scr_AddArray();
        if (!end) break;
        line = end + 1;
    }
}

static void PG_Cancel(void) { Scr_AddInt(pg_transport_cancel(request_id())); }

static void Uptown_GoldReport(void) {
    if (Scr_GetNumParam() == 2 && Scr_GetType(0) == VAR_STRING && Scr_GetType(1) == VAR_INTEGER)
        Uptown_Admin_ReportGold(Scr_GetString(0), Scr_GetInt(1));
}

static void PG_IsLoopbackPlayer(scr_entref_t player) {
    static const unsigned char ipv6_loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    if (!VM_GetGClientForEntityNumber(player) || (unsigned)player.entnum >= (unsigned)sv_maxclients->integer) {
        Scr_AddBool(qfalse);
        return;
    }
    const netadr_t address = svs.clients[player.entnum].netchan.remoteAddress;
    Scr_AddBool(address.type == NA_LOOPBACK ||
                (address.type == NA_IP && address.ip[0] == 127) ||
                (address.type == NA_IP6 && !memcmp(address.ip6, ipv6_loopback, sizeof(ipv6_loopback))));
}

static void PG_StatMirrorBudget(scr_entref_t player) {
    if (!VM_GetGClientForEntityNumber(player) || (unsigned)player.entnum >= (unsigned)sv_maxclients->integer) {
        Scr_AddInt(0);
        return;
    }
    const client_t *client = &svs.clients[player.entnum];
    if (client->state == CS_ACTIVE && client->netchan.remoteAddress.type == NA_BOT) {
        // Server-side bot stats still need to mirror, without queuing network traffic.
        Scr_AddInt(8);
        return;
    }
    // Leave room for menus, configstrings and other game commands while stats catch up.
    const int pending = client->reliableSequence - client->reliableAcknowledge;
    if (client->state != CS_ACTIVE || client->canNotReliable || pending < 0) {
        Scr_AddInt(0);
        return;
    }
    const int room = MAX_RELIABLE_COMMANDS / 4 - pending;
    Scr_AddInt(room < 0 ? 0 : room < 8 ? room : 8);
}

static void PG_MirrorStat(scr_entref_t player) {
    if (!VM_GetGClientForEntityNumber(player) || (unsigned)player.entnum >= (unsigned)sv_maxclients->integer ||
        Scr_GetNumParam() != 2 || Scr_GetType(0) != VAR_INTEGER || Scr_GetType(1) != VAR_INTEGER) {
        Scr_AddBool(qfalse);
        return;
    }
    const int index = Scr_GetInt(0);
    const int value = Scr_GetInt(1);
    if ((unsigned)index >= 3498 || value < 0 || (index < 2000 && value > 255) ||
        SV_GetClientStat(player.entnum, index) == value) {
        Scr_AddBool(qfalse);
        return;
    }
    SV_SetClientStat(player.entnum, index, value);
    Scr_AddBool(qtrue);
}

void Uptown_PG_Register(void) {
    /* Deliberately neither ARCHIVE nor SERVERINFO/SYSTEMINFO/USERINFO/CONFIG:
     * these are server-only values and are not auto-written or replicated. */
    Cvar_RegisterString("dr_db_host", "127.0.0.1", 0, "Local database RPC IPv4 address (127/8 only)");
    Cvar_RegisterInt("dr_db_port", 8766, 1, 65535, 0, "Local database RPC HTTP port");
    Cvar_RegisterString("dr_db_token", "", 0, "Required local database RPC bearer token");
    Cvar_RegisterString("dr_admin_gold_request", "", 0, "Internal admin gold grant request");
    Scr_AddFunction("pg_submit", PG_Submit, 0);
    Scr_AddFunction("pg_status", PG_Status, 0);
    Scr_AddFunction("pg_result", PG_Result, 0);
    Scr_AddFunction("pg_cancel", PG_Cancel, 0);
    Scr_AddFunction("uptown_gold_report", Uptown_GoldReport, 0);
    Scr_AddMethod("pg_is_loopback_player", PG_IsLoopbackPlayer, 0);
    Scr_AddMethod("pg_stat_mirror_budget", PG_StatMirrorBudget, 0);
    Scr_AddMethod("pg_mirror_stat", PG_MirrorStat, 0);
}
