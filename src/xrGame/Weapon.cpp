////////////////////////////////////////////////////////////////////////////
//	Modified by Axel DominatoR
//	Last updated: 13/08/2015
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "Weapon.h"
#include "ParticlesObject.h"
#include "entity_alive.h"
#include "inventory_item_impl.h"
#include "inventory.h"
#include "xrserver_objects_alife_items.h"
#include "actor.h"
#include "../xrEngine/CameraBase.h"
#include "actoreffector.h"
#include "level.h"
#include "xr_level_controller.h"
#include "game_cl_base.h"
#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../Include/xrRender/animation_blend.h"
#include "ai_object_location.h"
#include "../xrphysics/mathutils.h"
#include "object_broker.h"
#include "player_hud.h"
#include "gamepersistent.h"
#include "effectorFall.h"
#include "debug_renderer.h"
#include "static_cast_checked.hpp"
#include "clsid_game.h"
#include "ui/UIBinocularsVision.h"
#include "ui/UIWindow.h"
#include "ui/UIXmlInit.h"
#include "Torch.h"
#include "../xrCore/vector.h"
#include "HUDManager.h"
#include "WeaponMagazinedWGrenade.h"
#include "../xrEngine/GameMtlLib.h"
#include "pch_script.h"
#include "script_game_object.h"
#include "weapon_part_tree.h"
#include "instance_record_script.h"
#include "weapon_parts.h"
#include "weapon_part_devices.h"
#include "part_paint.h"
#include "script_attachment_manager.h"
#include "Scope.h"
#include "Silencer.h"
#include "GrenadeLauncher.h"
#include "ai/stalker/ai_stalker.h"

#define WEAPON_REMOVE_TIME		60000
#define ROTATION_TIME			0.25f


float f_weapon_deterioration = 1.0f;
extern CUIXml* pWpnScopeXml;

//////////
extern float scope_radius;

Flags32 zoomFlags = {};
extern float n_zoom_step_count;
float sens_multiple = 1.0f;
float hud_fov_aim_multiplier = 1.0f;

extern int g_nearwall;

BOOL g_use_non_linear_inertia = TRUE;

float CWeapon::SDS_Radius(bool alt) {
	// hack for GL to always return 0, fix later
	if (m_zoomtype == 2)
		return 0.0;

	shared_str scope_tex_name;
	if (zoomFlags.test(SDS))
	{
		if (0 != (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonScope) && m_scopes.size())
		{
			scope_tex_name = alt ? m_secondary_scope_tex_name : m_primary_scope_tex_name;
		}
		else
		{
			scope_tex_name = alt ? m_secondary_scope_tex_name : m_primary_scope_tex_name;

			// demonized: ugly hack to fix stuck scope texture on old scopes system
			if (!READ_IF_EXISTS(pSettings, r_string, config_section(), "scope_texture", NULL)) {
				scope_tex_name = NULL;
			}
		}

		if (scope_tex_name != 0) {
			auto item = listScopeRadii.find(scope_tex_name);
			if (item != listScopeRadii.end()) {
				return item->second;
			}
			else {
				return 0.0;
			}
		}
		else {
			return 0.0;
		}
	} else {
		return 0.0;
	}
}

//////////

CWeapon::CWeapon()
{
	m_hud_offset[0].set(0.f, 0.f, 0.f);
	m_hud_offset[1].set(0.f, 0.f, 0.f);
	m_hud_rotation.identity();
	m_hud_aim_rotation.identity();
	SetState(eHidden);
	SetNextState(eHidden);
	m_sub_state = eSubstateReloadBegin;
	m_bTriStateReload = false;
	SetDefaults();

	m_Offset.identity();
	m_StrapOffset.identity();
	isGrenadeLauncherActive = false;
	
	m_iAmmoCurrentTotal = 0;
	m_BriefInfo_CalcFrame = 0;

	iAmmoElapsed = -1;
	iMagazineSize = -1;
	m_ammoType = 0;

	eHandDependence = hdNone;
	m_APk = 1.0f;

	m_zoom_params.m_fCurrentZoomFactor = g_fov;
	m_zoom_params.m_fZoomRotationFactor = 0.f;
	m_zoom_params.m_pVision = NULL;
	m_zoom_params.m_pNight_vision = NULL;
	m_zoom_params.m_fSecondVPFovFactor = 0.0f;

	m_altAimPos = false;
	m_zoomtype = 0;

	m_pCurrentAmmo = NULL;

	m_pFlameParticles2 = NULL;
	m_sFlameParticles2 = NULL;

	m_fCurrentCartirdgeDisp = 1.f;

	m_strap_bone0 = 0;
	m_strap_bone1 = 0;
	m_StrapOffset.identity();
	m_strapped_mode = false;
	m_can_be_strapped = false;
	m_ef_main_weapon_type = u32(-1);
	m_ef_weapon_type = u32(-1);
	m_UIScope = NULL;
	m_set_next_ammoType_on_reload = undefined_ammo_type;
	m_crosshair_inertion = 0.f;
	m_activation_speed_is_overriden = false;
	m_cur_scope = 0;
	m_bRememberActorNVisnStatus = false;
	m_fLR_ShootingFactor = 0.f;
	m_fUD_ShootingFactor = 0.f;
	m_fBACKW_ShootingFactor = 0.f;
	m_bCanBeLowered = false;
	m_fSafeModeRotateTime = 0.f;
	bClearJamOnly = false;
	m_bHandleCustomHudOffset = false;
	m_bHandleZoomParameters = true;
	m_bUseEngineAttachments = true;

	bHasBulletsToHide = false;
	bullet_cnt = 0;
	IsCustomReloadAvaible = false;
	temperature = 0.f;	//--DSR-- SilencerOverheat
}

extern int scope_2dtexactive; //crookr
CWeapon::~CWeapon()
{
	xr_delete(m_UIScope);
	delete_data(m_scopes);
	xr_delete(m_part_devices); // before the tree: it takes its lights off the tree's parts
	xr_delete(m_part_tree);
	if (s_hud_painter == this)
		s_hud_painter = nullptr;
}

// W14: HUD models are pooled by HUD section, so another gun of the same section may have painted this one last
CWeapon* CWeapon::s_hud_painter = nullptr;

void CWeapon::Hit(SHit* pHDS)
{
	inherited::Hit(pHDS);
}

void CWeapon::UpdateXForm()
{
	if (Device.dwFrame == dwXF_Frame)
		return;

	dwXF_Frame = Device.dwFrame;

	if (!H_Parent())
		return;

	// Get access to entity and its visual
	CEntityAlive* E = smart_cast<CEntityAlive*>(H_Parent());

	if (!E)
	{
		if (!IsGameTypeSingle())
			UpdatePosition(H_Parent()->XFORM());

		return;
	}

	const CInventoryOwner* parent = smart_cast<const CInventoryOwner*>(E);
	if (parent && parent->use_simplified_visual())
		return;

	if (parent->attached(this))
		return;

	IKinematics* V = smart_cast<IKinematics*>(E->Visual());
	VERIFY(V);

	// Get matrices
	int boneL = -1, boneR = -1, boneR2 = -1;

	// this ugly case is possible in case of a CustomMonster, not a Stalker, nor an Actor
	E->g_WeaponBones(boneL, boneR, boneR2);

	if (boneR == -1) return;

	if ((HandDependence() == hd1Hand) || (GetState() == eReload) || (!E->g_Alive()))
		boneL = boneR2;

	V->CalculateBones_Invalidate();
	V->CalculateBones(TRUE);

	Fmatrix& mL = V->LL_GetTransform(u16(boneL));
	Fmatrix& mR = V->LL_GetTransform(u16(boneR));
	// Calculate
	Fmatrix mRes;
	Fvector R, D, N;
	D.sub(mL.c, mR.c);

	if (fis_zero(D.magnitude()))
	{
		mRes.set(E->XFORM());
		mRes.c.set(mR.c);
	}
	else
	{
		D.normalize();
		R.crossproduct(mR.j, D);

		N.crossproduct(D, R);
		N.normalize();

		mRes.set(R, N, D, mR.c);
		mRes.mulA_43(E->XFORM());
	}

	UpdatePosition(mRes);
}

void CWeapon::UpdateFireDependencies_internal()
{
	if (Device.dwFrame != dwFP_Frame)
	{
		dwFP_Frame = Device.dwFrame;

		UpdateXForm();

		if (GetHUDmode())
		{
			HudItemData()->setup_firedeps(m_current_firedeps);
			VERIFY(_valid(m_current_firedeps.m_FireParticlesXForm));
		}
		else
		{
			// 3rd person or no parent
			Fmatrix& parent = XFORM();
			Fvector& fp = vLoadedFirePoint;
			Fvector& fp2 = vLoadedFirePoint2;
			Fvector& sp = vLoadedShellPoint;
			Fvector& fps = vLoadedFirePointSilencer;

			parent.transform_tiny(m_current_firedeps.vLastFP, fp);
			parent.transform_tiny(m_current_firedeps.vLastFP2, fp2);
			parent.transform_tiny(m_current_firedeps.vLastSP, sp);
			parent.transform_tiny(m_current_firedeps.vLastFPSilencer, fps);

			m_current_firedeps.vLastFD.set(0.f, 0.f, 1.f);
			parent.transform_dir(m_current_firedeps.vLastFD);

			m_current_firedeps.m_FireParticlesXForm.set(parent);
			VERIFY(_valid(m_current_firedeps.m_FireParticlesXForm));
		}
	}
}

void updateCurrentScope() {
	if (!g_pGameLevel) return;

	CInventoryOwner* pGameObject = smart_cast<CInventoryOwner*>(Level().Objects.net_Find(0));
	if (pGameObject) {
		if (pGameObject->inventory().ActiveItem()) {
			CWeapon* weapon = smart_cast<CWeapon*>(pGameObject->inventory().ActiveItem());
			if (weapon) {
				weapon->UpdateZoomParams();
			}
		}
	}
}

void CWeapon::UpdateZoomParams() {
	if (!m_bHandleZoomParameters) {
		return;
	}

	//////////
	m_zoom_params.m_fMinBaseZoomFactor = READ_IF_EXISTS(pSettings, r_float, config_section(), "min_scope_zoom_factor", 200.0f);


	float zoom_multiple = 1.0f;
	if (zoomFlags.test(SDS_ZOOM) && (SDS_Radius(m_zoomtype == 1) > 0.0)) {
		zoom_multiple = scope_scrollpower;
	}

	//////////

	// Load scopes.xml if it's not loaded
	if (pWpnScopeXml == nullptr)
	{
		pWpnScopeXml = new CUIXml();
		pWpnScopeXml->Load(CONFIG_PATH, UI_PATH, "scopes.xml");
	}

	// update zoom factor
	if (m_zoomtype == 2) //GL
	{
		m_zoom_params.m_bUseDynamicZoom = m_zoom_params.m_bUseDynamicZoom_GL || READ_IF_EXISTS(pSettings, r_bool, config_section(), "scope_dynamic_zoom_gl", false);
		m_zoom_params.m_fScopeZoomFactor = g_player_hud->m_adjust_mode ? g_player_hud->m_adjust_zoom_factor[1] : READ_IF_EXISTS(pSettings, r_float, config_section(), "gl_zoom_factor", 0);
		m_zoom_params.m_fZoomStepCount = 0;
	} else if (m_zoomtype == 1) //Alt
	{
		m_zoom_params.m_bUseDynamicZoom = m_zoom_params.m_bUseDynamicZoom_Alt || READ_IF_EXISTS(pSettings, r_bool, config_section(), "scope_dynamic_zoom_alt", false);
		m_zoom_params.m_fScopeZoomFactor = (g_player_hud->m_adjust_mode ? g_player_hud->m_adjust_zoom_factor[2] : READ_IF_EXISTS(pSettings, r_float, config_section(), "scope_zoom_factor_alt", 0)) / (READ_IF_EXISTS(pSettings, r_string, config_section(), "scope_texture_alt", NULL) && zoomFlags.test(SDS_ZOOM) && (SDS_Radius(true) > 0.0) ? zoom_multiple : 1);
		m_zoom_params.m_fZoomStepCount = 0;
	} else //Main Sight
	{
		m_zoom_params.m_bUseDynamicZoom = m_zoom_params.m_bUseDynamicZoom_Primary || READ_IF_EXISTS(pSettings, r_bool, config_section(), "scope_dynamic_zoom", false);
		u32 stepCount = 0;
		if (g_player_hud->m_adjust_mode)
		{
			m_zoom_params.m_fScopeZoomFactor = g_player_hud->m_adjust_zoom_factor[0] / zoom_multiple;
		} else if (ALife::eAddonPermanent != m_eScopeStatus && 0 != (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonScope) && m_scopes.size())
		{
			m_zoom_params.m_fScopeZoomFactor = pSettings->r_float(GetScopeName(), "scope_zoom_factor") / zoom_multiple;
			if (m_modular_attachments) {
				m_zoom_params.m_bUseDynamicZoom = READ_IF_EXISTS(pSettings, r_bool, GetScopeName(), "scope_dynamic_zoom", false);
				m_zoom_params.m_fMinBaseZoomFactor = READ_IF_EXISTS(pSettings, r_float, GetScopeName(), "min_scope_zoom_factor", 200.0f);
				stepCount = READ_IF_EXISTS(pSettings, r_float, GetScopeName(), "zoom_step_count", 0);
			}
		} else
		{
			m_zoom_params.m_fScopeZoomFactor = m_zoom_params.m_fBaseZoomFactor / zoom_multiple;
		}
		if (stepCount == 0)
			stepCount = READ_IF_EXISTS(pSettings, r_float, config_section(), "zoom_step_count", 0);
		m_zoom_params.m_fZoomStepCount = stepCount;
	}

	if (IsZoomed()) {
		scope_radius = SDS_Radius(m_zoomtype == 1);
		if (m_zoomtype == 0 && zoomFlags.test(SDS_SPEED) && (scope_radius > 0.0)) {
			sens_multiple = scope_scrollpower;
		} else {
			sens_multiple = 1.0f;
		}


		if (m_zoom_params.m_bUseDynamicZoom) {
			SetZoomFactor(m_fRTZoomFactor / zoom_multiple);
		} else {
			SetZoomFactor(m_zoom_params.m_fScopeZoomFactor);
		}
	}
}

void CWeapon::UpdateUIScope()
{
	if (!m_bHandleZoomParameters) {
		return;
	}

	// Change or remove scope texture
	shared_str scope_tex_name;
	if (m_zoomtype == 0)
	{
		if (0 != (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonScope) && m_scopes.size())
		{
			if (!m_primary_scope_tex_name || m_modular_attachments) {
				m_primary_scope_tex_name = pSettings->r_string(GetScopeName(), "scope_texture");
			}
			scope_tex_name = m_primary_scope_tex_name;
		}
		else
		{
			if (!m_primary_scope_tex_name) {
				m_primary_scope_tex_name = READ_IF_EXISTS(pSettings, r_string, config_section(), "scope_texture", NULL);
			}
			scope_tex_name = m_primary_scope_tex_name;

			// demonized: ugly hack to fix stuck scope texture on old scopes system
			if (!READ_IF_EXISTS(pSettings, r_string, config_section(), "scope_texture", NULL)) {
				scope_tex_name = NULL;
			}
		}
	}
	else if (m_zoomtype == 1)
	{
		if (!m_secondary_scope_tex_name) {
			m_secondary_scope_tex_name = READ_IF_EXISTS(pSettings, r_string, config_section(), "scope_texture_alt", NULL);
		}
		scope_tex_name = m_secondary_scope_tex_name;
	}

	if (!g_dedicated_server)
	{
		xr_delete(m_UIScope);
		scope_2dtexactive = 0; //crookr

		if (!scope_tex_name || scope_tex_name.equal("none") || g_player_hud->m_adjust_mode) {
			//
		} else {
			m_scope_tex_name = scope_tex_name;
			m_UIScope = xr_new<CUIWindow>();
			CUIXmlInit::InitWindow(*pWpnScopeXml, scope_tex_name.c_str(), 0, m_UIScope);
		}		
	}
	UpdateZoomParams();
}

void CWeapon::ResetUIScope()
{
	xr_delete(m_UIScope);
	scope_2dtexactive = 0; //crookr
}

void CWeapon::SetUIScope(LPCSTR scope_texture)
{
	ResetUIScope();

	if (!pWpnScopeXml) {
		pWpnScopeXml = xr_new<CUIXml>();
		pWpnScopeXml->Load(CONFIG_PATH, UI_PATH, "scopes.xml");
	}

	m_scope_tex_name = scope_texture;
	m_UIScope = xr_new<CUIWindow>();
	CUIXmlInit::InitWindow(*pWpnScopeXml, scope_texture, 0, m_UIScope);
}

void CWeapon::SetHandleCustomHudOffset(bool value)
{
	m_bHandleCustomHudOffset = value;
}

BOOL useSeparateUBGLKeybind = TRUE;
void CWeapon::SwitchZoomType()
{
	if (!m_bHandleZoomParameters) {
		return;
	}

	if (!useSeparateUBGLKeybind)
    {
		if (m_zoomtype == 0 && (m_altAimPos || g_player_hud->m_adjust_mode || (m_modular_attachments && IsScopeAttached() && READ_IF_EXISTS(pSettings, r_bool, GetScopeName(), "use_alt_aim_hud", false))))
		{
            SetZoomTypeAndParams(1);
		}
        else if (IsGrenadeLauncherAttached())
		{
            ToggleGrenadeLauncher();
            return;
		}
        else if (m_zoomtype != 0)
		{
            SetZoomTypeAndParams(0);
		}

		UpdateUIScope();
	}
    else
    {
		if (m_zoomtype == 0 && (m_altAimPos || g_player_hud->m_adjust_mode || (m_modular_attachments && IsScopeAttached() && READ_IF_EXISTS(pSettings, r_bool, GetScopeName(), "use_alt_aim_hud", false))))
		{
			SetZoomTypeAndParams(1);
		}
        else if (m_zoomtype != 0)
		{
			SetZoomTypeAndParams(0);
		}

		UpdateUIScope();
	}
}

void CWeapon::ToggleGrenadeLauncher()
{
	if (!isGrenadeLauncherActive)
	{
		zoomTypeBeforeLauncher = m_zoomtype;
	}

	if (IsGrenadeLauncherAttached())
	{
		isGrenadeLauncherActive = !isGrenadeLauncherActive;
		SwitchState(eSwitch);
		return;
	}
}

void CWeapon::SetZoomTypeAndParams(u8 zoomType)
{
	if (zoomType == 1)
	{
		SetZoomType(1);
		m_zoom_params.m_bUseDynamicZoom = m_zoom_params.m_bUseDynamicZoom_Alt || READ_IF_EXISTS(pSettings, r_bool, config_section(), "scope_dynamic_zoom_alt", false);
	}

	if (zoomType == 0)
	{
		SetZoomType(0);
		m_zoom_params.m_bUseDynamicZoom = m_zoom_params.m_bUseDynamicZoom_Primary || READ_IF_EXISTS(pSettings, r_bool, config_section(), "scope_dynamic_zoom", false);
	}
}

void CWeapon::SetZoomType(u8 new_zoom_type)
{
    int previous_zoom_type = m_zoomtype;
    m_zoomtype = new_zoom_type;

    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("_G.CWeapon_OnSwitchZoomType", funct))
    {
        funct(this->lua_game_object(), previous_zoom_type, m_zoomtype);
    }
}

extern float g_ironsights_factor;

// new easing for hud_fov_aim_factor
inline float easeInQuart(float x)
{
	return x * x * x * x;
}

// new easing for hud_fov_aim_factor
inline float easeOutQuart(float x)
{
	return 1 - pow(1 - x, 4);
}

float CWeapon::GetTargetHudFov()
{
	float base = inherited::GetTargetHudFov();

	// check aim state to determine easing
	float x = IsZoomed() ? easeOutQuart(m_zoom_params.m_fZoomRotationFactor) : easeInQuart(m_zoom_params.m_fZoomRotationFactor);
	float factor = hud_fov_aim_factor > 0 ? hud_fov_aim_factor * hud_fov_aim_multiplier : 1; // ltx hud_fov_aim_factor
	base = (base * factor) * x + base * (1 - x);

	/*
	if (m_zoom_params.m_fBaseZoomFactor == 0.f)
	{
		base = _lerp(base, base * (g_ironsights_factor / 1.7f), m_zoom_params.m_fZoomRotationFactor);
		clamp(base, 0.1f, 1.f);
	}
	*/

	return base;
}

static float lerp(float a, float b, float t)
{
	return a * (1 - t) + b * t;
}

float CWeapon::GetTargetNearWallOffset()
{
	float ofs = inherited::GetTargetNearWallOffset();
	float ofs_ads = ofs;
	clamp(ofs_ads, ofs_ads, m_nearwall_zoomed_range);
	return lerp(ofs, ofs_ads, GetZRotatingFactor());
}

void CWeapon::ForceUpdateFireParticles()
{
	if (!GetHUDmode())
	{
		//update particlesXFORM real bullet direction
		if (!H_Parent()) return;

		Fvector p, d;
		smart_cast<CEntity*>(H_Parent())->g_fireParams(this, p, d);

		Fmatrix _pxf;
		_pxf.k = d;
		_pxf.i.crossproduct(Fvector().set(0.0f, 1.0f, 0.0f), _pxf.k);
		_pxf.j.crossproduct(_pxf.k, _pxf.i);
		_pxf.c = XFORM().c;

		m_current_firedeps.m_FireParticlesXForm.set(_pxf);
	}
}

