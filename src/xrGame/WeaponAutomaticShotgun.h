#pragma once
#include "WeaponMagazined.h"
#include "WeaponShotgun.h"
#include "script_export_space.h"

class CWeaponAutomaticShotgun : public CWeaponMagazined
{
    typedef CWeaponMagazined inherited;

public:
    CWeaponAutomaticShotgun();
    virtual ~CWeaponAutomaticShotgun();

    virtual void Load(LPCSTR section);

    virtual BOOL net_Spawn(CSE_Abstract* DC);
    virtual void net_Export(NET_Packet& P);
    virtual void net_Import(NET_Packet& P);

    virtual void Reload();
    void switch2_StartReload();
    void switch2_AddCartgidge();
    void switch2_EndReload();

    virtual void PlayAnimOpenWeapon();
    virtual void PlayAnimAddOneCartridgeWeapon();
    void PlayAnimCloseWeapon();

    virtual bool Action(u16 cmd, u32 flags);
    //virtual	int		GetCurrentFireMode	() { return m_aFireModes[m_iCurFireMode]; }; //AVO: this is already implemented in paremnt class (CWeaponMagazined)

protected:
    virtual void OnAnimationEnd(u32 state);
    void TriStateReload();
    virtual void OnStateSwitch(u32 S, u32 oldState);
    virtual void PlaySoundShot();
    bool HaveCartridgeInInventory(u8 cnt);
    bool BeginReloadWasEmpty;
    void OnMotionMark(u32 state, const motion_marks& M, float mark_start, float mark_end);
    virtual u8 AddCartridge(u8 cnt);
    bool ClickInterruptFlag; // ver
    bool MotionMarked;       // ver

    ESoundTypes m_eSoundOpen;
    ESoundTypes m_eSoundAddCartridge;
    ESoundTypes m_eSoundClose;

    DECLARE_SCRIPT_REGISTER_FUNCTION
};
