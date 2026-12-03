/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>

#include "q_shared.h"
#include "server.h"
#include "scr_vm.h"
#include "sv_auth.h"
#include "sys_main.h"
#include "uptown_admin.h"
#include "uptown_chat.h"
#include "uptown_control.h"
#include "uptown_ranks.h"

#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <time.h>

#define MAX_ACTIONS 16384
#define MAX_HISTORY 40
#define PAGE_SCAN 128
#define MAX_CHAT_EVENTS 48
#define MAX_REASON 120
#define WARNING_LIFETIME (7u * 24u * 60u * 60u)
#define WARNING_COOLDOWN 30u
#define WARNING_LIMIT 3u
#define ESCALATION_MINUTES 60u
#define TOKEN_SIZE 32
#define REQUEST_SIZE 512
#define RESPONSE_SIZE 20000
#define JOURNAL_VERSION 0x55414431u
#define MAX_GOLD_GRANT 1000000u
#define MAX_MUTE_MINUTES 10080u
#define GOLD_REQUEST "dr_admin_gold_request"

typedef enum {
    KICK = 1, TEMPBAN, UNBAN, PERMBAN, WARNING_ACTION, WARN_CLEAR, RULES_CHANGED,
    MAP_TRANSITION, ROTATION_CHANGED, ANNOUNCED, PLAYER_MESSAGE, NEXT_MAP_SET,
    RANK_CREATED, RANK_UPDATED, RANK_DELETED, RANK_ASSIGNED, RANK_REVOKED, GOLD_GRANT,
    MUTE, UNMUTE, NOTE_CREATED, NOTE_UPDATED, NOTE_DELETED
} action_kind_t;
typedef enum { CHAT = 1, GRPC } action_source_t;
typedef enum { GOLD_UNKNOWN, GOLD_PENDING, GOLD_COMMITTED, GOLD_REJECTED, GOLD_UNCONFIRMED } gold_state_t;

typedef struct {
    uint64_t actor, playerid, steamid, created, expires;
    uint32_t version, kind, source, slot, minutes;
    char id[TOKEN_SIZE + 1];
    char reference[TOKEN_SIZE + 1];
    char reason[MAX_REASON + 1];
} admin_action_t;

typedef struct {
    unsigned int slot;
    uint64_t created;
    char name[64], message[161];
} chat_event_t;

static chat_event_t chat_events[MAX_CHAT_EVENTS];
static uint64_t chat_sequence;
static char event_stream[TOKEN_SIZE + 1];

static admin_action_t actions[MAX_ACTIONS];
static unsigned int action_count;
/* One-based journal positions let chat checks skip unrelated moderation actions. */
static unsigned int latest_mute_change, previous_mute_change[MAX_ACTIONS];
static unsigned int current_note_revision[MAX_ACTIONS];
static byte gold_states[MAX_ACTIONS], gold_notices[MAX_ACTIONS];
static qboolean gold_notice_pending;
static int gold_snapshot_bit;
static qboolean rotation_restored;
static char sessions[MAX_CLIENTS][TOKEN_SIZE + 1];
static DWORD last_public_command[MAX_CLIENTS];
static DWORD next_mute_notice[MAX_CLIENTS];
static char bridge_token[129];
static HANDLE journal = INVALID_HANDLE_VALUE;
static SOCKET listener = INVALID_SOCKET, peer = INVALID_SOCKET;
static qboolean writable;
static DWORD peer_started;
static char request[REQUEST_SIZE], response[RESPONSE_SIZE];
static size_t received, response_length, sent;

static qboolean decimal(const char *value, uint64_t *out)
{
    const char *p;
    char *end;
    if (!*value || strlen(value) > 20)
        return qfalse;
    for (p = value; *p; ++p)
        if (*p < '0' || *p > '9')
            return qfalse;
    errno = 0;
    *out = strtoull(value, &end, 10);
    return !errno && !*end;
}

static qboolean hex_id(const char *id)
{
    return strlen(id) == TOKEN_SIZE && strspn(id, "0123456789abcdef") == TOKEN_SIZE;
}

static qboolean make_id(char *output)
{
    byte random[TOKEN_SIZE / 2];
    static const char digits[] = "0123456789abcdef";
    unsigned int i;
    if (!Sys_RandomBytes(random, sizeof(random)))
        return qfalse;
    for (i = 0; i < sizeof(random); ++i) {
        output[2 * i] = digits[random[i] >> 4];
        output[2 * i + 1] = digits[random[i] & 15];
    }
    output[TOKEN_SIZE] = '\0';
    return qtrue;
}

static qboolean valid_reason(const char *reason)
{
    const unsigned char *p = (const unsigned char *)reason;
    qboolean content = qfalse;
    if (!*p || strlen(reason) > MAX_REASON)
        return qfalse;
    for (; *p; ++p) {
        if (*p < 32 || *p == 127 || *p == '|')
            return qfalse;
        if (*p != ' ')
            content = qtrue;
    }
    return content;
}

static qboolean valid_action_text(unsigned int kind, const char *text)
{
    return (kind == RULES_CHANGED && !*text) || valid_reason(text);
}

static const char *kind_name(unsigned int kind)
{
    static const char *names[] = {
        "", "kick", "tempban", "unban", "permban", "warning", "warn_clear", "rules_changed",
        "map_transition", "rotation_changed", "announced", "player_message", "next_map_set",
        "rank_created", "rank_updated", "rank_deleted", "rank_assigned", "rank_revoked", "gold_grant",
        "mute", "unmute", "note_created", "note_updated", "note_deleted"
    };
    return kind <= NOTE_DELETED ? names[kind] : "";
}

static qboolean same_player(const admin_action_t *action, uint64_t playerid, uint64_t steamid)
{
    return (playerid && action->playerid == playerid) || (steamid && action->steamid == steamid);
}

static uint64_t ban_expires(const admin_action_t *action)
{
    if (action->kind == PERMBAN)
        return UINT64_MAX;
    if (action->kind == TEMPBAN)
        return action->expires;
    if (action->kind == WARNING_ACTION && action->minutes)
        return action->created + action->minutes * 60u;
    return 0;
}

static const admin_action_t *latest_ban(uint64_t playerid, uint64_t steamid)
{
    unsigned int i;
    for (i = action_count; i > 0; --i) {
        const admin_action_t *a = &actions[i - 1];
        if ((a->kind == UNBAN || ban_expires(a)) && same_player(a, playerid, steamid))
            return a;
    }
    return NULL;
}

static const admin_action_t *find_action(const char *id)
{
    unsigned int i;
    for (i = action_count; i > 0; --i)
        if (!strcmp(actions[i - 1].id, id))
            return &actions[i - 1];
    return NULL;
}

static void index_mute_change(unsigned int position)
{
    const admin_action_t *action = &actions[position - 1];
    if (action->kind == MUTE || action->kind == UNMUTE) {
        previous_mute_change[position - 1] = latest_mute_change;
        latest_mute_change = position;
    }
}

static qboolean is_note_action(unsigned int kind)
{
    return kind >= NOTE_CREATED && kind <= NOTE_DELETED;
}

static const admin_action_t *find_note(const char *id)
{
    const admin_action_t *note = find_action(id);
    return note && note->kind == NOTE_CREATED ? note : NULL;
}

/* The creation action ID identifies the note. Its current revision is a journal position. */
static qboolean index_note_change(unsigned int position)
{
    const admin_action_t *action = &actions[position - 1], *note;
    unsigned int index;
    if (!is_note_action(action->kind))
        return qtrue;
    if (!action->playerid && !action->steamid)
        return qfalse;
    if (action->kind == NOTE_CREATED) {
        current_note_revision[position - 1] = position;
        return qtrue;
    }
    note = find_note(action->reference);
    if (!note || note >= action || note->playerid != action->playerid || note->steamid != action->steamid)
        return qfalse;
    index = (unsigned int)(note - actions);
    if (!current_note_revision[index] || current_note_revision[index] != action->expires)
        return qfalse;
    current_note_revision[index] = action->kind == NOTE_DELETED ? 0 : position;
    return qtrue;
}

static const admin_action_t *active_mute(uint64_t playerid, uint64_t steamid, uint64_t now)
{
    unsigned int position;
    if (!playerid && !steamid)
        return NULL;
    for (position = latest_mute_change; position; position = previous_mute_change[position - 1]) {
        const admin_action_t *action = &actions[position - 1];
        if (same_player(action, playerid, steamid))
            return action->kind == MUTE && action->expires > now ? action : NULL;
    }
    return NULL;
}

static unsigned int active_warnings(uint64_t playerid, uint64_t steamid, uint64_t now, uint64_t *last)
{
    unsigned int i, count = 0;
    *last = 0;
    for (i = action_count; i > 0; --i) {
        const admin_action_t *a = &actions[i - 1];
        if (!same_player(a, playerid, steamid))
            continue;
        if (a->kind == WARN_CLEAR)
            break;
        if (a->kind == WARNING_ACTION && a->expires > now) {
            if (!count)
                *last = a->created;
            ++count;
        }
    }
    return count;
}

qboolean Uptown_Admin_IsBanned(uint64_t playerid, uint64_t steamid)
{
    const admin_action_t *a;
    if (journal == INVALID_HANDLE_VALUE || (!playerid && !steamid))
        return qfalse;
    a = latest_ban(playerid, steamid);
    return a && ban_expires(a) > (uint64_t)time(NULL);
}

void Uptown_Admin_NewSession(int slot)
{
    if (slot < 0 || slot >= MAX_CLIENTS)
        return;
    sessions[slot][0] = '\0';
    last_public_command[slot] = 0;
    next_mute_notice[slot] = 0;
    if (journal != INVALID_HANDLE_VALUE)
        make_id(sessions[slot]);
}