void CWeapon::Load(LPCSTR section)
{
	inherited::Load(section);
	CShootingObject::Load(section);

	// Load must be safe to run again on a live weapon (ReloadConfig): reset
	// everything a later Load appends to or only sets when a key exists
	m_scopes.clear();
	bullets_bones.clear();
	bullet_cnt = 0;
	bHasBulletsToHide = false;
	m_bTriStateReload = false;
	IsCustomReloadAvaible = false;

	m_world_shot_motion = READ_IF_EXISTS(pSettings, r_string, section, "world_shot_motion", "shoot");

	if (pSettings->line_exist(section, "flame_particles_2"))
		m_sFlameParticles2 = pSettings->r_string(section, "flame_particles_2");

	// load ammo classes
	m_ammoTypes.clear();
	LPCSTR S = pSettings->r_string(section, "ammo_class");
	if (S && S[0])
	{
		string128 _ammoItem;
		int count = _GetItemCount(S);
		for (int it = 0; it < count; ++it)
		{
			_GetItem(S, it, _ammoItem);
			m_ammoTypes.push_back(_ammoItem);
		}
	}

	iAmmoElapsed = pSettings->r_s32(section, "ammo_elapsed");
	iMagazineSize = pSettings->r_s32(section, "ammo_mag_size");

	////////////////////////////////////////////////////
	// дисперсия стрельбы

	//подбрасывание камеры во время отдачи
	u8 rm = READ_IF_EXISTS(pSettings, r_u8, section, "cam_return", 1);
	cam_recoil.ReturnMode = (rm == 1);

	rm = READ_IF_EXISTS(pSettings, r_u8, section, "cam_return_stop", 0);
	cam_recoil.StopReturn = (rm == 1);

	float temp_f = 0.0f;
	temp_f = pSettings->r_float(section, "cam_relax_speed");
	cam_recoil.RelaxSpeed = _abs(deg2rad(temp_f));
	//AVO: commented out as very minor and is clashing with weapon mods
	//UNDONE after non fatal VERIFY implementation
	VERIFY(!fis_zero(cam_recoil.RelaxSpeed));
	if (fis_zero(cam_recoil.RelaxSpeed))
	{
		cam_recoil.RelaxSpeed = EPS_L;
	}

	cam_recoil.RelaxSpeed_AI = cam_recoil.RelaxSpeed;
	if (pSettings->line_exist(section, "cam_relax_speed_ai"))
	{
		temp_f = pSettings->r_float(section, "cam_relax_speed_ai");
		cam_recoil.RelaxSpeed_AI = _abs(deg2rad(temp_f));
		VERIFY(!fis_zero(cam_recoil.RelaxSpeed_AI));
		if (fis_zero(cam_recoil.RelaxSpeed_AI))
		{
			cam_recoil.RelaxSpeed_AI = EPS_L;
		}
	}
	temp_f = pSettings->r_float(section, "cam_max_angle");
	cam_recoil.MaxAngleVert = _abs(deg2rad(temp_f));
	VERIFY(!fis_zero(cam_recoil.MaxAngleVert));
	if (fis_zero(cam_recoil.MaxAngleVert))
	{
		cam_recoil.MaxAngleVert = EPS;
	}

	temp_f = pSettings->r_float(section, "cam_max_angle_horz");
	cam_recoil.MaxAngleHorz = _abs(deg2rad(temp_f));
	VERIFY(!fis_zero(cam_recoil.MaxAngleHorz));
	if (fis_zero(cam_recoil.MaxAngleHorz))
	{
		cam_recoil.MaxAngleHorz = EPS;
	}

	temp_f = pSettings->r_float(section, "cam_step_angle_horz");
	cam_recoil.StepAngleHorz = deg2rad(temp_f);

	cam_recoil.DispersionFrac = _abs(READ_IF_EXISTS(pSettings, r_float, section, "cam_dispersion_frac", 0.7f));

	//ïîäáðàñûâàíèå êàìåðû âî âðåìÿ îòäà÷è â ðåæèìå zoom ==> ironsight or scope
	//zoom_cam_recoil.Clone( cam_recoil ); ==== íåëüçÿ !!!!!!!!!!
	zoom_cam_recoil.RelaxSpeed = cam_recoil.RelaxSpeed;
	zoom_cam_recoil.RelaxSpeed_AI = cam_recoil.RelaxSpeed_AI;
	zoom_cam_recoil.DispersionFrac = cam_recoil.DispersionFrac;
	zoom_cam_recoil.MaxAngleVert = cam_recoil.MaxAngleVert;
	zoom_cam_recoil.MaxAngleHorz = cam_recoil.MaxAngleHorz;
	zoom_cam_recoil.StepAngleHorz = cam_recoil.StepAngleHorz;

	zoom_cam_recoil.ReturnMode = cam_recoil.ReturnMode;
	zoom_cam_recoil.StopReturn = cam_recoil.StopReturn;

	if (pSettings->line_exist(section, "zoom_cam_relax_speed"))
	{
		zoom_cam_recoil.RelaxSpeed = _abs(deg2rad(pSettings->r_float(section, "zoom_cam_relax_speed")));
		VERIFY(!fis_zero(zoom_cam_recoil.RelaxSpeed));
		if (fis_zero(zoom_cam_recoil.RelaxSpeed))
		{
			zoom_cam_recoil.RelaxSpeed = EPS_L;
		}
	}
	if (pSettings->line_exist(section, "zoom_cam_relax_speed_ai"))
	{
		zoom_cam_recoil.RelaxSpeed_AI = _abs(deg2rad(pSettings->r_float(section, "zoom_cam_relax_speed_ai")));
		VERIFY(!fis_zero(zoom_cam_recoil.RelaxSpeed_AI));
		if (fis_zero(zoom_cam_recoil.RelaxSpeed_AI))
		{
			zoom_cam_recoil.RelaxSpeed_AI = EPS_L;
		}
	}
	if (pSettings->line_exist(section, "zoom_cam_max_angle"))
	{
		zoom_cam_recoil.MaxAngleVert = _abs(deg2rad(pSettings->r_float(section, "zoom_cam_max_angle")));
		VERIFY(!fis_zero(zoom_cam_recoil.MaxAngleVert));
		if (fis_zero(zoom_cam_recoil.MaxAngleVert))
		{
			zoom_cam_recoil.MaxAngleVert = EPS;
		}
	}
	if (pSettings->line_exist(section, "zoom_cam_max_angle_horz"))
	{
		zoom_cam_recoil.MaxAngleHorz = _abs(deg2rad(pSettings->r_float(section, "zoom_cam_max_angle_horz")));
		VERIFY(!fis_zero(zoom_cam_recoil.MaxAngleHorz));
		if (fis_zero(zoom_cam_recoil.MaxAngleHorz))
		{
			zoom_cam_recoil.MaxAngleHorz = EPS;
		}
	}
	if (pSettings->line_exist(section, "zoom_cam_step_angle_horz"))
	{
		zoom_cam_recoil.StepAngleHorz = deg2rad(pSettings->r_float(section, "zoom_cam_step_angle_horz"));
	}
	if (pSettings->line_exist(section, "zoom_cam_dispersion_frac"))
	{
		zoom_cam_recoil.DispersionFrac = _abs(pSettings->r_float(section, "zoom_cam_dispersion_frac"));
	}

	m_pdm.m_fPDM_disp_base = pSettings->r_float(section, "PDM_disp_base");
	m_pdm.m_fPDM_disp_vel_factor = pSettings->r_float(section, "PDM_disp_vel_factor");
	m_pdm.m_fPDM_disp_accel_factor = pSettings->r_float(section, "PDM_disp_accel_factor");
	m_pdm.m_fPDM_disp_crouch = pSettings->r_float(section, "PDM_disp_crouch");
	m_pdm.m_fPDM_disp_crouch_no_acc = pSettings->r_float(section, "PDM_disp_crouch_no_acc");
	m_pdm.m_fPDM_disp_buckShot = READ_IF_EXISTS(pSettings, r_float, section, "PDM_disp_buckshot", 1.f);
	m_crosshair_inertion = READ_IF_EXISTS(pSettings, r_float, section, "crosshair_inertion", 5.91f);
	m_first_bullet_controller.load(section);
	fireDispersionConditionFactor = pSettings->r_float(section, "fire_dispersion_condition_factor");

	// modified by Peacemaker [17.10.08]
	//	misfireProbability			  = pSettings->r_float(section,"misfire_probability");
	//	misfireConditionK			  = READ_IF_EXISTS(pSettings, r_float, section, "misfire_condition_k",	1.0f);
	misfireStartCondition = pSettings->r_float(section, "misfire_start_condition");
	misfireEndCondition = READ_IF_EXISTS(pSettings, r_float, section, "misfire_end_condition", 0.f);
	misfireStartProbability = READ_IF_EXISTS(pSettings, r_float, section, "misfire_start_prob", 0.f);
	misfireEndProbability = pSettings->r_float(section, "misfire_end_prob");
	conditionDecreasePerShot = pSettings->r_float(section, "condition_shot_dec");
	conditionDecreasePerQueueShot = READ_IF_EXISTS(pSettings, r_float, section, "condition_queue_shot_dec",
	                                               conditionDecreasePerShot);

	vLoadedFirePoint = pSettings->r_fvector3(section, "fire_point");

	if (pSettings->line_exist(section, "fire_point2"))
		vLoadedFirePoint2 = pSettings->r_fvector3(section, "fire_point2");
	else
		vLoadedFirePoint2 = vLoadedFirePoint;

	if (pSettings->line_exist(section, "fire_point_silencer"))
		vLoadedFirePointSilencer = pSettings->r_fvector3(section, "fire_point_silencer");
	else
		vLoadedFirePointSilencer = vLoadedFirePoint;

	// hands
	eHandDependence = EHandDependence(pSettings->r_s32(section, "hand_dependence"));
	m_bIsSingleHanded = true;
	if (pSettings->line_exist(section, "single_handed"))
		m_bIsSingleHanded = !!pSettings->r_bool(section, "single_handed");
	//
	m_fMinRadius = pSettings->r_float(section, "min_radius");
	m_fMaxRadius = pSettings->r_float(section, "max_radius");

	// èíôîðìàöèÿ î âîçìîæíûõ àïãðåéäàõ è èõ âèçóàëèçàöèè â èíâåíòàðå
	m_eScopeStatus = (ALife::EWeaponAddonStatus)pSettings->r_s32(section, "scope_status");
	m_eSilencerStatus = (ALife::EWeaponAddonStatus)pSettings->r_s32(section, "silencer_status");
	m_eGrenadeLauncherStatus = (ALife::EWeaponAddonStatus)pSettings->r_s32(section, "grenade_launcher_status");
	m_bUseEngineAttachments = READ_IF_EXISTS(pSettings, r_bool, section, "use_engine_attachments", true);
	m_bHandleZoomParameters = READ_IF_EXISTS(pSettings, r_bool, section, "handle_zoom_parameters", true);

	// hide_bones: gun bones this section always hides, on the world and the HUD model, so sections that differ
	// only in one part (e.g. the magazine) can share a model. A second Load shows the bones it no longer lists.
	{
		xr_vector<shared_str> hides;
		if (pSettings->line_exist(section, "hide_bones"))
		{
			LPCSTR v = pSettings->r_string(section, "hide_bones");
			string256 b;
			const int n = _GetItemCount(v);
			for (int i = 0; i < n; ++i)
			{
				_GetItem(v, i, b);
				if (b[0] && std::find(hides.begin(), hides.end(), shared_str(b)) == hides.end())
					hides.push_back(b);
			}
		}
		for (const shared_str& b : m_section_hides)
			if (std::find(hides.begin(), hides.end(), b) == hides.end()
				&& std::find(m_part_unhides.begin(), m_part_unhides.end(), b) == m_part_unhides.end())
				m_part_unhides.push_back(b);
		m_section_hides.swap(hides);
	}

	m_altAimPos = READ_IF_EXISTS(pSettings, r_bool, section, "use_alt_aim_hud", false);

	m_zoom_params.m_bZoomEnabled = !!pSettings->r_bool(section, "zoom_enabled");
	m_zoom_params.m_fZoomRotateTime = pSettings->r_float(section, "zoom_rotate_time");
	m_fZoomRotateModifier = READ_IF_EXISTS(pSettings, r_float, section, "zoom_rotate_modifier", 1);
	m_zoom_params.m_fBaseZoomFactor = READ_IF_EXISTS(pSettings, r_float, config_section(), "scope_zoom_factor", 0);
	{
		// 5c
		static LPCSTR const keys[2][2] = { { "part_aim_pos", "part_aim_rot" }, { "part_aim_alt_pos", "part_aim_alt_rot" } };
		for (int a = 0; a < 2; ++a)
			for (int k = 0; k < 2; ++k)
			{
				m_part_aim_set[a][k] = !!pSettings->line_exist(section, keys[a][k]);
				m_part_aim[a][k] = m_part_aim_set[a][k] ? pSettings->r_fvector3(section, keys[a][k]) : Fvector().set(0, 0, 0);
			}
		m_part_aim_delta[0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "part_aim_delta_pos", Fvector().set(0, 0, 0));
		m_part_aim_delta[1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "part_aim_delta_rot", Fvector().set(0, 0, 0));
		m_mount_aim_dirty = true; // W8: the sight line or active_sight may have changed
	}
	m_modular_attachments = READ_IF_EXISTS(pSettings, r_bool, section, "modular_attachments", false);

	if (m_eScopeStatus == ALife::eAddonAttachable)
	{
		if (m_modular_attachments)
		{
			LPCSTR scope_group = pSettings->r_string(section, "modular_scope_group");
			LPCSTR scopes = pSettings->r_string(scope_group, "scopes");

			for (int i = 0, count = _GetItemCount(scopes); i < count; ++i)
			{
				string128 scope;
				_GetItem(scopes, i, scope);
				m_scopes.push_back(scope);
			}
		}
		else if (pSettings->line_exist(section, "scopes_sect"))
		{
			LPCSTR str = pSettings->r_string(section, "scopes_sect");
			for (int i = 0, count = _GetItemCount(str); i < count; ++i)
			{
				string128 scope_section;
				_GetItem(str, i, scope_section);
				m_scopes.push_back(scope_section);
			}
		}
		else
		{
			m_scopes.push_back(section);
		}
	}
	else if (m_eScopeStatus == ALife::eAddonPermanent)
	{
		shared_str scope_tex_name = READ_IF_EXISTS(pSettings, r_string, config_section(), "scope_texture", NULL);

		if (!!scope_tex_name && !scope_tex_name.equal("none") && !g_player_hud->m_adjust_mode)
		{
			if (!g_dedicated_server)
			{
				xr_delete(m_UIScope); // a second Load would leak the first one (3a)
				m_UIScope = xr_new<CUIWindow>();
				if (!pWpnScopeXml)
				{
					pWpnScopeXml = xr_new<CUIXml>();
					pWpnScopeXml->Load(CONFIG_PATH, UI_PATH, "scopes.xml");
				}
				m_scope_tex_name = scope_tex_name;
				CUIXmlInit::InitWindow(*pWpnScopeXml, scope_tex_name.c_str(), 0, m_UIScope);
			}
		}
	}

	if (m_eSilencerStatus == ALife::eAddonAttachable)
	{
		m_sSilencerName = pSettings->r_string(section, "silencer_name");
		m_iSilencerX = pSettings->r_s32(section, "silencer_x");
		m_iSilencerY = pSettings->r_s32(section, "silencer_y");
	}
	else
		m_sSilencerName = nullptr; // a config switched to built-in (a muzzle part) must not weigh the old item

	if (m_eGrenadeLauncherStatus == ALife::eAddonAttachable)
	{
		m_sGrenadeLauncherName = pSettings->r_string(section, "grenade_launcher_name");
		m_iGrenadeLauncherX = pSettings->r_s32(section, "grenade_launcher_x");
		m_iGrenadeLauncherY = pSettings->r_s32(section, "grenade_launcher_y");
	}
	else
		m_sGrenadeLauncherName = nullptr; // as the silencer name above (5b-4)

	InitAddons();
	if (pSettings->line_exist(section, "weapon_remove_time"))
		m_dwWeaponRemoveTime = pSettings->r_u32(section, "weapon_remove_time");
	else
		m_dwWeaponRemoveTime = WEAPON_REMOVE_TIME;

	if (pSettings->line_exist(section, "auto_spawn_ammo"))
		m_bAutoSpawnAmmo = pSettings->r_bool(section, "auto_spawn_ammo");
	else
		m_bAutoSpawnAmmo = TRUE;

	m_zoom_params.m_fSecondVPFovFactor = READ_IF_EXISTS(pSettings, r_float, section, "scope_lense_fov", 0.0f);
	m_zoom_params.m_bHideCrosshairInZoom = true;

	if (pSettings->line_exist(hud_sect, "zoom_hide_crosshair"))
		m_zoom_params.m_bHideCrosshairInZoom = !!pSettings->r_bool(hud_sect, "zoom_hide_crosshair");

	Fvector def_dof;
	def_dof.set(-1, -1, -1);
	m_zoom_params.m_ZoomDof = READ_IF_EXISTS(pSettings, r_fvector3, section, "zoom_dof", Fvector().set(-1, -1, -1));
	m_zoom_params.m_bZoomDofEnabled = !def_dof.similar(m_zoom_params.m_ZoomDof);

	m_zoom_params.m_ReloadDof = READ_IF_EXISTS(pSettings, r_fvector4, section, "reload_dof",
	                                           Fvector4().set(-1, -1, -1, -1));

	//Swartz: empty reload
	m_zoom_params.m_ReloadEmptyDof = READ_IF_EXISTS(pSettings, r_fvector4, section, "reload_empty_dof",
	                                                Fvector4().set(-1, -1, -1, -1));
	//-Swartz

	m_bHasTracers = !!READ_IF_EXISTS(pSettings, r_bool, section, "tracers", true);
	m_u8TracerColorID = READ_IF_EXISTS(pSettings, r_u8, section, "tracers_color_ID", u8(-1));

	// momopate
	m_bSilencedTracers = READ_IF_EXISTS(pSettings, r_bool, section, "silenced_tracers", false);

	string256 temp;
	for (int i = egdNovice; i < egdCount; ++i)
	{
		strconcat(sizeof(temp), temp, "hit_probability_", get_token_name(difficulty_type_token, i));
		m_hit_probability[i] = READ_IF_EXISTS(pSettings, r_float, section, temp, 1.f);
	}

	m_zoom_params.m_bUseDynamicZoom = READ_IF_EXISTS(pSettings, r_bool, section, "scope_dynamic_zoom", FALSE);
	m_zoom_params.m_sUseZoomPostprocess = 0;
	m_zoom_params.m_sUseBinocularVision = 0;

	// Added by Axel, to enable optional condition use on any item
	m_flags.set(FUsingCondition, READ_IF_EXISTS(pSettings, r_bool, section, "use_condition", TRUE));

	m_APk = READ_IF_EXISTS(pSettings, r_float, section, "ap_modifier", 1.0f);

	m_bCanBeLowered = READ_IF_EXISTS(pSettings, r_bool, section, "can_be_lowered", false);

	m_fSafeModeRotateTime = READ_IF_EXISTS(pSettings, r_float, section, "weapon_lower_speed", 1.f);
	hud_fov_aim_multiplier = READ_IF_EXISTS(pSettings, r_float, section, "hud_fov_aim_factor", 1.f);

	UpdateUIScope();

	// Rezy safemode blend anms
	m_safemode_anm[0].name = READ_IF_EXISTS(pSettings, r_string, *hud_sect, "safemode_anm", nullptr);
	m_safemode_anm[1].name = READ_IF_EXISTS(pSettings, r_string, *hud_sect, "safemode_anm2", nullptr);
	m_safemode_anm[0].speed = READ_IF_EXISTS(pSettings, r_float, *hud_sect, "safemode_anm_speed", 1.f);
	m_safemode_anm[1].speed = READ_IF_EXISTS(pSettings, r_float, *hud_sect, "safemode_anm_speed2", 1.f);
	m_safemode_anm[0].power = READ_IF_EXISTS(pSettings, r_float, *hud_sect, "safemode_anm_power", 1.f);
	m_safemode_anm[1].power = READ_IF_EXISTS(pSettings, r_float, *hud_sect, "safemode_anm_power2", 1.f);

	m_shoot_shake_mat.identity();

	m_playFullShotAnim = READ_IF_EXISTS(pSettings, r_bool, *hud_sect, "rpm_anim_fix", true);
	m_nearwall_zoomed_range = READ_IF_EXISTS(pSettings, r_float, section, "nearwall_zoomed_range", 0.04f);

	m_firepos = READ_IF_EXISTS(pSettings, r_bool, section, "firepos", true);
	m_aimpos = READ_IF_EXISTS(pSettings, r_bool, section, "aimpos", true);

	//--DSR-- SilencerOverheat_start
	if (m_eSilencerStatus == ALife::eAddonAttachable)
	{
		auto kinematics = smart_cast<IKinematics*>(renderable.visual);
		if (kinematics)
		{
			auto visual = kinematics->GetVisualByBone("wpn_silencer");
			if (visual)
				visual->MarkAsGlowing(true);
		}
	}
	//--DSR-- SilencerOverheat_end
}

