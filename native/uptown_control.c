/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>

#include "q_shared.h"
#include "server.h"
#include "filesystem.h"
#include "cmd.h"
#include "qcommon.h"
#include "scr_vm.h"
#include "xassets.h"
#include "uptown_control.h"

#define RECENT_TRANSITIONS 16
#define DRAIN_TIMEOUT 25000
#define LOAD_TIMEOUT 12000
#define CONTROL_REQUEST "dr_control_request"
#define CONTROL_RESULT "dr_control_result"

extern int script_CallBacks_new[8];

typedef struct {
    char id[33];
    char map[MAX_QPATH];
    unsigned int kind, state;
    DWORD started;
    int snapshot_bit;
} transition_t;

static transition_t transitions[RECENT_TRANSITIONS];
static unsigned int next_transition;
static transition_t *pending;
static char authored_queue[CVAR_STRING_SIZE];
static size_t authored_prefix;

qboolean Uptown_Control_Available(void)
{
    const char *version = Cvar_GetVariantString("dr_control_version");
    const char *gametype;
    if (!sv.gentities || !script_CallBacks_new[SCR_CB_SCRIPTCOMMAND] ||
        !version || strcmp(version, "1"))
        return qfalse;
    gametype = Cvar_GetVariantString("g_gametype");
    return gametype && !strcmp(gametype, "deathrun");
}

qboolean Uptown_Control_Busy(void)
{
    return pending != NULL;
}

qboolean Uptown_Control_MapName(const char *name)
{
    size_t length = strlen(name);
    return length > 3 && length + sizeof("_load") <= MAX_QPATH && !strncmp(name, "mp_", 3) &&
        strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_") == length;
}

qboolean Uptown_Control_MapAvailable(const char *name)
{
    char path[MAX_QPATH], bsp[MAX_QPATH + 32];
    if (!Uptown_Control_MapName(name))
        return qfalse;
    if (useFastFile && !useFastFile->boolean) {
        snprintf(bsp, sizeof(bsp), "maps/mp/%s.d3dbsp", name);
        if (FS_ReadFile(bsp, NULL) == -1)
            return qfalse;
    }
    snprintf(path, sizeof(path), "%s_load", name);
    return (DB_FileExists(name, 0) || (fs_gameDirVar && fs_gameDirVar->string[0] && DB_FileExists(name, 2))) &&
        (DB_FileExists(path, 0) || DB_FileExists(path, 2));
}

static const char *rotation_map(const char *cursor, char *map)
{
    size_t len = strcspn(cursor, " ");
    if (!len || len >= MAX_QPATH)
        return NULL;
    memcpy(map, cursor, len);
    map[len] = '\0';
    return cursor + len;
}

qboolean Uptown_Control_ValidateRotation(const char *maps)
{
    char map[MAX_QPATH];
    const char *end;
    do {
        end = rotation_map(maps, map);
        if (!end || !Uptown_Control_MapAvailable(map))
            return qfalse;
        maps = end + 1;
    } while (*end);
    return qtrue;
}

void Uptown_Control_SetRotation(const char *maps)
{
    char map[MAX_QPATH], rotation[256] = "";
    size_t used = 0;
    const char *end;
    do {
        end = rotation_map(maps, map);
        if (!end || !Uptown_Control_MapName(map) || used + strlen(map) + 6 >= sizeof(rotation))
            return;
        used += snprintf(rotation + used, sizeof(rotation) - used, "%smap %s", used ? " " : "", map);
        maps = end + 1;
    } while (*end);
    Cvar_SetStringByName("sv_mapRotation", rotation);
    Cvar_SetStringByName("sv_mapRotationCurrent", "");
    authored_prefix = 0;
}

static const char *remaining_rotation(void)
{
    return sv_mapRotationCurrent && sv_mapRotationCurrent->string ? sv_mapRotationCurrent->string : "";
}

static const char *unmodified_tail(void)
{
    const char *remaining = remaining_rotation();
    if (authored_prefix && !strcmp(remaining, authored_queue))
        return remaining + authored_prefix;
    return remaining;
}

qboolean Uptown_Control_CanSetNextMap(const char *name)
{
    return strlen(name) + strlen(unmodified_tail()) + sizeof("map  ") <= sizeof(authored_queue);
}

void Uptown_Control_SetNextMap(const char *name)
{
    char queue[CVAR_STRING_SIZE];
    const char *tail = unmodified_tail();
    int prefix = snprintf(queue, sizeof(queue), "map %s%s", name, *tail ? " " : "");
    if (prefix < 0 || (size_t)prefix + strlen(tail) >= sizeof(queue))
        return;
    Q_strncpyz(queue + prefix, tail, sizeof(queue) - prefix);
    Q_strncpyz(authored_queue, queue, sizeof(authored_queue));
    authored_prefix = (size_t)prefix;
    Cvar_SetStringByName("sv_mapRotationCurrent", queue);
}