static client_t *live_player(unsigned int slot)
{
    client_t *client;
    if (slot >= MAX_CLIENTS || slot >= (unsigned int)sv_maxclients->integer || !sessions[slot][0])
        return NULL;
    client = &svs.clients[slot];
    return client->state == CS_ACTIVE && (client->playerid || client->steamid) ? client : NULL;
}

static qboolean append_action(const admin_action_t *action)
{
    DWORD written = 0;
    if (!writable || action_count == MAX_ACTIONS)
        return qfalse;
    if (!WriteFile(journal, action, sizeof(*action), &written, NULL) || written != sizeof(*action)) {
        writable = qfalse;
        Com_Printf(CON_CHANNEL_SERVER, "Uptown admin journal write failed. Mutations disabled.\n");
        return qfalse;
    }
    actions[action_count++] = *action;
    index_mute_change(action_count);
    if (!index_note_change(action_count))
        Com_Error(ERR_FATAL, "Invalid staff note update in Uptown moderation journal");
    return qtrue;
}

/* Store rank changes in the existing journal record format. */
static qboolean decode_rank_action(const admin_action_t *a, uptown_rank_change_t *change)
{
    const char *separator;
    size_t id_length;
    memset(change, 0, sizeof(*change));
    change->op = (uptown_rank_op_t)(a->kind - RANK_CREATED);
    change->steamid = a->steamid;
    change->expected_revision = a->expires;

    if (a->source != GRPC || !a->actor || strcmp(a->reference, a->id))
        return qfalse;
    if (a->kind == RANK_REVOKED)
        return qtrue;
    if (a->kind != RANK_CREATED && a->kind != RANK_UPDATED) {
        if (strlen(a->reason) >= sizeof(change->rank.id))
            return qfalse;
        Q_strncpyz(change->rank.id, a->reason, sizeof(change->rank.id));
        return qtrue;
    }

    separator = strchr(a->reason, ' ');
    if (!separator || separator[1] < '0' || separator[1] > '9' || separator[2] != ' ')
        return qfalse;
    id_length = separator - a->reason;
    if (id_length >= sizeof(change->rank.id) || strlen(separator + 3) >= sizeof(change->rank.name))
        return qfalse;
    memcpy(change->rank.id, a->reason, id_length);
    Q_strncpyz(change->rank.name, separator + 3, sizeof(change->rank.name));
    change->rank.color = separator[1] - '0';
    change->rank.power = a->minutes;
    change->rank.permissions = a->slot;
    return qtrue;
}

static void reply(int slot, const char *format, ...)
{
    char message[228];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    message[sizeof(message) - 1] = '\0';
    Uptown_Chat_Private(slot, message);
}

void Uptown_Admin_ReportGold(const char *id, int state)
{
    const admin_action_t *action = find_action(id);
    unsigned int index;
    if (!action || action->kind != GOLD_GRANT || state < GOLD_COMMITTED || state > GOLD_UNCONFIRMED)
        return;
    index = (unsigned int)(action - actions);
    if (gold_states[index] != GOLD_PENDING)
        return;
    gold_states[index] = (byte)state;
    if (action->source == CHAT) {
        gold_notices[index] = 1;
        gold_notice_pending = qtrue;
    }
}

static void gold_frame(void)
{
    unsigned int index, slot;
    if (gold_snapshot_bit != svs.snapFlagServerBit) {
        gold_snapshot_bit = svs.snapFlagServerBit;
        for (index = 0; index < action_count; ++index)
            if (gold_states[index] == GOLD_PENDING)
                gold_states[index] = GOLD_UNKNOWN;
    }
    if (!gold_notice_pending)
        return;
    gold_notice_pending = qfalse;
    for (index = 0; index < action_count; ++index) {
        const admin_action_t *action = &actions[index];
        if (!gold_notices[index])
            continue;
        gold_notices[index] = 0;
        for (slot = 0; slot < MAX_CLIENTS && slot < (unsigned int)sv_maxclients->integer; ++slot) {
            const client_t *client = live_player(slot);
            if (!client || client->steamid != action->actor)
                continue;
            if (gold_states[index] == GOLD_COMMITTED)
                reply(slot, "Granted %u gold.", action->minutes);
            else if (gold_states[index] == GOLD_UNCONFIRMED)
                reply(slot, "The database did not confirm the gold grant. Check the player's wallet before trying again.");
            else
                reply(slot, "Gold grant rejected. Check that the player's saved wallet is ready and below its limit.");
            break;
        }
    }
}

static void submit_gold(const admin_action_t *action)
{
    char request_text[64];
    snprintf(request_text, sizeof(request_text), "%s %u %u", action->id, action->slot, action->minutes);
    gold_states[action - actions] = GOLD_PENDING;
    gold_snapshot_bit = svs.snapFlagServerBit;
    Cvar_SetStringByName(GOLD_REQUEST, request_text);
    if (!Scr_ScriptCommand(-1, "uptown_gold", request_text))
        Uptown_Admin_ReportGold(action->id, GOLD_REJECTED);
    Cvar_SetStringByName(GOLD_REQUEST, "");
}

static qboolean gold_wallet_available(void)
{
    return sv.gentities && script_CallBacks_new[SCR_CB_SCRIPTCOMMAND] &&
        !strcmp(Cvar_GetVariantString("dr_admin_gold_version"), "1");
}

static uint32_t action_permission(unsigned int kind, unsigned int minutes)
{
    switch (kind) {
        case KICK: return UPTOWN_PERM_KICK;
        case WARNING_ACTION: return UPTOWN_PERM_WARN;
        case WARN_CLEAR: return UPTOWN_PERM_CLEAR_WARNINGS;
        case TEMPBAN: return UPTOWN_PERM_TEMPBAN | (minutes > 180 ? UPTOWN_PERM_LONG_TEMPBAN : 0);
        case PERMBAN: return UPTOWN_PERM_PERMBAN;
        case UNBAN: return UPTOWN_PERM_UNBAN;
        case RULES_CHANGED: return UPTOWN_PERM_RULES;
        case ANNOUNCED: return UPTOWN_PERM_ANNOUNCE;
        case PLAYER_MESSAGE: return UPTOWN_PERM_TELL;
        case GOLD_GRANT: return UPTOWN_PERM_GRANT_GOLD;
        case MUTE:
        case UNMUTE: return UPTOWN_PERM_MUTE;
        case NOTE_CREATED: return UPTOWN_PERM_NOTES;
        case MAP_TRANSITION:
        case ROTATION_CHANGED:
        case NEXT_MAP_SET: return UPTOWN_PERM_MAPS;
        default: return UPTOWN_PERM_ALL;
    }
}

static const char *apply_action(admin_action_t *value, const admin_action_t **result)
{
    int power = Uptown_Ranks_Power(value->actor);
    client_t *target = NULL;
    const admin_action_t *previous;
    uint64_t now = (uint64_t)time(NULL), last_warning;

    if (!Uptown_Ranks_Can(value->actor, action_permission(value->kind, value->minutes)))
        return "permission";
    if (!hex_id(value->id) || !valid_action_text(value->kind, value->reason))
        return "invalid";
    if (value->kind == TEMPBAN && (!value->minutes || value->minutes > 10080))
        return "invalid";
    if (value->kind == MUTE && (!value->minutes || value->minutes > MAX_MUTE_MINUTES))
        return "invalid";
    if (value->kind == GOLD_GRANT && (!value->minutes || value->minutes > MAX_GOLD_GRANT))
        return "invalid";

    previous = find_action(value->id);
    if (previous) {
        if (previous->actor != value->actor || previous->kind != value->kind ||
            previous->source != value->source || previous->slot != value->slot ||
            (previous->kind != WARNING_ACTION && previous->minutes != value->minutes) ||
            strcmp(previous->reference, value->reference) || strcmp(previous->reason, value->reason))
            return "conflict";
        *result = previous;
        return NULL;
    }

    if (value->kind == UNBAN || value->kind == UNMUTE) {
        const admin_action_t *active;
        previous = find_action(value->reference);
        if (!previous || (value->kind == UNMUTE ? previous->kind != MUTE : !ban_expires(previous)))
            return "not_found";
        active = value->kind == UNMUTE ? active_mute(previous->playerid, previous->steamid, now) :
            latest_ban(previous->playerid, previous->steamid);
        if (active != previous || (value->kind == UNBAN && ban_expires(previous) <= now))
            return "stale";
        if (power <= Uptown_Ranks_Power(previous->steamid))
            return "permission";
        value->steamid = previous->steamid;
        value->playerid = previous->playerid;
    } else if (value->kind == MAP_TRANSITION || value->kind == ROTATION_CHANGED || value->kind == NEXT_MAP_SET) {
        if (!Uptown_Control_Available())
            return "unavailable";
        if (Uptown_Control_Busy())
            return "busy";
        if (value->kind == ROTATION_CHANGED && !Uptown_Control_ValidateRotation(value->reason))
            return "invalid_rotation";
        if ((value->kind == NEXT_MAP_SET || (value->kind == MAP_TRANSITION && value->minutes == UPTOWN_CHANGE_MAP)) &&
            !Uptown_Control_MapAvailable(value->reason))
            return "unknown_map";
        if (value->kind == NEXT_MAP_SET && !Uptown_Control_CanSetNextMap(value->reason))
            return "invalid_rotation";
    } else if (value->kind != RULES_CHANGED && value->kind != ANNOUNCED) {
        target = live_player(value->slot);
        if (!target || strcmp(sessions[value->slot], value->reference))
            return "stale";
        if (value->kind != PLAYER_MESSAGE && value->kind != GOLD_GRANT && value->kind != NOTE_CREATED &&
            (value->actor == target->steamid || power <= Uptown_Ranks_Power(target->steamid)))
            return "permission";
        value->steamid = target->steamid;
        value->playerid = target->playerid;
        if (value->kind == GOLD_GRANT && !gold_wallet_available())
            return "gold_unavailable";
        if ((value->kind == TEMPBAN || value->kind == PERMBAN) &&
            Uptown_Admin_IsBanned(value->playerid, value->steamid))
            return "conflict";
        if (value->kind == MUTE && active_mute(value->playerid, value->steamid, now))
            return "already_muted";

        if (value->kind == WARNING_ACTION || value->kind == WARN_CLEAR) {
            unsigned int count = active_warnings(value->playerid, value->steamid, now, &last_warning);
            if (value->kind == WARN_CLEAR && !count)
                return "not_found";
            if (value->kind == WARNING_ACTION) {
                if (count && (now < last_warning || now - last_warning < WARNING_COOLDOWN))
                    return "cooldown";
                // One record commits both the warning and any resulting ban.
                if (count + 1 >= WARNING_LIMIT)
                    value->minutes = ESCALATION_MINUTES;
                value->expires = now + WARNING_LIFETIME;
            }
        }
    }
    value->version = JOURNAL_VERSION;
    value->created = now;
    if (value->kind == TEMPBAN || value->kind == MUTE)
        value->expires = now + value->minutes * 60u;
    if (!append_action(value))
        return "storage";

    if (value->kind == MAP_TRANSITION)
        Uptown_Control_Queue(value->id, value->minutes, value->reason);
    else if (value->kind == ROTATION_CHANGED)
        Uptown_Control_SetRotation(value->reason);
    else if (value->kind == NEXT_MAP_SET)
        Uptown_Control_SetNextMap(value->reason);
    else if (value->kind == GOLD_GRANT)
        submit_gold(&actions[action_count - 1]);
    else if (value->kind == ANNOUNCED) {
        Uptown_Chat_Announce(value->reason);
        Uptown_Admin_RecordChat(MAX_CLIENTS, "Staff", value->reason);
    } else if (target) {
        if (value->kind == PLAYER_MESSAGE)
            reply(value->slot, "%s", value->reason);
        else if (value->kind == MUTE)
            reply(value->slot, "Your chat is muted for %u minutes. %s", value->minutes, value->reason);
        else if (value->kind == WARNING_ACTION && value->minutes)
            SV_DropClientNoNotify(target, "Temporarily banned for repeated warnings");
        else if (value->kind == WARNING_ACTION)
            reply(value->slot, "Staff warning: %s", value->reason);
        else if (value->kind == TEMPBAN)
            SV_DropClientNoNotify(target, "Temporarily banned by Uptown staff");
        else if (value->kind == PERMBAN)
            SV_DropClientNoNotify(target, "Permanently banned by Uptown staff");
        else if (value->kind == KICK)
            SV_DropClientNoNotify(target, "Kicked by Uptown staff");
    }
    *result = &actions[action_count - 1];
    return NULL;
}