// demonized: World model on stalkers adjustments
void CWeapon::set_mFirePoint(Fvector &fire_point) {
	vLoadedFirePoint = fire_point;
}

void CWeapon::set_mFirePoint2(Fvector &fire_point) {
	vLoadedFirePoint2 = fire_point;
}

void CWeapon::set_mShellPoint(Fvector &fire_point) {
	vLoadedShellPoint = fire_point;
}

void CWeapon::set_mFirePointSilencer(Fvector &fire_point) {
	vLoadedFirePointSilencer = fire_point;
}

// Private_Pirate:
// Control weapon inertia on mouse movement
// Getters
Fvector4 CWeapon::GetInertionOffsetLRUD() {
	return HudItemData()->m_measures.m_inertion_params.m_offset_LRUD;
}

Fvector4 CWeapon::GetInertionOffsetLRUDAim() {
	return HudItemData()->m_measures.m_inertion_params.m_offset_LRUD_aim;
}

float CWeapon::GetInertionTendtoSpeed() {
	return HudItemData()->m_measures.m_inertion_params.m_tendto_speed;
}

float CWeapon::GetInertionTendtoAimSpeed() {
	return HudItemData()->m_measures.m_inertion_params.m_tendto_speed_aim;
}

float CWeapon::GetInertionTendtoRetSpeed() {
	return HudItemData()->m_measures.m_inertion_params.m_tendto_ret_speed;
}

float CWeapon::GetInertionTendtoRetAimSpeed() {
	return HudItemData()->m_measures.m_inertion_params.m_tendto_ret_speed_aim;
}

float CWeapon::GetInertionMinAngle() {
	return HudItemData()->m_measures.m_inertion_params.m_min_angle;
}

float CWeapon::GetInertionMinAngleAim() {
	return HudItemData()->m_measures.m_inertion_params.m_min_angle_aim;
}

// Setters
void CWeapon::SetInertionOffsetLRUD(Fvector4 LRUD) {
	HudItemData()->m_measures.m_inertion_params.m_offset_LRUD = LRUD;
}

void CWeapon::SetInertionOffsetLRUDAim(Fvector4 LRUD) {
	HudItemData()->m_measures.m_inertion_params.m_offset_LRUD_aim = LRUD;
}

void CWeapon::SetInertionTendtoSpeed(float val) {
	HudItemData()->m_measures.m_inertion_params.m_tendto_speed = val;
}

void CWeapon::SetInertionTendtoAimSpeed(float val) {
	HudItemData()->m_measures.m_inertion_params.m_tendto_speed_aim = val;
}

void CWeapon::SetInertionTendtoRetSpeed(float val) {
	HudItemData()->m_measures.m_inertion_params.m_tendto_ret_speed = val;
}

void CWeapon::SetInertionTendtoRetAimSpeed(float val) {
	HudItemData()->m_measures.m_inertion_params.m_tendto_ret_speed_aim = val;
}

void CWeapon::SetInertionMinAngle(float angle) {
	HudItemData()->m_measures.m_inertion_params.m_min_angle = angle;
}

void CWeapon::SetInertionMinAngleAim(float angle) {
	HudItemData()->m_measures.m_inertion_params.m_min_angle_aim = angle;
}
// Private_pirate end

// An attached suppressor is renamed only from the net spawn hook, where InitAddons follows
bool CWeapon::SetSilencerName(LPCSTR section)
{
	if (m_eSilencerStatus != ALife::eAddonAttachable || !section || !pSettings->section_exist(section))
		return false;
	// Detach spawns this section, so it must share the class of the current suppressor
	if (!pSettings->line_exist(section, "class") || !pSettings->line_exist(m_sSilencerName.c_str(), "class")
		|| pSettings->r_clsid(section, "class") != pSettings->r_clsid(m_sSilencerName.c_str(), "class"))
		return false;
	if (IsSilencerAttached() && !m_bNetSpawnHook)
		return false;

	m_sSilencerName = section;
	CWeaponMagazined* wm = smart_cast<CWeaponMagazined*>(this);
	if (wm)
		wm->LoadSilencerKoeffs();
	return true;
}

void CWeapon::SetSilencerBoneHidden(bool hidden)
{
	if (m_bSilencerBoneHidden == hidden)
		return;

	m_bSilencerBoneHidden = hidden;
	UpdateAddonsVisibility();
}

void CWeapon::LoadFireParams(LPCSTR section)
{
	cam_recoil.Dispersion = deg2rad(pSettings->r_float(section, "cam_dispersion"));
	cam_recoil.DispersionInc = 0.0f;

	if (pSettings->line_exist(section, "cam_dispersion_inc"))
	{
		cam_recoil.DispersionInc = deg2rad(pSettings->r_float(section, "cam_dispersion_inc"));
	}

	zoom_cam_recoil.Dispersion = cam_recoil.Dispersion;
	zoom_cam_recoil.DispersionInc = cam_recoil.DispersionInc;

	if (pSettings->line_exist(section, "zoom_cam_dispersion"))
	{
		zoom_cam_recoil.Dispersion = deg2rad(pSettings->r_float(section, "zoom_cam_dispersion"));
	}
	if (pSettings->line_exist(section, "zoom_cam_dispersion_inc"))
	{
		zoom_cam_recoil.DispersionInc = deg2rad(pSettings->r_float(section, "zoom_cam_dispersion_inc"));
	}

	CShootingObject::LoadFireParams(section);
};

void GetZoomData(const float scope_factor, const float zoom_step_count, const float min_zoom_setting, float& delta, float& min_zoom_factor);
void newGetZoomDelta(const float scope_factor, float& delta, const float min_zoom_factor, float steps);
extern BOOL useNewZoomDeltaAlgorithm;

void NewGetZoomData(const float scope_factor, const float zoom_step_count, float& delta, float& min_zoom_factor, float zoom, float min_zoom)
{
	float def_fov = float(g_fov);
	float delta_factor_total = def_fov - scope_factor;
	VERIFY(delta_factor_total > 0);
	float loc_min_zoom_factor = ((atan(tan(def_fov * (0.5 * PI / 180)) / g_ironsights_factor) / (0.5 * PI / 180)) / 0.75f) * (scope_radius > 0.0 ? scope_scrollpower : 1);

	if (min_zoom < loc_min_zoom_factor) {
		min_zoom_factor = min_zoom;
	} else {
		min_zoom_factor = loc_min_zoom_factor;
	}

	float steps = zoom_step_count ? zoom_step_count : n_zoom_step_count;
	delta = (min_zoom_factor - scope_factor) / steps;

	if (useNewZoomDeltaAlgorithm)
		newGetZoomDelta(scope_factor, delta, min_zoom_factor, steps);

	//Msg("min zoom factor %f, min zoom %f, loc min zoom factor %f, g_ironsights_factor %f, scope_radius %f, scope_scrollpower %f, zoom_step_count %f, n_zoom_step_count %f, steps %f, delta %f", min_zoom_factor, min_zoom, loc_min_zoom_factor, g_ironsights_factor, scope_radius, scope_scrollpower, zoom_step_count, n_zoom_step_count, steps, delta);
}

BOOL CWeapon::net_Spawn(CSE_Abstract* DC)
{
	if (m_bHandleZoomParameters && m_zoom_params.m_bUseDynamicZoom)
	{
		float delta, min_zoom_factor;
		float power = scope_radius > 0.0 ? scope_scrollpower : 1;
		if (zoomFlags.test(NEW_ZOOM)) {
			NewGetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, delta, min_zoom_factor, GetZoomFactor() * power, m_zoom_params.m_fMinBaseZoomFactor);
		} else {
			GetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, m_zoom_params.m_fMinBaseZoomFactor, delta, min_zoom_factor);
		}
		m_fRTZoomFactor = min_zoom_factor;
	}
	else
		m_fRTZoomFactor = m_zoom_params.m_fScopeZoomFactor;

	BOOL bResult = inherited::net_Spawn(DC);
	CSE_Abstract* e = (CSE_Abstract*)(DC);
	CSE_ALifeItemWeapon* E = smart_cast<CSE_ALifeItemWeapon*>(e);
	
	iAmmoElapsed = E->a_elapsed;
	m_flagsAddOnState = E->m_addon_flags.get();
	
	if (m_modular_attachments && m_cur_scope == 0 && (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonScope) != 0 && m_scopes.size() > 1)
	{
		m_cur_scope = ::Random.randI(1, m_scopes.size());
		CWeaponMagazined* wm = smart_cast<CWeaponMagazined*>(this);
		if (wm)
		{
			wm->LoadScopeKoeffs();
			m_scopeItem = xr_new<CAnonHudItem>();
			m_scopeItem->Load(m_scopes[m_cur_scope].c_str());
		}
	}

	m_ammoType = E->ammo_type;
	SetState(E->wpn_state);
	SetNextState(E->wpn_state);

    if (!m_ammoTypes[m_ammoType].c_str())
    {
        Msg("![%s] ERROR: CWeapon::net_Spawn: m_ammoTypes[m_ammoType] is invalid, m_ammoTypes.size %d, m_ammoType %d", Name(), m_ammoTypes.size(), m_ammoType);
        m_ammoType = 0;
    }

	m_DefaultCartridge.Load(m_ammoTypes[m_ammoType].c_str(), m_ammoType, m_APk);
	if (iAmmoElapsed)
	{
		m_fCurrentCartirdgeDisp = m_DefaultCartridge.param_s.kDisp;
		for (int i = 0; i < iAmmoElapsed; ++i)
			m_magazine.push_back(m_DefaultCartridge);
	}

	instance_runtime_apply(m_instance.runtime); // 2d: mixed magazine, fire mode
	::luabind::functor<void> funct;
	if (ai().script_engine().functor("_G.CWeapon_NetSpawn", funct))
	{
		m_bNetSpawnHook = true;
		funct(this->lua_game_object());
		m_bNetSpawnHook = false;
	}

	UpdateAddonsVisibility();
	InitAddons();

	m_dwWeaponIndependencyTime = 0;

	VERIFY((u32) iAmmoElapsed == m_magazine.size());
	m_bAmmoWasSpawned = false;

	// 4b: the part tree follows the record the item spawned with
	m_part_tree_dirty = true;
	m_role_parts_dirty = true;
	parts_update();
	refresh_role_parts(); // logs a vanilla addon and a part on the same subsystem once per spawn

	return bResult;
}

void CWeapon::parts_update()
{
	if (m_in_place_parts)
		return; // a place_parts hook is running; the rebuild that called it finishes the job
	if (m_part_tree_dirty)
		parts_rebuild();
	if (m_part_tree)
		m_part_tree->apply_view(!!GetHUDmode()); // 4c: script bone visibility follows the gun's view
}

void CWeapon::parts_rebuild()
{
	m_part_tree_dirty = false;
	string128 owner;
	xr_sprintf(owner, "%s [%u]", cNameSect().c_str(), ID());

	// 4d: place_parts hooks first; what they change goes back into the record, so the gun draws the same
	// without them. A placement-only change keeps the config, so this is no reload.
	if (instance_record_script::has_place_parts() && !instance_record().parts.empty())
	{
		CSE_InstanceRecord record = instance_record();
		m_in_place_parts = true;
		const bool changed = instance_record_script::run_place_parts(lua_game_object(), record, owner);
		m_in_place_parts = false;
		if (changed)
			set_instance_record(record);
		m_part_tree_dirty = false; // whatever the hooks or set_instance_record marked is handled below
	}

	IKinematics* gun = Visual() ? Visual()->dcast_PKinematics() : nullptr;
	if (instance_record().parts.empty())
		xr_delete(m_part_tree);
	else
	{
		if (!m_part_tree)
			m_part_tree = xr_new<CWeaponPartTree>();
		// 4d: a placement-only change moves the attachments in place; anything else rebuilds the tree
		if (!m_part_tree->update_placement(instance_record(), gun, cNameSect().c_str()))
			m_part_tree->build(instance_record(), gun, owner, this, cNameSect().c_str());
	}

	part_devices_sync(); // 5d: lights go on the freshly built parts
	m_mount_aim_dirty = true; // W8: the sights moved, came or went
	paint_apply();       // W14: fresh attachments come with their model's textures

	// 4c: the gun bones the parts hide
	xr_vector<shared_str> hides;
	if (m_part_tree)
		m_part_tree->hidden_bones(hides);
	if (hides != m_part_hides)
	{
		for (const shared_str& b : m_part_hides)
			if (std::find(hides.begin(), hides.end(), b) == hides.end()
				&& std::find(m_part_unhides.begin(), m_part_unhides.end(), b) == m_part_unhides.end())
				m_part_unhides.push_back(b);
		m_part_hides.swap(hides);
		if (Visual())
			UpdateAddonsVisibility();
	}
}

const char* CWeapon::part_paintjob(u16 id) const
{
	const SInstancePart* p = instance_record().find_part(id);
	if (!p)
		return nullptr;
	return p->paintjob.size() ? p->paintjob.c_str() : nullptr; // the record only, as for the gun (13.7)
}

// W14: the gun's paintjob on its visual and its own HUD model; each part with its own
// paintjob, else the textures the gun's paintjob lists (not its default, which is the gun's only)
void CWeapon::paint_apply()
{
	if (m_part_tree_dirty)
	{
		m_paint_dirty = true; // parts_rebuild paints the new tree
		return;
	}
	paint_own_visual();
	const part_paint::SPaint* gun = part_paint::get(own_paintjob());

	attachable_hud_item* hi = HudItemData();
	m_paint_hud_model = hi && !hi->m_model_shared ? hi->m_model : nullptr;
	if (m_paint_hud_model && m_paint_hud_model->dcast_RenderVisual() != Visual())
	{
		part_paint::apply(m_paint_hud_model->dcast_RenderVisual(), gun, nullptr);
		s_hud_painter = this;
	}

	if (m_part_tree)
		for (const CWeaponPartTree::SNode& n : m_part_tree->nodes())
			if (n.att)
				if (IRenderVisual* v = n.att->Visual())
					part_paint::apply(v, part_paint::get(part_paintjob(n.id)), gun);
}

void CWeapon::part_devices_sync()
{
	bool any = false;
	for (const SInstancePart& p : instance_record().parts)
		any = any || CWeaponPartDevices::is_device(p);
	if (!any)
	{
		xr_delete(m_part_devices);
		return;
	}
	if (!m_part_devices)
		m_part_devices = xr_new<CWeaponPartDevices>();
	m_part_devices->sync(*this);
}

LPCSTR CWeapon::part_subsystem_role(EPartSubsystem s)
{
	static LPCSTR const names[PART_SUBSYSTEMS] = { "sight", "muzzle", "launcher" };
	return s < PART_SUBSYSTEMS ? names[s] : "";
}

void CWeapon::refresh_role_parts()
{
	m_role_parts_dirty = false;
	for (auto& v : m_role_parts)
		v.clear();
	if (m_instance.is_opaque())
		return;
	for (const SInstancePart& p : m_instance.parts)
		for (int s = 0; s < PART_SUBSYSTEMS; ++s)
			if (weapon_parts::has_role(p, part_subsystem_role(EPartSubsystem(s))))
				m_role_parts[s].push_back(p.id);

	// Grandfathering: a vanilla addon and parts on one subsystem should not happen; the parts win
	const bool vanilla[PART_SUBSYSTEMS] = {
		m_eScopeStatus == ALife::eAddonAttachable && (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonScope),
		m_eSilencerStatus == ALife::eAddonAttachable && (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonSilencer),
		m_eGrenadeLauncherStatus == ALife::eAddonAttachable && (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher),
	};
	for (int s = 0; s < PART_SUBSYSTEMS; ++s)
		if (vanilla[s] && !m_role_parts[s].empty())
			Msg("! [weapon parts] %s [%u] has a vanilla %s addon and %u %s part(s); the parts win", cNameSect().c_str(), ID(),
				part_subsystem_role(EPartSubsystem(s)), u32(m_role_parts[s].size()), part_subsystem_role(EPartSubsystem(s)));
}

const xr_vector<u16>& CWeapon::role_parts(EPartSubsystem s)
{
	if (m_role_parts_dirty)
		refresh_role_parts();
	static const xr_vector<u16> none;
	return s < PART_SUBSYSTEMS ? m_role_parts[s] : none;
}

u16 CWeapon::active_sight()
{
	return role_parts(PART_SIGHT).empty() ? 0 : weapon_parts::active_sight(m_instance);
}

bool CWeapon::vanilla_addon_blocked(PIItem item)
{
	if (smart_cast<CScope*>(item))
		return part_takes_over(PART_SIGHT);
	if (smart_cast<CSilencer*>(item))
		return part_takes_over(PART_MUZZLE);
	if (smart_cast<CGrenadeLauncher*>(item))
		return part_takes_over(PART_LAUNCHER);
	return false;
}

void CWeapon::on_shell_attachments(bool create)
{
	inherited::on_shell_attachments(create);
	if (m_part_tree)
		m_part_tree->shell(create);
}

void CWeapon::RenderAttachments()
{
	inherited::RenderAttachments();
	parts_update();
	if (m_part_tree && Visual())
		m_part_tree->render(Visual()->dcast_PKinematics(), XFORM());
}

void CWeapon::render_hud_parts(IKinematics* model, const Fmatrix& xform)
{
	parts_update();
	if (m_part_tree)
		m_part_tree->render(model, xform);
}

void CWeapon::net_Destroy()
{
	inherited::net_Destroy();

	//óäàëèòü îáúåêòû ïàðòèêëîâ
	StopFlameParticles();
	StopFlameParticles2();
	StopLight();
	Light_Destroy();

	while (m_magazine.size()) m_magazine.pop_back();

	xr_delete(m_part_devices); // 5d
	xr_delete(m_part_tree); // 4b: rebuilt on the next spawn
	m_part_tree_dirty = false;
	m_part_hides.clear();
	m_part_unhides.clear();
}

BOOL CWeapon::IsUpdating()
{
	bool bIsActiveItem = m_pInventory && m_pInventory->ActiveItem() == this;
	return bIsActiveItem || bWorking; // || IsPending() || getVisible();
}

void CWeapon::net_Export(NET_Packet& P)
{
	inherited::net_Export(P);

	P.w_float_q8(GetCondition(), 0.0f, 1.0f);

	u8 need_upd = IsUpdating() ? 1 : 0;
	P.w_u8(need_upd);
	P.w_u16(u16(iAmmoElapsed));
	P.w_u8(m_flagsAddOnState);
	P.w_u8(m_ammoType);
	P.w_u8((u8)GetState());
	P.w_u8((u8)IsZoomed());
}

void CWeapon::net_Import(NET_Packet& P)
{
	inherited::net_Import(P);

	float _cond;
	P.r_float_q8(_cond, 0.0f, 1.0f);
	SetCondition(_cond);

	u8 flags = 0;
	P.r_u8(flags);

	u16 ammo_elapsed = 0;
	P.r_u16(ammo_elapsed);

	u8 NewAddonState;
	P.r_u8(NewAddonState);

	m_flagsAddOnState = NewAddonState;
	UpdateAddonsVisibility();

	u8 ammoType, wstate;
	P.r_u8(ammoType);
	P.r_u8(wstate);

	u8 Zoom;
	P.r_u8((u8)Zoom);

	if (H_Parent() && H_Parent()->Remote())
	{
		if (Zoom) OnZoomIn();
		else OnZoomOut();
	};
	switch (wstate)
	{
	case eFire:
	case eFire2:
	case eSwitch:
	case eReload:
		{
		}
		break;
	default:
		{
		if (ammoType >= m_ammoTypes.size())
				Msg("!! Weapon [%d], State - [%d]", ID(), wstate);
			else
			{
				m_ammoType = ammoType;
				SetAmmoElapsed((ammo_elapsed));
			}
		}
		break;
	}

	VERIFY((u32) iAmmoElapsed == m_magazine.size());
}

void CWeapon::save(NET_Packet& output_packet)
{
	instance_runtime_sync(); // 2d: the server copy must be current before the game is written
	inherited::save(output_packet);
	save_data(iAmmoElapsed, output_packet);
	save_data(m_cur_scope, output_packet);
	save_data(m_flagsAddOnState, output_packet);
	save_data(m_ammoType, output_packet);
	save_data(m_zoom_params.m_bIsZoomModeNow, output_packet);
	save_data(m_bRememberActorNVisnStatus, output_packet);
}

void CWeapon::load(IReader& input_packet)
{
	inherited::load(input_packet);
	load_data(iAmmoElapsed, input_packet);
	load_data(m_cur_scope, input_packet);
	load_data(m_flagsAddOnState, input_packet);
	UpdateAddonsVisibility();
	load_data(m_ammoType, input_packet);
	load_data(m_zoom_params.m_bIsZoomModeNow, input_packet);

	if (m_zoom_params.m_bIsZoomModeNow)
		OnZoomIn();
	else
		OnZoomOut();

	load_data(m_bRememberActorNVisnStatus, input_packet);
}

