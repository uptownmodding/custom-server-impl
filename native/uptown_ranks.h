/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_RANKS_H
#define UPTOWN_RANKS_H

#define UPTOWN_RANK_LIMIT 64
#define UPTOWN_ASSIGNMENT_LIMIT 512
#define UPTOWN_RANK_ID_SIZE 25
#define UPTOWN_RANK_NAME_SIZE 33
#define UPTOWN_INHERIT_PERMISSIONS UINT32_MAX

typedef enum {
    UPTOWN_PERM_VIEW = 1u << 0,
    UPTOWN_PERM_WARN = 1u << 1,
    UPTOWN_PERM_KICK = 1u << 2,
    UPTOWN_PERM_TELL = 1u << 3,
    UPTOWN_PERM_ANNOUNCE = 1u << 4,
    UPTOWN_PERM_CLEAR_WARNINGS = 1u << 5,
    UPTOWN_PERM_TEMPBAN = 1u << 6,
    UPTOWN_PERM_LONG_TEMPBAN = 1u << 7,
    UPTOWN_PERM_PERMBAN = 1u << 8,
    UPTOWN_PERM_UNBAN = 1u << 9,
    UPTOWN_PERM_RULES = 1u << 10,
    UPTOWN_PERM_MAPS = 1u << 11,
    UPTOWN_PERM_GRANT_GOLD = 1u << 12,
    UPTOWN_PERM_MUTE = 1u << 13,
    UPTOWN_PERM_NOTES = 1u << 14,
    UPTOWN_PERM_ALL = (1u << 15) - 1
} uptown_permission_t;

typedef enum {
    UPTOWN_RANK_CREATE, UPTOWN_RANK_UPDATE, UPTOWN_RANK_DELETE, UPTOWN_RANK_ASSIGN, UPTOWN_RANK_REVOKE
} uptown_rank_op_t;

typedef struct {
    char id[UPTOWN_RANK_ID_SIZE];
    char name[UPTOWN_RANK_NAME_SIZE];
    unsigned int power, color, revision;
    uint32_t permissions;
} uptown_rank_t;

typedef struct {
    uint64_t steamid;
    unsigned int revision;
    const uptown_rank_t *rank;
} uptown_rank_assignment_t;

typedef struct {
    uptown_rank_op_t op;
    uint64_t steamid, expected_revision;
    uptown_rank_t rank;
} uptown_rank_change_t;

qboolean Uptown_Ranks_ValidID(const char *id);
const uptown_rank_t *Uptown_Ranks_Get(const char *id);
const uptown_rank_t *Uptown_Ranks_At(unsigned int index);
const uptown_rank_assignment_t *Uptown_Ranks_Assignment(uint64_t steamid);
const uptown_rank_assignment_t *Uptown_Ranks_AssignmentAt(unsigned int index);
const char *Uptown_Ranks_Validate(const uptown_rank_change_t *change);
void Uptown_Ranks_Apply(const uptown_rank_change_t *change, unsigned int revision);
int Uptown_Ranks_Power(uint64_t steamid);
uint32_t Uptown_Ranks_DefaultPermissions(int power);
uint32_t Uptown_Ranks_Permissions(uint64_t steamid);
qboolean Uptown_Ranks_Can(uint64_t steamid, uint32_t required);

#endif
