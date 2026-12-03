/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_ADMIN_H
#define UPTOWN_ADMIN_H

void Uptown_Admin_Init(void);
void Uptown_Admin_ReportGold(const char *id, int state);
void Uptown_Admin_Frame(void);
void Uptown_Admin_NewSession(int slot);
qboolean Uptown_Admin_Chat(int slot, const char *text);
void Uptown_Admin_RecordChat(int slot, const char *name, const char *text);
qboolean Uptown_Admin_IsBanned(uint64_t playerid, uint64_t steamid);

#endif