void CWeapon::OnEvent(NET_Packet& P, u16 type)
{
	switch (type)
	{
	case GE_ADDON_CHANGE:
		{
			P.r_u8(m_flagsAddOnState);
			InitAddons();
			UpdateAddonsVisibility();
		}
		break;

	case GE_WPN_STATE_CHANGE:
		{
			u8 state;
			P.r_u8(state);
			P.r_u8(m_sub_state);
			//			u8 NewAmmoType =
			P.r_u8();
			u8 AmmoElapsed = P.r_u8();
			u8 NextAmmo = P.r_u8();
			if (NextAmmo == undefined_ammo_type)
				m_set_next_ammoType_on_reload = undefined_ammo_type;
			else
				m_set_next_ammoType_on_reload = NextAmmo;

			if (OnClient()) SetAmmoElapsed(int(AmmoElapsed));
			OnStateSwitch(u32(state), GetState());
		}
		break;
	default:
		{
			inherited::OnEvent(P, type);
		}
		break;
	}
};

void CWeapon::shedule_Update(u32 dT)
{
	// Queue shrink
	//	u32	dwTimeCL		= Level().timeServer()-NET_Latency;
	//	while ((NET.size()>2) && (NET[1].dwTimeStamp<dwTimeCL)) NET.pop_front();

	// Inherited
	inherited::shedule_Update(dT);
	//--DSR-- SilencerOverheat_start
	temperature -= (float)dT / 1000.f * sil_glow_cool_temp_rate;
	if (temperature < 0.f)
		temperature = 0.f;
	//--DSR-- SilencerOverheat_end
}

void CWeapon::OnH_B_Independent(bool just_before_destroy)
{
	RemoveShotEffector();
	StopWorldMotion();

	inherited::OnH_B_Independent(just_before_destroy);

	FireEnd();
	SetPending(FALSE);
	SwitchState(eHidden);

	m_strapped_mode = false;
	m_zoom_params.m_bIsZoomModeNow = false;
	UpdateXForm();

	if (ParentIsActor())
		Actor()->set_safemode(false);
}

void CWeapon::OnH_A_Independent()
{
	m_fLR_ShootingFactor = 0.f;
	m_fUD_ShootingFactor = 0.f;
	m_fBACKW_ShootingFactor = 0.f;
	m_dwWeaponIndependencyTime = Level().timeServer();
	inherited::OnH_A_Independent();
	Light_Destroy();
	UpdateAddonsVisibility();
};

void CWeapon::OnH_A_Chield()
{
	inherited::OnH_A_Chield();
	UpdateAddonsVisibility();
};

void CWeapon::OnActiveItem()
{
	//. from Activate
	UpdateAddonsVisibility();
	m_BriefInfo_CalcFrame = 0;

	//. Show
	SwitchState(eShowing);
	//-

	inherited::OnActiveItem();
	//åñëè ìû çàíðóæàåìñÿ è îðóæèå áûëî â ðóêàõ
	//.	SetState					(eIdle);
	//.	SetNextState				(eIdle);
}

void CWeapon::OnHiddenItem()
{
	m_BriefInfo_CalcFrame = 0;

	if (IsGameTypeSingle())
		SwitchState(eHiding);
	else
		SwitchState(eHidden);

	OnZoomOut();
	inherited::OnHiddenItem();

	m_set_next_ammoType_on_reload = undefined_ammo_type;
}

void CWeapon::SendHiddenItem()
{
	if (!CHudItem::object().getDestroy() && m_pInventory)
	{
		// !!! Just single entry for given state !!!
		NET_Packet P;
		CHudItem::object().u_EventGen(P, GE_WPN_STATE_CHANGE, CHudItem::object().ID());
		P.w_u8(u8(eHiding));
		P.w_u8(u8(m_sub_state));
		P.w_u8(m_ammoType);
		P.w_u8(u8(iAmmoElapsed & 0xff));
		P.w_u8(m_set_next_ammoType_on_reload);
		CHudItem::object().u_EventSend(P, net_flags(TRUE, TRUE, FALSE, TRUE));
		SetPending(TRUE);
	}
}

bool CWeapon::NeedBlendAnm()
{
	if (GetState() == eIdle && Actor()->is_safemode())
		return true;

	if (IsZoomed() && psDeviceFlags2.test(rsAimSway))
		return true;

	if (psDeviceFlags2.test(rsBlendMoveAnims))
		return true;
	
	return inherited::NeedBlendAnm();
}

void CWeapon::OnH_B_Chield()
{
	m_dwWeaponIndependencyTime = 0;
	inherited::OnH_B_Chield();

	OnZoomOut();
	m_set_next_ammoType_on_reload = undefined_ammo_type;
}

extern u32 hud_adj_mode;

bool CWeapon::AllowBore()
{
	return !Actor()->is_safemode();
}

void CWeapon::UpdateCL()
{
	inherited::UpdateCL();
	UpdateHUDAddonsVisibility();
	UpdateWorldMotion();
	update_aim_hides();
	parts_update();
	if (m_part_devices)
		m_part_devices->update(*this); // 5d
	{
		// W14: a HUD model created since the last paint (the gun was taken in hands) is painted too
		attachable_hud_item* hi = HudItemData();
		IKinematics* hud = hi && !hi->m_model_shared ? hi->m_model : nullptr;
		if (hud != m_paint_hud_model || (hud && s_hud_painter != this))
			m_paint_dirty = true;
		if (m_paint_dirty)
			paint_apply();
	}
	if (Device.dwTimeGlobal >= m_instance_sync_time)
	{
		m_instance_sync_time = Device.dwTimeGlobal + 500;
		instance_runtime_sync(); // 2d
	}
	//ïîäñâåòêà îò âûñòðåëà
	UpdateLight();

	//íàðèñîâàòü ïàðòèêëû
	UpdateFlameParticles();
	UpdateFlameParticles2();

	if (!IsGameTypeSingle())
		make_Interpolation();

	if ((GetNextState() == GetState()) && IsGameTypeSingle() && H_Parent() == Level().CurrentEntity())
	{
		CActor* pActor = smart_cast<CActor*>(H_Parent());
		if (pActor && !pActor->AnyMove() && this == pActor->inventory().ActiveItem())
		{
			if (hud_adj_mode == 0 &&
				g_player_hud->script_anim_part == u8(-1) &&
				GetState() == eIdle &&
				(Device.dwTimeGlobal - m_dw_curr_substate_time > 20000) &&
				!IsZoomed() &&
				g_player_hud->attached_item(1) == NULL)
			{
				if (AllowBore())
					SwitchState(eBore);

				ResetSubStateTime();
			}
		}
	}

	if (m_zoom_params.m_pNight_vision && !need_renderable())
	{
		if (!m_zoom_params.m_pNight_vision->IsActive())
		{
			CActor* pA = smart_cast<CActor *>(H_Parent());
			R_ASSERT(pA);
			if (pA->GetNightVisionStatus())
			{
				m_bRememberActorNVisnStatus = pA->GetNightVisionStatus();
				pA->SwitchNightVision(false, false, false);
			}
			m_zoom_params.m_pNight_vision->Start(m_zoom_params.m_sUseZoomPostprocess, pA, false);
		}
	}
	else if (m_bRememberActorNVisnStatus)
	{
		m_bRememberActorNVisnStatus = false;
		EnableActorNVisnAfterZoom();
	}

	if (m_zoom_params.m_pVision)
	{
		SetVisionScreenZoom(m_zoom_params.m_pVision);
		m_zoom_params.m_pVision->Update();
	}
}

void CWeapon::SetVisionScreenZoom(CUIBinocularsVision* vision)
{
	// Shader based 2D scopes widen the camera by scope_scrollpower, then fakescope.ps magnifies the scope circle back
	if (scope_fake_enabled && scope_radius > 0.f)
		vision->SetScreenZoom(1.f / scope_scrollpower, scope_radius);
	else
		vision->SetScreenZoom(1.f, 0.f);
}

void CWeapon::EnableActorNVisnAfterZoom()
{
	CActor* pA = smart_cast<CActor *>(H_Parent());
	if (IsGameTypeSingle() && !pA)
		pA = g_actor;

	if (pA)
	{
		pA->SwitchNightVision(true, false, false);
		pA->GetNightVision()->PlaySounds(CNightVisionEffector::eIdleSound);
	}
}

bool CWeapon::need_renderable()
{
	return !Device.m_SecondViewport.IsSVPFrame() && !(IsZoomed() && ZoomTexture() && !IsRotatingToZoom());
}

void CWeapon::renderable_Render()
{
	UpdateXForm();

	//íàðèñîâàòü ïîäñâåòêó
	RenderLight();

	//åñëè ìû â ðåæèìå ñíàéïåðêè, òî ñàì HUD ðèñîâàòü íå íàäî
	if (IsZoomed() && !IsRotatingToZoom() && ZoomTexture())
		RenderHud(FALSE);
	else
		RenderHud(TRUE);

	inherited::renderable_Render();
}

void CWeapon::signal_HideComplete()
{
	m_fLR_ShootingFactor = 0.f;
	m_fUD_ShootingFactor = 0.f;
	m_fBACKW_ShootingFactor = 0.f;
	if (H_Parent())
		setVisible(FALSE);
	SetPending(FALSE);
}

void CWeapon::SetDefaults()
{
	SetPending(FALSE);

	m_flags.set(FUsingCondition, TRUE);
	bMisfire = false;
	m_flagsAddOnState = 0;
	m_zoom_params.m_bIsZoomModeNow = false;
}

void CWeapon::UpdatePosition(const Fmatrix& trans)
{
	Position().set(trans.c);
	XFORM().mul(trans, m_strapped_mode ? m_StrapOffset : m_Offset);
	VERIFY(!fis_zero(DET(renderable.xform)));
}

BOOL interruptFireOnAimToggle = FALSE;
bool CWeapon::Action(u16 cmd, u32 flags)
{
	if (inherited::Action(cmd, flags)) return true;

	CActor* pActor = smart_cast<CActor*>(H_Parent());

	switch (cmd)
	{
	case kWPN_FIRE:
		if (IsPending())
			return false;

		if (flags & CMD_START)
		{
			if (pActor && pActor->is_safemode())
			{
				pActor->set_safemode(false);
				return true;
			}

			if (bMisfire)
			{
				OnEmptyClick();
				if (!m_current_motion_def || !m_playFullShotAnim)
					SwitchState(eIdle);
			}
			
			FireStart();
		}
		else
			FireEnd();
		return true;
	case kWPN_NEXT:
		{
			//Disabled for script usage
			//return SwitchAmmoType(flags);
			return true;
		}

	case kWPN_ZOOM:
		if (IsZoomEnabled())
		{
			if (psActorFlags.test(AF_AIM_TOGGLE))
			{
				if (flags & CMD_START)
				{
					if (!IsZoomed())
					{
						if (!IsPending())
						{
							if (pActor && pActor->is_safemode())
								pActor->set_safemode(false);

							if (GetState() != eAimStart && HudAnimationExist("anm_idle_aim_start"))
								SwitchState(eAimStart);
							else if (interruptFireOnAimToggle && GetState() != eIdle)
								SwitchState(eIdle);

							OnZoomIn();
						}
					}
					else
					{
						if (GetState() != eAimEnd && HudAnimationExist("anm_idle_aim_end"))
							SwitchState(eAimEnd);

						OnZoomOut();
					}
				}
			}
			else
			{
				if (flags & CMD_START)
				{
					if (!IsZoomed() && !IsPending())
					{
						if (pActor && pActor->is_safemode())
							pActor->set_safemode(false);

						if (GetState() != eAimStart && HudAnimationExist("anm_idle_aim_start"))
							SwitchState(eAimStart);
						else if (interruptFireOnAimToggle && GetState() != eIdle)
							SwitchState(eIdle);

						OnZoomIn();
					}
				}
				else if (IsZoomed())
				{
					if (GetState() != eAimEnd && HudAnimationExist("anm_idle_aim_end"))
						SwitchState(eAimEnd);
					OnZoomOut();
				}
			}
			return true;
		}
		else
			return false;

	case kWPN_ZOOM_INC:
	case kWPN_ZOOM_DEC:
		if (IsZoomEnabled() && IsZoomed() && (flags & CMD_START))
		{
			if (cmd == kWPN_ZOOM_INC) ZoomInc();
			else ZoomDec();
			return true;
		}
		else
			return false;
	case kWPN_FUNC:
		{
			if (flags & CMD_START && !IsPending())
			{
				if (pActor && pActor->is_safemode())
					pActor->set_safemode(false);

				SwitchZoomType();
			}
			return true;
		}
	case kSAFEMODE:
		{
			if (pActor && flags & CMD_START && !IsPending() && m_bCanBeLowered)
			{
				bool new_state = !pActor->is_safemode();
				pActor->set_safemode(new_state);
				SetPending(TRUE);

				if (!new_state && m_safemode_anm[1].name)
					PlayBlendAnm(m_safemode_anm[1].name, m_safemode_anm[1].speed, m_safemode_anm[1].power, false);
				else if (m_safemode_anm[0].name)
					PlayBlendAnm(m_safemode_anm[0].name, m_safemode_anm[0].speed, m_safemode_anm[0].power, false);
			}
			return true;
		}
	case kCUSTOM21:
		if (useSeparateUBGLKeybind && flags & CMD_START && !IsPending())
		{
			if (pActor && pActor->is_safemode())
				pActor->set_safemode(false);
			
			ToggleGrenadeLauncher();
		}
		return true;
	break;
	}
	return false;
}

bool CWeapon::SwitchAmmoType(u32 flags)
{
	if (IsPending() || OnClient())
		return false;

	if (!(flags & CMD_START))
		return false;

	u8 l_newType = m_ammoType;
	bool b1, b2;
	do
	{
		l_newType = u8((u32(l_newType + 1)) % m_ammoTypes.size());
		b1 = (l_newType != m_ammoType);
		b2 = unlimited_ammo() ? false : (!m_pInventory->GetAny(m_ammoTypes[l_newType].c_str()));
	}
	while (b1 && b2);

	if (l_newType != m_ammoType)
	{
		m_set_next_ammoType_on_reload = l_newType;
		if (OnServer())
		{
			Reload();
		}
	}
	return true;
}

void CWeapon::SpawnAmmo(u32 boxCurr, LPCSTR ammoSect, u32 ParentID)
{
	if (!m_ammoTypes.size()) return;
	if (OnClient()) return;
	m_bAmmoWasSpawned = true;

	int l_type = 0;
	l_type %= m_ammoTypes.size();

	if (!ammoSect) ammoSect = m_ammoTypes[l_type].c_str();

	++l_type;
	l_type %= m_ammoTypes.size();

	CSE_Abstract* D = F_entity_Create(ammoSect);

	{
		CSE_ALifeItemAmmo* l_pA = smart_cast<CSE_ALifeItemAmmo*>(D);
		R_ASSERT(l_pA);
		l_pA->m_boxSize = (u16)pSettings->r_s32(ammoSect, "box_size");
		D->s_name = ammoSect;
		D->set_name_replace("");
		//.		D->s_gameid					= u8(GameID());
		D->s_RP = 0xff;
		D->ID = 0xffff;
		if (ParentID == 0xffffffff)
			D->ID_Parent = (u16)H_Parent()->ID();
		else
			D->ID_Parent = (u16)ParentID;

		D->ID_Phantom = 0xffff;
		D->s_flags.assign(M_SPAWN_OBJECT_LOCAL);
		D->RespawnTime = 0;
		l_pA->m_tNodeID = g_dedicated_server ? u32(-1) : ai_location().level_vertex_id();

		if (boxCurr == 0xffffffff)
			boxCurr = l_pA->m_boxSize;

		while (boxCurr)
		{
			l_pA->a_elapsed = (u16)(boxCurr > l_pA->m_boxSize ? l_pA->m_boxSize : boxCurr);
			NET_Packet P;
			D->Spawn_Write(P, TRUE);
			Level().Send(P, net_flags(TRUE));

			if (boxCurr > l_pA->m_boxSize)
				boxCurr -= l_pA->m_boxSize;
			else
				boxCurr = 0;
		}
	}
	F_entity_Destroy(D);
}

int CWeapon::GetSuitableAmmoTotal(bool use_item_to_spawn) const
{
	if (const_cast<CWeapon*>(this)->unlimited_ammo())
		return 999;

	int ae_count = iAmmoElapsed;
	if (!m_pInventory)
	{
		return ae_count;
	}

	//÷òîá íå äåëàòü ëèøíèõ ïåðåñ÷åòîâ
	if (m_pInventory->ModifyFrame() <= m_BriefInfo_CalcFrame)
	{
		return ae_count + m_iAmmoCurrentTotal;
	}
	m_BriefInfo_CalcFrame = Device.dwFrame;

	m_iAmmoCurrentTotal = 0;
	for (u8 i = 0; i < u8(m_ammoTypes.size()); ++i)
	{
		m_iAmmoCurrentTotal += GetAmmoCount_forType(m_ammoTypes[i]);

		if (!use_item_to_spawn)
		{
			continue;
		}
		if (!inventory_owner().item_to_spawn())
		{
			continue;
		}
		m_iAmmoCurrentTotal += inventory_owner().ammo_in_box_to_spawn();
	}
	return ae_count + m_iAmmoCurrentTotal;
}

int CWeapon::GetAmmoCount(u8 ammo_type) const
{
	VERIFY(m_pInventory);
	R_ASSERT(ammo_type < m_ammoTypes.size());

	return GetAmmoCount_forType(m_ammoTypes[ammo_type]);
}

int CWeapon::GetAmmoCount_forType(shared_str const& ammo_type) const
{
    // PrivatePirate: prevent crash when calling this from Lua while m_pInventory is nullptr
    if (!m_pInventory) return 0;
	int res = 0;

	TIItemContainer::iterator itb = m_pInventory->m_belt.begin();
	TIItemContainer::iterator ite = m_pInventory->m_belt.end();
	for (; itb != ite; ++itb)
	{
		CWeaponAmmo* pAmmo = smart_cast<CWeaponAmmo*>(*itb);
		if (pAmmo && (pAmmo->cNameSect() == ammo_type))
		{
			res += pAmmo->m_boxCurr;
		}
	}

	itb = m_pInventory->m_ruck.begin();
	ite = m_pInventory->m_ruck.end();
	for (; itb != ite; ++itb)
	{
		CWeaponAmmo* pAmmo = smart_cast<CWeaponAmmo*>(*itb);
		if (pAmmo && (pAmmo->cNameSect() == ammo_type))
		{
			res += pAmmo->m_boxCurr;
		}
	}
	return res;
}

float CWeapon::GetConditionMisfireProbability() const
{
	// modified by Peacemaker [17.10.08]
	//	if(GetCondition() > 0.95f)
	//		return 0.0f;
    float result = 0.0f;
	if (GetCondition() > misfireStartCondition)
        result = 0.0f;
	else if (GetCondition() < misfireEndCondition)
        result = misfireEndProbability;
    else
    {
        //	float mis = misfireProbability+powf(1.f-GetCondition(), 3.f)*misfireConditionK;
        result = misfireStartProbability + (
            (misfireStartCondition - GetCondition()) * // condition goes from 1.f to 0.f
            (misfireEndProbability - misfireStartProbability) / // probability goes from 0.f to 1.f
            ((misfireStartCondition == misfireEndCondition)
                ? // !!!say "No" to devision by zero
                misfireStartCondition
                : (misfireStartCondition - misfireEndCondition))
            );
        
    }
    if (!smart_cast<CActor*>(H_Parent()))
    {
        ::luabind::functor<float> funct;
        if (ai().script_engine().functor("xr_weapon_jam.GetConditionMisfireProbability", funct))
        {
            auto gobj = smart_cast<CGameObject*>(H_Parent());
            result = funct(lua_game_object(), gobj ? gobj->lua_game_object() : nullptr, result);
        }
    }
    clamp(result, 0.0f, 1.f);
	return result;
}

BOOL CWeapon::CheckForMisfire()
{
	if (OnClient()) return FALSE;

	float rnd = ::Random.randF(0.f, 1.f);
	float mp = GetConditionMisfireProbability();
	if (rnd < mp)
	{
		StopShooting();
		bMisfire = true;

		return TRUE;
	}
	else
	{
		return FALSE;
	}
}

bool CWeapon::IsMisfire() const
{
	return bMisfire;
}

void CWeapon::SetMisfireScript(bool b)
{
	bMisfire = b;
}

void CWeapon::Reload()
{
	OnZoomOut();
}

void CWeapon::HUD_VisualBulletUpdate(bool force, int force_idx)
{
	if (!bHasBulletsToHide)
		return;

	if (!GetHUDmode())	return;

	bool hide = true;

	//Msg("Print %d bullets", last_hide_bullet);

	if (last_hide_bullet == bullet_cnt || force) hide = false;

	for (u8 b = 0; b < bullet_cnt; b++)
	{
		u16 bone_id = HudItemData()->m_model->LL_BoneID(bullets_bones[b]);

		if (bone_id != BI_NONE)
			HudItemData()->set_bone_visible(bullets_bones[b], !hide);

		if (b == last_hide_bullet) hide = false;
	}
}