static char *next_word(char **cursor)
{
    char *start;
    while (**cursor == ' ')
        ++*cursor;
    if (**cursor == '"') {
        start = ++*cursor;
        while (**cursor && **cursor != '"')
            ++*cursor;
        if (**cursor != '"' || ((*cursor)[1] && (*cursor)[1] != ' '))
            return NULL;
        *(*cursor)++ = '\0';
        return start;
    }
    start = *cursor;
    while (**cursor && **cursor != ' ')
        ++*cursor;
    if (**cursor)
        *(*cursor)++ = '\0';
    return start;
}

static qboolean parse_duration(char *value, uint32_t *minutes)
{
    uint64_t number;
    unsigned int factor = 1;
    size_t length = value ? strlen(value) : 0;
    if (!length)
        return qfalse;
    switch (value[length - 1]) {
    case 'm': case 'M': value[--length] = '\0'; break;
    case 'h': case 'H': value[--length] = '\0'; factor = 60; break;
    case 'd': case 'D': value[--length] = '\0'; factor = 1440; break;
    default: break;
    }
    if (!length || !decimal(value, &number) || !number || number > 10080 / factor)
        return qfalse;
    *minutes = (uint32_t)(number * factor);
    return qtrue;
}

static void wire_text(char *out, size_t size, const char *text)
{
    size_t i;
    Q_strncpyz(out, text, size);
    for (i = 0; out[i]; ++i)
        if ((unsigned char)out[i] < 32 || out[i] == '|' || out[i] == 127)
            out[i] = ' ';
}

void Uptown_Admin_RecordChat(int slot, const char *name, const char *text)
{
    chat_event_t *event;
    if (listener == INVALID_SOCKET)
        return;
    while (*text == 0x14 || *text == 0x15)
        ++text;
    if (!*text)
        return;
    event = &chat_events[chat_sequence++ % MAX_CHAT_EVENTS];
    event->slot = slot;
    event->created = (uint64_t)time(NULL);
    wire_text(event->name, sizeof(event->name), name);
    wire_text(event->message, sizeof(event->message), text);
    Q_CleanStr(event->message);
}

static unsigned int resolve_players(const char *query, unsigned int *slots)
{
    uint64_t number;
    char cleaned_query[64];
    unsigned int slot, count = 0;
    qboolean has_exact = qfalse;
    if (*query == '#' && decimal(query + 1, &number)) {
        if (number >= MAX_CLIENTS || !live_player((unsigned int)number))
            return 0;
        slots[0] = (unsigned int)number;
        return 1;
    }
    Q_strncpyz(cleaned_query, query, sizeof(cleaned_query));
    Q_CleanStr(cleaned_query);
    if (!cleaned_query[0])
        return 0;
    for (slot = 0; slot < MAX_CLIENTS && slot < (unsigned int)sv_maxclients->integer; ++slot) {
        client_t *client = live_player(slot);
        char name[64];
        if (!client)
            continue;
        Q_strncpyz(name, client->name, sizeof(name));
        Q_CleanStr(name);
        if (!Q_stricmp(name, cleaned_query)) {
            if (!has_exact)
                count = 0;
            has_exact = qtrue;
            slots[count++] = slot;
        } else if (!has_exact && Q_stristr(name, cleaned_query))
            slots[count++] = slot;
    }
    return count;
}

static int find_target(int issuer, const char *query)
{
    unsigned int slots[MAX_CLIENTS], i, count = resolve_players(query, slots);
    if (count == 1)
        return (int)slots[0];
    if (!count) {
        reply(issuer, "No active player matched that name or slot.");
        return -1;
    }
    reply(issuer, "%u players match. Retry using a #slot.", count);
    for (i = 0; i < count && i < 4; ++i)
        reply(issuer, "#%u %s", slots[i], svs.clients[slots[i]].name);
    return -1;
}

static qboolean decode_player_query(const char *input, char *query, size_t size)
{
    static const char digits[] = "0123456789abcdef";
    size_t i, length = strlen(input);
    if (!length || length % 2 || length / 2 >= size)
        return qfalse;
    for (i = 0; i < length; i += 2) {
        const char *high = strchr(digits, input[i]), *low = strchr(digits, input[i + 1]);
        unsigned char value;
        if (!high || !low)
            return qfalse;
        value = (unsigned char)((high - digits) * 16 + low - digits);
        if (value < 32 || value == 127)
            return qfalse;
        query[i / 2] = (char)value;
    }
    query[length / 2] = '\0';
    return qtrue;
}

typedef struct {
    const char *name, *alias, *usage;
    unsigned int kind;
} admin_chat_command_t;

static const admin_chat_command_t admin_commands[] = {
    {"kick", "k", "!kick #slot reason", KICK},
    {"tempban", "tb", "!tb #slot duration (30m, 2h, 1d) reason", TEMPBAN},
    {"permban", "ban", "!permban #slot reason", PERMBAN},
    {"unban", NULL, "!unban ban-id reason", UNBAN},
    {"warn", "w", "!warn #slot reason", WARNING_ACTION},
    {"warnclear", "wc", "!warnclear #slot reason", WARN_CLEAR},
    {"announce", "say", "!announce message", ANNOUNCED},
    {"tell", "pm", "!tell #slot message", PLAYER_MESSAGE},
    {"givegold", NULL, "!givegold player-name-or-#slot amount [reason]", GOLD_GRANT},
    {"mute", NULL, "!mute player-name-or-#slot duration reason", MUTE},
    {"unmute", NULL, "!unmute player-name, #slot or mute ID followed by a reason", UNMUTE},
    {"note", NULL, "!note player-name-or-#slot text", NOTE_CREATED},
};

static const char *transition_description(unsigned int kind)
{
    switch (kind) {
    case UPTOWN_ROTATE_MAP: return "Advance map rotation";
    case UPTOWN_RESTART_MAP: return "Restart map";
    case UPTOWN_RESTART_ROUND: return "Fast restart";
    default: return NULL;
    }
}

