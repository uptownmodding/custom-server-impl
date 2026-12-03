#include "g_shared.h"
#include "scr_vm.h"
#include "uptown_weapon_model.h"
#include "xassets/weapondef.h"

static void WeaponModelSlot(scr_entref_t player)
{
    gclient_t *client = VM_GetGClientForEntityNumber(player);
    if (!client || client->sess.sessionState != SESS_STATE_PLAYING)
    {
        Scr_AddInt(-1);
        return;
    }

    playerState_t *ps = &client->ps;
    const unsigned weapon = ps->weapon;
    if (weapon == 0 || weapon >= sizeof(ps->weaponmodels) || weapon >= (unsigned)BG_GetNumWeapons())
    {
        Scr_AddInt(-1);
        return;
    }

    if (Scr_GetNumParam() == 1)
    {
        const unsigned slot = Scr_GetInt(0);
        const struct WeaponDef *definition = BG_GetWeaponDef(weapon);
        if (!definition || slot >= sizeof(definition->gunXModel) / sizeof(definition->gunXModel[0]) ||
            !definition->gunXModel[slot] || !definition->worldModel[slot])
        {
            Scr_AddInt(-1);
            return;
        }

        // The stock snapshot format already replicates this model index.
        ps->weaponmodels[weapon] = slot;
    }
    else if (Scr_GetNumParam() != 0)
    {
        Scr_AddInt(-1);
        return;
    }

    Scr_AddInt((unsigned char)ps->weaponmodels[weapon]);
}

void Uptown_WeaponModel_Register(void)
{
    Scr_AddMethod("weaponmodelslot", WeaponModelSlot, qfalse);
}
