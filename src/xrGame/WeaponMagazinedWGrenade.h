#pragma once
#include "WeaponAutomaticShotgun.h"
#include <memory>
#include "rocketlauncher.h"


class CWeaponFakeGrenade;


class CWeaponMagazinedWGrenade : public CWeaponShellReload,
								 public CRocketLauncher
{
	typedef CWeaponMagazined inherited;
public:
	CWeaponMagazinedWGrenade(ESoundTypes eSoundType = SOUND_TYPE_WEAPON_SUBMACHINEGUN);
	virtual ~CWeaponMagazinedWGrenade();

	virtual void Load(LPCSTR section);
	void LoadLauncherKoeffs();
	virtual BOOL net_Spawn(CSE_Abstract* DC);
	virtual void net_Destroy();
	virtual void net_Export(NET_Packet& P);
	virtual void net_Import(NET_Packet& P);

	virtual void OnH_B_Independent(bool just_before_destroy);

	virtual void save(NET_Packet& output_packet);
	virtual void load(IReader& input_packet);


	virtual bool Attach(PIItem pIItem, bool b_send_event);
	virtual bool Detach(LPCSTR item_section_name, bool b_spawn_item);
	virtual bool CanAttach(PIItem pIItem);
	virtual bool CanDetach(LPCSTR item_section_name);
	virtual void InitAddons();
	virtual bool UseScopeTexture();
	virtual float CurrentZoomFactor();
	virtual u8 GetCurrentHudOffsetIdx();
	virtual void FireEnd();
	void LaunchGrenade();

	virtual void OnStateSwitch(u32 S, u32 oldState);

	virtual void switch2_Reload();
	virtual void switch2_StartAim();
	virtual void switch2_EndAim();


	virtual void state_Fire(float dt);
	virtual void OnShot();
	virtual void OnEvent(NET_Packet& P, u16 type);
	virtual void ReloadMagazine();

	virtual bool Action(u16 cmd, u32 flags);

	//переключение в режим подствольника
	virtual bool SwitchMode(bool force = false);
	void PerformSwitchGL();
	void OnAnimationEnd(u32 state);
	virtual void OnMagazineEmpty();
	virtual bool GetBriefInfo(II_BriefInfo& info);

	virtual bool IsNecessaryItem(const shared_str& item_sect);
	virtual float Weight() const;
	//виртуальные функции для проигрывания анимации HUD
	virtual void PlayAnimShow();
	virtual void PlayAnimHide();
	virtual void PlayAnimReload();
	virtual void PlayAnimIdle();
	virtual void PlayAnimShoot();
	virtual void PlayAnimModeSwitch();
	virtual void PlayAnimFireModeSwitch();
	virtual bool TryPlayAnimBore();

	virtual CWeaponMagazinedWGrenade* cast_weapon_magazined_w_grenade() { return this; }

	//Script exports
	int ClampShotgunAmmo(int count) const;
	void SetAmmoElapsed2(int ammo_count);
	void AmmoTypeForEach2(const ::luabind::functor<bool>& funct);
	virtual void SetAmmoType2(u8 type) { m_ammoType2 = type; };
	u8 GetAmmoType2() { return m_ammoType2; };
	int GetAmmoCount2(u8 ammo2_type) const;

	IC int GetAmmoElapsed2() const
	{
		return iAmmoElapsed2;
	}

	IC int GetAmmoMagSize2() const
	{
		return iMagazineSize2;
	}

	IC bool GetGrenadeLauncherMode() const
	{
		return m_supportsUBSG ? (m_bShotgunMode && m_secondaryIsGrenade) : m_bGrenadeMode;
	}

	IC void SetGrenadeLauncherMode(bool mode)
	{
		if (!IsGrenadeLauncherAttached())
			return;

		if (mode != GetGrenadeLauncherMode())
			PerformSwitchGL();
	}

#ifdef CROCKETLAUNCHER_CHANGE
	virtual void UnloadRocket();
#endif

	bool HasUnderbarrel() const { return IsGrenadeLauncherAttached() || (m_supportsUBSG && IsShotgunAttached()); }
	bool GetShotgunMode() const { return m_bShotgunMode && !m_secondaryIsGrenade; }
	void SetShotgunMode(bool mode)
	{
		if (m_supportsUBSG && IsShotgunAttached() && mode != m_bShotgunMode && GetState() == eIdle && !IsPending())
			PerformSwitchSG();
	}
	void Reload() override;
	void UnloadMagazine(bool spawn_ammo = true) override;
	Fmatrix RayTransform() override;
	const Fvector& get_CurrentFirePoint() override
	{
		return m_bShotgunMode ? get_LastFP2() : CWeaponMagazined::get_CurrentFirePoint();
	}
	void PlaySoundShot() override
	{
		if (m_supportsUBSG) return CWeaponShellReload::PlaySoundShot();
		CWeaponMagazined::PlaySoundShot();
	}
	void OnMotionMark(u32 state, const motion_marks& marks, float start, float end) override
	{
		if (GetShotgunMode() && m_bTriStateReload && state == eReload)
			return CWeaponShellReload::OnMotionMark(state, marks, start, end);
		CWeaponMagazined::OnMotionMark(state, marks, start, end);
	}
private:
	// Only sections with underbarrel_shotgun_status use the dual-capable reload and firing paths.
	bool m_supportsUBSG = false;
	bool m_bShotgunMode = false;
	bool m_secondaryIsGrenade = false;
	bool m_grenadeRocketPending = false;
	bool m_cancelPendingRocket = false;
	bool m_bUBSGIsMagFed = false;
	int iMagazineSizeShotgun = 0;
	xr_vector<shared_str> m_shotgunAmmoTypes;
	xr_vector<shared_str> m_grenadeAmmoTypes;
	struct SShotgunParams
	{
		CameraRecoil recoil;
		CameraRecoil zoomRecoil;
		int baseDispersionedBulletsCount = 0;
		float oldBulletSpeed = 0.f;
		Fvector4 hitPower;
		Fvector4 hitPowerCritical;
		float crosshairInertion;
		float zoomRotateTime;
		float hitImpulse;
		float fireDistance;
		float bulletSpeed;
		float shotTime;
		float dispersion;
	};
	std::unique_ptr<SShotgunParams> m_shotgunParams;
	void SwapShotgunParams();
	void LoadShotgunParams(LPCSTR weaponSection);
	void PerformSwitchSG();
	void EnsureGrenadeRocket();
	void RefreshSecondaryAmmo(bool grenade);
	int GetSecondaryCapacity() const { return m_secondaryIsGrenade ? 1 : iMagazineSizeShotgun; }
	void UpdateLoadedGrenadeVisibility();
	void switch2_StartReload();
	void switch2_AddCartgidge();
	void switch2_EndReload();
	void PlayAnimOpenWeapon() override;
	void PlayAnimAddOneCartridgeWeapon() override;
	struct SLoadedAmmo
	{
		bool pending = false;
		bool shotgunMode = false;
		int elapsed = 0;
		u32 inactiveElapsed = 0;
		u8 type = 0;
		u8 inactiveType = 0;
		xr_vector<u8> shellTypes;
	} m_loadedAmmo;
	void RestoreShotgunAmmo(const xr_vector<u8>& types);
	void WriteShotgunAmmo(NET_Packet& P);
	void ubsg_Load(LPCSTR section);
	void ubsg_net_Destroy();
	BOOL ubsg_net_Spawn(CSE_Abstract* DC);
	void ubsg_switch2_Reload();
	void ubsg_OnStateSwitch(u32 S, u32 oldState);
	void ubsg_OnShot();
	void ubsg_PlayAnimFireModeSwitch();
	bool ubsg_SwitchMode(bool force);
	bool ubsg_Action(u16 cmd, u32 flags);
	void ubsg_state_Fire(float dt);
	void ubsg_OnEvent(NET_Packet& packet, u16 type);
	void ubsg_LaunchGrenade();
	void ubsg_UnloadRocket();
	void ubsg_FireEnd();
	void ubsg_ReloadMagazine();
	void ubsg_OnAnimationEnd(u32 state);
	void ubsg_OnH_B_Independent(bool just_before_destroy);
	bool ubsg_CanAttach(PIItem item);
	bool ubsg_CanDetach(LPCSTR section);
	bool ubsg_Attach(PIItem item, bool sendEvent);
	bool ubsg_Detach(LPCSTR section, bool spawnItem);
	void ubsg_InitAddons();
	bool ubsg_UseScopeTexture();
	float ubsg_CurrentZoomFactor();
	void ubsg_PlayAnimShow();
	void ubsg_PlayAnimHide();
	void ubsg_PlayAnimReload();
	void ubsg_PlayAnimIdle();
	void ubsg_PlayAnimShoot();
	void ubsg_PlayAnimModeSwitch();
	bool ubsg_TryPlayAnimBore();
	void ubsg_save(NET_Packet& output_packet);
	void ubsg_load(IReader& input_packet);
	void ubsg_net_Export(NET_Packet& P);
	void ubsg_net_Import(NET_Packet& P);
	float ubsg_Weight() const;
	bool ubsg_install_upgrade_ammo_class(LPCSTR section, bool test);
	bool ubsg_install_upgrade_impl(LPCSTR section, bool test);
	bool ubsg_GetBriefInfo(II_BriefInfo& info);

	virtual void net_Spawn_install_upgrades(Upgrades_type saved_upgrades);
	virtual bool install_upgrade_impl(LPCSTR section, bool test);
	virtual bool install_upgrade_ammo_class(LPCSTR section, bool test);

public:
	//дополнительные параметры патронов 
	//для подствольника
	//-	CWeaponAmmo*			m_pAmmo2;
	xr_vector<shared_str> m_ammoTypes2;
	u8 m_ammoType2;

	int iMagazineSize2 = 0;
	xr_vector<CCartridge> m_magazine2;

	bool m_bGrenadeMode;

	CCartridge m_DefaultCartridge2;
	u16 iAmmoElapsed2 = 0;

	virtual void UpdateGrenadeVisibility(bool visibility);

protected:
	void ApplyLauncherKoeffs();
	void ResetLauncherKoeffs();
};