static qboolean server_chat_command(int slot, uint64_t actor, const char *command, char **cursor)
{
    admin_action_t value = {0};
    const admin_action_t *result;
    const char *description, *error;
    value.kind = MAP_TRANSITION;
    if (!Q_stricmp(command, "setnextmap"))
        value.kind = NEXT_MAP_SET;
    else if (!Q_stricmp(command, "map"))
        value.minutes = UPTOWN_CHANGE_MAP;
    else if (!Q_stricmp(command, "maprotate"))
        value.minutes = UPTOWN_ROTATE_MAP;
    else if (!Q_stricmp(command, "restartmap") || !Q_stricmp(command, "maprestart"))
        value.minutes = UPTOWN_RESTART_MAP;
    else if (!Q_stricmp(command, "fastrestart"))
        value.minutes = UPTOWN_RESTART_ROUND;
    else
        return qfalse;

    if (!Uptown_Ranks_Can(actor, action_permission(value.kind, value.minutes))) {
        reply(slot, "Uptown moderation permission required.");
        return qtrue;
    }
    if (value.kind == NEXT_MAP_SET || value.minutes == UPTOWN_CHANGE_MAP) {
        description = next_word(cursor);
        if (!description || !Uptown_Control_MapName(description)) {
            reply(slot, value.kind == NEXT_MAP_SET ? "Usage: !setnextmap mp_map_name" : "Usage: !map mp_map_name");
            return qtrue;
        }
    } else {
        description = transition_description(value.minutes);
    }
    if (!make_id(value.id)) {
        reply(slot, "Uptown moderation unavailable.");
        return qtrue;
    }
    value.actor = actor;
    value.source = CHAT;
    Q_strncpyz(value.reason, description, sizeof(value.reason));
    Q_strncpyz(value.reference, value.id, sizeof(value.reference));
    error = apply_action(&value, &result);
    if (!error && value.kind == NEXT_MAP_SET)
        reply(slot, "Next map set to %s.", result->reason);
    else if (!error)
        reply(slot, "Transition queued. ID: %s", result->id);
    else if (!strcmp(error, "unknown_map"))
        reply(slot, "That map is not installed.");
    else if (!strcmp(error, "busy"))
        reply(slot, "A transition is already running.");
    else
        reply(slot, "Could not queue the transition.");
    return qtrue;
}

static void staff_list(int slot)
{
    char list[180] = "";
    size_t used = 0;
    unsigned int i;
    for (i = 0; i < (unsigned int)sv_maxclients->integer; ++i) {
        client_t *cl = live_player(i);
        char name[64];
        if (!cl || cl->undercover || !Uptown_Ranks_Can(cl->steamid, UPTOWN_PERM_VIEW))
            continue;
        Q_strncpyz(name, cl->name, sizeof(name));
        Q_CleanStr(name);
        if (!name[0])
            continue;
        if (used + strlen(name) + 8 >= sizeof(list)) {
            snprintf(list + used, sizeof(list) - used, ", ...");
            break;
        }
        used += snprintf(list + used, sizeof(list) - used, "%s%s", used ? ", " : "", name);
    }
    reply(slot, "Staff online: %s", used ? list : "none");
}

static void player_list(int issuer, char **cursor)
{
    enum { PLAYERS_PER_PAGE = 5 };
    unsigned int slots[MAX_CLIENTS], count = 0, pages, first, i;
    uint64_t page = 1;
    const char *word = next_word(cursor);
    if (!word || (*word && (!decimal(word, &page) || !page))) {
        reply(issuer, "Usage: !players [page]");
        return;
    }
    for (i = 0; i < MAX_CLIENTS && i < (unsigned int)sv_maxclients->integer; ++i)
        if (svs.clients[i].state == CS_ACTIVE)
            slots[count++] = i;
    if (!count) {
        reply(issuer, "No online players.");
        return;
    }
    pages = (count + PLAYERS_PER_PAGE - 1) / PLAYERS_PER_PAGE;
    if (page > pages) {
        reply(issuer, "Player list pages: 1-%u.", pages);
        return;
    }
    first = ((unsigned int)page - 1) * PLAYERS_PER_PAGE;
    reply(issuer, "Online players: %u | Page %u/%u", count, (unsigned int)page, pages);
    for (i = first; i < count && i < first + PLAYERS_PER_PAGE; ++i)
        reply(issuer, "#%u %s", slots[i], svs.clients[slots[i]].name);
}

static void recent_bans(int slot)
{
    unsigned int i, count = 0;
    uint64_t now = (uint64_t)time(NULL);
    unsigned int oldest = action_count > MAX_HISTORY ? action_count - MAX_HISTORY : 0;
    for (i = action_count; i > oldest && count < 5; --i) {
        const admin_action_t *a = &actions[i - 1];
        if (ban_expires(a) <= now || latest_ban(a->playerid, a->steamid) != a)
            continue;
        reply(slot, "Ban %s [player %" PRIu64 "]: %s", a->id, a->steamid ? a->steamid : a->playerid, a->reason);
        ++count;
    }
    if (!count)
        reply(slot, "No active bans in recent moderation history.");
}

static void recent_mutes(int slot)
{
    unsigned int position, count = 0;
    uint64_t now = (uint64_t)time(NULL);
    for (position = latest_mute_change; position && count < 5; position = previous_mute_change[position - 1]) {
        const admin_action_t *action = &actions[position - 1];
        if (action->kind != MUTE || action->expires <= now ||
            active_mute(action->playerid, action->steamid, now) != action)
            continue;
        reply(slot, "Mute %s [player %" PRIu64 "]: %s", action->id,
              action->steamid ? action->steamid : action->playerid, action->reason);
        ++count;
    }
    if (!count)
        reply(slot, "No active chat mutes.");
}

static const char *current_rules(void)
{
    const char *configured;
    unsigned int i;
    for (i = action_count; i > 0; --i) {
        const admin_action_t *a = &actions[i - 1];
        if (a->kind != RULES_CHANGED)
            continue;
        if (a->reason[0])
            return a->reason;
        break;
    }
    configured = Cvar_GetVariantString("dr_admin_rules");
    return configured && *configured ? configured : "Respect other players. No cheating, exploits or chat spam.";
}

static void show_help(int slot, uint64_t actor)
{
    static const struct {
        uint32_t permission;
        const char *commands;
    } help[] = {
        { UPTOWN_PERM_VIEW, "!warns, !recentbans, !mutes" },
        { UPTOWN_PERM_WARN, "!warn" },
        { UPTOWN_PERM_KICK, "!kick" },
        { UPTOWN_PERM_TELL, "!tell" },
        { UPTOWN_PERM_ANNOUNCE, "!announce" },
        { UPTOWN_PERM_CLEAR_WARNINGS, "!warnclear" },
        { UPTOWN_PERM_TEMPBAN, "!tb" },
        { UPTOWN_PERM_PERMBAN, "!permban" },
        { UPTOWN_PERM_UNBAN, "!unban" },
        { UPTOWN_PERM_GRANT_GOLD, "!givegold" },
        { UPTOWN_PERM_MUTE, "!mute, !unmute" },
        { UPTOWN_PERM_NOTES, "!note, !notes" },
        { UPTOWN_PERM_MAPS, "!map, !setnextmap, !maprotate, !restartmap, !fastrestart" }
    };
    char line[64] = "";
    unsigned int i;
    uint32_t permissions = Uptown_Ranks_Permissions(actor);

    reply(slot, "Commands: !help, !rules, !admins, !nextmap, !players");
    for (i = 0; i < sizeof(help) / sizeof(help[0]); ++i) {
        if (!(permissions & help[i].permission))
            continue;
        if (strlen(line) + strlen(help[i].commands) + 2 >= sizeof(line)) {
            reply(slot, "%s", line);
            line[0] = '\0';
        }
        snprintf(line + strlen(line), sizeof(line) - strlen(line), "%s%s", *line ? ", " : "", help[i].commands);
    }
    if (*line)
        reply(slot, "%s", line);
}

static qboolean read_command(int slot, uint64_t actor, const char *command, char **cursor)
{
    unsigned int warnings;
    uint64_t last;
    client_t *target;
    int target_slot;
    const char *query;
    if (!Q_stricmp(command, "help") || !Q_stricmp(command, "rules") || !Q_stricmp(command, "admins") ||
        !Q_stricmp(command, "nextmap") || !Q_stricmp(command, "players") || !Q_stricmp(command, "list")) {
        DWORD now = GetTickCount();
        if (last_public_command[slot] && now - last_public_command[slot] < 1000)
            return qtrue;
        last_public_command[slot] = now;
        if (!Q_stricmp(command, "players") || !Q_stricmp(command, "list")) {
            player_list(slot, cursor);
        } else if (!Q_stricmp(command, "admins")) {
            staff_list(slot);
        } else if (!Q_stricmp(command, "rules")) {
            reply(slot, "%s", current_rules());
        } else if (!Q_stricmp(command, "nextmap")) {
            char name[MAX_QPATH];
            Uptown_Control_NextMap(name, sizeof(name));
            if (name[0])
                reply(slot, "Next in rotation: %s", name);
            else
                reply(slot, "No next map is currently selected in the rotation.");
        } else {
            show_help(slot, actor);
        }
        return qtrue;
    }

    if (!Q_stricmp(command, "notes")) {
        unsigned int i, count = 0;
        if (!Uptown_Ranks_Can(actor, UPTOWN_PERM_NOTES)) {
            reply(slot, "Staff note permission required.");
            return qtrue;
        }
        query = next_word(cursor);
        if (!query || !*query) {
            reply(slot, "Usage: !notes player-name-or-#slot");
            return qtrue;
        }
        target_slot = find_target(slot, query);
        if (target_slot < 0)
            return qtrue;
        target = &svs.clients[target_slot];
        for (i = action_count; i > 0 && count < 5; --i) {
            unsigned int revision = current_note_revision[i - 1];
            if (!revision || !same_player(&actions[i - 1], target->playerid, target->steamid))
                continue;
            reply(slot, "%s", actions[revision - 1].reason);
            ++count;
        }
        if (!count)
            reply(slot, "No staff notes for this player.");
        return qtrue;
    }

    if (Q_stricmp(command, "warns") && Q_stricmp(command, "recentbans") && Q_stricmp(command, "mutes"))
        return qfalse;
    if (!Uptown_Ranks_Can(actor, UPTOWN_PERM_VIEW)) {
        reply(slot, "Uptown moderation permission required.");
        return qtrue;
    }
    if (!Q_stricmp(command, "recentbans")) {
        recent_bans(slot);
        return qtrue;
    }
    if (!Q_stricmp(command, "mutes")) {
        recent_mutes(slot);
        return qtrue;
    }
    query = next_word(cursor);
    if (!query || !*query) {
        reply(slot, "Usage: !warns player-name-or-#slot");
        return qtrue;
    }
    target_slot = find_target(slot, query);
    if (target_slot < 0)
        return qtrue;
    target = &svs.clients[target_slot];
    warnings = active_warnings(target->playerid, target->steamid, (uint64_t)time(NULL), &last);
    reply(slot, "%s has %u active warnings. Escalation starts at %u.", target->name, warnings, WARNING_LIMIT);
    return qtrue;
}

