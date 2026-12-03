/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "uptown_platform.h"
#ifdef _WIN32
#include <bcrypt.h>
#else
#include <strings.h>
#include <sys/random.h>
#endif

#include "q_shared.h"
#include "server.h"
#include "entity.h"
#include "player.h"
#include "scr_vm.h"
#include "sv_auth.h"
#include "uptown_admin.h"
#include "uptown_chat.h"
#include "uptown_control.h"
#include "uptown_ranks.h"
#include <time.h>

#define STAFF UINT64_C(76561198000000001)
#define MODERATOR UINT64_C(76561198000000002)
#define OWNER UINT64_C(76561198000000003)
#define FIXTURE_TIME ((time_t)1800000000)

serverStatic_t svs;
server_t sv;
int script_CallBacks_new[8];
static gentity_t entities[10];
static gclient_t game_client;
static unsigned int script_arguments, script_replies, stock_chat_replies;
static int expected_chat_mode = 2;
static const char *expected_chat_name = "";
static const char *expected_chat_text;
static char last_chat_message[228];
static cvar_t maximum, map, rotation, remaining;
cvar_t *sv_maxclients = &maximum, *sv_mapname = &map;
cvar_t *sv_mapRotation = &rotation, *sv_mapRotationCurrent = &remaining;
cvar_t *sv_randomMapRotation;
cvar_t *fs_gameDirVar, *useFastFile;
static char map_name[MAX_QPATH] = "mp_dr_fixture";
static char configured[256], queued_maps[256], control_request[64], control_result[64];
static char gold_request[64];
static unsigned int gold_dispatched;
static qboolean transitions_available = qtrue, gold_wallet_available = qtrue;
static qboolean scripted_announcement;
static time_t now = FIXTURE_TIME;
static unsigned int private_replies;
static client_t *expected_recipient, *expected_other_recipient;
static unsigned int recipient_mask;

time_t Uptown_TestTime(time_t *out)
{
    if (out)
        *out = now;
    return now;
}

void QDECL Com_Printf(conChannel_t channel, const char *format, ...)
{
    (void)channel;
    (void)format;
}

void QDECL Com_Error(int level, const char *format, ...)
{
    (void)level;
    fprintf(stderr, "%s\n", format);
    exit(3);
}

void Q_strncpyz(char *destination, const char *source, int size)
{
    snprintf(destination, size, "%s", source);
}

char *Q_CleanStr(char *text)
{
    return text;
}

int Q_stricmp(const char *left, const char *right)
{
#ifdef _WIN32
    return _stricmp(left, right);
#else
    return strcasecmp(left, right);
#endif
}

const char *Q_stristr(const char *text, const char *query)
{
    size_t length = strlen(query);
    for (; *text; ++text)
#ifdef _WIN32
        if (!_strnicmp(text, query, length))
#else
        if (!strncasecmp(text, query, length))
#endif
            return text;
    return NULL;
}

char *Cvar_GetVariantString(const char *name)
{
    static char value[228];
    const char *source;
    if (!strcmp(name, "dr_control_version"))
        source = transitions_available ? "1" : "";
    else if (!strcmp(name, "dr_admin_gold_version"))
        source = gold_wallet_available ? "1" : "";
    else if (!strcmp(name, "dr_control_request"))
        source = control_request;
    else if (!strcmp(name, "dr_control_result"))
        source = control_result;
    else
        source = !strcmp(name, "dr_admin_rules") ? "Fixture default rules." : "deathrun";
    Q_strncpyz(value, source, sizeof(value));
    return value;
}

void Cvar_SetStringByName(const char *name, const char *value)
{
    if (!strcmp(name, "dr_control_request"))
        Q_strncpyz(control_request, value, sizeof(control_request));
    else if (!strcmp(name, "dr_control_result"))
        Q_strncpyz(control_result, value, sizeof(control_result));
    else if (!strcmp(name, "dr_admin_gold_request"))
        Q_strncpyz(gold_request, value, sizeof(gold_request));
    else if (!strcmp(name, "sv_mapRotation"))
        Q_strncpyz(configured, value, sizeof(configured));
    else if (!strcmp(name, "sv_mapRotationCurrent"))
        Q_strncpyz(queued_maps, value, sizeof(queued_maps));
    else
        exit(19);
}

int FS_ReadFile(const char *path, void **buffer)
{
    (void)path;
    (void)buffer;
    return -1;
}

qboolean DB_FileExists(const char *name, int mode)
{
    return mode == 0 && (!strcmp(name, "mp_dr_fixture") || !strcmp(name, "mp_dr_fixture_load") ||
                         !strcmp(name, "mp_dr_other") || !strcmp(name, "mp_dr_other_load"));
}