void Uptown_Control_NextMap(char *name, size_t size)
{
    const char *cursor = remaining_rotation();
    char key[MAX_QPATH], value[MAX_QPATH];
    const char *end;
    size_t length;
    name[0] = '\0';
    if (!*cursor) {
        if (!sv_mapRotation || !sv_mapRotation->string ||
            (sv_randomMapRotation && sv_randomMapRotation->boolean))
            return;
        cursor = sv_mapRotation->string;
    }
    for (;;) {
        cursor += strspn(cursor, " \t\r\n");
        end = cursor + strcspn(cursor, " \t\r\n");
        length = end - cursor;
        if (!length || length >= sizeof(key))
            return;
        memcpy(key, cursor, length);
        key[length] = '\0';
        cursor = end + strspn(end, " \t\r\n");
        end = cursor + strcspn(cursor, " \t\r\n");
        length = end - cursor;
        if (!length || length >= sizeof(value))
            return;
        memcpy(value, cursor, length);
        value[length] = '\0';
        if (!Q_stricmp(key, "map")) {
            if (Uptown_Control_MapName(value))
                Q_strncpyz(name, value, size);
            return;
        }
        if (Q_stricmp(key, "gametype"))
            return;
        cursor = end;
    }
}

void Uptown_Control_Queue(const char *id, unsigned int kind, const char *map)
{
    pending = &transitions[next_transition++ % RECENT_TRANSITIONS];
    Q_strncpyz(pending->id, id, sizeof(pending->id));
    Q_strncpyz(pending->map, map, sizeof(pending->map));
    pending->kind = kind;
    pending->state = UPTOWN_TRANSITION_QUEUED;
    pending->started = GetTickCount();
}

unsigned int Uptown_Control_Status(const char *id)
{
    unsigned int i;
    for (i = 0; i < RECENT_TRANSITIONS; ++i)
        if (!strcmp(transitions[i].id, id))
            return transitions[i].state;
    return UPTOWN_TRANSITION_UNKNOWN;
}

static void finish(unsigned int state)
{
    pending->state = state;
    pending = NULL;
    Cvar_SetStringByName(CONTROL_REQUEST, "");
}

static void load_map(void)
{
    char command[MAX_QPATH + 16];
    switch (pending->kind) {
    case UPTOWN_CHANGE_MAP:
        snprintf(command, sizeof(command), "map %s\n", pending->map);
        break;
    case UPTOWN_ROTATE_MAP:
        Q_strncpyz(command, "map_rotate\n", sizeof(command));
        break;
    case UPTOWN_RESTART_MAP:
        Q_strncpyz(command, "map_restart\n", sizeof(command));
        break;
    case UPTOWN_RESTART_ROUND:
        Q_strncpyz(command, "fast_restart\n", sizeof(command));
        break;
    default:
        finish(UPTOWN_TRANSITION_FAILED);
        return;
    }
    pending->snapshot_bit = svs.snapFlagServerBit;
    pending->started = GetTickCount();
    pending->state = UPTOWN_TRANSITION_LOADING;
    Cbuf_AddText(command);
}

void Uptown_Control_Frame(void)
{
    const char *result;
    if (!pending)
        return;
    if (pending->state == UPTOWN_TRANSITION_QUEUED) {
        if (!Uptown_Control_Available()) {
            finish(UPTOWN_TRANSITION_FAILED);
            return;
        }
        Cvar_SetStringByName(CONTROL_RESULT, "");
        Cvar_SetStringByName(CONTROL_REQUEST, pending->id);
        pending->state = UPTOWN_TRANSITION_DRAINING;
        if (!Scr_ScriptCommand(-1, "uptown_transition", pending->id))
            finish(UPTOWN_TRANSITION_FAILED);
        return;
    }
    if (pending->state == UPTOWN_TRANSITION_DRAINING) {
        result = Cvar_GetVariantString(CONTROL_RESULT);
        if (result && !strncmp(result, pending->id, 32)) {
            if (!strcmp(result + 32, ":ready")) {
                load_map();
                return;
            }
            if (!strcmp(result + 32, ":failed")) {
                finish(UPTOWN_TRANSITION_FAILED);
                return;
            }
        }
        if (GetTickCount() - pending->started >= DRAIN_TIMEOUT)
            finish(UPTOWN_TRANSITION_FAILED);
        return;
    }
    if (svs.snapFlagServerBit != pending->snapshot_bit) {
        const char *map = sv_mapname && sv_mapname->string ? sv_mapname->string : "";
        finish(pending->kind != UPTOWN_CHANGE_MAP || !strcmp(map, pending->map) ?
               UPTOWN_TRANSITION_COMPLETE : UPTOWN_TRANSITION_FAILED);
    } else if (GetTickCount() - pending->started >= LOAD_TIMEOUT) {
        finish(UPTOWN_TRANSITION_FAILED);
    }
}