static qboolean chat_command(int slot, const char *text)
{
    char input[256], *command, *cursor, *query;
    int target;
    unsigned int i;
    admin_action_t value = { 0 };
    const admin_action_t *result;
    const admin_chat_command_t *matched = NULL;
    const char *error;

    if (journal == INVALID_HANDLE_VALUE || *text != '!' || slot < 0 || slot >= MAX_CLIENTS)
        return qfalse;
    Q_strncpyz(input, text + 1, sizeof(input));
    cursor = input;
    command = next_word(&cursor);
    if (!command)
        return qfalse;
    value.actor = svs.clients[slot].steamid;
    if (read_command(slot, value.actor, command, &cursor))
        return qtrue;
    if (server_chat_command(slot, value.actor, command, &cursor))
        return qtrue;
    for (i = 0; i < sizeof(admin_commands) / sizeof(admin_commands[0]); ++i) {
        const admin_chat_command_t *entry = &admin_commands[i];
        if (!Q_stricmp(command, entry->name) || (entry->alias && !Q_stricmp(command, entry->alias))) {
            matched = entry;
            break;
        }
    }
    if (!matched)
        return qfalse;
    value.kind = matched->kind;
    if (!Uptown_Ranks_Can(value.actor, action_permission(value.kind, 0))) {
        reply(slot, "Uptown moderation permission required.");
        return qtrue;
    }

    query = NULL;
    if (value.kind != ANNOUNCED) {
        query = next_word(&cursor);
        if (!query || !*query)
            goto usage;
    }
    if ((value.kind == TEMPBAN || value.kind == MUTE) && !parse_duration(next_word(&cursor), &value.minutes))
        goto usage;
    if (value.kind == GOLD_GRANT) {
        const char *amount = next_word(&cursor);
        uint64_t gold;
        if (!amount || !decimal(amount, &gold) || !gold || gold > MAX_GOLD_GRANT)
            goto usage;
        value.minutes = (uint32_t)gold;
    }
    while (*cursor == ' ')
        ++cursor;
    if (value.kind == GOLD_GRANT && !*cursor)
        cursor = "Staff gold grant";
    if (!valid_reason(cursor))
        goto usage;

    if (value.kind == UNBAN || (value.kind == UNMUTE && hex_id(query))) {
        if (!hex_id(query))
            goto usage;
        Q_strncpyz(value.reference, query, sizeof(value.reference));
    } else if (value.kind != ANNOUNCED) {
        target = find_target(slot, query);
        if (target < 0)
            return qtrue;
        if (value.kind == UNMUTE) {
            const client_t *client = &svs.clients[target];
            const admin_action_t *mute = active_mute(client->playerid, client->steamid, (uint64_t)time(NULL));
            if (!mute) {
                reply(slot, "That player has no active chat mute.");
                return qtrue;
            }
            Q_strncpyz(value.reference, mute->id, sizeof(value.reference));
        } else {
            value.slot = (uint32_t)target;
            Q_strncpyz(value.reference, sessions[target], sizeof(value.reference));
        }
    }
    if (!make_id(value.id)) {
        reply(slot, "Uptown moderation unavailable.");
        return qtrue;
    }
    if (value.kind == ANNOUNCED)
        Q_strncpyz(value.reference, value.id, sizeof(value.reference));

    value.source = CHAT;
    Q_strncpyz(value.reason, cursor, sizeof(value.reason));
    error = apply_action(&value, &result);
    if (!error) {
        if (value.kind == GOLD_GRANT)
            reply(slot, "Gold grant queued. ID %s", result->id);
        else if (value.kind == MUTE)
            reply(slot, "Chat muted for %u minutes. Mute ID %s", result->minutes, result->id);
        else if (value.kind == UNMUTE)
            reply(slot, "Chat mute lifted.");
        else if (value.kind == NOTE_CREATED)
            reply(slot, "Staff note saved.");
        else if (value.kind == WARNING_ACTION && result->minutes)
            reply(slot, "Warning recorded. %u-minute ban applied. Ban ID: %s", result->minutes, result->id);
        else if (ban_expires(result))
            reply(slot, "Ban applied. Ban ID: %s", result->id);
        else if (value.kind == KICK)
            reply(slot, "Kick applied.");
        else if (value.kind == WARNING_ACTION)
            reply(slot, "Warning recorded.");
        else if (value.kind == WARN_CLEAR)
            reply(slot, "Active warnings cleared.");
        else if (value.kind == ANNOUNCED || value.kind == PLAYER_MESSAGE)
            reply(slot, "Message sent.");
        else
            reply(slot, "Ban lifted.");
    } else if (!strcmp(error, "cooldown")) {
        reply(slot, "Wait %u seconds between warnings for the same player.", WARNING_COOLDOWN);
    } else if (!strcmp(error, "permission")) {
        reply(slot, "Uptown moderation permission denied.");
    } else if (!strcmp(error, "not_found")) {
        reply(slot, "No matching active warnings or ban.");
    } else if (!strcmp(error, "gold_unavailable")) {
        reply(slot, "Gold grants require the updated saved-wallet script.");
    } else if (!strcmp(error, "already_muted")) {
        reply(slot, "That player already has an active chat mute.");
    } else if (!strcmp(error, "stale")) {
        reply(slot, "That player connection or moderation penalty is no longer active.");
    } else if (!strcmp(error, "conflict")) {
        reply(slot, "A conflicting moderation action already exists.");
    } else {
        reply(slot, "Uptown moderation action failed.");
    }
    return qtrue;

usage:
    reply(slot, "Usage: %s", matched->usage);
    return qtrue;
}

qboolean Uptown_Admin_Chat(int slot, const char *text)
{
    const client_t *client;
    const admin_action_t *mute;
    uint64_t now;
    DWORD tick;

    if (chat_command(slot, text))
        return qtrue;
    if (journal == INVALID_HANDLE_VALUE || !*text || slot < 0 || slot >= MAX_CLIENTS)
        return qfalse;
    client = live_player((unsigned int)slot);
    if (!client)
        return qfalse;
    now = (uint64_t)time(NULL);
    mute = active_mute(client->playerid, client->steamid, now);
    if (!mute)
        return qfalse;
    tick = GetTickCount();
    if (!next_mute_notice[slot] || (int32_t)(tick - next_mute_notice[slot]) >= 0) {
        next_mute_notice[slot] = tick + 5000;
        reply(slot, "Chat is muted for another %" PRIu64 " minute(s).", (mute->expires - now + 59) / 60);
    }
    return qtrue;
}

static void output(const char *format, ...)
{
    va_list args;
    int n;
    va_start(args, format);
    n = vsnprintf(response + response_length, sizeof(response) - response_length, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(response) - response_length) {
        Q_strncpyz(response, "error|internal\n", sizeof(response));
        response_length = strlen(response);
        return;
    }
    response_length += (size_t)n;
}

static void output_action(const admin_action_t *a)
{
    output("action|%s|%s|%s|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|",
           a->id, kind_name(a->kind), a->source == CHAT ? "chat" : "grpc",
           a->actor, a->playerid, a->steamid, a->created,
           ((a->kind >= RANK_CREATED && a->kind <= RANK_REVOKED) || is_note_action(a->kind)) ?
           (uint64_t)0 : a->expires);
    if (a->kind == WARNING_ACTION && a->minutes)
        output("%" PRIu64 "|", ban_expires(a));
    if (a->kind == GOLD_GRANT)
        output("%u|%u|", a->minutes, (unsigned int)gold_states[a - actions]);
    if (a->kind == UNMUTE)
        output("%s|", a->reference);
    if (is_note_action(a->kind))
        output("%s|", a->kind == NOTE_CREATED ? a->id : a->reference);
    output("%s\n", a->reason);
}

static void output_player(unsigned int slot, const client_t *cl)
{
    const admin_action_t *mute = active_mute(cl->playerid, cl->steamid, (uint64_t)time(NULL));
    char name[64];
    wire_text(name, sizeof(name), cl->name);
    Q_CleanStr(name);
    output("player|%u|%s|%" PRIu64 "|%" PRIu64 "|%d|%d|%s|%" PRIu64 "\n", slot,
           live_player(slot) ? sessions[slot] : "",
           cl->playerid, cl->steamid, cl->ping, Uptown_Ranks_Power(cl->steamid), name,
           mute ? mute->expires : (uint64_t)0);
}

typedef enum { ALL_ACTIONS, ACTIVE_BANS, ACTIVE_MUTES } history_filter_t;