bool CWeapon::IsGrenadeLauncherAttached() const
{
	return (ALife::eAddonAttachable == m_eGrenadeLauncherStatus &&
			0 != (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher)) ||
		ALife::eAddonPermanent == m_eGrenadeLauncherStatus;
}

bool CWeapon::IsScopeAttached() const
{
	return (ALife::eAddonAttachable == m_eScopeStatus &&
		0 != (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonScope)) ||
		ALife::eAddonPermanent == m_eScopeStatus;
}

bool CWeapon::IsSilencerAttached() const
{
	return (ALife::eAddonAttachable == m_eSilencerStatus &&
		0 != (m_flagsAddOnState & CSE_ALifeItemWeapon::eWeaponAddonSilencer)) ||
		ALife::eAddonPermanent == m_eSilencerStatus;
}

bool CWeapon::GrenadeLauncherAttachable()
{
	return (ALife::eAddonAttachable == m_eGrenadeLauncherStatus);
}

bool CWeapon::ScopeAttachable()
{
	return (ALife::eAddonAttachable == m_eScopeStatus);
}

bool CWeapon::SilencerAttachable()
{
	return (ALife::eAddonAttachable == m_eSilencerStatus);
}

#define WPN_SCOPE "wpn_scope"
#define WPN_SILENCER "wpn_silencer"
#define WPN_GRENADE_LAUNCHER "wpn_launcher"
#define WPN_SCOPED_HIDE "wpn_scoped_hide"
#define WPN_SCOPED_UNHIDE "wpn_scoped_unhide"

// Per-frame refresh of a separate first-person copy. A shared model (1b) is the world model,
// so UpdateAddonsVisibility already set its bones.
void CWeapon::UpdateHUDAddonsVisibility()
{
	if (!m_bUseEngineAttachments && m_part_hides.empty() && m_part_unhides.empty() && m_section_hides.empty())
		return;

	//actor only
	if (!GetHUDmode()) return;

	if (HudSharesWorldVisual()) return;

	ApplyAddonsVisibility(HudItemData()->m_model, true);
}

// One rule for the scope, silencer and launcher bones, applied
// to each model instance the weapon has. hud_copy is a separate first-person model: it keeps
// the old first-person behaviour, asserting on a missing bone and, with modular attachments,
// hiding wpn_scope because the scope is drawn as its own HUD item. The world model never
// asserts on a missing bone, as before.
void CWeapon::ApplyAddonsVisibility(IKinematics* K, bool hud_copy)
{
	static shared_str wpn_scope = WPN_SCOPE;
	static shared_str wpn_silencer = WPN_SILENCER;
	static shared_str wpn_grenade_launcher = WPN_GRENADE_LAUNCHER;
	static shared_str wpn_scoped_hide = WPN_SCOPED_HIDE;
	static shared_str wpn_scoped_unhide = WPN_SCOPED_UNHIDE;

	auto set = [&](const shared_str& bone, bool visible, bool silent)
	{
		if (hud_copy)
		{
			HudItemData()->set_bone_visible(bone, visible, silent);
			return;
		}
		const u16 id = K->LL_BoneID(bone);
		if (id != BI_NONE && !!K->LL_GetBoneVisible(id) != visible)
			K->LL_SetBoneVisible(id, visible, TRUE);
	};

	// One addon bone: shown when attached, hidden when disabled, shown when permanent
	auto addon = [&](const shared_str& bone, bool attachable, bool attached, ALife::EWeaponAddonStatus status)
	{
		if (attachable)
			set(bone, attached, false);
		if (status == ALife::eAddonDisabled)
			set(bone, false, true);
		else if (status == ALife::eAddonPermanent)
			set(bone, true, true);
	};

	// 4c: bones the parts no longer hide come back first, then the addon rule runs, then the parts' hides win
	for (const shared_str& b : m_part_unhides)
		set(b, true, true);

	if (m_bUseEngineAttachments)
	{
		if (m_modular_attachments && hud_copy)
		{
			set(wpn_scope, false, true);
			if (ScopeAttachable())
			{
				set(wpn_scoped_hide, !IsScopeAttached(), true);
				set(wpn_scoped_unhide, IsScopeAttached(), true);
			}
		}
		else
			addon(wpn_scope, ScopeAttachable(), IsScopeAttached(), m_eScopeStatus);

		addon(wpn_silencer, SilencerAttachable(), IsSilencerAttached() && !m_bSilencerBoneHidden, m_eSilencerStatus);
		addon(wpn_grenade_launcher, GrenadeLauncherAttachable(), IsGrenadeLauncherAttached(), m_eGrenadeLauncherStatus);
	}

	// 5b: a subsystem the parts have taken over is drawn by its parts, so the gun's own addon bone stays hidden
	if (part_takes_over(PART_SIGHT))
		set(wpn_scope, false, true);
	if (part_takes_over(PART_MUZZLE))
		set(wpn_silencer, false, true);
	if (part_takes_over(PART_LAUNCHER))
		set(wpn_grenade_launcher, false, true);

	for (const shared_str& b : m_part_hides)
		set(b, false, true);
	for (const shared_str& b : m_section_hides)
		set(b, false, true);
}

void CWeapon::hud_aim_offset(u8 idx, attachable_hud_item* hi, Fvector& pos, Fvector& rot) const
{
	pos = hi->m_measures.m_hands_offset[0][idx];
	rot = hi->m_measures.m_hands_offset[1][idx];
	if (idx != 1 && idx != 3)
		return;
	const int a = idx == 1 ? 0 : 1;
	// W8: the fitted sight's aim, worked out from the section's normal aim (both slots, as Part_bench did), while
	// the HUD draws the gun's own model file and so its parts where the world model has them: shared, or a separate
	// copy of the same file (hud_shared_model 0). A different first-person file keeps its own aim.
	if (hi->m_model_world_file)
	{
		const part_aim::SAim& m = mount_aim();
		if (m.valid)
			part_aim::aim_of(m, a ? m.alt : m.main, hi->m_measures.m_hands_offset[0][1], hi->m_measures.m_hands_offset[1][1], pos, rot);
	}
	if (m_part_aim_set[a][0])
		pos = m_part_aim[a][0];
	if (m_part_aim_set[a][1])
		rot = m_part_aim[a][1];
	pos.add(m_part_aim_delta[0]);
	rot.add(m_part_aim_delta[1]);
}

void CWeapon::update_aim_hides()
{
	if (!m_part_tree)
		return;
	// The sight looked through: the main or alternative aim's part while aiming in first person with the mount
	// aim in use. Its secondary_aim bone is another sight on top of it, so its glass stays.
	u16 id = 0;
	const u8 idx = GetHUDmode() ? GetCurrentHudOffsetIdx() : 0;
	attachable_hud_item* hi = HudItemData();
	if ((idx == 1 || idx == 3) && hi && hi->m_model_world_file)
	{
		const part_aim::SAim& m = mount_aim();
		const part_aim::SSight& s = idx == 1 ? m.main : m.alt;
		if (m.valid && s.valid && !s.secondary)
			id = s.id;
	}
	if (id != m_aim_hide_part)
	{
		m_aim_hide_part = id;
		m_aim_hide_since = Device.dwTimeGlobal;
		m_aim_hide_applied = false;
		m_part_tree->set_aim_hidden(0, {});
	}
	if (!id || m_aim_hide_applied)
		return;
	const SInstancePart* p = instance_record().find_part(id);
	xr_vector<shared_str> bones;
	float delay = 0.f;
	if (p)
		weapon_parts::aim_hides(*p, bones, delay);
	if (Device.dwTimeGlobal - m_aim_hide_since < u32(delay * 1000.f))
		return;
	m_aim_hide_applied = true;
	m_part_tree->set_aim_hidden(id, bones);
}

const part_aim::SAim& CWeapon::mount_aim() const
{
	// active_sight is a state value: switching between two sights of one section changes no config
	LPCSTR active = instance_record().get_override("active_sight");
	if (m_mount_aim_active != shared_str(active))
		m_mount_aim_dirty = true;
	if (m_mount_aim_dirty && !m_part_tree_dirty)
	{
		m_mount_aim_dirty = false;
		m_mount_aim_active = active;
		m_mount_aim = part_aim::SAim();
		if (m_part_tree)
			part_aim::resolve(*m_part_tree, instance_record(), config_section().c_str(), cNameVisual().c_str(), m_mount_aim);
	}
	return m_mount_aim;
}

void CWeapon::UpdateAddonsVisibility()
{
	if (!m_bUseEngineAttachments && m_part_hides.empty() && m_part_unhides.empty() && m_section_hides.empty())
		return;

	IKinematics* pWeaponVisual = smart_cast<IKinematics*>(Visual());
	R_ASSERT(pWeaponVisual);

	if (m_bUseEngineAttachments && GrenadeLauncherAttachable() && !IsGrenadeLauncherAttached())
		isGrenadeLauncherActive = false;

	UpdateHUDAddonsVisibility();

	pWeaponVisual->CalculateBones_Invalidate();
	ApplyAddonsVisibility(pWeaponVisual, false);
	pWeaponVisual->CalculateBones_Invalidate();
	pWeaponVisual->CalculateBones(TRUE);
	m_part_unhides.clear();
}

// 1g: a short motion on the world model when the gun fires outside
// the first-person view, e.g. the bolt cycling in an NPC's hands. Plays only on a visible gun
// within wpn_world_shot_motion_dist metres (0 turns it off), and only if the model has the
// motion named by world_shot_motion (default "shoot"; empty turns it off for that gun).
float ps_wpn_world_shot_motion_dist = 50.f;
int ps_wpn_world_shot_motion_debug = 0;

void CWeapon::PlayWorldShotMotion()
{
	// wpn_world_shot_motion_debug 1 logs why a shot plays no motion
	auto skip = [this](LPCSTR why)
	{
		if (ps_wpn_world_shot_motion_debug)
			Msg("[1g] %s (%s): no world shot motion, %s", cName().c_str(), cNameSect().c_str(), why);
	};

	if (ps_wpn_world_shot_motion_dist <= 0.f || !m_world_shot_motion.size())
		return skip("turned off");
	if (!H_Parent())
		return skip("not held");
	if (IsAttachedToHUD())
		return skip("attached to the first-person view"); // the first-person motion already drives it (1b)

	IKinematicsAnimated* ka = Visual() ? Visual()->dcast_PKinematicsAnimated() : nullptr;
	if (!ka)
		return skip("world model is not animated"); // vanilla world models are rigid
	const MotionID mid = ka->ID_Cycle_Safe(m_world_shot_motion);
	if (!mid.valid())
		return skip(make_string("model has no motion [%s]", m_world_shot_motion.c_str()).c_str());

	// The holder's bounds: a held item doesn't keep its own spatial sphere up to date
	const CObject* root_obj = H_Root();
	const Fsphere& S = root_obj->spatial.sphere;
	if (Device.vCameraPosition.distance_to_sqr(Position()) > _sqr(ps_wpn_world_shot_motion_dist))
		return skip("too far");
	if (!::Render->ViewBase.testSphere_dirty(const_cast<Fvector&>(S.P), S.R))
		return skip("holder outside the view");

	// Pin the root like attachable_hud_item::anim_play, so first-person recoil in the motion
	// doesn't move the gun out of the hands
	IKinematics* K = ka->dcast_PKinematics();
	CBoneInstance& root = K->LL_GetBoneInstance(K->LL_GetBoneRoot());
	if (!root.callback())
	{
		root.set_callback_overwrite(TRUE);
		root.mTransform.identity();
		m_world_motion_root = true;
	}

	float length = 0.f;
	const u16 pc = ka->partitions().count();
	for (u16 pid = 0; pid < pc; ++pid)
	{
		CBlend* B = ka->LL_PlayCycle(pid, mid, FALSE, 0, 0);
		if (B && B->speed > 0.f)
			length = _max(length, B->timeTotal / B->speed);
	}
	K->CalculateBones_Invalidate();
	m_world_motion_end = Device.dwTimeGlobal + iCeil(length * 1000.f) + 1;
	if (ps_wpn_world_shot_motion_debug)
		Msg("[1g] %s (%s): playing [%s], %.3f s on %u partition(s)", cName().c_str(), cNameSect().c_str(), m_world_shot_motion.c_str(), length, u32(pc));
}

void CWeapon::UpdateWorldMotion()
{
	if (!m_world_motion_end)
		return;
	if (Device.dwTimeGlobal >= m_world_motion_end || IsAttachedToHUD())
	{
		StopWorldMotion();
		return;
	}
	if (IKinematicsAnimated* ka = Visual() ? Visual()->dcast_PKinematicsAnimated() : nullptr)
		ka->UpdateTracks();
}

void CWeapon::StopWorldMotion()
{
	if (!m_world_motion_end)
		return;
	m_world_motion_end = 0;
	const bool pinned = m_world_motion_root;
	m_world_motion_root = false;

	// A shared model now driven by the first-person view keeps its motions (1b)
	if (IsAttachedToHUD() && HudSharesWorldVisual())
		return;

	IKinematicsAnimated* ka = Visual() ? Visual()->dcast_PKinematicsAnimated() : nullptr;
	if (!ka)
		return;
	IKinematics* K = ka->dcast_PKinematics();
	if (pinned)
	{
		CBoneInstance& root = K->LL_GetBoneInstance(K->LL_GetBoneRoot());
		if (!root.callback())
			root.set_callback_overwrite(FALSE);
	}
	// Back to the bind pose (1a)
	const u16 pc = ka->partitions().count();
	for (u16 pid = 0; pid < pc; ++pid)
		ka->LL_CloseCycle(pid, u8(-1));
	K->CalculateBones_Invalidate();
}

// 2d: runtime block of the instance record. Only state net_Spawn would not rebuild
// on its own is stored: a magazine of mixed ammo types, a fire mode other than the default, launcher mode.
void CWeapon::instance_runtime_capture(SInstanceRuntime& rt) const
{
	rt = SInstanceRuntime();
	rt.valid = true;
	const u32 n = _min(u32(m_magazine.size()), u32(CSE_InstanceRecord::MAX_ROUNDS));
	rt.rounds.reserve(n);
	for (u32 i = 0; i < n; ++i)
		rt.rounds.push_back(m_magazine[i].m_LocalAmmoType);
}

bool CWeapon::instance_runtime_is_default(const SInstanceRuntime& rt) const
{
	// net_Spawn refills the magazine with copies of the current ammo type
	for (u8 t : rt.rounds)
		if (t != m_ammoType)
			return false;
	return true;
}

// net_Spawn filled the magazine with iAmmoElapsed copies of the current type. Shots remove rounds from the end
// only, so the first iAmmoElapsed stored types are the rounds still in the magazine.
void CWeapon::instance_runtime_apply(const SInstanceRuntime& rt)
{
	if (!rt.valid || rt.gl_mode)
		return; // in launcher mode the saved round count is the grenades'

	xr_vector<CCartridge> loaded(m_ammoTypes.size());
	xr_vector<u8> has;
	has.resize(m_ammoTypes.size(), 0);
	const u32 n = _min(u32(m_magazine.size()), u32(rt.rounds.size()));
	for (u32 i = 0; i < n; ++i)
	{
		const u8 t = rt.rounds[i];
		if (t >= m_ammoTypes.size() || t == m_magazine[i].m_LocalAmmoType)
			continue;
		if (!has[t])
		{
			loaded[t].Load(m_ammoTypes[t].c_str(), t, m_APk);
			has[t] = 1;
		}
		m_magazine[i] = loaded[t];
	}
}

// Sends the runtime block when the stored one no longer describes the weapon. Firing alone never triggers it:
// the remaining rounds stay a prefix of the stored list, and the saved round count says how many are left.
void CWeapon::instance_runtime_sync()
{
	if (m_instance.is_opaque())
		return;

	SInstanceRuntime now;
	instance_runtime_capture(now);
	if (instance_runtime_is_default(now))
		now = SInstanceRuntime(); // nothing net_Spawn would not rebuild

	const SInstanceRuntime& stored = m_instance.runtime;
	bool covered;
	if (!now.valid)
		covered = !stored.valid;
	else
		covered = stored.valid && stored.fire_mode == now.fire_mode && stored.gl_mode == now.gl_mode &&
			now.rounds.size() <= stored.rounds.size() &&
			std::equal(now.rounds.begin(), now.rounds.end(), stored.rounds.begin());
	if (covered)
		return;

	CSE_InstanceRecord r = m_instance;
	r.runtime = now;
	set_instance_record(r);
}

// Change 3a/3b. Load overwrites iAmmoElapsed with the section's ammo_elapsed, resets the fire mode and rebuilds the
// ammo lists, and CObject::Load hides the object. Everything the gun had is taken by section name before Load and
// put back after it, clamped to what the new config accepts.
void CWeapon::RerunLoad(SWeaponRestoreReport* report)
{
	SWeaponRuntimeSnapshot s;
	runtime_snapshot(s);
	const shared_str section = config_section(); // Load reassigns the member config_section() returns

	// Zoom keeps effectors and factors that Load replaces; leave aim first
	if (s.zoomed)
		OnZoomOut();
	runtime_prepare_load();
	// UpdateUIScope caches the config's scope textures; the new config (a sight part, 5b-2) may name others.
	// The upgrade replay below sets them again where an upgrade gives them.
	m_primary_scope_tex_name = nullptr;
	m_secondary_scope_tex_name = nullptr;

	Load(section.c_str());
	m_paint_dirty = true; // W14: the config may name another paintjob
	// Upgrades change config values Load just reset, addon statuses among them, so replay them as net_Spawn does.
	// The gun is in rifle layout here, which is what the ammo upgrades expect.
	{
		// Qualified: CWeaponMagazinedWGrenade overrides it with an empty body (its net_Spawn installs them itself), so
		// the virtual call would install nothing on launcher-capable guns
		const Upgrades_type upgrades = m_upgrades;
		CInventoryItem::net_Spawn_install_upgrades(upgrades);
	}

	SWeaponRestoreReport r;
	runtime_restore(s, r);
	setVisible(s.visible);
	m_BriefInfo_CalcFrame = 0;
	instance_runtime_sync(); // unloaded rounds or a lost mode change the runtime block
	if (report)
		*report = r;
}

// 3c: weapons waiting for a ReloadConfig, by ID, so a weapon destroyed meanwhile is simply dropped
static xr_vector<u16> g_weapon_reload_config_queue;

void CWeapon::request_reload_config()
{
	if (std::find(g_weapon_reload_config_queue.begin(), g_weapon_reload_config_queue.end(), ID()) ==
		g_weapon_reload_config_queue.end())
		g_weapon_reload_config_queue.push_back(ID());
}

// Idle or hidden, nothing in progress (reload, shot, mode switch) and not aiming: the rebuild must not cut an
// animation or pull the player out of aim
bool CWeapon::can_reload_config() const
{
	const u32 state = GetState();
	return (state == eIdle || state == eHidden) && !IsPending() && !IsZoomed();
}

void weapon_reload_config_queue_update()
{
	if (g_weapon_reload_config_queue.empty())
		return;
	if (!g_pGameLevel)
	{
		g_weapon_reload_config_queue.clear();
		return;
	}
	for (u32 i = 0; i < g_weapon_reload_config_queue.size();)
	{
		CWeapon* w = smart_cast<CWeapon*>(Level().Objects.net_Find(g_weapon_reload_config_queue[i]));
		if (w && !w->getDestroy() && !w->can_reload_config())
		{
			++i; // busy: try again next frame
			continue;
		}
		g_weapon_reload_config_queue.erase(g_weapon_reload_config_queue.begin() + i);
		if (w && !w->getDestroy())
		{
			SWeaponRestoreReport r;
			w->RerunLoad(&r);
			Msg("* [reload config] %s [%u] rebuilt from [%s]%s%s%s%s", w->cName().c_str(), w->ID(),
				w->config_section().c_str(), r.unloaded.size() ? "; unloaded " : "", r.unloaded.c_str(),
				r.addons_removed.size() ? "; removed " : "", r.addons_removed.c_str());
		}
	}
}

int CWeapon::find_ammo_type(const xr_vector<shared_str>& types, const shared_str& sect)
{
	for (u32 i = 0; i < types.size(); ++i)
		if (types[i] == sect)
			return int(i);
	return -1;
}

void CWeapon::runtime_snapshot(SWeaponRuntimeSnapshot& s) const
{
	s = SWeaponRuntimeSnapshot();
	s.rounds.reserve(m_magazine.size());
	for (const CCartridge& c : m_magazine)
		s.rounds.push_back(c.m_ammoSect);
	if (m_ammoType < m_ammoTypes.size())
		s.ammo_type = m_ammoTypes[m_ammoType];
	if (m_set_next_ammoType_on_reload != undefined_ammo_type && m_set_next_ammoType_on_reload < m_ammoTypes.size())
		s.next_ammo_type = m_ammoTypes[m_set_next_ammoType_on_reload];
	s.cur_scope = m_cur_scope;
	s.addon_flags = m_flagsAddOnState;
	if (m_eScopeStatus == ALife::eAddonAttachable && IsScopeAttached())
		s.scope_name = GetScopeName();
	if (m_eSilencerStatus == ALife::eAddonAttachable && IsSilencerAttached())
		s.silencer_name = GetSilencerName();
	if (m_eGrenadeLauncherStatus == ALife::eAddonAttachable && IsGrenadeLauncherAttached())
		s.launcher_name = GetGrenadeLauncherName();
	s.condition = GetCondition();
	s.visible = getVisible();
	s.zoomed = IsZoomed();
}

