#include "stdafx.h"
#include "WeaponAutomaticShotgun.h"
#include "entity.h"
#include "xr_level_controller.h"
#include "inventory.h"
#include "level.h"
#include "actor.h"
#include "script_game_object.h"

#include "HudItem.h"

CWeaponAutomaticShotgun::CWeaponAutomaticShotgun()
{
    m_eSoundClose = ESoundTypes(SOUND_TYPE_WEAPON_SHOOTING);
    m_eSoundAddCartridge = ESoundTypes(SOUND_TYPE_WEAPON_SHOOTING);
}

CWeaponAutomaticShotgun::~CWeaponAutomaticShotgun()
{
}

BOOL CWeaponAutomaticShotgun::net_Spawn(CSE_Abstract* DC)
{
    BOOL bResult = inherited::net_Spawn(DC);
    CSE_ALifeItemWeaponShotGun* SG = smart_cast<CSE_ALifeItemWeaponShotGun*>(DC);
    if (!SG || SG->m_AmmoIDs.size() != m_magazine.size())
        return bResult;

    for (u32 i = 0; i < m_magazine.size(); ++i)
    {
        u8 id = SG->m_AmmoIDs[i];
        if (id == m_magazine[i].m_LocalAmmoType || id >= m_ammoTypes.size() || !m_ammoTypes[id].c_str())
            continue;
        m_magazine[i].Load(m_ammoTypes[id].c_str(), id, m_APk);
    }
    return bResult;
}

void CWeaponAutomaticShotgun::Load(LPCSTR section)
{
    inherited::Load(section);

    if (pSettings->line_exist(section, "tri_state_reload"))
    {
        m_bTriStateReload = !!pSettings->r_bool(section, "tri_state_reload");
    };
    if (pSettings->line_exist(section, "bas_state_reload"))
    {
        IsCustomReloadAvaible = !!pSettings->r_bool(section, "bas_state_reload");
    }

    if (m_bTriStateReload)
    {
        m_sounds.LoadSound(section, "snd_open_weapon", "sndOpen", false, m_eSoundOpen);

        m_sounds.LoadSound(section, "snd_add_cartridge", "sndAddCartridge", false, m_eSoundAddCartridge);

        m_sounds.LoadSound(section, "snd_close_weapon", "sndClose", false, m_eSoundClose);

        m_sounds.LoadSound(section, "snd_close_weapon_empty", "sndCloseEmpty", false, m_eSoundClose);

        m_sounds.LoadSound(section, "snd_shoot_last", "sndShootL", false, m_eSoundShot);
    };
}

bool CWeaponAutomaticShotgun::Action(u16 cmd, u32 flags)
{
    if (g_shotgun_finish_shell_on_cancel && m_bTriStateReload && GetState() == eReload)
    {
        if (cmd == kWPN_RELOAD && (flags & CMD_START) && (m_sub_state == eSubstateReloadInProcess || m_sub_state == eSubstateReloadBegin) && ClickInterruptFlag)
        {
            ClickInterruptFlag = false;
            return true;
        }

        if (cmd == kWPN_FIRE && (flags & CMD_START))
        {
            if (m_sub_state == eSubstateReloadInProcessEmptyEnd)
            {
                // The close animation is already playing.
                m_sub_state = eSubstateReloadEnd;
                return true;
            }

            if (m_sub_state == eSubstateReloadBegin)
                ClickInterruptFlag = true;

            if (m_sub_state == eSubstateReloadInProcess)
            {
                ClickInterruptFlag = true;
                return true;
            }

            if (fShotTimeCounter > 0.f)
                return true;
        }
        return inherited::Action(cmd, flags);
    }

    if (cmd == kWPN_FIRE && flags & CMD_START && GetState() == eReload) // ver
    {
        ClickInterruptFlag = true; // ver
    }
    if (cmd == kWPN_FIRE && flags & CMD_START)
    {
        if (fShotTimeCounter > 0.f)
            return true;
    }
    if (inherited::Action(cmd, flags))
        return true;

    if (m_bTriStateReload && GetState() == eReload &&
            ClickInterruptFlag && // ver
            m_sub_state == eSubstateReloadInProcess ||
        m_sub_state == eSubstateReloadInProcessEmptyEnd) //постановить перезагрузку
    {
        AddCartridge(1);
        m_sub_state = eSubstateReloadEnd;
        if (IsCustomReloadAvaible)
            SwitchState(eReload);
        return true;
    }
    return false;
}