qboolean Scr_ScriptCommand(int clientnum, const char *command, const char *args)
{
    if (clientnum == -1 && !strcmp(command, "uptown_gold") && !strcmp(args, gold_request)) {
        char id[33];
        unsigned int slot, amount;
        if (sscanf(args, "%32s %u %u", id, &slot, &amount) != 3 || slot != 8 || !amount)
            exit(24);
        ++gold_dispatched;
        Uptown_Admin_ReportGold(id, amount == 250 ? 2 : 3);
        return qtrue;
    }
    if (clientnum != -1 || strcmp(command, "uptown_transition") || strcmp(args, control_request))
        return qfalse;
    snprintf(control_result, sizeof(control_result), "%s:%s", args,
             !strcmp(args, "000000000000000000000000000000da") ? "failed" : "ready");
    return qtrue;
}

void Cbuf_AddText(const char *text)
{
    if (!strncmp(text, "map ", 4)) {
        Q_strncpyz(map_name, text + 4, sizeof(map_name));
        map_name[strcspn(map_name, "\n")] = '\0';
    } else if (strcmp(text, "map_rotate\n") && strcmp(text, "map_restart\n") && strcmp(text, "fast_restart\n")) {
        exit(20);
    }
    svs.snapFlagServerBit ^= 4;
}