static void output_history(unsigned int before, uint64_t playerid, uint64_t steamid,
                           history_filter_t filter, qboolean legacy, qboolean show_notes)
{
    const admin_action_t *entries[MAX_HISTORY];
    unsigned int i = before ? before : action_count, count = 0, entry;
    unsigned int floor = !legacy && i > PAGE_SCAN ? i - PAGE_SCAN : 0;
    uint64_t now = (uint64_t)time(NULL);

    for (; i > floor && count < MAX_HISTORY; --i) {
        const admin_action_t *a = &actions[i - 1];
        if (!show_notes && is_note_action(a->kind))
            continue;
        if ((playerid || steamid) && !same_player(a, playerid, steamid))
            continue;
        if (filter == ACTIVE_BANS && (ban_expires(a) <= now || latest_ban(a->playerid, a->steamid) != a))
            continue;
        if (filter == ACTIVE_MUTES && (a->kind != MUTE || a->expires <= now ||
                                      active_mute(a->playerid, a->steamid, now) != a))
            continue;
        entries[count++] = a;
    }

    if (legacy)
        output("history\n");
    else
        output("%s|%u\n", filter == ACTIVE_BANS ? "bans" : filter == ACTIVE_MUTES ? "mutes" : "history", i);
    for (entry = 0; entry < count; ++entry)
        output_action(entries[entry]);
}

static qboolean authorized_token(const char *candidate)
{
    size_t i, len = strlen(bridge_token);
    unsigned int difference = 0;
    if (strlen(candidate) != len)
        return qfalse;
    for (i = 0; i < len; ++i)
        difference |= (unsigned char)candidate[i] ^ (unsigned char)bridge_token[i];
    return difference == 0;
}

static void output_rank(const uptown_rank_t *rank)
{
    uint32_t effective = rank->permissions == UPTOWN_INHERIT_PERMISSIONS ?
        Uptown_Ranks_DefaultPermissions(rank->power) : rank->permissions;
    output("rank|%s|%s|%u|%" PRIu32 "|%u|%u|%" PRIu32 "\n",
           rank->id, rank->name, rank->power, rank->permissions, rank->color, rank->revision, effective);
}

static void output_assignment(const uptown_rank_assignment_t *assignment)
{
    output("assignment|%" PRIu64 "|%s|%u\n",
           assignment->steamid, assignment->rank->id, assignment->revision);
}

static const char *mutate_rank(char **fields, unsigned int count, uint64_t actor)
{
    static const char *commands[] = { "rank_create", "rank_update", "rank_delete", "rank_assign", "rank_revoke" };
    static const unsigned int lengths[] = { 10, 10, 6, 6, 5 };
    admin_action_t action = { 0 };
    uptown_rank_change_t change;
    const admin_action_t *previous;
    const char *error;
    uint64_t power, permissions, color;
    unsigned int i;

    for (i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i)
        if (!strcmp(fields[1], commands[i]))
            break;
    if (i == sizeof(commands) / sizeof(commands[0]) || count != lengths[i] || !hex_id(fields[3]))
        return "invalid";
    action.kind = RANK_CREATED + i;
    action.actor = actor;
    action.source = GRPC;
    Q_strncpyz(action.id, fields[3], sizeof(action.id));
    Q_strncpyz(action.reference, fields[3], sizeof(action.reference));
    if (action.kind == RANK_CREATED || action.kind == RANK_UPDATED) {
        if (!Uptown_Ranks_ValidID(fields[4]) || strlen(fields[5]) >= UPTOWN_RANK_NAME_SIZE ||
            !decimal(fields[6], &power) || power > 99 ||
            !decimal(fields[7], &permissions) || permissions > UINT32_MAX ||
            !decimal(fields[8], &color) || color > 9 || !decimal(fields[9], &action.expires))
            return "invalid";
        action.minutes = (uint32_t)power;
        action.slot = (uint32_t)permissions;
        snprintf(action.reason, sizeof(action.reason), "%s %u %s", fields[4], (unsigned int)color, fields[5]);
    } else if (action.kind == RANK_DELETED) {
        if (!Uptown_Ranks_ValidID(fields[4]) || !decimal(fields[5], &action.expires))
            return "invalid";
        Q_strncpyz(action.reason, fields[4], sizeof(action.reason));
    } else {
        if (!decimal(fields[4], &action.steamid) || !action.steamid)
            return "invalid";
        if (action.kind == RANK_ASSIGNED) {
            if (!Uptown_Ranks_ValidID(fields[5]))
                return "invalid";
            Q_strncpyz(action.reason, fields[5], sizeof(action.reason));
        } else {
            Q_strncpyz(action.reason, "Rank assignment revoked", sizeof(action.reason));
        }
    }

    previous = find_action(action.id);
    if (previous) {
        if (previous->kind != action.kind || previous->actor != actor || previous->steamid != action.steamid ||
            previous->minutes != action.minutes || previous->slot != action.slot ||
            previous->expires != action.expires || strcmp(previous->reason, action.reason))
            return "conflict";
        output_action(previous);
        return NULL;
    }
    if (action.kind == RANK_ASSIGNED && Auth_GetClPowerBySteamID(action.steamid) >= 100)
        return "permission";
    if (!decode_rank_action(&action, &change))
        return "invalid";
    error = Uptown_Ranks_Validate(&change);
    if (error)
        return error;
    action.version = JOURNAL_VERSION;
    action.created = (uint64_t)time(NULL);
    if (!append_action(&action))
        return "storage";
    Uptown_Ranks_Apply(&change, action_count);
    output_action(&action);
    return NULL;
}

static const char *dispatch_rank(char **fields, unsigned int count, uint64_t actor)
{
    const uptown_rank_t *rank;
    const uptown_rank_assignment_t *assignment;
    uint64_t steamid, offset;
    unsigned int i, page_size = 0;
    const uptown_rank_assignment_t *page[64];

    if (Auth_GetClPowerBySteamID(actor) < 100)
        return "permission";
    if (count == 3 && !strcmp(fields[1], "rank_list")) {
        output("ranks\n");
        for (i = 0; i < UPTOWN_RANK_LIMIT; ++i)
            if ((rank = Uptown_Ranks_At(i)))
                output_rank(rank);
    } else if (count == 4 && !strcmp(fields[1], "rank_get")) {
        if (!Uptown_Ranks_ValidID(fields[3]))
            return "invalid";
        rank = Uptown_Ranks_Get(fields[3]);
        if (!rank)
            return "not_found";
        output_rank(rank);
    } else if (count == 4 && !strcmp(fields[1], "rank_assignment")) {
        if (!decimal(fields[3], &steamid) || !steamid)
            return "invalid";
        assignment = Uptown_Ranks_Assignment(steamid);
        if (!assignment)
            return "not_found";
        output_assignment(assignment);
    } else if (count == 5 && !strcmp(fields[1], "rank_assignments")) {
        if ((*fields[3] && !Uptown_Ranks_ValidID(fields[3])) ||
            !decimal(fields[4], &offset) || offset >= UPTOWN_ASSIGNMENT_LIMIT)
            return "invalid";
        for (i = (unsigned int)offset; i < UPTOWN_ASSIGNMENT_LIMIT; ++i) {
            assignment = Uptown_Ranks_AssignmentAt(i);
            if (!assignment || (*fields[3] && strcmp(assignment->rank->id, fields[3])))
                continue;
            if (page_size == sizeof(page) / sizeof(page[0]))
                break;
            page[page_size++] = assignment;
        }
        output("assignments|%u\n", i == UPTOWN_ASSIGNMENT_LIMIT ? 0 : i);
        for (i = 0; i < page_size; ++i)
            output_assignment(page[i]);
    } else {
        return mutate_rank(fields, count, actor);
    }
    return NULL;
}

static qboolean requires_view(const char *command)
{
    static const char *reads[] = {
        "rules", "rotation", "transition", "warnings", "status", "resolve_player",
        "events", "history", "bans", "mutes", "mute_status", "action"
    };
    unsigned int i;
    for (i = 0; i < sizeof(reads) / sizeof(reads[0]); ++i)
        if (!strcmp(command, reads[i]))
            return qtrue;
    return qfalse;
}

static void output_note(const admin_action_t *note, unsigned int revision)
{
    const admin_action_t *current = &actions[revision - 1];
    output("note|%s|%u|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|%" PRIu64 "|%s\n",
           note->id, revision, note->playerid, note->steamid, note->actor, current->actor,
           note->created, current->created, current->reason);
}

static const char *write_note(char **fields, unsigned int count, uint64_t actor)
{
    admin_action_t value = { 0 };
    const admin_action_t *previous, *note = NULL;
    if (count != 7 || !hex_id(fields[3]) || !valid_reason(fields[6]))
        return "invalid";
    value.actor = actor;
    value.source = GRPC;
    Q_strncpyz(value.id, fields[3], sizeof(value.id));
    Q_strncpyz(value.reason, fields[6], sizeof(value.reason));
    if (!strcmp(fields[1], "note_create")) {
        value.kind = NOTE_CREATED;
        if (!decimal(fields[4], &value.playerid) || !decimal(fields[5], &value.steamid) ||
            ((!value.playerid && !value.steamid) || (value.playerid && value.steamid)))
            return "invalid";
        Q_strncpyz(value.reference, value.id, sizeof(value.reference));
    } else if (!strcmp(fields[1], "note_update") || !strcmp(fields[1], "note_delete")) {
        value.kind = !strcmp(fields[1], "note_delete") ? NOTE_DELETED : NOTE_UPDATED;
        if (!hex_id(fields[4]) || !decimal(fields[5], &value.expires) || !value.expires)
            return "invalid";
        note = find_note(fields[4]);
        if (!note)
            return "not_found";
        value.playerid = note->playerid;
        value.steamid = note->steamid;
        Q_strncpyz(value.reference, note->id, sizeof(value.reference));
    } else {
        return "invalid";
    }
    previous = find_action(value.id);
    if (previous) {
        if (previous->kind != value.kind || previous->source != value.source || previous->actor != actor ||
            previous->playerid != value.playerid || previous->steamid != value.steamid ||
            previous->expires != value.expires || strcmp(previous->reference, value.reference) ||
            strcmp(previous->reason, value.reason))
            return "conflict";
        output_action(previous);
        return NULL;
    }
    if (note && current_note_revision[note - actions] != value.expires)
        return "note_revision";
    value.version = JOURNAL_VERSION;
    value.created = (uint64_t)time(NULL);
    if (!append_action(&value))
        return "storage";
    output_action(&actions[action_count - 1]);
    return NULL;
}