void CWeaponAutomaticShotgun::OnAnimationEnd(u32 state)
{
    if (!m_bTriStateReload || state != eReload || m_sub_state == eSubstateReloadUnjam)
        return inherited::OnAnimationEnd(state);

    if (ClickInterruptFlag && MotionMarked && (!g_shotgun_finish_shell_on_cancel || m_sub_state == eSubstateReloadBegin))
    {
        m_sub_state = eSubstateReloadEnd;
        if (g_shotgun_finish_shell_on_cancel)
        {
            SwitchState(eReload);
            return;
        }
    }

    switch (m_sub_state)
    {
    case eSubstateReloadBegin: {
        m_sub_state = eSubstateReloadInProcess;
        SwitchState(eReload);
    }
    break;

    case eSubstateReloadInProcess: {
        if (0 != AddCartridge(1) || (g_shotgun_finish_shell_on_cancel && ClickInterruptFlag))
        {
            m_sub_state = eSubstateReloadEnd;
            MotionMarked = false; // ver
        }
        else if (BeginReloadWasEmpty && IsCustomReloadAvaible)
        {
            m_sub_state = eSubstateReloadInProcessEmptyEnd;
            MotionMarked = false; // ver
        }
        SwitchState(eReload);
    }
    break;

    case eSubstateReloadEnd: {
        BeginReloadWasEmpty = false;
        m_sub_state = eSubstateReloadBegin;
        SwitchState(eIdle);
        ClickInterruptFlag = false; // ver
        MotionMarked = false;       // ver
    }
    break;
    case eSubstateReloadInProcessEmptyEnd: {
        m_sub_state = eSubstateReloadBegin;
        SwitchState(eReload);
    }
    break;
    };
}

void CWeaponAutomaticShotgun::Reload()
{
    if (m_bTriStateReload)
    {
        TriStateReload();
    }
    else
        inherited::Reload();
}

void CWeaponAutomaticShotgun::TriStateReload()
{
    if (TryStartShotgunUnjam())
        return;

    if (m_magazine.size() == (u32)iMagazineSize || !HaveCartridgeInInventory(1))
        return;
    CWeapon::Reload();
    m_sub_state = eSubstateReloadBegin;
    SwitchState(eReload);
}

void CWeaponAutomaticShotgun::OnStateSwitch(u32 S, u32 oldState)
{
    if (!m_bTriStateReload || S != eReload || m_sub_state == eSubstateReloadUnjam)
    {
        inherited::OnStateSwitch(S, oldState);
        return;
    }

    CWeapon::OnStateSwitch(S, oldState);

    if (m_magazine.size() == (u32)iMagazineSize || !HaveCartridgeInInventory(1))
    {
        switch2_EndReload();
        m_sub_state = eSubstateReloadEnd;
        return;
    };

    switch (m_sub_state)
    {
    case eSubstateReloadBegin:
        if (HaveCartridgeInInventory(1))
            switch2_StartReload();
        break;
    case eSubstateReloadInProcess:
        if (HaveCartridgeInInventory(1))
            switch2_AddCartgidge();
        break;
    case eSubstateReloadEnd:
        switch2_EndReload();
        break;
    case eSubstateReloadInProcessEmptyEnd:
        switch2_EndReload();
        break;
    };
}

void CWeaponAutomaticShotgun::PlaySoundShot()
{
    // Temp fix for shotguns last shot
    if (iAmmoElapsed > 1 || !HudAnimationExist("anm_shot_l"))
    {
        inherited::PlaySoundShot();
    }
    else
    {
        if (m_sounds.FindSoundItem("sndShootL", false))
        {
            m_sounds.PlaySound("sndShootL", get_LastFP(), H_Root(), !!GetHUDmode(), false, (u8)-1);
        }
        else
        {
            inherited::PlaySoundShot();
        }
    }
}

void CWeaponAutomaticShotgun::switch2_StartReload()
{
    BeginReloadWasEmpty = !m_magazine.size();
    PlaySound("sndOpen", get_LastFP());
    PlayAnimOpenWeapon();
    SetPending(TRUE);
}

void CWeaponAutomaticShotgun::switch2_AddCartgidge()
{
    if (ParentIsActor())
        Actor()->callback(GameObject::eWeaponNoAmmoAvailable)(lua_game_object(), GetSuitableAmmoTotal());
    PlaySound("sndAddCartridge", get_LastFP());
    PlayAnimAddOneCartridgeWeapon();
    SetPending(TRUE);
}

void CWeaponAutomaticShotgun::switch2_EndReload()
{
    SetPending(FALSE);
    if (BeginReloadWasEmpty && m_sounds.FindSoundItem("sndCloseEmpty", false))
        PlaySound("sndCloseEmpty", get_LastFP());
    else
        PlaySound("sndClose", get_LastFP());

    PlayAnimCloseWeapon();
}

void CWeaponAutomaticShotgun::PlayAnimOpenWeapon()
{
    VERIFY(GetState() == eReload);

    ClickInterruptFlag = false;
    if (g_shotgun_finish_shell_on_cancel)
        MotionMarked = false;

    PlayHUDMotion("anm_open", TRUE, this, GetState(), 1.f, 0.f, false);
}

void CWeaponAutomaticShotgun::PlayAnimAddOneCartridgeWeapon()
{
    VERIFY(GetState() == eReload);
    PlayHUDMotion("anm_add_cartridge", FALSE, this, GetState());
}