qboolean Sys_RandomBytes(byte *out, int size)
{
#ifdef _WIN32
    return BCryptGenRandom(NULL, out, size, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    return getrandom(out, size, 0) == size;
#endif
}

int Auth_GetClPowerBySteamID(uint64_t steamid)
{
    if (steamid == OWNER)
        return 100;
    if (steamid == STAFF)
        return 80;
    if (steamid == MODERATOR)
        return 40;
    return 1;
}

static void check_private_recipient(client_t *client)
{
    if (!client || !expected_recipient ||
        (client != expected_recipient && client != expected_other_recipient))
        exit(6);
    recipient_mask |= 1u << (client - svs.clients);
    ++private_replies;
}

static void check_text(const char *message)
{
    if (!*message || strchr(message, '"') || strchr(message, '\\') || strchr(message, '\n'))
        exit(6);
}

gentity_t *SV_GentityNum(int slot)
{
    return &entities[slot];
}

void Scr_AddString(const char *value)
{
    if (script_arguments == 0) {
        check_text(value);
        Q_strncpyz(last_chat_message, value, sizeof(last_chat_message));
        if (expected_chat_text && strcmp(value, expected_chat_text))
            exit(6);
    } else {
        if (script_arguments != 1)
            exit(6);
        scripted_announcement = !strcmp(value, "Staff") && expected_chat_mode == 2;
        if (!scripted_announcement && strcmp(value, expected_chat_name))
            exit(6);
    }
    ++script_arguments;
}

void Scr_AddBool(bool value)
{
    if (script_arguments++ != 2 || value)
        exit(6);
}

void Scr_AddInt(int value)
{
    if (script_arguments++ != 3 || value != (scripted_announcement ? 0 : expected_chat_mode))
        exit(6);
}

short Scr_ExecEntThread(gentity_t *entity, int callback, unsigned int count)
{
    if (script_arguments != 4 || callback != 1 || count != 4)
        exit(6);
    if (!scripted_announcement)
        check_private_recipient(&svs.clients[entity - entities]);
    else if (svs.clients[entity - entities].state != CS_ACTIVE)
        exit(6);
    script_arguments = 0;
    ++script_replies;
    return 2;
}

void Scr_FreeThread(short id)
{
    if (id != 2)
        exit(6);
}

void QDECL SV_SendServerCommand(client_t *client, const char *format, ...)
{
    va_list args;
    const char *message;
    if (strcmp(format, "h \"\x15[PRIVATE] %s\""))
        exit(6);
    va_start(args, format);
    message = va_arg(args, const char *);
    va_end(args);
    check_text(message);
    check_private_recipient(client);
    ++stock_chat_replies;
}

void SV_DropClientNoNotify(client_t *client, const char *reason)
{
    (void)reason;
    client->state = CS_FREE;
}

static void seed(int slot, uint64_t player, uint64_t steam, const char *name)
{
    client_t *client = &svs.clients[slot];
    client->state = CS_ACTIVE;
    client->playerid = player;
    client->steamid = steam;
    client->ping = 22;
    entities[slot].client = &game_client;
    Q_strncpyz(client->name, name, sizeof(client->name));
    Uptown_Admin_NewSession(slot);
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    Uptown_Admin_Init();
    if (!strcmp(argv[1], "restart"))
        return !(Uptown_Admin_IsBanned(1001, 0) && Uptown_Admin_IsBanned(0, 2001) &&
                 Uptown_Admin_IsBanned(1002, 2002) && !Uptown_Admin_IsBanned(1004, 2004) &&
                 Uptown_Admin_IsBanned(1006, 2006) && Uptown_Admin_IsBanned(1007, 2007));
    if (!strcmp(argv[1], "expired")) {
        now += 3720;
        return Uptown_Admin_IsBanned(1001, 2001) || Uptown_Admin_IsBanned(1002, 2002) ||
            Uptown_Admin_IsBanned(1006, 2006) || !Uptown_Admin_IsBanned(1007, 2007);
    }

    sv.gentities = entities;
    script_CallBacks_new[SCR_CB_SAY] = 1;
    script_CallBacks_new[SCR_CB_SCRIPTCOMMAND] = 1;
    maximum.integer = 10;
    map.string = map_name;
    rotation.string = configured;
    remaining.string = queued_maps;
    seed(0, 1010, STAFF, "Staff");
    seed(1, 1001, 2001, "Chat target");
    seed(2, 1002, 2002, "<Panel target>");
    seed(3, 1003, MODERATOR, "Moderator");
    seed(4, 1004, 2004, "Unban target");
    seed(5, 1005, 0, "Kick target");
    seed(6, 1006, 2006, "Warning target");
    seed(7, 1007, 2007, "Permanent target");
    seed(8, 1008, 2008, "Moderator target");
    seed(9, 0, 0, "Observer");
    if (!strcmp(argv[1], "note-chat")) {
        expected_recipient = &svs.clients[3];
        if (!Uptown_Admin_Chat(3, "!notes #8") || strcmp(last_chat_message, "Staff note permission required."))
            return 34;
        expected_recipient = &svs.clients[0];
        if (!Uptown_Admin_Chat(0, "!notes #8") || strcmp(last_chat_message, "Persisted moderator context.") ||
            private_replies != 2)
            return 35;
        if (!Uptown_Admin_Chat(0, "!note \"Unban target\" Private chat note.") || private_replies != 3 ||
            strcmp(last_chat_message, "Staff note saved."))
            return 36;
        if (!Uptown_Admin_Chat(0, "!notes #4") || strcmp(last_chat_message, "Private chat note.") ||
            private_replies != 4)
            return 37;
        return 0;
    }
    if (!strcmp(argv[1], "mute-restart")) {
        expected_recipient = &svs.clients[8];
        if (!Uptown_Admin_Chat(8, "Suppressed public or team chat.") || private_replies != 1)
            return 27;
        if (!Uptown_Admin_Chat(8, "Suppress again without spamming the player.") || private_replies != 1)
            return 28;
        if (!Uptown_Admin_Chat(8, "!rules") || private_replies != 2)
            return 29;
        Uptown_Admin_NewSession(8);
        if (!Uptown_Admin_Chat(8, "Still suppressed after reconnect.") || private_replies != 3)
            return 30;
        now += 61 * 60;
        return Uptown_Admin_Chat(8, "Allowed after expiry.");
    }
    if (!strcmp(argv[1], "mute-chat")) {
        expected_recipient = &svs.clients[3];
        expected_other_recipient = &svs.clients[4];
        if (!Uptown_Admin_Chat(3, "!mute \"Unban target\" 10m Repeat spam") ||
            private_replies != 2 || recipient_mask != ((1u << 3) | (1u << 4)))
            return 31;
        expected_other_recipient = NULL;
        if (!Uptown_Admin_Chat(3, "!mutes") || private_replies != 4)
            return 32;
        if (!Uptown_Admin_Chat(3, "!unmute #4 Resolved") || strcmp(last_chat_message, "Chat mute lifted."))
            return 33;
        return Uptown_Admin_Chat(4, "Allowed after unmute.");
    }
    if (!strcmp(argv[1], "rank-restart")) {
        const uptown_rank_t *rank = Uptown_Ranks_Get("helper");
        if (!rank || strcmp(rank->name, "Shift Lead") || Uptown_Ranks_Power(2008) != 60 ||
            !Uptown_Ranks_Can(2008, UPTOWN_PERM_TEMPBAN))
            return 23;
        expected_recipient = &svs.clients[8];
        expected_chat_mode = 0;
        expected_chat_name = "^6[Shift Lead] ^7Moderator target";
        return !Uptown_Chat_Deliver(&entities[8], 8, 0, qfalse, "Moderator target", "Private fixture.");
    }
    if (!strcmp(argv[1], "gold-chat")) {
        transitions_available = qfalse;
        expected_recipient = &svs.clients[3];
        if (!Uptown_Admin_Chat(3, "!givegold #8 250") || gold_dispatched || private_replies != 1)
            return 24;
        expected_recipient = &svs.clients[0];
        gold_wallet_available = qfalse;
        if (!Uptown_Admin_Chat(0, "!givegold #8 250") || gold_dispatched || private_replies != 2 ||
            strcmp(last_chat_message, "Gold grants require the updated saved-wallet script."))
            return 25;
        gold_wallet_available = qtrue;
        if (!Uptown_Admin_Chat(0, "!givegold \"moderator target\" 250 event prize") ||
            gold_dispatched != 1 || private_replies != 3)
            return 26;
        Uptown_Admin_Frame();
        return private_replies != 4 || strcmp(last_chat_message, "Granted 250 gold.") != 0;
    }
    if (!strcmp(argv[1], "rules-restart")) {
        expected_recipient = &svs.clients[0];
        expected_chat_text = "Final rules saved from gRPC.";
        return !Uptown_Admin_Chat(0, "!rules") || private_replies != 1;
    }
    if (!strcmp(argv[1], "rotation-restart")) {
        Uptown_Admin_Frame();
        return strcmp(configured, "map mp_dr_fixture map mp_dr_other") != 0;
    }
    expected_recipient = &svs.clients[0];
    if (!Uptown_Admin_Chat(0, "!tb \"CHAT TAR\" 1h Chat-issued reason") ||
        svs.clients[1].state != CS_FREE || !Uptown_Admin_IsBanned(1001, 2001) || private_replies != 1)
        return 4;
    expected_recipient = &svs.clients[3];
    if (!Uptown_Admin_Chat(3, "!tb #4 60 unauthorized") ||
        svs.clients[4].state != CS_ACTIVE || private_replies != 2)
        return 5;
    expected_recipient = &svs.clients[3];
    expected_other_recipient = &svs.clients[6];
    recipient_mask = 0;
    if (!Uptown_Admin_Chat(3, "!warn \"Warning target\" needs \"care\"") ||
        private_replies != 4 || recipient_mask != ((1u << 3) | (1u << 6)))
        return 7;
    expected_other_recipient = NULL;
    if (!Uptown_Admin_Chat(3, "!w #6 too quick") || private_replies != 5)
        return 8;
    now += 31;
    expected_other_recipient = &svs.clients[6];
    if (!Uptown_Admin_Chat(3, "!warn #6 second warning") || private_replies != 7)
        return 9;
    now += 31;
    expected_other_recipient = NULL;
    if (!Uptown_Admin_Chat(3, "!warn #6 third warning") ||
        private_replies != 8 || !Uptown_Admin_IsBanned(1006, 2006))
        return 10;
    expected_recipient = &svs.clients[0];
    if (!Uptown_Admin_Chat(0, "!permban #7 persistent ban") || !Uptown_Admin_IsBanned(1007, 2007))
        return 11;
    expected_other_recipient = &svs.clients[8];
    if (!Uptown_Admin_Chat(0, "!warn #8 warning for clear"))
        return 12;
    expected_other_recipient = NULL;
    if (!Uptown_Admin_Chat(0, "!warnclear #8 clear this warning") ||
        !Uptown_Admin_Chat(0, "!warns #8") || Uptown_Admin_IsBanned(1008, 2008))
        return 13;
    expected_recipient = &svs.clients[5];
    if (!Uptown_Admin_Chat(5, "!help") || !script_replies || stock_chat_replies)
        return 14;
    expected_recipient = &svs.clients[4];
    script_CallBacks_new[SCR_CB_SAY] = 0;
    if (!Uptown_Admin_Chat(4, "!rules") || stock_chat_replies != 1)
        return 15;
    script_CallBacks_new[SCR_CB_SAY] = 1;
    expected_recipient = NULL;
    if (!strcmp(argv[1], "standalone")) {
        expected_recipient = &svs.clients[2];
        if (!Uptown_Admin_Chat(2, "!list 2") || strcmp(last_chat_message, "#9 Observer"))
            return 21;
        expected_recipient = &svs.clients[3];
        if (!Uptown_Admin_Chat(3, "!warn target ambiguous") || svs.clients[8].state != CS_ACTIVE)
            return 22;
        expected_recipient = &svs.clients[4];
        expected_chat_mode = 0;
        expected_chat_name = "^1[SENIOR ADMIN] ^7Staff";
        if (!Uptown_Chat_Deliver(&entities[4], 0, 0, qfalse, "Staff", "Tagged chat"))
            return 16;
        svs.clients[0].undercover = qtrue;
        expected_chat_name = "Staff";
        if (!Uptown_Chat_Deliver(&entities[4], 0, 0, qfalse, "Staff", "Undercover chat"))
            return 17;
        expected_chat_name = "Kick target";
        if (!Uptown_Chat_Deliver(&entities[4], 5, 0, qfalse, "Kick target", "Player chat"))
            return 18;
        return 0;
    }
    expected_recipient = &svs.clients[8]; // Optional RPC warning recipient.
    Uptown_Admin_RecordChat(0, "Staff", "Fixture public message");
    puts("ready");
    fflush(stdout);
    for (;;) {
        Uptown_Admin_Frame();
#ifdef _WIN32
        Sleep(5);
#else
        usleep(5000);
#endif
    }
}


