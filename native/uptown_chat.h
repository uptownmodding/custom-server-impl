/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_CHAT_H
#define UPTOWN_CHAT_H

qboolean Uptown_Chat_Deliver(gentity_t *recipient, int sender_slot, int mode, qboolean dead,
                            const char *name, const char *message);

void Uptown_Chat_Private(int slot, const char *message);
void Uptown_Chat_Announce(const char *message);

#endif
