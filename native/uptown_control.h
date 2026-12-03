/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_CONTROL_H
#define UPTOWN_CONTROL_H

typedef enum {
    UPTOWN_CHANGE_MAP = 1, UPTOWN_ROTATE_MAP, UPTOWN_RESTART_MAP, UPTOWN_RESTART_ROUND
} uptown_transition_t;

typedef enum {
    UPTOWN_TRANSITION_UNKNOWN, UPTOWN_TRANSITION_QUEUED, UPTOWN_TRANSITION_DRAINING,
    UPTOWN_TRANSITION_LOADING, UPTOWN_TRANSITION_COMPLETE, UPTOWN_TRANSITION_FAILED
} uptown_transition_state_t;

qboolean Uptown_Control_Available(void);
qboolean Uptown_Control_Busy(void);
qboolean Uptown_Control_MapName(const char *name);
qboolean Uptown_Control_MapAvailable(const char *name);
qboolean Uptown_Control_ValidateRotation(const char *maps);
void Uptown_Control_SetRotation(const char *maps);
void Uptown_Control_NextMap(char *name, size_t size);
qboolean Uptown_Control_CanSetNextMap(const char *name);
void Uptown_Control_SetNextMap(const char *name);
void Uptown_Control_Queue(const char *id, unsigned int kind, const char *map);
unsigned int Uptown_Control_Status(const char *id);
void Uptown_Control_Frame(void);

#endif