void CWeapon::runtime_fill_magazine(xr_vector<CCartridge>& mag, const xr_vector<shared_str>& types,
	const xr_vector<shared_str>& rounds, u32 capacity, xr_vector<shared_str>& unload) const
{
	mag.clear();
	// Walk from the round that fires next, so a smaller magazine keeps those and drops the bottom ones
	xr_vector<CCartridge> top;
	xr_vector<CCartridge> loaded(types.size());
	xr_vector<u8> has(types.size(), 0);
	for (u32 i = u32(rounds.size()); i-- > 0;)
	{
		const int t = find_ammo_type(types, rounds[i]);
		if (t < 0 || top.size() >= capacity)
		{
			unload.push_back(rounds[i]);
			continue;
		}
		if (!has[t])
		{
			loaded[t].Load(types[t].c_str(), u8(t), m_APk);
			has[t] = 1;
		}
		top.push_back(loaded[t]);
	}
	mag.assign(top.rbegin(), top.rend());
}

void CWeapon::runtime_check_ammo_list(xr_vector<shared_str>& types, LPCSTR key, xr_string& log) const
{
	auto drop_missing = [&](xr_vector<shared_str>& list) {
		for (auto it = list.begin(); it != list.end();)
		{
			if (it->size() && pSettings->section_exist(it->c_str()))
			{
				++it;
				continue;
			}
			Msg("! [rebuild] %s [%u]: %s lists [%s], which is not a section; dropped", cName().c_str(), ID(), key,
				it->c_str());
			log += log.empty() ? "" : ", ";
			log += it->c_str();
			it = list.erase(it);
		}
	};
	drop_missing(types);
	if (!types.empty() || !pSettings->line_exist(cNameSect(), key))
		return;
	// Nothing valid is left: the base section's list, so the gun keeps a usable ammo type
	LPCSTR str = pSettings->r_string(cNameSect(), key);
	for (int i = 0, count = _GetItemCount(str); i < count; ++i)
	{
		string128 item;
		types.push_back(_GetItem(str, i, item));
	}
	drop_missing(types);
	Msg("! [rebuild] %s [%u]: %s fell back to [%s]", cName().c_str(), ID(), key, cNameSect().c_str());
}

void CWeapon::runtime_restore_addons(const SWeaponRuntimeSnapshot& s, SWeaponRestoreReport& r)
{
	auto take_off = [&](const shared_str& item, u8 flag) {
		m_flagsAddOnState &= ~flag;
		r.addons_removed += r.addons_removed.empty() ? "" : ", ";
		r.addons_removed += item.c_str();
		if (H_Parent())
			CInventoryItem::Detach(item.c_str(), true); // spawns the item in the owner's inventory
		else
			Msg("! [rebuild] %s [%u] has no owner; addon [%s] was taken off and lost", cName().c_str(), ID(), item.c_str());
	};

	// Scope: found again by name, since the new list can differ
	m_cur_scope = s.cur_scope < m_scopes.size() ? s.cur_scope : 0;
	if (s.scope_name.size())
	{
		int found = -1;
		if (m_eScopeStatus == ALife::eAddonAttachable)
			for (u32 i = 0; i < m_scopes.size() && found < 0; ++i)
			{
				m_cur_scope = u8(i);
				if (GetScopeName() == s.scope_name)
					found = int(i);
			}
		m_cur_scope = found >= 0 ? u8(found) : 0;
		if (found < 0)
			take_off(s.scope_name, CSE_ALifeItemWeapon::eWeaponAddonScope);
	}
	if (s.silencer_name.size() && (m_eSilencerStatus != ALife::eAddonAttachable || GetSilencerName() != s.silencer_name))
		take_off(s.silencer_name, CSE_ALifeItemWeapon::eWeaponAddonSilencer);
	if (s.launcher_name.size() &&
		(m_eGrenadeLauncherStatus != ALife::eAddonAttachable || GetGrenadeLauncherName() != s.launcher_name))
		take_off(s.launcher_name, CSE_ALifeItemWeapon::eWeaponAddonGrenadeLauncher);

	// Always, as net_Spawn does after the upgrades: Load ran InitAddons before the upgrade replay, while an upgrade-given
	// addon status was still the base one, so values taken from the attached addons (the launcher's grenade_vel,
	// launcher dispersion factors, scope UI) were skipped and CRocketLauncher::Load left the gun's own launch_speed
	InitAddons();
	UpdateAddonsVisibility();
}

void CWeapon::runtime_restore(const SWeaponRuntimeSnapshot& s, SWeaponRestoreReport& r)
{
	runtime_restore_addons(s, r);
	runtime_check_ammo_list(m_ammoTypes, "ammo_class", r.ammo_dropped);

	xr_vector<shared_str> unload;
	runtime_fill_magazine(m_magazine, m_ammoTypes, s.rounds, u32(_max(iMagazineSize, 0)), unload);
	iAmmoElapsed = int(m_magazine.size());
	r.rounds_unloaded = u32(unload.size());
	unload_rounds_to_owner(unload, &r.unloaded);

	// Selected ammo: the same section when the new list has it, otherwise the first type
	const int t = find_ammo_type(m_ammoTypes, s.ammo_type);
	r.ammo_type_kept = t >= 0 || !s.ammo_type.size();
	m_ammoType = u8(t >= 0 ? t : 0);
	if (!m_ammoTypes.empty())
		m_DefaultCartridge.Load(m_ammoTypes[m_ammoType].c_str(), m_ammoType, m_APk);
	const int next = find_ammo_type(m_ammoTypes, s.next_ammo_type);
	m_set_next_ammoType_on_reload = next >= 0 ? u8(next) : undefined_ammo_type;

	SetCondition(s.condition);

	last_hide_bullet = -1;
	HUD_VisualBulletUpdate();
}

void CWeapon::unload_rounds_to_owner(const xr_vector<shared_str>& rounds, xr_string* log)
{
	if (rounds.empty())
		return;

	// Count per section, keeping the order they were met in
	xr_vector<std::pair<shared_str, u32>> counts;
	for (const shared_str& sect : rounds)
	{
		auto it = std::find_if(counts.begin(), counts.end(), [&](const std::pair<shared_str, u32>& p) { return p.first == sect; });
		if (it == counts.end())
			counts.push_back(std::make_pair(sect, 1u));
		else
			++it->second;
	}

	for (auto& p : counts)
	{
		if (log)
		{
			string128 buf;
			xr_sprintf(buf, "%s%s x%u", log->empty() ? "" : ", ", p.first.c_str(), p.second);
			*log += buf;
		}
		if (OnClient())
			continue;

		u32 left = p.second;
		// Same as UnloadMagazine: top up a box the owner already has
		if (m_pInventory)
		{
			if (CWeaponAmmo* box = smart_cast<CWeaponAmmo*>(m_pInventory->GetAny(p.first.c_str())))
			{
				const u32 free = box->m_boxSize > box->m_boxCurr ? u32(box->m_boxSize - box->m_boxCurr) : 0;
				const u32 add = _min(free, left);
				box->m_boxCurr = u16(box->m_boxCurr + add);
				left -= add;
			}
		}
		if (!left)
			continue;

		CSE_Abstract* D = F_entity_Create(p.first.c_str());
		CSE_ALifeItemAmmo* A = smart_cast<CSE_ALifeItemAmmo*>(D);
		if (!A)
		{
			Msg("! [rebuild] %s: [%s] is not ammo, %u rounds lost", cName().c_str(), p.first.c_str(), left);
			F_entity_Destroy(D);
			continue;
		}
		A->m_boxSize = (u16)pSettings->r_s32(p.first.c_str(), "box_size");
		D->s_name = p.first;
		D->set_name_replace("");
		D->s_RP = 0xff;
		D->ID = 0xffff;
		D->ID_Parent = H_Parent() ? H_Parent()->ID() : 0xffff;
		D->ID_Phantom = 0xffff;
		D->o_Position = Position();
		D->s_flags.assign(M_SPAWN_OBJECT_LOCAL);
		D->RespawnTime = 0;
		A->m_tNodeID = g_dedicated_server ? u32(-1) : ai_location().level_vertex_id();
		while (left)
		{
			const u32 n = _min(left, u32(_max(A->m_boxSize, u16(1))));
			A->a_elapsed = u16(n);
			NET_Packet P;
			D->Spawn_Write(P, TRUE);
			Level().Send(P, net_flags(TRUE));
			left -= n;
		}
		F_entity_Destroy(D);
	}
}

void CWeapon::LoadSignature(xr_string& out) const
{
	string512 buf;
	xr_sprintf(buf,
		"ammo_types=%u scopes=%u bullet_bones=%u/%d sounds=%u tri_state=%d ui_scope=%d mag=%d rpm=%.4f disp=%.6f hit=%.4f zoom=%.4f",
		u32(m_ammoTypes.size()), u32(m_scopes.size()), u32(bullets_bones.size()), bullet_cnt, m_sounds.size(),
		int(m_bTriStateReload), int(m_UIScope != nullptr), iMagazineSize, fOneShotTime, fireDispersionBase,
		fvHitPower[egdMaster], m_zoom_params.m_fBaseZoomFactor);
	out = buf;
}

void CWeapon::InitAddons()
{
	if (!m_bUseEngineAttachments)
		return;

	UpdateUIScope();
}

bool CWeapon::ZoomHideCrosshair()
{
	if (g_player_hud->m_adjust_mode)
		return false;

	return m_zoom_params.m_bHideCrosshairInZoom || ZoomTexture();
}

void CWeapon::ResetCurrentZoomFactor() {
	if (!m_bHandleZoomParameters) return;

	if (m_zoom_params.m_bUseDynamicZoom) {
		float delta, min_zoom_factor;
		GetZoomData(m_zoom_params.m_fScopeZoomFactor, m_zoom_params.m_fZoomStepCount, m_zoom_params.m_fMinBaseZoomFactor, delta, min_zoom_factor);
		SetZoomFactor(min_zoom_factor);
	} else {
		SetZoomFactor(m_zoom_params.m_fScopeZoomFactor);
	}
}

float CWeapon::CurrentZoomFactor()
{
	return m_zoom_params.m_fScopeZoomFactor;
};

bool CWeapon::IsRotatingToZoom()
{
	if (interpolation_based_scope_zoom) {
		CActor* pActor = smart_cast<CActor*>(H_Parent());
		if (!pActor)
			return false;

		attachable_hud_item* hi = HudItemData();

		u8 idx = GetCurrentHudOffsetIdx();
		if (idx == 0) {
			return !hi->m_measures.m_hands_offset[0][5].similar(m_hud_offset[0], .02f);
		}
		Fvector pos, rot;
		hud_aim_offset(idx, hi, pos, rot);
		return !pos.similar(m_hud_offset[0], .02f);
	}
	return (m_zoom_params.m_fZoomRotationFactor < 1.f);
}

void CWeapon::OnZoomIn()
{
    //////////
    scope_radius = SDS_Radius(m_zoomtype == 1);

	if ((scope_radius > 0.0) && zoomFlags.test(SDS_SPEED)) {
		sens_multiple = scope_scrollpower;
	}
	else {
		sens_multiple = 1.0f;
	}
    //////////
    
	m_zoom_params.m_bIsZoomModeNow = true;

	if (m_bHandleZoomParameters) {
		if (!firstZoomDone) {
			firstZoomDone = true;

			if (m_zoom_params.m_bUseDynamicZoom) {
				float delta, min_zoom_factor;
				float power = scope_radius > 0.0 ? scope_scrollpower : 1;

				if (zoomFlags.test(NEW_ZOOM)) {
					NewGetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, delta, min_zoom_factor, GetZoomFactor() * power, m_zoom_params.m_fMinBaseZoomFactor);
				} else {
					GetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, m_zoom_params.m_fMinBaseZoomFactor, delta, min_zoom_factor);
				}

				m_fRTZoomFactor = min_zoom_factor;
			}
		}

		//Msg("m_fRTZoomFactor %f, scope_scrollpower %f", m_fRTZoomFactor, scope_scrollpower);

		if (m_zoom_params.m_bUseDynamicZoom)
			SetZoomFactor(scope_radius > 0.0 ? m_fRTZoomFactor / scope_scrollpower : m_fRTZoomFactor);
		else
			SetZoomFactor(CurrentZoomFactor());
	}

	if (m_zoom_params.m_bZoomDofEnabled && !IsScopeAttached())
		GamePersistent().SetEffectorDOF(m_zoom_params.m_ZoomDof);

	if (GetHUDmode())
		GamePersistent().SetPickableEffectorDOF(true);

	if (m_zoom_params.m_sUseBinocularVision.size() && IsScopeAttached() && NULL == m_zoom_params.m_pVision)
		m_zoom_params.m_pVision = xr_new<CUIBinocularsVision>(m_zoom_params.m_sUseBinocularVision);

	if (m_zoom_params.m_sUseZoomPostprocess.size() && IsScopeAttached())
	{
		CActor* pA = smart_cast<CActor *>(H_Parent());
		if (pA)
		{
			if (NULL == m_zoom_params.m_pNight_vision)
			{
				m_zoom_params.m_pNight_vision = xr_new<CNightVisionEffector>(
					m_zoom_params.m_sUseZoomPostprocess);
			}
		}
	}

	g_player_hud->updateMovementLayerState();
}

void CWeapon::OnZoomOut()
{
	m_zoom_params.m_bIsZoomModeNow = false;

	if (m_bHandleZoomParameters)
	{
		if (m_zoom_params.m_bUseDynamicZoom)
			m_fRTZoomFactor = scope_radius > 0.0 ? GetZoomFactor() * scope_scrollpower : GetZoomFactor();
		m_zoom_params.m_fCurrentZoomFactor = g_fov;
	}

	GamePersistent().RestoreEffectorDOF();

	if (GetHUDmode())
		GamePersistent().SetPickableEffectorDOF(false);

	ResetSubStateTime();

	xr_delete(m_zoom_params.m_pVision);
	if (m_zoom_params.m_pNight_vision)
	{
		m_zoom_params.m_pNight_vision->Stop(100000.0f, false);
		xr_delete(m_zoom_params.m_pNight_vision);
	}

	g_player_hud->updateMovementLayerState();
    
    scope_radius = 0.0;
    scope_2dtexactive = 0;
    sens_multiple = 1.0f;

}

bool CWeapon::StopZoom()
{
	if (!IsZoomed())
		return false;

	if (GetState() != eAimEnd && HudAnimationExist("anm_idle_aim_end"))
		SwitchState(eAimEnd);

	OnZoomOut();
	return true;
}

bool CWeapon::IsTextureZoomActive()
{
	return IsZoomed() && ZoomTexture() && !IsRotatingToZoom();
}

CUIWindow* CWeapon::ZoomTexture()
{
	if (UseScopeTexture())
		return m_UIScope;
	else
	{
		scope_2dtexactive = 0; //crookr
		return NULL;
	}
}

void CWeapon::SwitchState(u32 S)
{
	if (OnClient()) return;

#ifndef MASTER_GOLD
    if ( bDebug )
    {
        Msg("---Server is going to send GE_WPN_STATE_CHANGE to [%d], weapon_section[%s], parent[%s]",
            S, cNameSect().c_str(), H_Parent() ? H_Parent()->cName().c_str() : "NULL Parent");
    }
#endif // #ifndef MASTER_GOLD

	SetNextState(S);
	if (CHudItem::object().Local() && !CHudItem::object().getDestroy() && m_pInventory && OnServer())
	{
		// !!! Just single entry for given state !!!
		NET_Packet P;
		CHudItem::object().u_EventGen(P, GE_WPN_STATE_CHANGE, CHudItem::object().ID());
		P.w_u8(u8(S));
		P.w_u8(u8(m_sub_state));
		P.w_u8(m_ammoType);
		P.w_u8(u8(iAmmoElapsed & 0xff));
		P.w_u8(m_set_next_ammoType_on_reload);
		CHudItem::object().u_EventSend(P, net_flags(TRUE, TRUE, FALSE, TRUE));
	}
}

void CWeapon::OnMagazineEmpty()
{
	VERIFY((u32) iAmmoElapsed == m_magazine.size());
}

void CWeapon::reinit()
{
	CShootingObject::reinit();
	CHudItemObject::reinit();
}

void CWeapon::reload(LPCSTR section)
{
	CShootingObject::reload(section);
	CHudItemObject::reload(section);

	m_can_be_strapped = true;
	m_strapped_mode = false;

	if (pSettings->line_exist(section, "strap_bone0"))
		m_strap_bone0 = pSettings->r_string(section, "strap_bone0");
	else
		m_can_be_strapped = false;

	if (pSettings->line_exist(section, "strap_bone1"))
		m_strap_bone1 = pSettings->r_string(section, "strap_bone1");
	else
		m_can_be_strapped = false;

	if (m_eScopeStatus == ALife::eAddonAttachable && m_scopes.size())
	{
		m_addon_holder_range_modifier = READ_IF_EXISTS(pSettings, r_float, GetScopeName(), "holder_range_modifier",
		                                               m_holder_range_modifier);
		m_addon_holder_fov_modifier = READ_IF_EXISTS(pSettings, r_float, GetScopeName(), "holder_fov_modifier",
		                                             m_holder_fov_modifier);
	}
	else
	{
		m_addon_holder_range_modifier = m_holder_range_modifier;
		m_addon_holder_fov_modifier = m_holder_fov_modifier;
	}

	{
		Fvector pos, ypr;
		pos = pSettings->r_fvector3(section, "position");
		ypr = pSettings->r_fvector3(section, "orientation");
		ypr.mul(PI / 180.f);

		m_Offset.setHPB(ypr.x, ypr.y, ypr.z);
		m_Offset.translate_over(pos);
	}

	m_StrapOffset = m_Offset;
	if (pSettings->line_exist(section, "strap_position") && pSettings->line_exist(section, "strap_orientation"))
	{
		Fvector pos, ypr;
		pos = pSettings->r_fvector3(section, "strap_position");
		ypr = pSettings->r_fvector3(section, "strap_orientation");
		ypr.mul(PI / 180.f);

		m_StrapOffset.setHPB(ypr.x, ypr.y, ypr.z);
		m_StrapOffset.translate_over(pos);
	}
	else
		m_can_be_strapped = false;

	m_ef_main_weapon_type = READ_IF_EXISTS(pSettings, r_u32, section, "ef_main_weapon_type", u32(-1));
	m_ef_weapon_type = READ_IF_EXISTS(pSettings, r_u32, section, "ef_weapon_type", u32(-1));
}

// demonized: World model on stalkers adjustments
void CWeapon::set_mOffset(Fvector position, Fvector orientation) {
	orientation.mul(PI / 180.f);

	m_Offset.setHPB(orientation.x, orientation.y, orientation.z);
	m_Offset.translate_over(position);
}

void CWeapon::set_mStrapOffset(Fvector position, Fvector orientation) {
	orientation.mul(PI / 180.f);

	m_StrapOffset.setHPB(orientation.x, orientation.y, orientation.z);
	m_StrapOffset.translate_over(position);
}

void CWeapon::create_physic_shell()
{
	UpdateAddonsVisibility();
	CPhysicsShellHolder::create_physic_shell();
}

bool CWeapon::ActivationSpeedOverriden(Fvector& dest, bool clear_override)
{
	if (m_activation_speed_is_overriden)
	{
		if (clear_override)
		{
			m_activation_speed_is_overriden = false;
		}

		dest = m_overriden_activation_speed;
		return true;
	}

	return false;
}

void CWeapon::SetActivationSpeedOverride(Fvector const& speed)
{
	m_overriden_activation_speed = speed;
	m_activation_speed_is_overriden = true;
}

void CWeapon::activate_physic_shell()
{
	UpdateXForm();

	CActor* actor = smart_cast<CActor*>(H_Parent());
	if (actor)
	{
		Fvector dir = actor->cam_Active()->vDirection;
		dir.y = 0.f;
		dir.normalize_safe();
		XFORM().c.x = actor->Position().x;
		XFORM().c.z = actor->Position().z;
		XFORM().c.mad(dir, 0.3f);
	}
	CPhysicsShellHolder::activate_physic_shell();
}

void CWeapon::setup_physic_shell()
{
	CPhysicsShellHolder::setup_physic_shell();
}

int g_iWeaponRemove = 1;

bool CWeapon::NeedToDestroyObject() const
{
	if (GameID() == eGameIDSingle) return false;
	if (Remote()) return false;
	if (H_Parent()) return false;
	if (g_iWeaponRemove == -1) return false;
	if (g_iWeaponRemove == 0) return true;
	if (TimePassedAfterIndependant() > m_dwWeaponRemoveTime)
		return true;

	return false;
}

ALife::_TIME_ID CWeapon::TimePassedAfterIndependant() const
{
	if (!H_Parent() && m_dwWeaponIndependencyTime != 0)
		return Level().timeServer() - m_dwWeaponIndependencyTime;
	else
		return 0;
}

bool CWeapon::can_kill() const
{
	if (GetSuitableAmmoTotal(true) || m_ammoTypes.empty())
		return (true);

	return (false);
}

