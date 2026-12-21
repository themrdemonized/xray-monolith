#include "stdafx.h"
#include "WeaponMagazinedWGrenade.h"
#include "weaponshotgun.h"
#include "entity.h"
#include "ParticlesObject.h"
#include "xrserver_objects_alife_items.h"
#include "Actor.h"
#include "xr_level_controller.h"
#include "level.h"
#include "object_broker.h"
#include "game_base_space.h"
#include "../xrphysics/MathUtils.h"
#include "player_hud.h"
#include "../build_config_defines.h"
#include "GrenadeLauncher.h"
#include "ExplosiveRocket.h"
#include "inventory.h"
#include "string_table.h"

#ifdef DEBUG
#	include "phdebug.h"
#endif

extern BOOL g_aimmode_remember;
extern BOOL g_launcher_dynamic_range_zoom;

void CWeaponMagazinedWGrenade::ubsg_Load(LPCSTR section)
{
	CWeaponShellReload::Load(section);

	CRocketLauncher::Load(section);
	if (m_eGrenadeLauncherStatus != ALife::eAddonDisabled)
	{
		m_sounds.LoadSound(section, "snd_shoot_grenade", "sndShotG", true, m_eSoundShot);
		m_sounds.LoadSound(section, "snd_reload_grenade", "sndReloadG", true, m_eSoundReload);
		m_sFlameParticles2 = pSettings->r_string(section, "grenade_flame_particles");
	}

	m_sounds.LoadSound(section, "snd_shoot_shotgun", "sndShotS", true, m_eSoundShot);
	m_sounds.LoadSound(section, "snd_reload_shotgun", "sndReloadS", true, m_eSoundReload);
	m_sounds.LoadSound(section, "snd_switch", "sndSwitch", true, m_eSoundReload);

	m_bUBSGIsMagFed = READ_IF_EXISTS(pSettings, r_bool, section, "ubsg_mag_fed", false);
	m_bTriStateReload = false;
	if (!m_bUBSGIsMagFed)
	{
		m_sounds.LoadSound(section, "snd_open_weapon", "sndOpenS", false, m_eSoundOpen);
		m_sounds.LoadSound(section, "snd_add_cartridge", "sndAddCartridgeS", false, m_eSoundAddCartridge);
		m_sounds.LoadSound(section, "snd_close_weapon", "sndCloseS", false, m_eSoundClose);
		m_sounds.LoadSound(section, "snd_close_weapon_empty", "sndCloseEmptyS", false, m_eSoundClose);
	}
	if (m_eGrenadeLauncherStatus == ALife::eAddonPermanent)
	{
		// permanent launchers get their speed from the weapon config
		CRocketLauncher::m_fLaunchSpeed = pSettings->r_float(section, "grenade_vel");
	}

	LoadLauncherKoeffs();

	LoadShotgunParams(section);

	m_ammoTypes2.clear();

	LPCSTR S = pSettings->r_string(section, "ammo_class_sg");
	if (S && S[0])
	{
		string128 _ammoItem;
		int count = _GetItemCount(S);
		for (int it = 0; it < count; ++it)
		{
			_GetItem(S, it, _ammoItem);
			m_ammoTypes2.push_back(_ammoItem);
		}
	}

	iMagazineSize2 = iMagazineSize;
	iMagazineSizeShotgun = pSettings->r_s32(section, "ammo_mag_size_s");
	R_ASSERT2(!m_ammoTypes2.empty() && m_ammoTypes2.size() <= 0xff, "Invalid ammo_class_sg");
	R_ASSERT2(iMagazineSizeShotgun > 0 && iMagazineSizeShotgun <= CSE_ALifeItemWeaponMagazinedWGL::eMaxShotgunShells, "Invalid ammo_mag_size_s");
	// keep both ammo lists available but only one secondary magazine can be fitted
	m_shotgunAmmoTypes = m_ammoTypes2;
	m_grenadeAmmoTypes.clear();
	if (m_eGrenadeLauncherStatus != ALife::eAddonDisabled)
	{
		LPCSTR grenades = pSettings->r_string(section, "grenade_class");
		for (int i = 0, count = _GetItemCount(grenades); i < count; ++i)
		{
			string128 ammo;
			_GetItem(grenades, i, ammo);
			m_grenadeAmmoTypes.push_back(ammo);
		}
		R_ASSERT2(!m_grenadeAmmoTypes.empty(), "Dual underbarrel needs grenade_class");
		if (ShotgunAttachable() && GrenadeLauncherAttachable())
			R_ASSERT2(m_sGrenadeLauncherName != m_sShotgunName, "UBGL and UBSG need different addon sections");
	}
	R_ASSERT2(!(IsShotgunAttached() && IsGrenadeLauncherAttached()), "Only one underbarrel can be attached");
	RefreshSecondaryAmmo(IsGrenadeLauncherAttached());
}

// switch ammo lists only after the old underbarrel has been unloaded or during state restoration
void CWeaponMagazinedWGrenade::RefreshSecondaryAmmo(bool grenade)
{
	if (m_shotgunAmmoTypes.empty() || grenade == m_secondaryIsGrenade)
		return;
	if (m_bShotgunMode)
		PerformSwitchSG();
	m_secondaryIsGrenade = grenade;
	m_ammoTypes2 = grenade ? m_grenadeAmmoTypes : m_shotgunAmmoTypes;
	R_ASSERT(!m_ammoTypes2.empty());
	m_magazine2.clear();
	m_ammoType2 = 0;
	iAmmoElapsed2 = 0;
	m_DefaultCartridge2.Load(m_ammoTypes2[0].c_str(), 0, m_APk);
	m_BriefInfo_CalcFrame = 0;
}

void CWeaponMagazinedWGrenade::ubsg_net_Destroy()
{
	// clear the pending marker when the level tears down the rocket owner
	m_grenadeRocketPending = false;
	m_cancelPendingRocket = false;
	CWeaponShellReload::net_Destroy();
}

