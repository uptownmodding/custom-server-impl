/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "q_shared.h"
#include "entity.h"
#include "server.h"
#include "scr_vm.h"
#include "uptown_chat.h"
#include "uptown_ranks.h"

extern int script_CallBacks_new[8];

enum { CHAT_MODE_TELL = 2, CHAT_MESSAGE_SIZE = 228 };

static void clean_for_client_dvar(char *out, size_t size, const char *input)
{
    char *cursor;
    Q_strncpyz(out, input, size);
    Q_CleanStr(out);
    for (cursor = out; *cursor; ++cursor)
    {
        // setClientDvars is carried in a recipient-only, quoted command.
        if (*cursor == '"')
            *cursor = '\'';
        else if (*cursor == '\\')
            *cursor = '/';
        else if (*cursor == '^')
            *cursor = '~';
        else if (*cursor == 127)
            *cursor = ' ';
    }
}

static void staff_prefix(int slot, char *prefix, size_t size)
{
    const uptown_rank_assignment_t *assignment;
    uint64_t steamid;
    int power;
    prefix[0] = '\0';
    if (slot < 0 || slot >= MAX_CLIENTS || svs.clients[slot].undercover)
        return;
    steamid = svs.clients[slot].steamid;
    assignment = Uptown_Ranks_Assignment(steamid);
    power = Uptown_Ranks_Power(steamid);
    if (assignment && power < 100)
        snprintf(prefix, size, "^%u[%s] ^7", assignment->rank->color, assignment->rank->name);
    else if (power >= 100)
        Q_strncpyz(prefix, "^3[SUPER ADMIN] ^7", size);
    else if (power >= 80)
        Q_strncpyz(prefix, "^1[SENIOR ADMIN] ^7", size);
    else if (power >= 60)
        Q_strncpyz(prefix, "^2[ADMIN] ^7", size);
    else if (power >= 40)
        Q_strncpyz(prefix, "^5[MOD] ^7", size);
}

qboolean Uptown_Chat_Deliver(gentity_t *recipient, int sender_slot, int mode, qboolean dead,
                            const char *name, const char *message)
{
    char safe_name[64], prefix[UPTOWN_RANK_NAME_SIZE + 7];
    char display_name[sizeof(safe_name) + sizeof(prefix)] = "";
    char safe_message[CHAT_MESSAGE_SIZE];
    int callback = script_CallBacks_new[SCR_CB_SAY];
    unsigned short thread;
    if (!callback)
        return qfalse;

    if (name) {
        clean_for_client_dvar(safe_name, sizeof(safe_name), name);
        staff_prefix(sender_slot, prefix, sizeof(prefix));
        snprintf(display_name, sizeof(display_name), "%s%s", prefix,
                 safe_name[0] ? safe_name : "Player");
    }
    clean_for_client_dvar(safe_message, sizeof(safe_message), message);
    if (!safe_message[0])
        return qfalse;

    // VM arguments are pushed in reverse order. The recipient is the script's self.
    Scr_AddString(safe_message);
    Scr_AddString(display_name);
    Scr_AddBool(dead);
    Scr_AddInt(mode);
    thread = Scr_ExecEntThread(recipient, callback, 4);
    Scr_FreeThread(thread);
    return qtrue;
}

void Uptown_Chat_Private(int slot, const char *message)
{
    char safe_message[CHAT_MESSAGE_SIZE];
    gentity_t *recipient;
    if (slot < 0 || slot >= MAX_CLIENTS || svs.clients[slot].state != CS_ACTIVE)
        return;
    recipient = sv.gentities ? SV_GentityNum(slot) : NULL;
    if (recipient && recipient->client && Uptown_Chat_Deliver(recipient, -1, CHAT_MODE_TELL, qfalse, NULL, message))
        return;

    // Stock maps without the Uptown script callback use the ordinary chat opcode.
    clean_for_client_dvar(safe_message, sizeof(safe_message), message);
    if (safe_message[0])
        SV_SendServerCommand(&svs.clients[slot], "h \"\x15[PRIVATE] %s\"", safe_message);
}

void Uptown_Chat_Announce(const char *message)
{
    char safe_message[CHAT_MESSAGE_SIZE];
    unsigned int slot;
    clean_for_client_dvar(safe_message, sizeof(safe_message), message);
    if (!safe_message[0])
        return;
    for (slot = 0; slot < MAX_CLIENTS && slot < (unsigned int)sv_maxclients->integer; ++slot) {
        gentity_t *recipient;
        if (svs.clients[slot].state != CS_ACTIVE)
            continue;
        recipient = sv.gentities ? SV_GentityNum(slot) : NULL;
        if (recipient && recipient->client &&
            Uptown_Chat_Deliver(recipient, -1, 0, qfalse, "Staff", message))
            continue;
        SV_SendServerCommand(&svs.clients[slot], "h \"\x15Staff: %s\"", safe_message);
    }
}