CInventoryItem* CWeapon::can_kill(CInventory* inventory) const
{
	if (const_cast<CWeapon*>(this)->unlimited_ammo() || GetAmmoElapsed() || m_ammoTypes.empty())
		return (const_cast<CWeapon*>(this));

	TIItemContainer::iterator I = inventory->m_all.begin();
	TIItemContainer::iterator E = inventory->m_all.end();
	for (; I != E; ++I)
	{
		CInventoryItem* inventory_item = smart_cast<CInventoryItem*>(*I);
		if (!inventory_item)
			continue;

		xr_vector<shared_str>::const_iterator i = std::find(m_ammoTypes.begin(), m_ammoTypes.end(),
		                                                    inventory_item->object().cNameSect());
		if (i != m_ammoTypes.end())
			return (inventory_item);
	}

	return (0);
}

const CInventoryItem* CWeapon::can_kill(const xr_vector<const CGameObject*>& items) const
{
	if (const_cast<CWeapon*>(this)->unlimited_ammo() || m_ammoTypes.empty())
		return (this);

	xr_vector<const CGameObject*>::const_iterator I = items.begin();
	xr_vector<const CGameObject*>::const_iterator E = items.end();
	for (; I != E; ++I)
	{
		const CInventoryItem* inventory_item = smart_cast<const CInventoryItem*>(*I);
		if (!inventory_item)
			continue;

		xr_vector<shared_str>::const_iterator i = std::find(m_ammoTypes.begin(), m_ammoTypes.end(),
		                                                    inventory_item->object().cNameSect());
		if (i != m_ammoTypes.end())
			return (inventory_item);
	}

	return (0);
}

bool CWeapon::ready_to_kill() const
{
	//Alundaio
	const CInventoryOwner* io = smart_cast<const CInventoryOwner*>(H_Parent());
	if (!io)
		return false;

	if (io->inventory().ActiveItem() == NULL || io->inventory().ActiveItem()->object().ID() != ID())
		return false;
	//-Alundaio
	return (
		!IsMisfire() &&
		((GetState() == eIdle) || (GetState() == eFire) || (GetState() == eFire2)) &&
		GetAmmoElapsed()
	);
}

void CWeapon::InterpolateOffset(Fvector& current, const Fvector& target, const float factor) const
{
	if (target.similar(current, EPS))
	{
		current.set(target);
	}
	else
	{
		Fvector diff;
		diff.set(target);
		diff.sub(current);
		diff.mul(clampr(factor * 2.5f, 0.f, 1.f));
		current.add(diff);
	}
}

// Returns whether the main HUD rotation is within the transition completion tolerance.
bool CWeapon::InterpolateHudRotation(const Fvector& rotation, const Fvector& aim_rotation, float factor)
{
	// Preserve the configured X/Y/Z composition; interpolate orientations, not Euler angles.
	Fmatrix target_rotation, axis_rotation;
	target_rotation.rotateX(rotation.x);
	axis_rotation.rotateY(rotation.y);
	target_rotation.mulA_43(axis_rotation);
	axis_rotation.rotateZ(rotation.z);
	target_rotation.mulA_43(axis_rotation);
	Fquaternion target_quaternion, target_aim_quaternion;
	target_quaternion.set(target_rotation).normalize();
	target_rotation.setHPB(aim_rotation);
	target_aim_quaternion.set(target_rotation).normalize();
	const float rotation_factor = clampr(factor * 2.5f, 0.f, 1.f);
	auto interpolate_rotation = [&](Fquaternion& current, const Fquaternion& target)
	{
		Fquaternion blended;
		blended.slerp(current, target, rotation_factor).normalize();
		current = blended.cmp(target, EPS) ? target : blended;
	};
	interpolate_rotation(m_hud_rotation, target_quaternion);
	interpolate_rotation(m_hud_aim_rotation, target_aim_quaternion);

	// Compare orientations so equivalent Euler representations do not delay completion.
	const float rotation_dot = _abs(m_hud_rotation.x * target_quaternion.x
		+ m_hud_rotation.y * target_quaternion.y + m_hud_rotation.z * target_quaternion.z
		+ m_hud_rotation.w * target_quaternion.w);

	Fmatrix hud_rotation;
	hud_rotation.rotation(m_hud_rotation);
	// Inertia compensation only needs the projected screen-plane roll.
	if (hud_rotation.i.x * hud_rotation.i.x + hud_rotation.i.y * hud_rotation.i.y > EPS_S * EPS_S)
		m_hud_offset[1].z = atan2f(hud_rotation.i.y, hud_rotation.i.x);
	return rotation_dot >= cosf(.02f * .5f);
}

// Обновление координат текущего худа
void CWeapon::UpdateHudAdditional(Fmatrix& trans)
{
	CActor* pActor = smart_cast<CActor*>(H_Parent());
	if (!pActor)
		return;

	if (IsZoomed() && (pActor->is_safemode()))
		OnZoomOut();

	attachable_hud_item* hi = HudItemData();
	attachable_hud_item* si = g_player_hud->attached_item(SCOPE_ATTACH_IDX);
	R_ASSERT(hi);

	u8 idx = GetCurrentHudOffsetIdx();

	//============= Поворот ствола во время аима =============//
	{
		Fvector curr_offs, curr_rot, curr_aim_rot;
		curr_aim_rot.set(0, 0, 0);

		if ((idx == 1 || idx == 3) && m_modular_attachments) {
			if (si) {
				curr_offs.set(hi->attach_base_offset_pos());
				curr_rot.set(hi->attach_base_offset_rot());

				curr_offs.sub(hi->attach_mount_offset_pos());
				curr_rot.sub(hi->attach_mount_offset_rot());

				Fvector aim_offs;
				if (idx == 1) {
					aim_offs.set(si->aim_offset_pos());
					curr_aim_rot.set(si->aim_offset_rot());
				} else {
					aim_offs.set(si->alt_aim_offset_pos());
					curr_aim_rot.set(si->alt_aim_offset_rot());
				}
				aim_offs.mul(hi->attach_scale());
				curr_offs.add(aim_offs);
			} else {
				curr_offs.set(hi->attach_base_offset_pos());
				curr_rot.set(hi->attach_base_offset_rot());

				curr_offs.add(hi->aim_offset_pos());
				curr_rot.add(hi->aim_offset_rot());
			}
		}
		else if (g_player_hud->m_adjust_mode)
		{
			if (idx == 0)
			{
				curr_offs = g_player_hud->m_adjust_offset[0][5]; //pos,normal2
				curr_rot = g_player_hud->m_adjust_offset[1][5]; //rot,normal2
			}
			else
			{
				curr_offs = g_player_hud->m_adjust_offset[0][idx]; //pos,aim
				curr_rot = g_player_hud->m_adjust_offset[1][idx]; //rot,aim
			}
		}
		else
		{
			if (idx == 0)
			{
				curr_offs = hi->m_measures.m_hands_offset[0][5]; //pos,normal2
				curr_rot = hi->m_measures.m_hands_offset[1][5]; //pos,normal2
			}
			else
				hud_aim_offset(idx, hi, curr_offs, curr_rot); //pos,rot,aim; 5c: a part's or script's aim wins
		}
		
		float factor;
		
		if (idx == 4 || last_idx == 4 || idx == 8 || last_idx == 8)
			factor = Device.fTimeDelta / m_fSafeModeRotateTime;
		else
			factor = Device.fTimeDelta /
			(m_zoom_params.m_fZoomRotateTime * cur_silencer_koef.zoom_rotate_time * cur_scope_koef.zoom_rotate_time
					* cur_launcher_koef.zoom_rotate_time);

		InterpolateOffset(m_hud_offset[0], curr_offs, factor);

		const bool rotation_reached = InterpolateHudRotation(curr_rot, curr_aim_rot, factor);
		if (curr_offs.similar(m_hud_offset[0], .02f) && rotation_reached)
		{
			if ((idx == 4 || last_idx == 4) && IsPending()) SetPending(FALSE);
			last_idx = idx;
		}

		Fmatrix hud_rotation;
		hud_rotation.rotation(m_hud_aim_rotation);
		trans.mulB_43(hud_rotation);
		hud_rotation.rotation(m_hud_rotation);
		hud_rotation.translate_over(m_hud_offset[0]);
		trans.mulB_43(hud_rotation);

		if (pActor->IsZoomAimingMode())
			m_zoom_params.m_fZoomRotationFactor += factor;
		else
			m_zoom_params.m_fZoomRotationFactor -= factor;

		clamp(m_zoom_params.m_fZoomRotationFactor, 0.f, 1.f);
	}

	//============= Подготавливаем общие переменные =============//
	clamp(idx, u8(0), u8(1));
	bool bForAim = (idx == 1);

	static float fAvgTimeDelta = Device.fTimeDelta;
	fAvgTimeDelta = _inertion(fAvgTimeDelta, Device.fTimeDelta, 0.8f);

	//============= Сдвиг оружия при стрельбе =============//
	if (hi->m_measures.m_shooting_params.bShootShake)
	{
		// Параметры сдвига
		float fShootingReturnSpeedMod = _lerp(
			hi->m_measures.m_shooting_params.m_ret_speed,
			hi->m_measures.m_shooting_params.m_ret_speed_aim,
			m_zoom_params.m_fZoomRotationFactor);

		float fShootingBackwOffset = _lerp(
			hi->m_measures.m_shooting_params.m_shot_offset_BACKW.x,
			hi->m_measures.m_shooting_params.m_shot_offset_BACKW.y,
			m_zoom_params.m_fZoomRotationFactor);

		Fvector4 vShOffsets; // x = L, y = R, z = U, w = D
		vShOffsets.x = _lerp(
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD.x,
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD_aim.x,
			m_zoom_params.m_fZoomRotationFactor);
		vShOffsets.y = _lerp(
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD.y,
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD_aim.y,
			m_zoom_params.m_fZoomRotationFactor);
		vShOffsets.z = _lerp(
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD.z,
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD_aim.z,
			m_zoom_params.m_fZoomRotationFactor);
		vShOffsets.w = _lerp(
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD.w,
			hi->m_measures.m_shooting_params.m_shot_max_offset_LRUD_aim.w,
			m_zoom_params.m_fZoomRotationFactor);

		// Плавное затухание сдвига от стрельбы (основное, но без линейной никогда не опустит до полного 0.0f)
		m_fLR_ShootingFactor *= clampr(1.f - fAvgTimeDelta * fShootingReturnSpeedMod, 0.0f, 1.0f);
		m_fUD_ShootingFactor *= clampr(1.f - fAvgTimeDelta * fShootingReturnSpeedMod, 0.0f, 1.0f);
		m_fBACKW_ShootingFactor *= clampr(1.f - fAvgTimeDelta * fShootingReturnSpeedMod, 0.0f, 1.0f);

		// Минимальное линейное затухание сдвига от стрельбы при покое (горизонталь)
		{
			float fRetSpeedMod = fShootingReturnSpeedMod * 0.125f;
			if (m_fLR_ShootingFactor < 0.0f)
			{
				m_fLR_ShootingFactor += fAvgTimeDelta * fRetSpeedMod;
				clamp(m_fLR_ShootingFactor, -1.0f, 0.0f);
			}
			else
			{
				m_fLR_ShootingFactor -= fAvgTimeDelta * fRetSpeedMod;
				clamp(m_fLR_ShootingFactor, 0.0f, 1.0f);
			}
		}

		// Минимальное линейное затухание сдвига от стрельбы при покое (вертикаль)
		{
			float fRetSpeedMod = fShootingReturnSpeedMod * 0.125f;
			if (m_fUD_ShootingFactor < 0.0f)
			{
				m_fUD_ShootingFactor += fAvgTimeDelta * fRetSpeedMod;
				clamp(m_fUD_ShootingFactor, -1.0f, 0.0f);
			}
			else
			{
				m_fUD_ShootingFactor -= fAvgTimeDelta * fRetSpeedMod;
				clamp(m_fUD_ShootingFactor, 0.0f, 1.0f);
			}
		}

		// Минимальное линейное затухание сдвига от стрельбы при покое (вперёд\назад)
		{
			float fRetSpeedMod = fShootingReturnSpeedMod * 0.125f;
			m_fBACKW_ShootingFactor -= fAvgTimeDelta * fRetSpeedMod;
			clamp(m_fBACKW_ShootingFactor, 0.0f, 1.0f);
		}

		// Применяем сдвиг от стрельбы к худу
		{
			float fLR_lim = (m_fLR_ShootingFactor < 0.0f ? vShOffsets.x : vShOffsets.y);
			float fUD_lim = (m_fUD_ShootingFactor < 0.0f ? vShOffsets.z : vShOffsets.w);

			Fvector curr_offs;
			curr_offs = {
				fLR_lim * m_fLR_ShootingFactor, fUD_lim * -1.f * m_fUD_ShootingFactor,
				-1.f * fShootingBackwOffset * m_fBACKW_ShootingFactor
			};

			m_shoot_shake_mat.translate_over(curr_offs);
			trans.mulB_43(m_shoot_shake_mat);
		}
	}

	//======== Проверяем доступность инерции и стрейфа ========//
	if (!g_player_hud->inertion_allowed())
		return;

	float fYMag = pActor->fFPCamYawMagnitude;
	float fPMag = pActor->fFPCamPitchMagnitude;

	//============= Боковой стрейф с оружием =============//
	// Рассчитываем фактор боковой ходьбы
	float fStrafeMaxTime = hi->m_measures.m_strafe_offset[2][idx].y;
	// Макс. время в секундах, за которое мы наклонимся из центрального положения
	if (fStrafeMaxTime <= EPS)
		fStrafeMaxTime = 0.01f;

	float fStepPerUpd = fAvgTimeDelta / fStrafeMaxTime; // Величина изменение фактора поворота

	// Добавляем боковой наклон от движения камеры
	float fCamReturnSpeedMod = 1.5f;
	// Восколько ускоряем нормализацию наклона, полученного от движения камеры (только от бедра)

	// Высчитываем минимальную скорость поворота камеры для начала инерции
	float fStrafeMinAngle = _lerp(
		hi->m_measures.m_strafe_offset[3][0].y,
		hi->m_measures.m_strafe_offset[3][1].y,
		m_zoom_params.m_fZoomRotationFactor);

	// Высчитываем мксимальный наклон от поворота камеры
	float fCamLimitBlend = _lerp(
		hi->m_measures.m_strafe_offset[3][0].x,
		hi->m_measures.m_strafe_offset[3][1].x,
		m_zoom_params.m_fZoomRotationFactor);

	// Считаем стрейф от поворота камеры
	if (abs(fYMag) > (m_fLR_CameraFactor == 0.0f ? fStrafeMinAngle : 0.0f))
	{
		//--> Камера крутится по оси Y
		m_fLR_CameraFactor -= (fYMag * fAvgTimeDelta * 0.75f);
		clamp(m_fLR_CameraFactor, -fCamLimitBlend, fCamLimitBlend);
	}
	else
	{
		//--> Камера не поворачивается - убираем наклон
		if (m_fLR_CameraFactor < 0.0f)
		{
			m_fLR_CameraFactor += fStepPerUpd * (bForAim ? 1.0f : fCamReturnSpeedMod);
			clamp(m_fLR_CameraFactor, -fCamLimitBlend, 0.0f);
		}
		else
		{
			m_fLR_CameraFactor -= fStepPerUpd * (bForAim ? 1.0f : fCamReturnSpeedMod);
			clamp(m_fLR_CameraFactor, 0.0f, fCamLimitBlend);
		}
	}

	// Добавляем боковой наклон от ходьбы вбок
	float fChangeDirSpeedMod = 3;
	// Восколько быстро меняем направление направление наклона, если оно в другую сторону от текущего
	u32 iMovingState = pActor->MovingState();
	if ((iMovingState & mcLStrafe) != 0)
	{
		// Движемся влево
		float fVal = (m_fLR_MovingFactor > 0.f ? fStepPerUpd * fChangeDirSpeedMod : fStepPerUpd);
		m_fLR_MovingFactor -= fVal;
	}
	else if ((iMovingState & mcRStrafe) != 0)
	{
		// Движемся вправо
		float fVal = (m_fLR_MovingFactor < 0.f ? fStepPerUpd * fChangeDirSpeedMod : fStepPerUpd);
		m_fLR_MovingFactor += fVal;
	}
	else
	{
		// Двигаемся в любом другом направлении - плавно убираем наклон
		if (m_fLR_MovingFactor < 0.0f)
		{
			if (g_use_non_linear_inertia)
			{
				m_fLR_MovingFactor += fStepPerUpd * (0.1f - 2.f * m_fLR_MovingFactor);
			}
			else
			{
				m_fLR_MovingFactor += fStepPerUpd;
			}
			clamp(m_fLR_MovingFactor, -1.0f, 0.0f);
		}
		else
		{
			if (g_use_non_linear_inertia)
			{
				m_fLR_MovingFactor -= fStepPerUpd * (0.1f + 2.f * m_fLR_MovingFactor);
			}
			else
			{
				m_fLR_MovingFactor -= fStepPerUpd;
			}
			clamp(m_fLR_MovingFactor, 0.0f, 1.0f);
		}
	}
	clamp(m_fLR_MovingFactor, -1.0f, 1.0f); // Фактор боковой ходьбы не должен превышать эти лимиты

	// Вычисляем и нормализируем итоговый фактор наклона
	float fLR_Factor = m_fLR_MovingFactor; 
	fLR_Factor += m_fLR_CameraFactor;

	clamp(fLR_Factor, -1.0f, 1.0f); // Фактор боковой ходьбы не должен превышать эти лимиты

	// Производим наклон ствола для нормального режима и аима
	for (int _idx = 0; _idx <= 1; _idx++) //<-- Для плавного перехода
	{
		bool bEnabled = (hi->m_measures.m_strafe_offset[2][_idx].x != 0.0f);
		if (!bEnabled)
			continue;

		Fvector curr_offs, curr_rot;

		// Смещение позиции худа в стрейфе
		curr_offs = hi->m_measures.m_strafe_offset[0][_idx]; // pos
		curr_offs.mul(fLR_Factor); // Умножаем на фактор стрейфа

		// Поворот худа в стрейфе
		curr_rot = hi->m_measures.m_strafe_offset[1][_idx]; // rot
		curr_rot.mul(-PI / 180.f); // Преобразуем углы в радианы
		curr_rot.mul(fLR_Factor); // Умножаем на фактор стрейфа

		// Мягкий переход между бедром \ прицелом
		if (_idx == 0)
		{
			// От бедра
			curr_offs.mul(1.f - m_zoom_params.m_fZoomRotationFactor);
			curr_rot.mul(1.f - m_zoom_params.m_fZoomRotationFactor);
		}
		else
		{
			// Во время аима
			curr_offs.mul(m_zoom_params.m_fZoomRotationFactor);
			curr_rot.mul(m_zoom_params.m_fZoomRotationFactor);
		}

		Fmatrix hud_rotation;
		Fmatrix hud_rotation_y;

		hud_rotation.identity();
		hud_rotation.rotateX(curr_rot.x);

		hud_rotation_y.identity();
		hud_rotation_y.rotateY(curr_rot.y);
		hud_rotation.mulA_43(hud_rotation_y);

		hud_rotation_y.identity();
		hud_rotation_y.rotateZ(curr_rot.z);
		hud_rotation.mulA_43(hud_rotation_y);

		hud_rotation.translate_over(curr_offs);
		trans.mulB_43(hud_rotation);
	}

	//============= Инерция оружия =============//
	// Параметры инерции
	float fInertiaSpeedMod = _lerp(
		hi->m_measures.m_inertion_params.m_tendto_speed,
		hi->m_measures.m_inertion_params.m_tendto_speed_aim,
		m_zoom_params.m_fZoomRotationFactor);

	float fInertiaReturnSpeedMod = _lerp(
		hi->m_measures.m_inertion_params.m_tendto_ret_speed,
		hi->m_measures.m_inertion_params.m_tendto_ret_speed_aim,
		m_zoom_params.m_fZoomRotationFactor);

	float fInertiaMinAngle = _lerp(
		hi->m_measures.m_inertion_params.m_min_angle,
		hi->m_measures.m_inertion_params.m_min_angle_aim,
		m_zoom_params.m_fZoomRotationFactor);

	Fvector4 vIOffsets; // x = L, y = R, z = U, w = D
	vIOffsets.x = _lerp(
		hi->m_measures.m_inertion_params.m_offset_LRUD.x,
		hi->m_measures.m_inertion_params.m_offset_LRUD_aim.x,
		m_zoom_params.m_fZoomRotationFactor);
	vIOffsets.y = _lerp(
		hi->m_measures.m_inertion_params.m_offset_LRUD.y,
		hi->m_measures.m_inertion_params.m_offset_LRUD_aim.y,
		m_zoom_params.m_fZoomRotationFactor);
	vIOffsets.z = _lerp(
		hi->m_measures.m_inertion_params.m_offset_LRUD.z,
		hi->m_measures.m_inertion_params.m_offset_LRUD_aim.z,
		m_zoom_params.m_fZoomRotationFactor);
	vIOffsets.w = _lerp(
		hi->m_measures.m_inertion_params.m_offset_LRUD.w,
		hi->m_measures.m_inertion_params.m_offset_LRUD_aim.w,
		m_zoom_params.m_fZoomRotationFactor);

	// Высчитываем инерцию из поворотов камеры
	bool bIsInertionPresent = m_fLR_InertiaFactor != 0.0f || m_fUD_InertiaFactor != 0.0f;
	if (abs(fYMag) > fInertiaMinAngle || bIsInertionPresent)
	{
		float fSpeed = fInertiaSpeedMod;
		if (fYMag > 0.0f && m_fLR_InertiaFactor > 0.0f ||
			fYMag < 0.0f && m_fLR_InertiaFactor < 0.0f)
		{
			fSpeed *= 2.f; //--> Ускоряем инерцию при движении в противоположную сторону
		}

		m_fLR_InertiaFactor -= (fYMag * fAvgTimeDelta * fSpeed); // Горизонталь (м.б. > |1.0|)
	}

	if (abs(fPMag) > fInertiaMinAngle || bIsInertionPresent)
	{
		float fSpeed = fInertiaSpeedMod;
		if (fPMag > 0.0f && m_fUD_InertiaFactor > 0.0f ||
			fPMag < 0.0f && m_fUD_InertiaFactor < 0.0f)
		{
			fSpeed *= 2.f; //--> Ускоряем инерцию при движении в противоположную сторону
		}

		m_fUD_InertiaFactor -= (fPMag * fAvgTimeDelta * fSpeed); // Вертикаль (м.б. > |1.0|)
	}

	clamp(m_fLR_InertiaFactor, -1.0f, 1.0f);
	clamp(m_fUD_InertiaFactor, -1.0f, 1.0f);

	// Плавное затухание инерции (основное, но без линейной никогда не опустит инерцию до полного 0.0f)
	m_fLR_InertiaFactor *= clampr(1.f - fAvgTimeDelta * fInertiaReturnSpeedMod, 0.0f, 1.0f);
	m_fUD_InertiaFactor *= clampr(1.f - fAvgTimeDelta * fInertiaReturnSpeedMod, 0.0f, 1.0f);

	// Минимальное линейное затухание инерции при покое (горизонталь)
	if (fYMag == 0.0f)
	{
		float fRetSpeedMod = (fYMag == 0.0f ? 1.0f : 0.75f) * (fInertiaReturnSpeedMod * 0.075f);
		if (m_fLR_InertiaFactor < 0.0f)
		{
			if (g_use_non_linear_inertia)
			{
				m_fLR_InertiaFactor += (0.3f - m_fLR_InertiaFactor) * fAvgTimeDelta * fRetSpeedMod;
			}
			else
			{
				m_fLR_InertiaFactor += fAvgTimeDelta * fRetSpeedMod;
			}
			clamp(m_fLR_InertiaFactor, -1.0f, 0.0f);
		}
		else
		{
			if (g_use_non_linear_inertia)
			{
				m_fLR_InertiaFactor -= (0.3f + m_fLR_InertiaFactor) * fAvgTimeDelta * fRetSpeedMod;
			}
			else
			{
				m_fLR_InertiaFactor -= fAvgTimeDelta * fRetSpeedMod;
			}
			clamp(m_fLR_InertiaFactor, 0.0f, 1.0f);
		}
	}

	// Минимальное линейное затухание инерции при покое (вертикаль)
	if (fPMag == 0.0f)
	{
		float fRetSpeedMod = (fPMag == 0.0f ? 1.0f : 0.75f) * (fInertiaReturnSpeedMod * 0.075f);
		if (m_fUD_InertiaFactor < 0.0f)
		{
			if (g_use_non_linear_inertia)
			{
				m_fUD_InertiaFactor += (0.3f - m_fUD_InertiaFactor) * fAvgTimeDelta * fRetSpeedMod;
			}
			else
			{
				m_fUD_InertiaFactor += fAvgTimeDelta * fRetSpeedMod;
			}
			clamp(m_fUD_InertiaFactor, -1.0f, 0.0f);
		}
		else
		{
			if (g_use_non_linear_inertia)
			{
				m_fUD_InertiaFactor -= (0.3f + m_fUD_InertiaFactor) * fAvgTimeDelta * fRetSpeedMod;
			}
			else
			{
				m_fUD_InertiaFactor -= fAvgTimeDelta * fRetSpeedMod;
			}
			clamp(m_fUD_InertiaFactor, 0.0f, 1.0f);
		}
	}

	// Применяем инерцию к худу
	float fLR_lim = (m_fLR_InertiaFactor < 0.0f ? vIOffsets.x : vIOffsets.y);
	float fUD_lim = (m_fUD_InertiaFactor < 0.0f ? vIOffsets.z : vIOffsets.w);

	Fvector curr_offs;
	curr_offs = {fLR_lim * -1.f * m_fLR_InertiaFactor, fUD_lim * m_fUD_InertiaFactor, 0.0f};

	// PrivatePirate: rotate inertia offset around Z axis to compensate roll
	Fmatrix R;
	R.rotateZ(-m_hud_offset[1].z);
	R.transform_dir(curr_offs);

	Fmatrix hud_rotation;
	hud_rotation.identity();
	hud_rotation.translate_over(curr_offs);
	trans.mulB_43(hud_rotation);
}