BOOL CWeaponMagazinedWGrenade::ubsg_net_Spawn(CSE_Abstract* DC)
{
	CSE_ALifeItemWeaponMagazinedWGL* const weapon = smart_cast<CSE_ALifeItemWeaponMagazinedWGL*>(DC);
	R_ASSERT(weapon);
	if (IsGameTypeSingle())
		CWeaponShellReload::net_Spawn_install_upgrades(weapon->m_upgrades);

	const u16 activeCount = weapon->a_elapsed;
	const u8 activeType = weapon->ammo_type;
	// the base spawn expects rifle ammo even when the save has the underbarrel selected
	// restore both magazines after it finishes rebuilding the rifle magazine
	if (weapon->m_bGrenadeMode)
	{
		weapon->a_elapsed = weapon->m_bHasAmmoData ? weapon->m_inactiveAmmoElapsed : 0;
		weapon->ammo_type = weapon->m_bHasAmmoData ? weapon->m_inactiveAmmoType : 0;
	}
	if (weapon->ammo_type >= m_ammoTypes.size())
		weapon->ammo_type = 0;
	const BOOL result = CWeaponShellReload::net_Spawn(DC);
	weapon->a_elapsed = activeCount;
	weapon->ammo_type = activeType;
	if (!result) return FALSE;

	const bool mode = m_loadedAmmo.pending ? m_loadedAmmo.shotgunMode : weapon->m_bGrenadeMode;
	const int count = m_loadedAmmo.pending ? m_loadedAmmo.elapsed : activeCount;
	const u8 type = m_loadedAmmo.pending ? m_loadedAmmo.type : activeType;
	const u32 inactiveCount = m_loadedAmmo.pending ? m_loadedAmmo.inactiveElapsed :
		(weapon->m_bHasAmmoData ? weapon->m_inactiveAmmoElapsed : weapon->a_elapsed_grenades.grenades_count);
	const u8 inactiveType = m_loadedAmmo.pending ? m_loadedAmmo.inactiveType :
		(weapon->m_bHasAmmoData ? weapon->m_inactiveAmmoType : weapon->a_elapsed_grenades.grenades_type);

	m_ammoType = mode ? inactiveType : type;
	m_ammoType2 = mode ? type : inactiveType;
	if (m_ammoType >= m_ammoTypes.size()) m_ammoType = 0;
	if (m_ammoType2 >= m_ammoTypes2.size()) m_ammoType2 = 0;
	m_DefaultCartridge.Load(m_ammoTypes[m_ammoType].c_str(), m_ammoType, m_APk);
	m_DefaultCartridge2.Load(m_ammoTypes2[m_ammoType2].c_str(), m_ammoType2, m_APk);
	m_magazine.clear();
	m_magazine2.clear();
	SetAmmoElapsed(mode ? int(_min(inactiveCount, u32(iMagazineSize2))) : clampr(count, 0, iMagazineSize2));
	// use the capacity of the installed attachment while rebuilding its magazine
	SetAmmoElapsed2(mode ? clampr(count, 0, GetSecondaryCapacity()) : int(_min(inactiveCount, u32(GetSecondaryCapacity()))));

	if (m_loadedAmmo.pending)
		RestoreShotgunAmmo(m_loadedAmmo.shellTypes);
	else if (weapon->m_bHasAmmoData)
		RestoreShotgunAmmo(weapon->m_shotgunAmmoIDs);

	// a saved secondary mode can now belong to either attachment
	if (mode && HasUnderbarrel())
		PerformSwitchSG();
	m_loadedAmmo.pending = false;
	m_loadedAmmo.shellTypes.clear();
	SetPending(FALSE);
	UpdateLoadedGrenadeVisibility();
	EnsureGrenadeRocket();
	return result;
}

// apply the selected shell type before the inherited reload checks inventory ammo
void CWeaponMagazinedWGrenade::Reload()
{
	if (!m_supportsUBSG) return CWeaponMagazined::Reload();
	// only shells use the per-cartridge ammo selection path
	if (GetShotgunMode() && !m_bUBSGIsMagFed && m_set_next_ammoType_on_reload != undefined_ammo_type)
	{
		if (m_set_next_ammoType_on_reload < m_ammoTypes.size())
			m_ammoType = m_set_next_ammoType_on_reload;
		m_set_next_ammoType_on_reload = undefined_ammo_type;
	}
	CWeaponShellReload::Reload();
}

void CWeaponMagazinedWGrenade::ubsg_switch2_Reload()
{
	VERIFY(GetState() == eReload);
	if (m_sub_state == eSubstateReloadUnjam)
		return CWeaponShellReload::switch2_Reload();

	if (m_bShotgunMode)
	{
		if (GetGrenadeLauncherMode())
		{
			m_needReload = true;
			PlaySound("sndReloadG", get_LastFP2());
			PlayHUDMotion("anm_reload_g", TRUE, this, GetState());
			SetPending(TRUE);
			return;
		}
		if (m_bUBSGIsMagFed)
		{
			m_needReload = true;
			PlaySound("sndReloadS", get_LastFP2());
			PlayHUDMotion("anm_reload_sg", TRUE, this, GetState());
			SetPending(TRUE);
		}
		else
		{

			TriStateReload();
		}
	}
	else
	{
		CWeaponShellReload::switch2_Reload();
	}
}


void CWeaponMagazinedWGrenade::switch2_StartReload()
{
	if (m_bShotgunMode)
	{
		BeginReloadWasEmpty = !m_magazine.size();
		PlaySound("sndOpenS", get_LastFP2());
		VERIFY(GetState() == eReload);
		ClickInterruptFlag = false;
		PlayHUDMotion("anm_reload_w_sg_open", TRUE, this, GetState(), 1.f, 0.f, false);

		SetPending(TRUE);
	}
	else
	{
		CWeaponShellReload::switch2_StartReload();
	}
}

void CWeaponMagazinedWGrenade::switch2_AddCartgidge()
{
	if (m_bShotgunMode)
	{
		PlaySound("sndAddCartridgeS", get_LastFP2());
		VERIFY(GetState() == eReload);
		PlayHUDMotion("anm_reload_w_sg_add_cartridge", FALSE, this, GetState());

		SetPending(TRUE);
	}
	else
	{
		CWeaponShellReload::switch2_AddCartgidge();
	}
}

void CWeaponMagazinedWGrenade::PlayAnimOpenWeapon()
{
	CWeaponShellReload::PlayAnimShow();
}

void CWeaponMagazinedWGrenade::PlayAnimAddOneCartridgeWeapon()
{
	PlayAnimReload();
}

void CWeaponMagazinedWGrenade::switch2_EndReload()
{
	if (m_bShotgunMode)
	{
		SetPending(FALSE);
		if (BeginReloadWasEmpty && m_sounds.FindSoundItem("sndCloseEmptyS", false))
			PlaySound("sndCloseEmptyS", get_LastFP2());
		else
			PlaySound("sndCloseS", get_LastFP2());

		VERIFY(GetState() == eReload);
		ClickInterruptFlag = false;

		if (BeginReloadWasEmpty && HudAnimationExist("anm_reload_w_sg_close_empty"))
			PlayHUDMotion("anm_reload_w_sg_close_empty", FALSE, this, GetState());
		else
			PlayHUDMotion("anm_reload_w_sg_close", FALSE, this, GetState());
	}
	else
	{
		CWeaponShellReload::switch2_EndReload();
	}
}