static const char *dispatch_note(char **fields, unsigned int count, uint64_t actor)
{
    if (!Uptown_Ranks_Can(actor, UPTOWN_PERM_NOTES))
        return "permission";
    if (count == 4 && !strcmp(fields[1], "note_get")) {
        const admin_action_t *note = hex_id(fields[3]) ? find_note(fields[3]) : NULL;
        if (!note || !current_note_revision[note - actions])
            return "not_found";
        output_note(note, current_note_revision[note - actions]);
    } else if (count == 6 && !strcmp(fields[1], "note_list")) {
        unsigned int indexes[MAX_HISTORY], size = 0, i, floor;
        uint64_t playerid, steamid, before;
        if (!decimal(fields[3], &playerid) || !decimal(fields[4], &steamid) ||
            !decimal(fields[5], &before) || before > action_count)
            return "invalid";
        i = before ? (unsigned int)before : action_count;
        floor = i > PAGE_SCAN ? i - PAGE_SCAN : 0;
        for (; i > floor && size < MAX_HISTORY; --i)
            if (current_note_revision[i - 1] && (!(playerid || steamid) ||
                                               same_player(&actions[i - 1], playerid, steamid)))
                indexes[size++] = i - 1;
        output("notes|%u\n", i);
        for (i = 0; i < size; ++i)
            output_note(&actions[indexes[i]], current_note_revision[indexes[i]]);
    } else {
        return write_note(fields, count, actor);
    }
    return NULL;
}

static void dispatch(void)
{
    char *fields[10], *cursor;
    unsigned int count = 1, i;
    uint64_t slot, minutes, before;
    const admin_action_t *result;
    const char *error, *action_text = NULL;
    admin_action_t value = { 0 };

    fields[0] = request;
    for (cursor = request; *cursor; ++cursor) {
        if (*cursor != '|')
            continue;
        if (count == sizeof(fields) / sizeof(fields[0]))
            goto invalid;
        *cursor = '\0';
        fields[count++] = cursor + 1;
    }

    if (count < 3 || !authorized_token(fields[0])) {
        output("error|auth\n");
        return;
    }
    if (!decimal(fields[2], &value.actor) || !value.actor)
        goto invalid;
    if (count == 3 && !strcmp(fields[1], "operator")) {
        const uptown_rank_assignment_t *assignment = Uptown_Ranks_Assignment(value.actor);
        int power = Uptown_Ranks_Power(value.actor);
        output("operator|%" PRIu64 "|%d|%" PRIu32 "|%s|%d\n", value.actor, power,
               Uptown_Ranks_Permissions(value.actor), assignment && power < 100 ? assignment->rank->id : "", power >= 100);
        return;
    }
    if (!strncmp(fields[1], "rank_", 5)) {
        error = dispatch_rank(fields, count, value.actor);
        if (error)
            output("error|%s\n", error);
        return;
    }
    if (!strncmp(fields[1], "note_", 5)) {
        error = dispatch_note(fields, count, value.actor);
        if (error)
            output("error|%s\n", error);
        return;
    }
    if (requires_view(fields[1]) && !Uptown_Ranks_Can(value.actor, UPTOWN_PERM_VIEW)) {
        output("error|permission\n");
        return;
    }

    if (count == 3 && !strcmp(fields[1], "rules")) {
        char rules[228];
        wire_text(rules, sizeof(rules), current_rules());
        output("rules|%s\n", rules);
        return;
    }

    if (count == 3 && !strcmp(fields[1], "rotation")) {
        char configured[CVAR_STRING_SIZE], remaining[CVAR_STRING_SIZE], next_map[MAX_QPATH];
        wire_text(configured, sizeof(configured), sv_mapRotation ? sv_mapRotation->string : "");
        wire_text(remaining, sizeof(remaining), sv_mapRotationCurrent ? sv_mapRotationCurrent->string : "");
        Uptown_Control_NextMap(next_map, sizeof(next_map));
        output("rotation|%s|%s|%d|%d|%s\n", configured, remaining, Uptown_Control_Available(),
               Uptown_Control_Busy(), next_map);
        return;
    }

    if (count == 4 && !strcmp(fields[1], "transition") && hex_id(fields[3])) {
        const admin_action_t *action = find_action(fields[3]);
        if (!action || action->kind != MAP_TRANSITION)
            output("error|not_found\n");
        else
            output("transition|%s|%u|%u\n", action->id, action->minutes, Uptown_Control_Status(action->id));
        return;
    }

    if (count == 5 && !strcmp(fields[1], "warnings")) {
        uint64_t last, now = (uint64_t)time(NULL);
        unsigned int active, delay = 0;
        if (!decimal(fields[3], &value.playerid) || !decimal(fields[4], &value.steamid) ||
            (!value.playerid && !value.steamid))
            goto invalid;
        active = active_warnings(value.playerid, value.steamid, now, &last);
        if (active && now <= last)
            delay = WARNING_COOLDOWN;
        else if (active && now - last < WARNING_COOLDOWN)
            delay = WARNING_COOLDOWN - (unsigned int)(now - last);
        output("warnings|%u|%u|%u|%u|%u\n", active, WARNING_LIMIT,
               WARNING_LIFETIME, delay, ESCALATION_MINUTES);
        return;
    }

    if (count == 5 && !strcmp(fields[1], "mute_status")) {
        const admin_action_t *mute;
        if (!decimal(fields[3], &value.playerid) || !decimal(fields[4], &value.steamid) ||
            (!value.playerid && !value.steamid))
            goto invalid;
        mute = active_mute(value.playerid, value.steamid, (uint64_t)time(NULL));
        output("mute_status\n");
        if (mute)
            output_action(mute);
        return;
    }

    if (count == 3 && !strcmp(fields[1], "status")) {
        char map[64], gametype[32];
        wire_text(map, sizeof(map), sv_mapname && sv_mapname->string ? sv_mapname->string : "");
        wire_text(gametype, sizeof(gametype), Cvar_GetVariantString("g_gametype"));
        output("status|%s|%s|%d\n", map, gametype, sv_maxclients->integer);
        for (i = 0; i < MAX_CLIENTS && i < (unsigned int)sv_maxclients->integer; ++i) {
            const client_t *cl = &svs.clients[i];
            if (cl->state == CS_ACTIVE)
                output_player(i, cl);
        }
        return;
    }

    if (count == 4 && !strcmp(fields[1], "resolve_player")) {
        char query[64];
        unsigned int slots[MAX_CLIENTS], matched;
        if (!decode_player_query(fields[3], query, sizeof(query)))
            goto invalid;
        matched = resolve_players(query, slots);
        output("resolved|%u\n", matched);
        for (i = 0; i < matched; ++i)
            output_player(slots[i], &svs.clients[slots[i]]);
        return;
    }

    if (count == 5 && !strcmp(fields[1], "events")) {
        uint64_t sequence, oldest = chat_sequence > MAX_CHAT_EVENTS ? chat_sequence - MAX_CHAT_EVENTS : 0;
        qboolean reset;
        if (!decimal(fields[4], &sequence))
            goto invalid;
        reset = strcmp(fields[3], event_stream) || sequence < oldest || sequence > chat_sequence;
        if (reset)
            sequence = oldest;
        output("events|%s|%" PRIu64 "|%d\n", event_stream, chat_sequence, reset);
        for (; sequence < chat_sequence; ++sequence) {
            const chat_event_t *event = &chat_events[sequence % MAX_CHAT_EVENTS];
            output("chat|%" PRIu64 "|%" PRIu64 "|%u|%s|%s\n",
                   sequence + 1, event->created, event->slot, event->name, event->message);
        }
        return;
    }

    if ((count == 5 || count == 6) && !strcmp(fields[1], "history")) {
        before = 0;
        if (!decimal(fields[3], &value.playerid) || !decimal(fields[4], &value.steamid) ||
            (count == 6 && (!decimal(fields[5], &before) || before > action_count)))
            goto invalid;
        output_history((unsigned int)before, value.playerid, value.steamid, ALL_ACTIONS, count == 5,
                       Uptown_Ranks_Can(value.actor, UPTOWN_PERM_NOTES));
        return;
    }

    if (count == 4 && (!strcmp(fields[1], "bans") || !strcmp(fields[1], "mutes"))) {
        if (!decimal(fields[3], &before) || before > action_count)
            goto invalid;
        output_history((unsigned int)before, 0, 0, !strcmp(fields[1], "bans") ? ACTIVE_BANS : ACTIVE_MUTES, qfalse, qfalse);
        return;
    }

    if (count == 4 && !strcmp(fields[1], "action") && hex_id(fields[3])) {
        for (i = action_count; i > 0; --i) {
            if (!strcmp(actions[i - 1].id, fields[3])) {
                if (is_note_action(actions[i - 1].kind) && !Uptown_Ranks_Can(value.actor, UPTOWN_PERM_NOTES))
                    output("error|not_found\n");
                else
                    output_action(&actions[i - 1]);
                return;
            }
        }
        output("error|not_found\n");
        return;
    }

    value.source = GRPC;
    for (i = KICK; i <= WARN_CLEAR; ++i) {
        if (i != UNBAN && !strcmp(fields[1], kind_name(i))) {
            value.kind = i;
            break;
        }
    }
    if (!strcmp(fields[1], "player_message"))
        value.kind = PLAYER_MESSAGE;
    if (!strcmp(fields[1], "gold_grant"))
        value.kind = GOLD_GRANT;
    if (!strcmp(fields[1], "mute"))
        value.kind = MUTE;
    if (count == 8 && value.kind) {
        if (!decimal(fields[4], &slot) || slot >= MAX_CLIENTS || !hex_id(fields[5]) ||
            !decimal(fields[6], &minutes) ||
            minutes > (value.kind == GOLD_GRANT ? MAX_GOLD_GRANT : value.kind == MUTE ? MAX_MUTE_MINUTES :
                       value.kind == TEMPBAN ? 10080u : 0))
            goto invalid;
        value.slot = (uint32_t)slot;
        value.minutes = (uint32_t)minutes;
        Q_strncpyz(value.reference, fields[5], sizeof(value.reference));
    } else if (count == 5 && !strcmp(fields[1], "set_rules")) {
        value.kind = RULES_CHANGED;
        Q_strncpyz(value.reference, fields[3], sizeof(value.reference));
    } else if (count == 5 && (!strcmp(fields[1], "set_rotation") || !strcmp(fields[1], "announce"))) {
        value.kind = !strcmp(fields[1], "set_rotation") ? ROTATION_CHANGED : ANNOUNCED;
        Q_strncpyz(value.reference, fields[3], sizeof(value.reference));
    } else if (count == 5 && !strcmp(fields[1], "set_next_map")) {
        if (!Uptown_Control_MapName(fields[4]))
            goto invalid;
        value.kind = NEXT_MAP_SET;
        Q_strncpyz(value.reference, fields[3], sizeof(value.reference));
    } else if (count == 6 && !strcmp(fields[1], "map_transition")) {
        if (!decimal(fields[4], &minutes) || minutes < UPTOWN_CHANGE_MAP || minutes > UPTOWN_RESTART_ROUND)
            goto invalid;
        value.kind = MAP_TRANSITION;
        value.minutes = (uint32_t)minutes;
        if (minutes == UPTOWN_CHANGE_MAP) {
            if (!Uptown_Control_MapName(fields[5]))
                goto invalid;
            action_text = fields[5];
        } else {
            if (fields[5][0])
                goto invalid;
            action_text = transition_description(value.minutes);
        }
        Q_strncpyz(value.reference, fields[3], sizeof(value.reference));
    } else if (count == 6 && (!strcmp(fields[1], "unban") || !strcmp(fields[1], "unmute")) && hex_id(fields[4])) {
        value.kind = !strcmp(fields[1], "unban") ? UNBAN : UNMUTE;
        Q_strncpyz(value.reference, fields[4], sizeof(value.reference));
    } else {
        goto invalid;
    }

    if (!action_text)
        action_text = fields[count - 1];
    if (!hex_id(fields[3]) || !valid_action_text(value.kind, action_text))
        goto invalid;
    Q_strncpyz(value.id, fields[3], sizeof(value.id));
    Q_strncpyz(value.reason, action_text, sizeof(value.reason));
    error = apply_action(&value, &result);
    if (error)
        output("error|%s\n", error);
    else
        output_action(result);
    return;

invalid:
    output("error|invalid\n");
}