// Добавить эффект сдвига оружия от выстрела
void CWeapon::AddHUDShootingEffect()
{
	if (IsHidden() || ParentIsActor() == false)
		return;

	// Отдача назад
	m_fBACKW_ShootingFactor = 1.0f;

	// Отдача в бока
	float fPowerMin = 0.0f;
	attachable_hud_item* hi = HudItemData();
	if (hi != nullptr)
	{
		if (!hi->m_measures.m_shooting_params.bShootShake)
			return;
		fPowerMin = clampr(hi->m_measures.m_shooting_params.m_min_LRUD_power, 0.0f, 0.99f);
	}

	float fPowerRnd = 1.0f - fPowerMin;

	m_fLR_ShootingFactor = ::Random.randF(-fPowerRnd, fPowerRnd);
	m_fLR_ShootingFactor += (m_fLR_ShootingFactor >= 0.0f ? fPowerMin : -fPowerMin);

	m_fUD_ShootingFactor = ::Random.randF(-fPowerRnd, fPowerRnd);
	m_fUD_ShootingFactor += (m_fUD_ShootingFactor >= 0.0f ? fPowerMin : -fPowerMin);
}


void CWeapon::SetAmmoElapsed(int ammo_count)
{
	iAmmoElapsed = ammo_count > 0 ? ammo_count : 0;

	u32 uAmmo = u32(iAmmoElapsed);

	if (uAmmo != m_magazine.size())
	{
		if (uAmmo > m_magazine.size())
		{
			CCartridge l_cartridge;
			l_cartridge.Load(m_ammoTypes[m_ammoType].c_str(), m_ammoType, m_APk);
			while (uAmmo > m_magazine.size())
				m_magazine.push_back(l_cartridge);
		}
		else
		{
			while (uAmmo < m_magazine.size())
				m_magazine.pop_back();
		};
	};
}

u32 CWeapon::ef_main_weapon_type() const
{
	VERIFY(m_ef_main_weapon_type != u32(-1));
	return (m_ef_main_weapon_type);
}

u32 CWeapon::ef_weapon_type() const
{
	VERIFY(m_ef_weapon_type != u32(-1));
	return (m_ef_weapon_type);
}

bool CWeapon::IsNecessaryItem(const shared_str& item_sect)
{
	return (std::find(m_ammoTypes.begin(), m_ammoTypes.end(), item_sect) != m_ammoTypes.end());
}

void CWeapon::modify_holder_params(float& range, float& fov) const
{
	if (!IsScopeAttached())
	{
		inherited::modify_holder_params(range, fov);
		return;
	}
	range *= m_addon_holder_range_modifier;
	fov *= m_addon_holder_fov_modifier;
}

bool CWeapon::render_item_ui_query()
{
	bool b_is_active_item = (m_pInventory->ActiveItem() == this);
	bool res = b_is_active_item && IsZoomed() && ZoomHideCrosshair() && ZoomTexture() && !IsRotatingToZoom();
	return res;
}

void CWeapon::render_item_ui()
{
	if (m_zoom_params.m_pVision)
		m_zoom_params.m_pVision->Draw();

	ZoomTexture()->Update();
	ZoomTexture()->Draw();

	//crookr
	scope_2dtexactive = ZoomTexture()->IsShown() ? 1 : 0;
}

bool CWeapon::unlimited_ammo()
{
	if (IsGameTypeSingle())
	{
		if (m_pInventory)
		{
			return inventory_owner().unlimited_ammo() && m_DefaultCartridge.m_flags.test(CCartridge::cfCanBeUnlimited);
		}
		else
			return false;
	}

	return ((GameID() == eGameIDDeathmatch) &&
		m_DefaultCartridge.m_flags.test(CCartridge::cfCanBeUnlimited));
};

float CWeapon::GetMagazineWeight(const decltype(CWeapon::m_magazine)& mag) const
{
	float res = 0;
	const char* last_type = nullptr;
	float last_ammo_weight = 0;
	for (auto& c : mag)
	{
		// Usually ammos in mag have same type, use this fact to improve performance
		if (last_type != c.m_ammoSect.c_str())
		{
			last_type = c.m_ammoSect.c_str();
			last_ammo_weight = c.Weight();
		}
		res += last_ammo_weight;
	}
	return res;
}

void CWeapon::AmmoTypeForEach(const ::luabind::functor<bool> &funct)
{
	for (u8 i = 0; i < u8(m_ammoTypes.size()); ++i)
	{
		if (funct(i, *m_ammoTypes[i]))
			break;
	}
}

float CWeapon::Weight() const
{
	float res = CInventoryItemObject::Weight();

	if (IsGrenadeLauncherAttached() && GetGrenadeLauncherName().size())
	{
		res += pSettings->r_float(GetGrenadeLauncherName(), "inv_weight");
	}
	if (IsScopeAttached() && m_scopes.size())
	{
		res += pSettings->r_float(GetScopeName(), "inv_weight");
	}
	if (IsSilencerAttached() && GetSilencerName().size())
	{
		res += pSettings->r_float(GetSilencerName(), "inv_weight");
	}

	res += GetMagazineWeight(m_magazine);
	return res;
}

bool CWeapon::show_crosshair()
{
	if (psCrosshair_Flags.is(CROSSHAIR_SHOW_ALWAYS))
		return true;

	return !IsPending() && (!IsZoomed() || !ZoomHideCrosshair());
}

bool CWeapon::show_indicators()
{
	return !(IsZoomed() && ZoomTexture());
}

float CWeapon::GetConditionToShow() const
{
	return (GetCondition()); //powf(GetCondition(),4.0f));
}

BOOL CWeapon::ParentMayHaveAimBullet()
{
	CObject* O = H_Parent();
	CEntityAlive* EA = smart_cast<CEntityAlive*>(O);
	return EA->cast_actor() != 0;
}

extern u32 hud_adj_mode;

void CWeapon::debug_draw_firedeps()
{
#ifdef DEBUG
    if(hud_adj_mode==5||hud_adj_mode==6||hud_adj_mode==7)
    {
        CDebugRenderer			&render = Level().debug_renderer();

        if(hud_adj_mode==5)
            render.draw_aabb(get_LastFP(),	0.005f,0.005f,0.005f,D3DCOLOR_XRGB(255,0,0));

        if(hud_adj_mode==6)
            render.draw_aabb(get_LastFP2(),	0.005f,0.005f,0.005f,D3DCOLOR_XRGB(0,0,255));

        if(hud_adj_mode==7)
            render.draw_aabb(get_LastSP(),		0.005f,0.005f,0.005f,D3DCOLOR_XRGB(0,255,0));
    }
#endif // DEBUG
}

const float& CWeapon::hit_probability() const
{
	VERIFY((g_SingleGameDifficulty >= egdNovice) && (g_SingleGameDifficulty <= egdMaster));
	return (m_hit_probability[egdNovice]);
}

void CWeapon::OnStateSwitch(u32 S, u32 oldState)
{
	inherited::OnStateSwitch(S, oldState);
	m_BriefInfo_CalcFrame = 0;

	// NPC reload edges for Lua (npc_on_weapon_reload_start / _stop). Actor reloads already surface
	// through the actor binder callback (actor_on_weapon_reload); a stalker's reload was observable
	// only by polling get_state() == eReload per tick. Fired here because every weapon type converges
	// on CWeapon::OnStateSwitch - the tri-state shotgun path skips CWeaponMagazined's override for
	// S == eReload. Best-effort stop edge: a weapon detached mid-reload (death, drop) loses its
	// stalker parent and fires nothing - get_state() stays the authoritative read.
	if (S != oldState && (S == eReload || oldState == eReload))
	{
		CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(H_Parent());
		if (stalker)
		{
			::luabind::functor<void> funct;
			LPCSTR fname = (S == eReload)
				? "_G.CAI_Stalker__OnWeaponReloadStart"
				: "_G.CAI_Stalker__OnWeaponReloadStop";
			if (ai().script_engine().functor(fname, funct))
				funct(stalker->lua_game_object(), lua_game_object());
		}
	}

	if (GetState() == eReload)
	{
		if (iAmmoElapsed == 0) //Swartz: re-written to use reload empty DOF
		{
			if (H_Parent() == Level().CurrentEntity() && !fsimilar(m_zoom_params.m_ReloadEmptyDof.w, -1.0f))
			{
				CActor* current_actor = smart_cast<CActor*>(H_Parent());
				if (current_actor)
					current_actor->Cameras().AddCamEffector(xr_new<CEffectorDOF>(m_zoom_params.m_ReloadEmptyDof));
			}
		}
		else
		{
			if (H_Parent() == Level().CurrentEntity() && !fsimilar(m_zoom_params.m_ReloadDof.w, -1.0f))
			{
				CActor* current_actor = smart_cast<CActor*>(H_Parent());
				if (current_actor)
					current_actor->Cameras().AddCamEffector(xr_new<CEffectorDOF>(m_zoom_params.m_ReloadDof));
			}
		}
	}

	if (ParentIsActor() && smart_cast<CActor*>(H_Parent())->inventory().ActiveItem() == this && GetState() != eIdle)
		Actor()->set_safemode(false);
}

void CWeapon::OnAnimationEnd(u32 state)
{
	inherited::OnAnimationEnd(state);
}

u8 CWeapon::GetCurrentHudOffsetIdx()
{
	CActor* pActor = smart_cast<CActor*>(H_Parent());
	if (!pActor) return 0;

	if (m_bHandleCustomHudOffset)
		return 8;
	else if (m_bCanBeLowered && Actor()->is_safemode())
		return 4;
	else if (!IsZoomed())
		return 0;
	else if (m_zoomtype == 1)
		return 3;
	else
		return 1;
}

void CWeapon::render_hud_mode()
{
	RenderLight();
}

bool CWeapon::MovingAnimAllowedNow()
{
	return !IsZoomed() && !psDeviceFlags2.test(rsBlendMoveAnims);
}

bool CWeapon::IsHudModeNow()
{
	return GetHUDmode();
}

float CWeapon::GetEffectiveMinScopeZoomFactor() const
{
	if (!m_bHandleZoomParameters) return m_zoom_params.m_fMinBaseZoomFactor;

	float delta, min_zoom_factor;
	float power = scope_radius > 0.0 ? scope_scrollpower : 1;
	if (zoomFlags.test(NEW_ZOOM)) {
		NewGetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, delta, min_zoom_factor, GetZoomFactor() * power, m_zoom_params.m_fMinBaseZoomFactor);
	}
	else {
		GetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, m_zoom_params.m_fMinBaseZoomFactor, delta, min_zoom_factor);
	}
	return min_zoom_factor;
}

void CWeapon::ZoomInc()
{
	if (!m_bHandleZoomParameters || !m_zoom_params.m_bUseDynamicZoom) return;

	if (!IsScopeAttached()) return;
	float delta, min_zoom_factor;
	float power = scope_radius > 0.0 ? scope_scrollpower : 1;

	if (zoomFlags.test(NEW_ZOOM)) {
		NewGetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, delta, min_zoom_factor, GetZoomFactor() * power, m_zoom_params.m_fMinBaseZoomFactor);
	} else {
		GetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, m_zoom_params.m_fMinBaseZoomFactor, delta, min_zoom_factor);
	}

	float f = GetZoomFactor() * power - delta;
	if (useNewZoomDeltaAlgorithm)
		f = GetZoomFactor() * power * delta;

	clamp(f, m_zoom_params.m_fScopeZoomFactor * power, min_zoom_factor);
	SetZoomFactor(f / power);

	m_fRTZoomFactor = GetZoomFactor() * power;
}

void CWeapon::ZoomDec()
{
	if (!m_bHandleZoomParameters || !m_zoom_params.m_bUseDynamicZoom) return;

	if (!IsScopeAttached()) return;
	float delta, min_zoom_factor;
	float power = scope_radius > 0.0 ? scope_scrollpower : 1;

	if (zoomFlags.test(NEW_ZOOM)) {
		NewGetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, delta, min_zoom_factor, GetZoomFactor() * power, m_zoom_params.m_fMinBaseZoomFactor);
	} else {
		GetZoomData(m_zoom_params.m_fScopeZoomFactor * power, m_zoom_params.m_fZoomStepCount, m_zoom_params.m_fMinBaseZoomFactor, delta, min_zoom_factor);
	}

	float f = GetZoomFactor() * power + delta;
	if (useNewZoomDeltaAlgorithm)
		f = GetZoomFactor() * power / std::max(delta, 0.001f);

	clamp(f, m_zoom_params.m_fScopeZoomFactor * power, min_zoom_factor);
	SetZoomFactor(f / power);
	
	m_fRTZoomFactor = GetZoomFactor() * power;
}

u32 CWeapon::Cost() const
{
	u32 res = CInventoryItem::Cost();
	if (IsGrenadeLauncherAttached() && GetGrenadeLauncherName().size())
	{
		res += pSettings->r_u32(GetGrenadeLauncherName(), "cost");
	}
	if (IsScopeAttached() && m_scopes.size())
	{
		res += pSettings->r_u32(GetScopeName(), "cost");
	}
	if (IsSilencerAttached() && GetSilencerName().size())
	{
		res += pSettings->r_u32(GetSilencerName(), "cost");
	}

	if (iAmmoElapsed)
	{
		float w = pSettings->r_float(m_ammoTypes[m_ammoType].c_str(), "cost");
		float bs = pSettings->r_float(m_ammoTypes[m_ammoType].c_str(), "box_size");

		res += iFloor(w * (iAmmoElapsed / bs));
	}
	return res;
}

float CWeapon::GetSecondVPFov() const
{
	if (m_zoom_params.m_bUseDynamicZoom && IsSecondVPZoomPresent())
		return (m_fRTZoomFactor / 100.f) * g_fov;

	return GetSecondVPZoomFactor() * g_fov;
}

void CWeapon::UpdateSecondVP()
{
	if (!(ParentIsActor() && (m_pInventory != NULL) && (m_pInventory->ActiveItem() == this)))
		return;

	CActor* pActor = smart_cast<CActor*>(H_Parent());
	Device.m_SecondViewport.SetSVPActive(m_zoomtype == 0 && pActor->cam_Active() == pActor->cam_FirstEye() && IsSecondVPZoomPresent() && m_zoom_params.m_fZoomRotationFactor > 0.05f);
}

Fmatrix CWeapon::RayTransform()
{
	attachable_hud_item* hi = HudItemData();
	hud_item_measures& measures = hi->m_measures;

	Fmatrix matrix;

	if (GetHUDmode())
	{
		// If we're in first-person, use the HUD item transform
		matrix = hi->m_item_transform;
		matrix.mulB_43(hi->m_model->LL_GetTransform(measures.m_fire_bone));
		matrix.mulB_43(Fmatrix().translate(measures.m_fire_point_offset));
	}
	else
	{
		// If we're in third-person, use the world item transform
		matrix = XFORM();

		if (psActorFlags.test(AF_FIREDIR_THIRD_PERSON))
		{
			// If firedir is enabled, override the barrel orientation with the HUD equivalent
			Fmatrix hud_rot = hi->m_item_transform;

			float h, p, b;
			hud_rot.getHPB(h, p, b);

			float _h, _p;
			matrix.getHPB(_h, _p, b);

			Fvector pos = matrix.c;
			matrix.setHPB(h, p, b);
			matrix.c = pos;
		}
		else {
			// Otherwise, transform it by the hands' HUD orientation
			// to account for Lua-side free aim hackery
			Fmatrix hud_rot = hi->m_parent->m_transform;
			hud_rot.mulA_43(Device.mView);
			hud_rot.c = Fvector();
			matrix.mulB_43(hud_rot);
		}

		// Offset by the world-space fire point
		matrix.mulB_43(Fmatrix().translate(vLoadedFirePoint));
	}

	ApplyAimModifiers(matrix);

	return matrix;
}

void CWeapon::net_Relcase(CObject* object)
{
	CHudItem::net_Relcase(object);
}

void CWeapon::SetAmmoType(shared_str const& ammo_type)
{
    auto it = std::find(m_ammoTypes.begin(), m_ammoTypes.end(), ammo_type);

    if (it != m_ammoTypes.end())
    {
        u8 ammo_idx = std::distance(m_ammoTypes.begin(), it);
        SetAmmoType(ammo_idx);
    }
}
