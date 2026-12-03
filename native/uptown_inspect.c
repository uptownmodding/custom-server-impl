#include "g_shared.h"
#include "scr_vm.h"
#include "server.h"
#include "uptown_inspect.h"
#include "uptown_weapon_model.h"

enum
{
    WEAPON_READY = 0,
    VIEWANIM_IDLE = 0,
    VIEWANIM_BLEND_IDLE = 1,
    VIEWANIM_INSPECT_RAISE = 18,
    VIEWANIM_INSPECT_LOWER = 17,
    VIEWANIM_RESTART = 0x200
};

enum InspectCommand
{
    INSPECT_STOP,
    INSPECT_RAISE,
    INSPECT_LOWER,
    INSPECT_ACTIVE,
    INSPECT_BLEND
};

static void PlayViewAnimation(playerState_t *ps, int animation)
{
    ps->weapAnim = ((ps->weapAnim ^ VIEWANIM_RESTART) & VIEWANIM_RESTART) | animation;
}

static void InspectAnimation(scr_entref_t player)
{
    gclient_t *client = VM_GetGClientForEntityNumber(player);
    if (!client || Scr_GetNumParam() != 1)
    {
        Scr_AddBool(false);
        return;
    }

    playerState_t *ps = &client->ps;
    const int animation = ps->weapAnim & ~VIEWANIM_RESTART;
    const bool inspecting = ps->weaponstate == WEAPON_READY &&
                            (animation == VIEWANIM_INSPECT_RAISE || animation == VIEWANIM_INSPECT_LOWER);
    const int command = Scr_GetInt(0);
    if (command == INSPECT_ACTIVE || command == INSPECT_STOP || command == INSPECT_BLEND)
    {
        if (inspecting && command != INSPECT_ACTIVE)
        {
            // IW3's blend-to-idle state crossfades the current pose over 500 ms.
            PlayViewAnimation(ps, command == INSPECT_BLEND ? VIEWANIM_BLEND_IDLE : VIEWANIM_IDLE);
        }
        Scr_AddBool(inspecting);
        return;
    }

    if (client->sess.sessionState != SESS_STATE_PLAYING || ps->pm_type != 0 ||
        ps->weaponstate != WEAPON_READY || ps->weaponTime > 0 || ps->fWeaponPosFrac > 0 ||
        ps->weapon == 0)
    {
        Scr_AddBool(false);
        return;
    }

    if (command != INSPECT_RAISE && (command != INSPECT_LOWER || animation != VIEWANIM_INSPECT_RAISE))
    {
        Scr_AddBool(false);
        return;
    }

    // The stock client resolves the alternate slots from the equipped weapon.
    // The game script limits inspect to the weapons with those clips.
    PlayViewAnimation(ps, command == INSPECT_RAISE ? VIEWANIM_INSPECT_RAISE : VIEWANIM_INSPECT_LOWER);
    Scr_AddBool(true);
}

static void UseButtonHeld(scr_entref_t player)
{
    if (!VM_GetGClientForEntityNumber(player))
    {
        Scr_AddBool(false);
        return;
    }

    // Read the latest input command, before gameplay can latch the use bit.
    const client_t *client = VM_GetClientForEntRef(player);
    Scr_AddBool((client->lastUsercmd.buttons & (KEY_MASK_USE | KEY_MASK_USERELOAD)) != 0);
}

void Uptown_Inspect_Register(void)
{
    Scr_AddMethod("weaponinspectanim", InspectAnimation, qfalse);
    Scr_AddMethod("usebuttonheld", UseButtonHeld, qfalse);
    Uptown_WeaponModel_Register();
}