static void close_peer(void)
{
    closesocket(peer);
    peer = INVALID_SOCKET;
    received = response_length = sent = 0;
}

void Uptown_Admin_Frame(void)
{
    int count;
    u_long nonblocking = 1;
    char *end;
    if (journal != INVALID_HANDLE_VALUE && !rotation_restored && Uptown_Control_Available()) {
        unsigned int i;
        rotation_restored = qtrue;
        for (i = action_count; i > 0; --i) {
            if (actions[i - 1].kind != ROTATION_CHANGED)
                continue;
            if (Uptown_Control_ValidateRotation(actions[i - 1].reason))
                Uptown_Control_SetRotation(actions[i - 1].reason);
            else
                Com_Printf(CON_CHANNEL_SERVER, "Saved Uptown map rotation includes a missing map. Using the server config.\n");
            break;
        }
    }
    Uptown_Control_Frame();
    gold_frame();
    if (listener == INVALID_SOCKET)
        return;
    if (peer == INVALID_SOCKET) {
        peer = accept(listener, NULL, NULL);
        if (peer == INVALID_SOCKET)
            return;
        if (ioctlsocket(peer, FIONBIO, &nonblocking)) {
            close_peer();
            return;
        }
        peer_started = GetTickCount();
    }
    if (GetTickCount() - peer_started > 1000) {
        close_peer();
        return;
    }
    if (!response_length) {
        count = recv(peer, request + received, sizeof(request) - received - 1, 0);
        if (count <= 0) {
            if (!count || WSAGetLastError() != WSAEWOULDBLOCK)
                close_peer();
            return;
        }
        received += count;
        end = memchr(request, '\n', received);
        if (!end) {
            if (received == sizeof(request) - 1)
                close_peer();
            return;
        }
        if (end != request + received - 1 || memchr(request, '\0', received)) {
            close_peer();
            return;
        }
        *end = '\0';
        dispatch();
    }
    count = send(peer, response + sent, response_length - sent, 0);
    if (count > 0)
        sent += count;
    if (sent == response_length || !count || (count < 0 && WSAGetLastError() != WSAEWOULDBLOCK))
        close_peer();
}

static void open_journal(const char *path)
{
    LARGE_INTEGER size, valid_size;
    DWORD bytes;
    unsigned int i;
    journal = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (journal == INVALID_HANDLE_VALUE || !GetFileSizeEx(journal, &size) ||
        size.QuadPart > (LONGLONG)sizeof(actions))
        Com_Error(ERR_FATAL, "Cannot open Uptown moderation journal");
    action_count = size.QuadPart / sizeof(actions[0]);
    valid_size.QuadPart = (LONGLONG)action_count * sizeof(actions[0]);
    if (!ReadFile(journal, actions, (DWORD)valid_size.QuadPart, &bytes, NULL) || bytes != valid_size.QuadPart)
        Com_Error(ERR_FATAL, "Cannot read Uptown moderation journal");
    for (i = 0; i < action_count; ++i) {
        const admin_action_t *a = &actions[i];
        if (a->version != JOURNAL_VERSION || a->id[TOKEN_SIZE] || !hex_id(a->id) ||
            a->reference[TOKEN_SIZE] || !hex_id(a->reference) || a->reason[MAX_REASON] || !valid_action_text(a->kind, a->reason) ||
            a->kind < KICK || a->kind > NOTE_DELETED || a->source < CHAT || a->source > GRPC)
            Com_Error(ERR_FATAL, "Invalid Uptown moderation journal");
        if (a->kind >= RANK_CREATED && a->kind <= RANK_REVOKED) {
            uptown_rank_change_t change;
            if (!decode_rank_action(a, &change) || Uptown_Ranks_Validate(&change))
                Com_Error(ERR_FATAL, "Invalid staff rank change in Uptown moderation journal");
            Uptown_Ranks_Apply(&change, i + 1);
        }
        index_mute_change(i + 1);
        if (!index_note_change(i + 1))
            Com_Error(ERR_FATAL, "Invalid staff note update in Uptown moderation journal");
    }
    if (valid_size.QuadPart != size.QuadPart) {
        if (!SetEndOfFile(journal))
            Com_Error(ERR_FATAL, "Cannot recover incomplete Uptown moderation action");
        Com_Printf(CON_CHANNEL_SERVER, "Recovered incomplete Uptown moderation journal tail.\n");
    }
    writable = qtrue;
}

void Uptown_Admin_Init(void)
{
    char path[MAX_PATH], port_text[8];
    DWORD path_size, token_size, port_size;
    uint64_t port = 28970;
    WSADATA winsock;
    struct sockaddr_in address = { 0 };
    u_long nonblocking = 1;
    BOOL exclusive = TRUE;
    if (journal != INVALID_HANDLE_VALUE)
        return;
    path_size = GetEnvironmentVariableA("UPTOWN_ADMIN_JOURNAL", path, sizeof(path));
    if (!path_size)
        return;
    if (path_size >= sizeof(path) || path_size < 4 || path[1] != ':' || path[2] != '\\')
        Com_Error(ERR_FATAL, "UPTOWN_ADMIN_JOURNAL requires a local absolute Windows file path");
    open_journal(path);

    token_size = GetEnvironmentVariableA("UPTOWN_ADMIN_BRIDGE_TOKEN", bridge_token, sizeof(bridge_token));
    if (!token_size)
        return;
    if (token_size >= sizeof(bridge_token) || token_size < 32 ||
        strspn(bridge_token, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != token_size)
        Com_Error(ERR_FATAL, "Invalid Uptown admin bridge token");
    port_size = GetEnvironmentVariableA("UPTOWN_ADMIN_BRIDGE_PORT", port_text, sizeof(port_text));
    if (port_size && (port_size >= sizeof(port_text) || !decimal(port_text, &port) || !port || port > 65535))
        Com_Error(ERR_FATAL, "Invalid Uptown admin bridge port");
    if (!make_id(event_stream))
        Com_Error(ERR_FATAL, "Cannot initialize Uptown admin event stream");
    if (WSAStartup(MAKEWORD(2, 2), &winsock))
        Com_Error(ERR_FATAL, "Cannot initialize Uptown admin bridge");
    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((unsigned short)port);
    if (listener == INVALID_SOCKET ||
        setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&exclusive, sizeof(exclusive)) ||
        ioctlsocket(listener, FIONBIO, &nonblocking) ||
        bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 8))
        Com_Error(ERR_FATAL, "Cannot start Uptown admin loopback bridge");
    Com_Printf(CON_CHANNEL_SERVER, "Uptown admin bridge is listening on loopback.\n");
}