void CWeaponAutomaticShotgun::PlayAnimCloseWeapon()
{
    VERIFY(GetState() == eReload);

    ClickInterruptFlag = false; // ver

    if (BeginReloadWasEmpty && HudAnimationExist("anm_close_empty"))
        PlayHUDMotion("anm_close_empty", FALSE, this, GetState());
    else
        PlayHUDMotion("anm_close", FALSE, this, GetState());
}

bool CWeaponAutomaticShotgun::HaveCartridgeInInventory(u8 cnt)
{
    if (unlimited_ammo())
        return true;
    if (!m_pInventory)
        return false;

    u32 ac = GetAmmoCount(m_ammoType);
    if (ac < cnt)
    {
        for (u8 i = 0; i < u8(m_ammoTypes.size()); ++i)
        {
            if (m_ammoType == i)
                continue;
            ac += GetAmmoCount(i);
            if (ac >= cnt)
            {
                m_ammoType = i;
                break;
            }
        }
    }
    return ac >= cnt;
}

void CWeaponAutomaticShotgun::OnMotionMark(u32 state, const motion_marks& M, float mark_start, float mark_end)
{
    // edited by Verdatim 18.4.2026
    // changed to allow motion marks on automatic shotgun reloads
    // what the fuckkkk

    //Msg("motion mark detected on reload!");
    inherited::OnMotionMark(state, M, mark_start, mark_end);

    if (state == eIdle)
    {
        bMisfire = false;
        bClearJamOnly = false;
        m_sub_state = eSubstateReloadEnd; // Verdatim, fix for anm_reload_misfire with motion marks causing reloads
        //Msg("unjam detected! clearing unjam instead");
        return;
    }

    shared_str reloadMarkName = READ_IF_EXISTS(pSettings, r_string, cNameSect(), "motion_mark_reload", "");
    if ((m_sub_state == eSubstateReloadInProcess || m_sub_state == eSubstateReloadBegin) && (state == eReload) && (reloadMarkName.size() == 0 || reloadMarkName == M.name))
    {
        AddCartridge(1);
        m_sub_state = eSubstateReloadBegin;
        MotionMarked = true;
        //Msg("AddCartridge from motion mark!");
    }
    //SwitchState(eReload);
}

u8 CWeaponAutomaticShotgun::AddCartridge(u8 cnt)
{
    if (IsMisfire())
        bMisfire = false;

    if (m_set_next_ammoType_on_reload != undefined_ammo_type)
    {
        m_ammoType = m_set_next_ammoType_on_reload;
        m_set_next_ammoType_on_reload = undefined_ammo_type;
    }

    if (!HaveCartridgeInInventory(1) || iAmmoElapsed >= iMagazineSize)
        return 0;

    m_pCurrentAmmo = smart_cast<CWeaponAmmo*>(m_pInventory->GetAny(m_ammoTypes[m_ammoType].c_str()));
    VERIFY((u32)iAmmoElapsed == m_magazine.size());

    if (m_DefaultCartridge.m_LocalAmmoType != m_ammoType)
        m_DefaultCartridge.Load(m_ammoTypes[m_ammoType].c_str(), m_ammoType, m_APk);
    CCartridge l_cartridge = m_DefaultCartridge;
    while (cnt)
    {
        if (!unlimited_ammo())
        {
            if (!m_pCurrentAmmo->Get(l_cartridge))
                break;
        }
        --cnt;
        ++iAmmoElapsed;
        l_cartridge.m_LocalAmmoType = m_ammoType;
        m_magazine.push_back(l_cartridge);
        //		m_fCurrentCartirdgeDisp = l_cartridge.m_kDisp;
    }

    VERIFY((u32)iAmmoElapsed == m_magazine.size());

    //выкинуть коробку патронов, если она пустая
    if (m_pCurrentAmmo && !m_pCurrentAmmo->m_boxCurr && OnServer())
        m_pCurrentAmmo->SetDropManual(TRUE);

    return cnt;
}

void CWeaponAutomaticShotgun::net_Export(NET_Packet& P)
{
    inherited::net_Export(P);
    P.w_u8(u8(m_magazine.size()));
    for (u32 i = 0; i < m_magazine.size(); i++)
    {
        CCartridge& l_cartridge = *(m_magazine.begin() + i);
        P.w_u8(l_cartridge.m_LocalAmmoType);
    }
}

void CWeaponAutomaticShotgun::net_Import(NET_Packet& P)
{
    inherited::net_Import(P);
    u8 AmmoCount = P.r_u8();
    for (u32 i = 0; i < AmmoCount; i++)
    {
        u8 LocalAmmoType = P.r_u8();
        if (i >= m_magazine.size())
            continue;
        CCartridge& l_cartridge = *(m_magazine.begin() + i);
        if (LocalAmmoType == l_cartridge.m_LocalAmmoType)
            continue;
#ifdef DEBUG
        Msg("! %s reload to %s", *l_cartridge.m_ammoSect, m_ammoTypes[LocalAmmoType].c_str());
#endif
        l_cartridge.Load(m_ammoTypes[LocalAmmoType].c_str(), LocalAmmoType, m_APk);
    }
}
