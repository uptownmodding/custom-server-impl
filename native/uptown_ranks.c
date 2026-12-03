/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "q_shared.h"
#include "server.h"
#include "sv_auth.h"
#include "uptown_ranks.h"

static uptown_rank_t ranks[UPTOWN_RANK_LIMIT];
static uptown_rank_assignment_t assignments[UPTOWN_ASSIGNMENT_LIMIT];

qboolean Uptown_Ranks_ValidID(const char *id)
{
    size_t length = strlen(id);
    return length && length < UPTOWN_RANK_ID_SIZE && id[0] >= 'a' && id[0] <= 'z' &&
        strspn(id, "abcdefghijklmnopqrstuvwxyz0123456789_-") == length;
}

static qboolean valid_definition(const uptown_rank_t *rank)
{
    size_t length = strlen(rank->name);
    return length && length < UPTOWN_RANK_NAME_SIZE && rank->name[0] != ' ' && rank->name[length - 1] != ' ' &&
        strspn(rank->name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 ._-") == length &&
        rank->power >= 1 && rank->power < 100 && rank->color <= 9 &&
        (rank->permissions == UPTOWN_INHERIT_PERMISSIONS || !(rank->permissions & ~UPTOWN_PERM_ALL));
}

const uptown_rank_t *Uptown_Ranks_At(unsigned int index)
{
    return index < UPTOWN_RANK_LIMIT && ranks[index].id[0] ? &ranks[index] : NULL;
}

static int rank_index(const char *id)
{
    unsigned int i;
    for (i = 0; i < UPTOWN_RANK_LIMIT; ++i)
        if (ranks[i].id[0] && !strcmp(ranks[i].id, id))
            return (int)i;
    return -1;
}

static int free_rank_index(void)
{
    unsigned int i;
    for (i = 0; i < UPTOWN_RANK_LIMIT; ++i)
        if (!ranks[i].id[0])
            return (int)i;
    return -1;
}

const uptown_rank_t *Uptown_Ranks_Get(const char *id)
{
    int index = rank_index(id);
    return index >= 0 ? &ranks[index] : NULL;
}

const uptown_rank_assignment_t *Uptown_Ranks_AssignmentAt(unsigned int index)
{
    return index < UPTOWN_ASSIGNMENT_LIMIT && assignments[index].steamid ? &assignments[index] : NULL;
}

static int assignment_index(uint64_t steamid)
{
    unsigned int i;
    if (steamid)
        for (i = 0; i < UPTOWN_ASSIGNMENT_LIMIT; ++i)
            if (assignments[i].steamid == steamid)
                return (int)i;
    return -1;
}

static int free_assignment_index(void)
{
    unsigned int i;
    for (i = 0; i < UPTOWN_ASSIGNMENT_LIMIT; ++i)
        if (!assignments[i].steamid)
            return (int)i;
    return -1;
}

const uptown_rank_assignment_t *Uptown_Ranks_Assignment(uint64_t steamid)
{
    int index = assignment_index(steamid);
    return index >= 0 ? &assignments[index] : NULL;
}

const char *Uptown_Ranks_Validate(const uptown_rank_change_t *change)
{
    const uptown_rank_t *rank;
    unsigned int i;
    if (change->op == UPTOWN_RANK_REVOKE)
        return Uptown_Ranks_Assignment(change->steamid) ? NULL : "not_found";
    if (!Uptown_Ranks_ValidID(change->rank.id))
        return "invalid";
    rank = Uptown_Ranks_Get(change->rank.id);

    switch (change->op) {
    case UPTOWN_RANK_CREATE:
        if (!valid_definition(&change->rank) || change->expected_revision)
            return "invalid";
        if (rank)
            return "conflict";
        return free_rank_index() >= 0 ? NULL : "rank_limit";
    case UPTOWN_RANK_UPDATE:
    case UPTOWN_RANK_DELETE:
        if (!rank)
            return "not_found";
        if (!change->expected_revision || rank->revision != change->expected_revision)
            return "rank_revision";
        if (change->op == UPTOWN_RANK_UPDATE)
            return valid_definition(&change->rank) ? NULL : "invalid";
        for (i = 0; i < UPTOWN_ASSIGNMENT_LIMIT; ++i)
            if (assignments[i].steamid && assignments[i].rank == rank)
                return "rank_in_use";
        return NULL;
    case UPTOWN_RANK_ASSIGN:
        if (!change->steamid)
            return "invalid";
        if (!rank)
            return "not_found";
        return Uptown_Ranks_Assignment(change->steamid) || free_assignment_index() >= 0 ? NULL : "rank_limit";
    default:
        return "invalid";
    }
}

void Uptown_Ranks_Apply(const uptown_rank_change_t *change, unsigned int revision)
{
    int index;
    switch (change->op) {
    case UPTOWN_RANK_CREATE:
    case UPTOWN_RANK_UPDATE:
        index = change->op == UPTOWN_RANK_CREATE ? free_rank_index() : rank_index(change->rank.id);
        ranks[index] = change->rank;
        ranks[index].revision = revision;
        break;
    case UPTOWN_RANK_DELETE:
        memset(&ranks[rank_index(change->rank.id)], 0, sizeof(ranks[0]));
        break;
    case UPTOWN_RANK_ASSIGN:
        index = assignment_index(change->steamid);
        if (index < 0)
            index = free_assignment_index();
        assignments[index].steamid = change->steamid;
        assignments[index].rank = Uptown_Ranks_Get(change->rank.id);
        assignments[index].revision = revision;
        break;
    case UPTOWN_RANK_REVOKE:
        memset(&assignments[assignment_index(change->steamid)], 0, sizeof(assignments[0]));
        break;
    }
}

int Uptown_Ranks_Power(uint64_t steamid)
{
    const uptown_rank_assignment_t *assignment = Uptown_Ranks_Assignment(steamid);
    int engine_power = Auth_GetClPowerBySteamID(steamid);
    return assignment && engine_power < 100 ? (int)assignment->rank->power : engine_power;
}

uint32_t Uptown_Ranks_DefaultPermissions(int power)
{
    uint32_t permissions = 0;
    if (power >= 40)
        permissions |= UPTOWN_PERM_VIEW | UPTOWN_PERM_WARN | UPTOWN_PERM_KICK | UPTOWN_PERM_TELL | UPTOWN_PERM_MUTE;
    if (power >= 60)
        permissions |= UPTOWN_PERM_ANNOUNCE | UPTOWN_PERM_CLEAR_WARNINGS | UPTOWN_PERM_TEMPBAN | UPTOWN_PERM_NOTES;
    if (power >= 80)
        permissions |= UPTOWN_PERM_LONG_TEMPBAN | UPTOWN_PERM_PERMBAN | UPTOWN_PERM_UNBAN |
            UPTOWN_PERM_RULES | UPTOWN_PERM_MAPS | UPTOWN_PERM_GRANT_GOLD;
    return permissions;
}

uint32_t Uptown_Ranks_Permissions(uint64_t steamid)
{
    const uptown_rank_assignment_t *assignment = Uptown_Ranks_Assignment(steamid);
    const int engine_power = Auth_GetClPowerBySteamID(steamid);
    if (!assignment || engine_power >= 100)
        return Uptown_Ranks_DefaultPermissions(engine_power);
    if (assignment->rank->permissions == UPTOWN_INHERIT_PERMISSIONS)
        return Uptown_Ranks_DefaultPermissions((int)assignment->rank->power);
    return assignment->rank->permissions;
}

qboolean Uptown_Ranks_Can(uint64_t steamid, uint32_t required)
{
    return (Uptown_Ranks_Permissions(steamid) & required) == required;
}