void CWeaponMagazinedWGrenade::ubsg_OnStateSwitch(u32 S, u32 oldState)
{

	if (!m_bTriStateReload || S != eReload || m_sub_state == eSubstateReloadUnjam)
	{
		switch (S)
		{
		case eSwitch:
		{
			if (!SwitchMode())
			{
				SwitchState(eIdle);
				return;
			}
		}
		break;
		}
		CWeaponShellReload::OnStateSwitch(S, oldState);
		// refresh the loaded grenade mesh during reload and state changes
		UpdateLoadedGrenadeVisibility();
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

void CWeaponMagazinedWGrenade::ubsg_OnShot()
{
	if (m_bShotgunMode)
	{
		PlayAnimShoot();
		PlaySound("sndShotS", get_LastFP2());
		AddShotEffector();
		StartFlameParticles2();

		CGameObject* object = smart_cast<CGameObject*>(H_Parent());
		if (object)
		{
#ifdef EXTENDED_WEAPON_CALLBACKS
			const shared_str& ammo = m_magazine.empty() ? m_ammoTypes[m_ammoType] : m_magazine.back().m_ammoSect;
			object->callback(GameObject::eOnWeaponFired)(object->lua_game_object(), this->lua_game_object(), iAmmoElapsed, 0, *ammo, 0);
#else
			object->callback(GameObject::eOnWeaponFired)(object->lua_game_object(), this->lua_game_object(), iAmmoElapsed);
#endif
		}
	}
	else
		CWeaponShellReload::OnShot();
}

void CWeaponMagazinedWGrenade::ubsg_PlayAnimFireModeSwitch()
{
	if (!m_bShotgunMode)
	{
		if (!m_bHasDifferentFireModes) return;
		if (m_aFireModes.size() <= 1) return;
		if (GetState() != eIdle) return;

		if (HudAnimationExist("anm_switch_mode_w_sg"))
		{
			SetPending(TRUE);
			iAmmoElapsed == 0 && HudAnimationExist("anm_switch_mode_w_sg_empty")
				? PlayHUDMotion("anm_switch_mode_w_sg_empty", TRUE, this, eSwitchMode)
				: PlayHUDMotion("anm_switch_mode_w_sg", TRUE, this, eSwitchMode);
		}
		else
			UpdateFireMode();

		if (m_sounds.FindSoundItem("sndSwitchMode", false))
			PlaySound("sndSwitchMode", get_LastFP());
	}
}

bool CWeaponMagazinedWGrenade::ubsg_SwitchMode(bool force)
{
	bool bUsefulStateToSwitch = (eIdle == GetState() && !IsPending());

	if (!force && !bUsefulStateToSwitch)
		return false;

	// either attachment can select the shared secondary magazine
	if (!HasUnderbarrel())
		return false;

	SetPending(TRUE);

	PerformSwitchSG();

	PlaySound("sndSwitch", get_LastFP());

	PlayAnimModeSwitch();

	return true;
}

// Swap the full difficulty tables so returning to rifle mode restores every value.
void CWeaponMagazinedWGrenade::SwapShotgunParams()
{
	SShotgunParams& params = *m_shotgunParams;
	swap(cam_recoil, params.recoil);
	swap(zoom_cam_recoil, params.zoomRecoil);
	swap(m_crosshair_inertion, params.crosshairInertion);
	swap(m_zoom_params.m_fZoomRotateTime, params.zoomRotateTime);
	swap(fHitImpulse, params.hitImpulse);
	swap(fireDistance, params.fireDistance);
	swap(m_fStartBulletSpeed, params.bulletSpeed);
	swap(m_iBaseDispersionedBulletsCount, params.baseDispersionedBulletsCount);
	swap(m_fOldBulletSpeed, params.oldBulletSpeed);
	swap(fOneShotTime, params.shotTime);
	swap(fireDispersionBase, params.dispersion);
	swap(fvHitPower, params.hitPower);
	swap(fvHitPowerCritical, params.hitPowerCritical);
}

extern BOOL useSeparateUBGLKeybind;
void CWeaponMagazinedWGrenade::PerformSwitchSG()
{
	m_bShotgunMode = !m_bShotgunMode;
	m_bGrenadeMode = GetGrenadeLauncherMode();
	// only use shell-by-shell reload when the non-mag-fed UBSG is selected, not for the rifle
	m_bTriStateReload = GetShotgunMode() && !m_bUBSGIsMagFed;
	m_BriefInfo_CalcFrame = 0;

	if (GetShotgunMode())
		ResetSilencerKoeffs();
	else if (!m_secondaryIsGrenade && IsSilencerAttached())
		ApplySilencerKoeffs();

	if (useSeparateUBGLKeybind) {
		u8 newzoomtype = 0;

		if (g_aimmode_remember)
		{
			newzoomtype = zoomTypeBeforeLauncher;
		}

		SetZoomType(m_bShotgunMode ? 2 : newzoomtype);
	} else {
		SetZoomType(m_bShotgunMode ? 2 : 0);
	}

	UpdateUIScope();

	// grenades have one chamber while the shotgun keeps its configured capacity
	iMagazineSize = m_bShotgunMode ? GetSecondaryCapacity() : iMagazineSize2;

	m_ammoTypes.swap(m_ammoTypes2);

	swap(m_ammoType, m_ammoType2);
	swap(m_DefaultCartridge, m_DefaultCartridge2);

	// grenade mode must never borrow shotgun recoil or damage values
	if (!m_secondaryIsGrenade && m_shotgunParams)
		SwapShotgunParams();

	m_magazine.swap(m_magazine2);
	iAmmoElapsed = (int)m_magazine.size();
	// both counts must follow the swapped magazines so the inactive ammo query stays correct
	iAmmoElapsed2 = u16(m_magazine2.size());
	m_set_next_ammoType_on_reload = undefined_ammo_type;
}

bool CWeaponMagazinedWGrenade::ubsg_Action(u16 cmd, u32 flags)
{
	// grenades launch once per trigger press while the UBSG keeps the normal bullet firing path
	if (GetGrenadeLauncherMode() && cmd == kWPN_FIRE)
	{
		if (IsPending()) return false;
		if (ParentIsActor() && Actor()->is_safemode())
		{
			Actor()->set_safemode(false);
			if (iAmmoElapsed) return false;
		}
		if (flags & CMD_START)
		{
			if (iAmmoElapsed) LaunchGrenade();
			else Reload();
		}
		return true;
	}

	if (GetShotgunMode())
		return CWeaponShellReload::Action(cmd, flags);

	return CWeaponMagazined::Action(cmd, flags);
}

void CWeaponMagazinedWGrenade::ubsg_state_Fire(float dt)
{
	// Grenade fire is handled by LaunchGrenade, never by the bullet path.
	if (!GetGrenadeLauncherMode())
		CWeaponMagazined::state_Fire(dt);
}

void CWeaponMagazinedWGrenade::ubsg_OnEvent(NET_Packet& packet, u16 type)
{
	CWeaponShellReload::OnEvent(packet, type);
	switch (type)
	{
	case GE_OWNERSHIP_TAKE:
		CRocketLauncher::AttachRocket(packet.r_u16(), this);
		m_grenadeRocketPending = false;
		// a late spawn may arrive after the grenade was unloaded or the UBGL detached
		if (m_cancelPendingRocket || !IsGrenadeLauncherAttached() || (m_bShotgunMode ? m_magazine.empty() : m_magazine2.empty()))
			ubsg_UnloadRocket();
		m_cancelPendingRocket = false;
		UpdateLoadedGrenadeVisibility();
		break;
	case GE_OWNERSHIP_REJECT:
	case GE_LAUNCH_ROCKET:
	{
		const bool launch = type == GE_LAUNCH_ROCKET;
		CRocketLauncher::DetachRocket(packet.r_u16(), launch);
		if (launch)
		{
			PlayAnimShoot();
			PlaySound("sndShotG", get_LastFP2());
			AddShotEffector();
			StartFlameParticles2();
		}
		// a replacement ammo type may have finished loading while the old rocket was being rejected
		if (!launch) EnsureGrenadeRocket();
		UpdateLoadedGrenadeVisibility();
		break;
	}
	}
}

Fmatrix CWeaponMagazinedWGrenade::RayTransform()
{
	if (!m_supportsUBSG) return CWeapon::RayTransform();
	if (GetGrenadeLauncherMode() && GetHUDmode())
	{
		attachable_hud_item* item = HudItemData();
		// use the normal HUD muzzle because the shotgun branch is hidden with a UBGL fitted
		const u16 bone = item->m_measures.m_fire_bone;
		R_ASSERT2(bone != BI_NONE, "fire_bone is missing from the HUD model");
		R_ASSERT2(item->m_model->LL_GetBoneVisible(bone), "fire_bone must stay visible while using the UBGL");
		return CWeapon::RayTransform(false);
	}
	// rifle and shotgun still use their original muzzle selection
	return CWeapon::RayTransform(m_bShotgunMode);
}

void CWeaponMagazinedWGrenade::ubsg_LaunchGrenade()
{
	if (!getRocketCount()) return;
	R_ASSERT(GetGrenadeLauncherMode());
	{
#ifdef CROCKETLAUNCHER_CHANGE
		LPCSTR ammo_name = m_ammoTypes[m_ammoType].c_str();
		float launch_speed = READ_IF_EXISTS(pSettings, r_float, ammo_name, "ammo_grenade_vel", CRocketLauncher::m_fLaunchSpeed);
#endif
		Fvector p1, d;
		// use the visible rifle HUD muzzle and the normal UBGL world fire point
		p1.set(GetHUDmode() ? get_LastFP() : get_LastFP2());
		d.set(get_LastFD());
		CEntity* E = smart_cast<CEntity*>(H_Parent());

		if (!E)
			return;
		E->g_fireParams(this, p1, d);
		if (IsGameTypeSingle())
			p1.set(GetHUDmode() ? get_LastFP() : get_LastFP2());

		// catch invalid launch data here instead of letting a bad velocity reach explosion physics later
		R_ASSERT2(_valid(p1), "UBSG invalid grenade launch position");
		R_ASSERT2(_valid(d) && d.square_magnitude() > EPS_S, "UBSG invalid grenade launch direction");
#ifdef CROCKETLAUNCHER_CHANGE
		R_ASSERT2(_valid(launch_speed) && launch_speed > 0.f, "UBSG invalid grenade launch speed");
#endif

		Fmatrix launch_matrix;
		launch_matrix.identity();
		launch_matrix.k.set(d);
		Fvector::generate_orthonormal_basis(launch_matrix.k,
											launch_matrix.j,
											launch_matrix.i);

		launch_matrix.c.set(p1);

		if (IsGameTypeSingle() && IsZoomed() && smart_cast<CActor*>(H_Parent()) && g_launcher_dynamic_range_zoom)
		{
			H_Parent()->setEnabled(FALSE);
			setEnabled(FALSE);

			collide::rq_result RQ;
			BOOL HasPick = Level().ObjectSpace.RayPick(p1, d, 300.0f, collide::rqtStatic, RQ, this);

			setEnabled(TRUE);
			H_Parent()->setEnabled(TRUE);

			if (HasPick)
			{
				Fvector Transference;
				Transference.mul(d, RQ.range);
				Fvector res[2];
#ifdef CROCKETLAUNCHER_CHANGE
				u8 canfire0 = TransferenceAndThrowVelToThrowDir(Transference, launch_speed, EffectiveGravity(), res);
#else
				u8 canfire0 = TransferenceAndThrowVelToThrowDir(Transference,
																CRocketLauncher::m_fLaunchSpeed,
																EffectiveGravity(),
																res);
#endif

				if (canfire0 != 0)
				{
					d = res[0];
				};
			}
		};

		d.normalize();
#ifdef CROCKETLAUNCHER_CHANGE
		d.mul(launch_speed);
#else
		d.mul(CRocketLauncher::m_fLaunchSpeed);
#endif
		VERIFY2(_valid(launch_matrix), "CWeaponMagazinedWGrenade::SwitchState. Invalid launch_matrix!");
		R_ASSERT2(_valid(d) && d.square_magnitude() > EPS_S, "UBSG invalid grenade velocity after ballistic aiming");
		CExplosiveRocket* pGrenade = smart_cast<CExplosiveRocket*>(getCurrentRocket());
		VERIFY(pGrenade);
		pGrenade->SetInitiator(H_Parent()->ID());

		if (!Local() || !OnServer())
		{
			// Keep the rocket selectable until the server confirms the launch.
			getCurrentRocket()->SetLaunchParams(launch_matrix, d, zero_vel);
			return;
		}

		CRocketLauncher::LaunchRocket(launch_matrix, d, zero_vel);
		dropCurrentRocket();
		VERIFY(m_magazine.size());
		m_magazine.pop_back();
		--iAmmoElapsed;
		VERIFY((u32) iAmmoElapsed == m_magazine.size());

		NET_Packet P;
		u_EventGen(P, GE_LAUNCH_ROCKET, ID());
		P.w_u16(pGrenade->ID());
		u_EventSend(P);
	}
}

// create one fake grenade entity for the loaded cartridge and wait for its ownership event
void CWeaponMagazinedWGrenade::EnsureGrenadeRocket()
{
	if (!IsGrenadeLauncherAttached() || !m_secondaryIsGrenade || getRocketCount() || m_grenadeRocketPending)
		return;
	const auto& magazine = m_bShotgunMode ? m_magazine : m_magazine2;
	if (magazine.empty() || !OnServer()) return;
	const shared_str section = pSettings->r_string(magazine.back().m_ammoSect, "fake_grenade_name");
	m_grenadeRocketPending = true;
	CRocketLauncher::SpawnRocket(section, this);
}

void CWeaponMagazinedWGrenade::ubsg_UnloadRocket()
{
	// Clients wait for the ownership event even if their magazine still looks empty.
	if (!OnServer()) return;

	if (m_grenadeRocketPending) m_cancelPendingRocket = true;
	while (getRocketCount())
	{
		// DetachRocket also searches this list. Keep the rocket out of firing selection until rejection.
		CCustomRocket* rocket = getCurrentRocket();
		m_launched_rockets.push_back(rocket);
		dropCurrentRocket();

		NET_Packet packet;
		u_EventGen(packet, GE_OWNERSHIP_REJECT, ID());
		packet.w_u16(rocket->ID());
		u_EventSend(packet);
	}
}

void CWeaponMagazinedWGrenade::ubsg_FireEnd()
{
	if (m_bShotgunMode)
	{
		CWeapon::FireEnd();
	}
	else
		CWeaponShellReload::FireEnd();
}

void CWeaponMagazinedWGrenade::ubsg_ReloadMagazine()
{
	CWeaponShellReload::ReloadMagazine();
	EnsureGrenadeRocket();
}

void CWeaponMagazinedWGrenade::UnloadMagazine(bool spawn_ammo)
{
	if (!m_supportsUBSG) return CWeaponMagazined::UnloadMagazine(spawn_ammo);
	if (GetGrenadeLauncherMode()) ubsg_UnloadRocket();
	CWeaponShellReload::UnloadMagazine(spawn_ammo);
	UpdateLoadedGrenadeVisibility();
}

void CWeaponMagazinedWGrenade::ubsg_OnAnimationEnd(u32 state)
{
	switch (state)
	{
	case eSwitch:
		{
			SetPending(FALSE);
			SwitchState(eIdle);
		}
		break;
	case eFire:
		{
		}
		break;
	}
	CWeaponShellReload::OnAnimationEnd(state);
}

void CWeaponMagazinedWGrenade::ubsg_OnH_B_Independent(bool just_before_destroy)
{
	CWeaponShellReload::OnH_B_Independent(just_before_destroy);

	SetPending(FALSE);
	if (m_bShotgunMode)
	{
		SetState(eIdle);
		SetPending(FALSE);
	}
}

bool CWeaponMagazinedWGrenade::ubsg_CanAttach(PIItem item)
{
	if (!item) return false;
	CGrenadeLauncher* addon = smart_cast<CGrenadeLauncher*>(item);
	if (!addon) return CWeaponShellReload::CanAttach(item);
	if (HasUnderbarrel() || IsPending() || (GetState() != eIdle && GetState() != eHidden))
		return false;
	const shared_str section = item->object().cNameSect();
	return (m_eShotgunStatus == ALife::eAddonAttachable && section == m_sShotgunName) ||
		(m_eGrenadeLauncherStatus == ALife::eAddonAttachable && section == m_sGrenadeLauncherName);
}

bool CWeaponMagazinedWGrenade::ubsg_CanDetach(LPCSTR section)
{
	if (!section || !*section) return false;
	// Disabled and permanent addons have no detachable section name.
	const shared_str addon(section);
	const bool shotgun = addon == m_sShotgunName;
	const bool grenade = addon == m_sGrenadeLauncherName;
	if (!shotgun && !grenade) return CWeaponShellReload::CanDetach(section);
	if (IsPending() || (GetState() != eIdle && GetState() != eHidden)) return false;
	return (shotgun && m_eShotgunStatus == ALife::eAddonAttachable && IsShotgunAttached()) ||
		(grenade && m_eGrenadeLauncherStatus == ALife::eAddonAttachable && IsGrenadeLauncherAttached());
}

bool CWeaponMagazinedWGrenade::ubsg_Attach(PIItem item, bool sendEvent)
{
	if (!item) return false;
	CGrenadeLauncher* addon = smart_cast<CGrenadeLauncher*>(item);
	if (!addon) return CWeaponShellReload::Attach(item, sendEvent);
	if (!CanAttach(item)) return false;
	const bool grenade = item->object().cNameSect() == m_sGrenadeLauncherName;
	m_flagsAddOnState |= grenade ? CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher :
		CSE_ALifeItemWeapon::eWeaponAddonShotgun;
	InitAddons();
	UpdateAddonsVisibility();
	if (sendEvent && OnServer()) item->object().DestroyObject();
	if (GetState() == eIdle) PlayAnimIdle();
	return true;
}

bool CWeaponMagazinedWGrenade::ubsg_Detach(LPCSTR section, bool spawnItem)
{
	if (!section || !*section) return false;
	// Disabled and permanent addons have no detachable section name.
	const shared_str addon(section);
	const bool shotgun = addon == m_sShotgunName;
	const bool grenade = addon == m_sGrenadeLauncherName;
	if (!shotgun && !grenade) return CWeaponShellReload::Detach(section, spawnItem);
	if (!CanDetach(section)) return false;
	// keep the attachment kind until its ammo and firing parameters have been restored
	if (!m_bShotgunMode) PerformSwitchSG();
	UnloadMagazine();
	PerformSwitchSG();
	m_flagsAddOnState &= ~(grenade ? CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher :
		CSE_ALifeItemWeapon::eWeaponAddonShotgun);
	m_set_next_ammoType_on_reload = undefined_ammo_type;
	InitAddons();
	UpdateAddonsVisibility();
	if (GetState() == eIdle) PlayAnimIdle();
	return CInventoryItemObject::Detach(section, spawnItem);
}

void CWeaponMagazinedWGrenade::ubsg_InitAddons()
{
	CWeaponShellReload::InitAddons();
	if (GetShotgunMode())
		ResetSilencerKoeffs();

	R_ASSERT2(!(IsShotgunAttached() && IsGrenadeLauncherAttached()), "Only one underbarrel can be attached");
	RefreshSecondaryAmmo(IsGrenadeLauncherAttached());
	if (IsGrenadeLauncherAttached())
	{
		// Spawning a saved weapon bypasses Attach.
		if (GrenadeLauncherAttachable())
			CRocketLauncher::m_fLaunchSpeed = pSettings->r_float(*m_sGrenadeLauncherName, "grenade_vel");
		ApplyLauncherKoeffs();
	}
	else
		ResetLauncherKoeffs();
}

void CWeaponMagazinedWGrenade::LoadShotgunParams(LPCSTR weaponSection)
{
	// A permanent shotgun can specify a separate tuning section without a detachable item.
	LPCSTR section = READ_IF_EXISTS(pSettings, r_string, weaponSection, "shotgun_name", nullptr);
	if (!section || !*section)
		return;

	m_shotgunParams.reset(new SShotgunParams());
	SShotgunParams& params = *m_shotgunParams;
	LoadRecoilDispersion(section, params.recoil, params.zoomRecoil);
	LoadRecoil(section, params.recoil, params.zoomRecoil);
	LoadHitPower(section, params.hitPower, params.hitPowerCritical);
	params.crosshairInertion = READ_IF_EXISTS(pSettings, r_float, section, "crosshair_inertion", 5.91f);
	params.zoomRotateTime = pSettings->r_float(section, "zoom_rotate_time");
	params.hitImpulse = pSettings->r_float(section, "hit_impulse");
	params.fireDistance = pSettings->r_float(section, "fire_distance");
	params.bulletSpeed = pSettings->r_float(section, "bullet_speed");
	params.dispersion = deg2rad(pSettings->r_float(section, "fire_dispersion_base"));
	const float rpm = pSettings->r_float(section, "rpm");
	R_ASSERT2(rpm > 0.f, "Invalid underbarrel shotgun rpm");
	params.shotTime = 60.f / rpm;
}

bool CWeaponMagazinedWGrenade::ubsg_UseScopeTexture()
{
	if (HasUnderbarrel() && m_bShotgunMode) return false;

	return true;
};

float CWeaponMagazinedWGrenade::ubsg_CurrentZoomFactor()
{
	if (HasUnderbarrel() && m_bShotgunMode) return m_zoom_params.m_fScopeZoomFactor;
	return CWeaponShellReload::CurrentZoomFactor();
}

//виртуальные функции для проигрывания анимации HUD
void CWeaponMagazinedWGrenade::ubsg_PlayAnimShow()
{
	VERIFY(GetState() == eShowing);

	if (!m_bShotgunMode)
		HUD_VisualBulletUpdate();

	if (!m_bShotgunMode)
		iAmmoElapsed == 0 && HudAnimationExist("anm_show_empty_w_sg")
		? PlayHUDMotion("anm_show_empty_w_sg", FALSE, this, GetState(), 1.f, 0.f, false)
		: PlayHUDMotion("anm_show_w_sg", FALSE, this, GetState(), 1.f, 0.f, false);
	else

		iAmmoElapsed == 0 && HudAnimationExist("anm_show_empty_sg")
		? PlayHUDMotion("anm_show_empty_sg", FALSE, this, GetState(), 1.f, 0.f, false)
		: PlayHUDMotion("anm_show_sg", FALSE, this, GetState(), 1.f, 0.f, false);
}

void CWeaponMagazinedWGrenade::ubsg_PlayAnimHide()
{
	VERIFY(GetState() == eHiding);

	if (!m_bShotgunMode)
		iAmmoElapsed == 0 && HudAnimationExist("anm_hide_empty_w_sg")
		? PlayHUDMotion("anm_hide_empty_w_sg", TRUE, this, GetState())
		: PlayHUDMotion("anm_hide_w_sg", TRUE, this, GetState());
	else

		iAmmoElapsed == 0 && HudAnimationExist("anm_hide_empty_sg")
		? PlayHUDMotion("anm_hide_empty_sg", TRUE, this, GetState())
		: PlayHUDMotion("anm_hide_sg", TRUE, this, GetState());
}

void CWeaponMagazinedWGrenade::ubsg_PlayAnimReload()
{
	VERIFY(GetState() == eReload);

#ifdef NEW_ANIMS //AVO: use new animations
	if (bMisfire)
	{
		if (HudAnimationExist("anm_reload_misfire_w_sg"))
		{
			PlayHUDMotion("anm_reload_misfire_w_sg", TRUE, this, GetState());
			bClearJamOnly = true;
			return;
		}
		else
			PlayHUDMotion("anm_reload_w_sg", TRUE, this, GetState());
	}
	else
	{
		if (iAmmoElapsed == 0)
		{
			if (HudAnimationExist("anm_reload_empty_w_sg"))
				PlayHUDMotion("anm_reload_empty_w_sg", TRUE, this, GetState());
			else
				PlayHUDMotion("anm_reload_w_sg", TRUE, this, GetState());
		}
		else
		{
			PlayHUDMotion("anm_reload_w_sg", TRUE, this, GetState());
		}
	}
#else
	PlayHUDMotion("anm_reload_w_sg", TRUE, this, GetState());
#endif //-NEW_ANIMS
}

void CWeaponMagazinedWGrenade::ubsg_PlayAnimIdle()
{
	if (GetState() == eSwitch)
		return;

	if (IsZoomed())
	{
		if (m_bShotgunMode)

			iAmmoElapsed == 0 && HudAnimationExist("anm_idle_empty_sg_aim")
			? PlayHUDMotion("anm_idle_empty_sg_aim", TRUE, NULL, GetState())
			: PlayHUDMotion("anm_idle_sg_aim", TRUE, NULL, GetState());
		else
			iAmmoElapsed == 0 && HudAnimationExist("anm_idle_empty_w_sg_aim")
			? PlayHUDMotion("anm_idle_empty_w_sg_aim", TRUE, NULL, GetState())
			: PlayHUDMotion("anm_idle_w_sg_aim", TRUE, NULL, GetState());
	}
	else
	{
		int act_state = 0;
		CActor* pActor = smart_cast<CActor*>(H_Parent());
		if (pActor && pActor->AnyMove())
		{
			CEntity::SEntityState st;
			pActor->g_State(st);
			if (pActor->is_safemode())
				act_state = 0;
			else if (st.bSprint)
			{
				act_state = 1;
			}
			else if (!st.bCrouch)
			{
				act_state = 2;
			}
			else if (st.bCrouch)
			{
				act_state = 3;
			}
		}

		if (m_bShotgunMode)
		{
			if (act_state == 0 || blend_move_anims_enabled())
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_empty_sg")
				? PlayHUDMotion("anm_idle_empty_sg", TRUE, NULL, GetState())
				: PlayHUDMotion("anm_idle_sg", TRUE, NULL, GetState());
			else if (act_state == 1)
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_sprint_empty_sg")
				? PlayHUDMotion("anm_idle_sprint_empty_sg", TRUE, NULL, GetState())
				: PlayHUDMotion("anm_idle_sprint_sg", TRUE, NULL, GetState());
			else if (act_state == 2)
			{
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_moving_empty_sg")
					? PlayHUDMotion("anm_idle_moving_empty_sg", TRUE, NULL, GetState())
					: PlayHUDMotion("anm_idle_moving_sg", TRUE, NULL, GetState());
			}
			else if (act_state == 3)
			{
#ifdef NEW_ANIMS //AVO: custom move animation
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_moving_crouch_empty_sg")
					? PlayHUDMotion("anm_idle_moving_crouch_empty_sg", TRUE, NULL, GetState())
					: iAmmoElapsed == 0 && HudAnimationExist("anm_idle_moving_empty_sg") ? PlayHUDMotion("anm_idle_moving_empty_sg", TRUE, NULL, GetState(), .7f) : PlayHUDMotion("anm_idle_moving_sg", TRUE, NULL, GetState(), .7f);
#endif //-NEW_ANIMS
			}
		}
		else
		{
			if (act_state == 0 || blend_move_anims_enabled())
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_empty_w_sg")
					? PlayHUDMotion("anm_idle_empty_w_sg", TRUE, NULL, GetState())
					: PlayHUDMotion("anm_idle_w_sg", TRUE, NULL, GetState());
			else if (act_state == 1)
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_sprint_empty_w_sg")
					? PlayHUDMotion("anm_idle_sprint_empty_w_sg", TRUE, NULL, GetState())
					: PlayHUDMotion("anm_idle_sprint_w_sg", TRUE, NULL, GetState());
			else if (act_state == 2)
			{
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_moving_empty_w_sg")
					? PlayHUDMotion("anm_idle_moving_empty_w_sg", TRUE, NULL, GetState())
					: PlayHUDMotion("anm_idle_moving_w_sg", TRUE, NULL, GetState());
			}
			else if (act_state == 3)
			{
#ifdef NEW_ANIMS //AVO: custom move animation
				iAmmoElapsed == 0 && HudAnimationExist("anm_idle_moving_crouch_empty_w_sg")
					? PlayHUDMotion("anm_idle_moving_crouch_empty_w_sg", TRUE, NULL, GetState())
					: iAmmoElapsed == 0 && HudAnimationExist("anm_idle_moving_empty_w_sg") ? PlayHUDMotion("anm_idle_moving_empty_w_sg", TRUE, NULL, GetState(), .7f) : PlayHUDMotion("anm_idle_moving_w_sg", TRUE, NULL, GetState(), .7f);
#endif //-NEW_ANIMS
			}
		}
	}
}

void CWeaponMagazinedWGrenade::ubsg_PlayAnimShoot()
{
	if (m_bShotgunMode)
	{
		if (iAmmoElapsed > 1 || !HudAnimationExist("anm_shot_sg_l"))
		{
			if (!IsZoomed() || !HudAnimationExist("anm_shots_sg_aim"))
				PlayHUDMotion("anm_shots_sg", TRUE, this, GetState(), 1.f, 0.f, false);
			else
				PlayHUDMotion("anm_shots_sg_aim", TRUE, this, GetState(), 1.f, 0.f, false);
		}
		else
		{
			if(!IsZoomed() || !HudAnimationExist("anm_shot_sg_l_aim"))
				PlayHUDMotion("anm_shot_sg_l", TRUE, this, GetState(), 1.f, 0.f, false);
			else
				PlayHUDMotion("anm_shot_sg_l_aim", TRUE, this, GetState(), 1.f, 0.f, false);
		}
	}
	else
	{
		VERIFY(GetState() == eFire);
		// the rifle with a UBSG attached keeps its shotgun attachment firing pose
		if (iAmmoElapsed > 1 || !HudAnimationExist("anm_shot_w_sg_l"))
		{
			if (!IsZoomed() || !HudAnimationExist("anm_shots_w_sg_aim"))
				PlayHUDMotion("anm_shots_w_sg", TRUE, this, GetState(), 1.f, 0.f, false);
			else
				PlayHUDMotion("anm_shots_w_sg_aim", TRUE, this, GetState(), 1.f, 0.f, false);
		}
		else
		{
			if (!IsZoomed() || !HudAnimationExist("anm_shot_w_sg_l_aim"))
				PlayHUDMotion("anm_shot_w_sg_l", TRUE, this, GetState(), 1.f, 0.f, false);
			else
				PlayHUDMotion("anm_shot_w_sg_l_aim", TRUE, this, GetState(), 1.f, 0.f, false);
		}
	}
}

void CWeaponMagazinedWGrenade::ubsg_PlayAnimModeSwitch()
{
	if (m_bShotgunMode)
		iAmmoElapsed == 0 && HudAnimationExist("anm_switch_sg_empty")
		? PlayHUDMotion("anm_switch_sg_empty", TRUE, this, eSwitch)
		: HudAnimationExist("anm_switch_sg") ? PlayHUDMotion("anm_switch_sg", TRUE, this, eSwitch) : SwitchState(eSwitch);
	else
		iAmmoElapsed == 0 && HudAnimationExist("anm_switch_w_sg_empty")
		? PlayHUDMotion("anm_switch_w_sg_empty", TRUE, this, eSwitch)
		: HudAnimationExist("anm_switch_w_sg") ? PlayHUDMotion("anm_switch_w_sg", TRUE, this, eSwitch) : SwitchState(eSwitch);
}

bool CWeaponMagazinedWGrenade::ubsg_TryPlayAnimBore()
{
	if (m_bShotgunMode)
	{
		if (iAmmoElapsed == 0 && HudAnimationExist("anm_bore_empty_sg"))
		{
			PlayHUDMotion("anm_bore_empty_sg", TRUE, NULL, GetState());
			return true;
		}

		if (HudAnimationExist("anm_bore_sg"))
		{
			PlayHUDMotion("anm_bore_sg", TRUE, NULL, GetState());
			return true;
		}
	}
	else
	{
		if (iAmmoElapsed == 0 && HudAnimationExist("anm_bore_empty_w_sg"))
		{
			PlayHUDMotion("anm_bore_empty_w_sg", TRUE, NULL, GetState());
			return true;
		}

		if (HudAnimationExist("anm_bore_w_sg"))
		{
			PlayHUDMotion("anm_bore_w_sg", TRUE, NULL, GetState());
			return true;
		}
	}
	return false;
}

void CWeaponMagazinedWGrenade::UpdateLoadedGrenadeVisibility()
{
	if (!GetHUDmode()) return;
	// the grenade mesh must stay hidden when a shotgun is fitted
	const bool loaded = m_bShotgunMode ? !m_magazine.empty() : !m_magazine2.empty();
	HudItemData()->set_bone_visible("grenade", IsGrenadeLauncherAttached() &&
		(loaded || (GetGrenadeLauncherMode() && GetState() == eReload)), TRUE);
}

int CWeaponMagazinedWGrenade::ClampShotgunAmmo(int count) const
{
	return clampr(count, 0, _min(iMagazineSizeShotgun, int(CSE_ALifeItemWeaponMagazinedWGL::eMaxShotgunShells)));
}

// Always serialize the physical UBSG magazine, not whichever vector happens to be active
void CWeaponMagazinedWGrenade::WriteShotgunAmmo(NET_Packet& P)
{
	// the existing shell extension stays empty when the shared magazine holds a grenade
	if (m_secondaryIsGrenade)
	{
		P.w_u8(0);
		return;
	}
	const auto& magazine = m_bShotgunMode ? m_magazine : m_magazine2;
	R_ASSERT(magazine.size() <= CSE_ALifeItemWeaponMagazinedWGL::eMaxShotgunShells);
	P.w_u8(u8(magazine.size()));
	for (const CCartridge& cartridge : magazine)
		P.w_u8(cartridge.m_LocalAmmoType);
}

void CWeaponMagazinedWGrenade::RestoreShotgunAmmo(const xr_vector<u8>& types)
{
	// grenade count and type are already restored by the regular magazine fields
	if (m_secondaryIsGrenade) return;
	auto& magazine = m_bShotgunMode ? m_magazine : m_magazine2;
	const auto& ammoTypes = m_bShotgunMode ? m_ammoTypes : m_ammoTypes2;
	magazine.clear();
	for (u32 i = 0; i < types.size() && i < u32(iMagazineSizeShotgun); ++i)
	{
		// Consume all bytes before getting here, but don't index a removed/invalid ammo class
		const u8 type = types[i] < ammoTypes.size() ? types[i] : 0;
		CCartridge cartridge;
		cartridge.Load(ammoTypes[type].c_str(), type, m_APk);
		magazine.push_back(cartridge);
	}
	if (m_bShotgunMode)
		iAmmoElapsed = int(magazine.size());
	else
		iAmmoElapsed2 = u16(magazine.size());
	m_BriefInfo_CalcFrame = 0;
}

void CWeaponMagazinedWGrenade::ubsg_save(NET_Packet& output_packet)
{
	CWeaponShellReload::save(output_packet);
	save_data(m_bShotgunMode, output_packet);
	// keep the tested save layout with its reserved high bit
	output_packet.w_u32(u32(m_magazine2.size()) | 0x80000000u);
	output_packet.w_u8(m_ammoType2);
	WriteShotgunAmmo(output_packet);
}

void CWeaponMagazinedWGrenade::ubsg_load(IReader& input_packet)
{
	CWeaponShellReload::load(input_packet);
	m_loadedAmmo.pending = true;
	m_loadedAmmo.elapsed = iAmmoElapsed;
	m_loadedAmmo.type = m_ammoType;
	load_data(m_loadedAmmo.shotgunMode, input_packet);
	const u32 size = input_packet.r_u32();
	R_ASSERT2(size & 0x80000000u, "Missing UBSG save marker. Use a new weapon section for UBSG.");
	m_loadedAmmo.inactiveElapsed = size & 0x7fffffffu;
	R_ASSERT(input_packet.elapsed() >= 2);
	m_loadedAmmo.inactiveType = input_packet.r_u8();
	const u8 count = input_packet.r_u8();
	R_ASSERT(count <= CSE_ALifeItemWeaponMagazinedWGL::eMaxShotgunShells && input_packet.elapsed() >= count);
	m_loadedAmmo.shellTypes.resize(count);
	for (u8& type : m_loadedAmmo.shellTypes)
		type = input_packet.r_u8();
}

void CWeaponMagazinedWGrenade::ubsg_net_Export(NET_Packet& P)
{
	const u32 start = P.w_tell();
	// add attachment identity to the existing flag byte without adding any payload bytes
	P.w_u8((m_bShotgunMode ? 1 : 0) | CSE_ALifeItemWeaponMagazinedWGL::eAmmoData |
		(m_secondaryIsGrenade ? CSE_ALifeItemWeaponMagazinedWGL::eGrenadeAttachment : 0));
	CWeaponMagazined::net_Export(P);
	P.w_u16(u16(m_magazine2.size()));
	P.w_u8(m_ammoType2);
	WriteShotgunAmmo(P);
	R_ASSERT2(P.w_tell() - start <= CSE_ALifeItemWeaponMagazinedWGL::eMaxUpdateSize, "UBSG update exceeds the object packet size limit");
}

void CWeaponMagazinedWGrenade::ubsg_net_Import(NET_Packet& P)
{
	const u8 flags = P.r_u8();
	const bool mode = (flags & 1) != 0;
	// select the correct ammo list before the base reader interprets an active ammo index
	RefreshSecondaryAmmo((flags & CSE_ALifeItemWeaponMagazinedWGL::eGrenadeAttachment) != 0);
	// SwitchMode(); can fail while pending and leave the ammo index in the wrong list
	if (mode != m_bShotgunMode)
		PerformSwitchSG();
	// Apply the active count, type and shell order together.
	const u32 state = GetState();
	const bool importAmmo = !GetShotgunMode() || (state != eFire && state != eFire2 && state != eSwitch && state != eReload);
	const bool ammoImported = ImportMagazineData(P, importAmmo);
	if (!(flags & CSE_ALifeItemWeaponMagazinedWGL::eAmmoData))
		return;

	R_ASSERT(P.r_elapsed() >= 4);
	const u16 inactiveCount = P.r_u16();
	const u8 inactiveType = P.r_u8();
	const u8 count = P.r_u8();
	R_ASSERT(count <= CSE_ALifeItemWeaponMagazinedWGL::eMaxShotgunShells && P.r_elapsed() >= count);
	xr_vector<u8> types(count);
	for (u8& type : types)
		type = P.r_u8();

	m_ammoType2 = inactiveType < m_ammoTypes2.size() ? inactiveType : 0;
	m_DefaultCartridge2.Load(m_ammoTypes2[m_ammoType2].c_str(), m_ammoType2, m_APk);
	m_magazine2.clear();
	SetAmmoElapsed2(_min(int(inactiveCount), m_bShotgunMode ? iMagazineSize2 : GetSecondaryCapacity()));
	// Match CWeapon's rule: a network update must not replace shells mid-shot or mid-reload
	// When the UBSG is inactive its shell list is safe to restore immediately
	if (!m_bShotgunMode || ammoImported)
		RestoreShotgunAmmo(types);
	EnsureGrenadeRocket();
}

float CWeaponMagazinedWGrenade::ubsg_Weight() const
{
	float res = CWeaponShellReload::Weight();
	res += GetMagazineWeight(m_magazine2);

	return res;
}

bool CWeaponMagazinedWGrenade::ubsg_install_upgrade_ammo_class(LPCSTR section, bool test)
{
	LPCSTR str;

	bool result = process_if_exists(section, "ammo_mag_size", &CInifile::r_s32, iMagazineSize2, test);
	// upgrades must preserve the single grenade chamber
	iMagazineSize = m_bShotgunMode ? GetSecondaryCapacity() : iMagazineSize2;

	//	ammo_class = ammo_5.45x39_fmj, ammo_5.45x39_ap  // name of the ltx-section of used ammo
	bool result2 = process_if_exists_set(section, "ammo_class", &CInifile::r_string, str, test);
	if (result2 && !test)
	{
		xr_vector<shared_str>& ammo_types = m_bShotgunMode ? m_ammoTypes2 : m_ammoTypes;
		ammo_types.clear();
		for (int i = 0, count = _GetItemCount(str); i < count; ++i)
		{
			string128 ammo_item;
			_GetItem(str, i, ammo_item);
			ammo_types.push_back(ammo_item);
		}

		m_ammoType = 0;
		m_ammoType2 = 0;
	}
	result |= result2;

	return result;
}

bool CWeaponMagazinedWGrenade::ubsg_install_upgrade_impl(LPCSTR section, bool test)
{
	LPCSTR str;
	bool result = CWeaponShellReload::install_upgrade_impl(section, test);

	//	grenade_class = ammo_vog-25, ammo_vog-25p          // name of the ltx-section of used grenades
	bool result2 = process_if_exists_set(section, "grenade_class", &CInifile::r_string, str, test);
	if (result2 && !test)
	{
		// grenade upgrades must not replace the shotgun shell list when the UBSG is fitted
		xr_vector<shared_str>& ammo_types = m_grenadeAmmoTypes;
		ammo_types.clear();
		for (int i = 0, count = _GetItemCount(str); i < count; ++i)
		{
			string128 ammo_item;
			_GetItem(str, i, ammo_item);
			ammo_types.push_back(ammo_item);
		}

		m_ammoType = 0;
		m_ammoType2 = 0;
		if (m_secondaryIsGrenade)
			(m_bShotgunMode ? m_ammoTypes : m_ammoTypes2) = m_grenadeAmmoTypes;
	}
	result |= result2;

	// launcher speed upgrades now apply to real UBGL projectiles
	result |= process_if_exists(section, "launch_speed", &CInifile::r_float, m_fLaunchSpeed, test);

	result2 = process_if_exists_set(section, "snd_shoot_grenade", &CInifile::r_string, str, test);
	if (result2 && !test)
	{
		m_sounds.LoadSound(section, "snd_shoot_grenade", "sndShotG", false, m_eSoundShot);
	}
	result |= result2;

	result2 = process_if_exists_set(section, "snd_reload_grenade", &CInifile::r_string, str, test);
	if (result2 && !test)
	{
		m_sounds.LoadSound(section, "snd_reload_grenade", "sndReloadG", true, m_eSoundReload);
	}
	result |= result2;

	result2 = process_if_exists_set(section, "snd_switch", &CInifile::r_string, str, test);
	if (result2 && !test)
	{
		m_sounds.LoadSound(section, "snd_switch", "sndSwitch", true, m_eSoundReload);
	}
	result |= result2;

	return result;
}

bool CWeaponMagazinedWGrenade::ubsg_GetBriefInfo(II_BriefInfo& info)
{
	VERIFY(m_pInventory);

	string32 int_str;
	int ae = GetAmmoElapsed();
	xr_sprintf(int_str, "%d", ae);
	info.cur_ammo._set(int_str);

	if (bHasBulletsToHide && !m_bShotgunMode)
	{
		last_hide_bullet = ae >= bullet_cnt ? bullet_cnt : bullet_cnt - ae - 1;
		if (ae == 0) last_hide_bullet = -1;
	}

	if (HasFireModes())
	{
		if (m_iQueueSize == WEAPON_ININITE_QUEUE)
			info.fire_mode._set("A");
		else
		{
			xr_sprintf(int_str, "%d", m_iQueueSize);
			info.fire_mode._set(int_str);
		}
	}
	if (m_pInventory->ModifyFrame() <= m_BriefInfo_CalcFrame)
		return false;

	GetSuitableAmmoTotal();

	u32 at_size = m_bShotgunMode ? m_ammoTypes2.size() : m_ammoTypes.size();
	if (unlimited_ammo() || at_size == 0)
	{
		info.fmj_ammo._set("--");
		info.ap_ammo._set("--");
		info.third_ammo._set("--"); //Alundaio
	}
	else
	{
		info.fmj_ammo._set("");
		info.ap_ammo._set("");
		info.third_ammo._set("");

		if (at_size >= 1)
		{
			xr_sprintf(int_str, "%d", m_bShotgunMode ? GetAmmoCount2(0) : GetAmmoCount(0));
			info.fmj_ammo._set(int_str);
		}
		if (at_size >= 2)
		{
			xr_sprintf(int_str, "%d", m_bShotgunMode ? GetAmmoCount2(1) : GetAmmoCount(1));
			info.ap_ammo._set(int_str);
		}
		if (at_size >= 3)
		{
			xr_sprintf(int_str, "%d", m_bShotgunMode ? GetAmmoCount2(2) : GetAmmoCount(2));
			info.third_ammo._set(int_str);
		}
		//-Alundaio
	}

	if (ae != 0 && m_magazine.size() != 0)
	{
		LPCSTR ammo_type = m_ammoTypes[m_magazine.back().m_LocalAmmoType].c_str();
		info.name._set(CStringTable().translate(pSettings->r_string(ammo_type, "inv_name_short")));
		info.icon._set(ammo_type);
	}
	else
	{
		LPCSTR ammo_type = m_ammoTypes[m_ammoType].c_str();
		info.name._set(CStringTable().translate(pSettings->r_string(ammo_type, "inv_name_short")));
		info.icon._set(ammo_type);
	}

	if (!HasUnderbarrel())
	{
		info.grenade = "";
		return false;
	}

	if (unlimited_ammo())
		xr_sprintf(int_str, "--");
	else
	{
		int total2 = 0;
		if (IsShotgunAttached())
		{
			for (const shared_str& ammo : m_shotgunAmmoTypes)
				total2 += GetAmmoCount_forType(ammo);
		}
		else
			total2 = m_bShotgunMode ? GetAmmoCount(0) : GetAmmoCount2(0);

		if (total2)
			xr_sprintf(int_str, "%d", total2);
		else
			xr_sprintf(int_str, "X");
	}
	info.grenade = int_str;

	return true;
}
