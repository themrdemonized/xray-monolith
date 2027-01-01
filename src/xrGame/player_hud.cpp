#include "stdafx.h"
#include "player_hud.h"
#include "Level.h"
#include "HudItem.h"
#include "ui_base.h"
#include "actor.h"
#include "physic_item.h"
#include "static_cast_checked.hpp"
#include "actoreffector.h"
#include "../xrEngine/IGame_Persistent.h"
#include "inventory_item.h"
#include "weapon.h"
#include "script_attachment_manager.h"
#include "../xrEngine/CameraBase.h"
#include "../xrEngine/shader_bus.h"

extern int g_nearwall;

int ps_hud_ik_compensation = 0;
float ps_hud_ik_tolerance = .2f;
float ps_hud_ik_tolerance_offset = .01f;

player_hud* g_player_hud = NULL;
int g_blend_move_anims_override = -1;

bool blend_move_anims_enabled()
{
	if (g_blend_move_anims_override >= 0)
		return g_blend_move_anims_override > 0;

	return !!psDeviceFlags2.test(rsBlendMoveAnims);
}

Fvector _ancor_pos;
Fvector _wpn_root_pos;
void ParkourReportReach(float error, float excess);

namespace
{
static bool parkour_ik_from_to(Fmatrix& result, const Fvector& from, const Fvector& to)
{
	Fvector a = from;
	Fvector b = to;
	if (a.square_magnitude() < EPS_S)
		return false;
	a.normalize();
	if (b.square_magnitude() < EPS_S)
		return false;
	b.normalize();
	Fvector axis;
	axis.crossproduct(a, b);
	float sine = axis.magnitude();
	float cosine = a.dotproduct(b);
	if (sine < 0.0001f)
	{
		if (cosine > 0.f)
			return false;
		Fvector up;
		up.set(0.f, 1.f, 0.f);
		axis.crossproduct(a, up);
		if (axis.square_magnitude() < EPS_S)
		{
			up.set(1.f, 0.f, 0.f);
			axis.crossproduct(a, up);
		}
		axis.normalize();
		result.rotation(axis, PI);
		return true;
	}
	axis.mul(1.f / sine);
	result.rotation(axis, atan2(sine, cosine));
	return true;
}
}

player_hud_motion* player_hud_motion_container::find_motion(const shared_str& name)
{
	xr_vector<player_hud_motion>::iterator it = m_anims.begin();
	xr_vector<player_hud_motion>::iterator it_e = m_anims.end();
	for (; it != it_e; ++it)
	{
		const shared_str& s = (true) ? (*it).m_alias_name : (*it).m_base_name;
		if (s == name)
			return &(*it);
	}
	return NULL;
}

void player_hud_motion_container::load(IKinematicsAnimated* model, const shared_str& sect)
{
	CInifile::Sect& _sect = pSettings->r_section(sect);
	CInifile::SectCIt _b = _sect.Data.begin();
	CInifile::SectCIt _e = _sect.Data.end();
	player_hud_motion* pm = NULL;

	string512 buff;
	MotionID motion_ID;

	for (; _b != _e; ++_b)
	{
		if (strstr(_b->first.c_str(), "anm_") == _b->first.c_str())
		{
			const shared_str& anm = _b->second;
			m_anims.resize(m_anims.size() + 1);
			pm = &m_anims.back();
			//base and alias name
			pm->m_alias_name = _b->first;

			string512 str_item;
			int item_count = _GetItemCount(anm.c_str());

			switch (item_count)
			{
			case 1:
				pm->m_base_name = anm;
				pm->m_additional_name = anm;
				pm->m_anim_speed = 1.f;
				break;
			case 2:
				_GetItem(anm.c_str(), 0, str_item);
				pm->m_base_name = str_item;

				_GetItem(anm.c_str(), 1, str_item);
				pm->m_additional_name = str_item;

				pm->m_anim_speed = 1.f;
				break;
			case 3:
			default:
				_GetItem(anm.c_str(), 0, str_item);
				pm->m_base_name = str_item;

				_GetItem(anm.c_str(), 1, str_item);
				pm->m_additional_name = str_item;

				_GetItem(anm.c_str(), 2, str_item);
				pm->m_anim_speed = atof(str_item);
				if (item_count >= 4)
				{
					_GetItem(anm.c_str(), 3, str_item);
					pm->m_anim_end = atof(str_item);
				}
				break;
			}

			//and load all motions for it

			for (u32 i = 0; i <= 8; ++i)
			{
				if (i == 0)
					xr_strcpy(buff, pm->m_base_name.c_str());
				else
					xr_sprintf(buff, "%s%d", pm->m_base_name.c_str(), i);

				motion_ID = model->ID_Cycle_Safe(buff);
				if (!motion_ID.valid() && i == 0)
				{
					motion_ID = model->ID_Cycle_Safe("hand_idle_doun");
				}
				if (motion_ID.valid())
				{
					pm->m_animations.resize(pm->m_animations.size() + 1);
					pm->m_animations.back().mid = motion_ID;
					pm->m_animations.back().name = buff;
#ifdef DEBUG
					//					Msg(" alias=[%s] base=[%s] name=[%s]",pm->m_alias_name.c_str(), pm->m_base_name.c_str(), buff);
#endif // #ifdef DEBUG
				}
			}
			VERIFY2(pm->m_animations.size(), make_string("motion not found [%s]", pm->m_base_name.c_str()).c_str());
		}
	}
}

BOOL player_hud_motion_container::load_single_motion(IKinematicsAnimated *model, const shared_str &alias, const shared_str &hand_anim, const shared_str &item_anim)
{
    player_hud_motion *pm = NULL;

    string512 buff;
    MotionID motion_ID;

    xr_vector<player_hud_motion>::iterator it = m_anims.begin();
    xr_vector<player_hud_motion>::iterator it_e = m_anims.end();
    for (; it != it_e; ++it)
    {
        const shared_str &s = (true) ? (*it).m_alias_name : (*it).m_base_name; // ??
        if (s == alias)
            // return false if alias is already being used
            return FALSE;
    }

    m_anims.resize(m_anims.size() + 1);
    pm = &m_anims.back();

    //base and alias name
    pm->m_alias_name = alias;
    pm->m_base_name = hand_anim;
    pm->m_additional_name = item_anim;

    //and load all motions for it

    xr_strcpy(buff, pm->m_base_name.c_str());

    motion_ID = model->ID_Cycle_Safe(buff);

    if (!motion_ID.valid())
    {
        motion_ID = model->ID_Cycle_Safe("hand_idle_doun");
    }
    if (motion_ID.valid())
    {
        pm->m_animations.resize(pm->m_animations.size() + 1);
        pm->m_animations.back().mid = motion_ID;
        pm->m_animations.back().name = buff;
#ifdef DEBUG
        //					Msg(" alias=[%s] base=[%s] name=[%s]",pm->m_alias_name.c_str(), pm->m_base_name.c_str(), buff);
#endif // #ifdef DEBUG
    }
    VERIFY2(pm->m_animations.size(), make_string("motion not found [%s]", pm->m_base_name.c_str()).c_str());
    return TRUE;
}

Fvector& attachable_hud_item::hands_attach_pos()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_offset[0][0];
	return m_measures.m_hands_attach[0];
}

Fvector& attachable_hud_item::hands_attach_rot()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_offset[1][0];
	return m_measures.m_hands_attach[1];
}

Fvector& attachable_hud_item::hands_offset_pos()
{
	u8 idx = m_parent_hud_item->GetCurrentHudOffsetIdx();
	return m_measures.m_hands_offset[0][idx];
}

Fvector& attachable_hud_item::hands_offset_rot()
{
	u8 idx = m_parent_hud_item->GetCurrentHudOffsetIdx();
	return m_measures.m_hands_offset[1][idx];
}

Fvector& attachable_hud_item::aim_offset_pos()
{
	if (g_player_hud->m_adjust_mode) {
		if (m_attach_place_idx == SCOPE_ATTACH_IDX)
			return g_player_hud->m_adjust_offset[0][8];
		return g_player_hud->m_adjust_offset[0][1];
	}
	return m_measures.m_hands_offset[0][1];
}

Fvector& attachable_hud_item::aim_offset_rot()
{
	if (g_player_hud->m_adjust_mode) {
		if (m_attach_place_idx == SCOPE_ATTACH_IDX)
			return g_player_hud->m_adjust_offset[1][8];
		return g_player_hud->m_adjust_offset[1][1];
	}
	return m_measures.m_hands_offset[1][1];
}

Fvector& attachable_hud_item::alt_aim_offset_pos()
{
	if (g_player_hud->m_adjust_mode) {
		if (m_attach_place_idx == SCOPE_ATTACH_IDX)
			return g_player_hud->m_adjust_offset[0][9];
		return g_player_hud->m_adjust_offset[0][3];
	}
	return m_measures.m_hands_offset[0][3];
}

Fvector& attachable_hud_item::alt_aim_offset_rot()
{
	if (g_player_hud->m_adjust_mode) {
		if (m_attach_place_idx == SCOPE_ATTACH_IDX)
			return g_player_hud->m_adjust_offset[1][9];
		return g_player_hud->m_adjust_offset[1][3];
	}
	return m_measures.m_hands_offset[1][3];
}

Fvector& attachable_hud_item::attach_base_offset_pos()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_offset[0][6];
	return m_measures.m_hands_offset[0][6];
}

Fvector& attachable_hud_item::attach_base_offset_rot()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_offset[1][6];
	return m_measures.m_hands_offset[1][6];
}

Fvector& attachable_hud_item::attach_mount_offset_pos()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_offset[0][7];
	return m_measures.m_hands_offset[0][7];
}

Fvector& attachable_hud_item::attach_mount_offset_rot()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_offset[1][7];
	return m_measures.m_hands_offset[1][7];
}

float attachable_hud_item::attach_scale()
{
	if (g_player_hud->m_adjust_mode)
		return g_player_hud->m_adjust_scale;
	return m_measures.m_attach_scale;
}

void attachable_hud_item::set_bone_visible(const shared_str& bone_name, BOOL bVisibility, BOOL bSilent)
{
	u16 bone_id;
	BOOL bVisibleNow;
	bone_id = m_model->LL_BoneID(bone_name);
	if (bone_id == BI_NONE)
	{
		if (bSilent) return;
		R_ASSERT2(
			0, make_string("model [%s] has no bone [%s]", pSettings->r_string(m_sect_name, "item_visual"), bone_name.
				c_str()).c_str());
	}
	bVisibleNow = m_model->LL_GetBoneVisible(bone_id);
	if (bVisibleNow != bVisibility)
		m_model->LL_SetBoneVisible(bone_id, bVisibility, TRUE);
}

void attachable_hud_item::update(bool bForce)
{
	if (!bForce && m_upd_firedeps_frame == Device.dwFrame) return;
	bool is_16x9 = UI().is_widescreen();

	if (!!m_measures.m_prop_flags.test(hud_item_measures::e_16x9_mode_now) != is_16x9)
		m_measures.load(m_sect_name, m_model);

	Fvector ypr = m_parent->m_adjust_mode ? m_parent->m_adjust_obj[1] : m_measures.m_item_attach[1];
	ypr.mul(PI / 180.f);
	m_attach_offset.setHPB(ypr.x, ypr.y, ypr.z);
	m_attach_offset.translate_over(m_parent->m_adjust_mode ? m_parent->m_adjust_obj[0] : m_measures.m_item_attach[0]);

	if (m_attach_place_idx == SCOPE_ATTACH_IDX) {
		m_item_transform.set(m_parent->attached_item(0)->m_item_transform);

		Fmatrix hud_rotation;
		hud_rotation.identity();
		hud_rotation.rotateX(m_parent->attached_item(0)->attach_mount_offset_rot().x);

		Fmatrix hud_rotation_y;
		hud_rotation_y.identity();
		hud_rotation_y.rotateY(m_parent->attached_item(0)->attach_mount_offset_rot().y);
		hud_rotation.mulA_43(hud_rotation_y);

		hud_rotation_y.identity();
		hud_rotation_y.rotateZ(m_parent->attached_item(0)->attach_mount_offset_rot().z);
		hud_rotation.mulA_43(hud_rotation_y);

		hud_rotation.translate_over(m_parent->attached_item(0)->attach_mount_offset_pos());
		m_item_transform.mulB_43(hud_rotation);
	}
	else {
        m_item_transform_prev = m_item_transform;
		m_parent->calc_transform(m_attach_place_idx, m_attach_offset, m_item_transform, m_measures.m_bLeadGunLeftHand);
		m_upd_firedeps_frame = Device.dwFrame;
	}

	IKinematicsAnimated* ka = m_model->dcast_PKinematicsAnimated();
	if (ka)
	{
		ka->UpdateTracks();
		ka->dcast_PKinematics()->CalculateBones_Invalidate();
		ka->dcast_PKinematics()->CalculateBones(TRUE);
	}
}

void attachable_hud_item::update_attachments_xform()
{
	if (!m_parent_hud_item->has_object()) return;

	for (auto& pair : *m_parent_hud_item->object().GetAttachments())
	{
		script_attachment* att = pair.second;
		if (att->GetType() == eSA_HUD)
			att->UpdateXFORM(m_model, &m_item_transform);
	}
}

void attachable_hud_item::setup_firedeps(firedeps& fd)
{
	update(false);
	// fire point&direction
	if (m_measures.m_prop_flags.test(hud_item_measures::e_fire_point))
	{
		Fmatrix& fire_mat = m_model->LL_GetTransform(m_measures.m_fire_bone);
		fire_mat.transform_tiny(fd.vLastFP, m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[0][0] : m_measures.m_fire_point_offset);
		m_item_transform.transform_tiny(fd.vLastFP);

		fd.vLastFD.set(m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[1][0] : m_measures.m_fire_direction);
		m_item_transform.transform_dir(fd.vLastFD);
		VERIFY(_valid(fd.vLastFD));

		fd.m_FireParticlesXForm.identity();
		fd.m_FireParticlesXForm.k.set(fd.vLastFD);
		Fvector::generate_orthonormal_basis_normalized(fd.m_FireParticlesXForm.k,
			fd.m_FireParticlesXForm.j,
			fd.m_FireParticlesXForm.i);

		VERIFY(_valid(fd.m_FireParticlesXForm));

		// demonized: transforms for fire bone/point silencer, they should be identical to above if they dont exist
		{
			Fmatrix& fire_mat = m_model->LL_GetTransform(m_measures.m_fire_bone_silencer);
			fire_mat.transform_tiny(fd.vLastFPSilencer, m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[0][0] : m_measures.m_fire_point_silencer);
			m_item_transform.transform_tiny(fd.vLastFPSilencer);
			fd.vLastFD.set(m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[1][0] : m_measures.m_fire_direction);
			VERIFY(_valid(fd.vLastFPSilencer));
		}
	}

	if (m_measures.m_prop_flags.test(hud_item_measures::e_fire_point2))
	{
		Fmatrix& fire_mat = m_model->LL_GetTransform(m_measures.m_fire_bone2);
		fire_mat.transform_tiny(fd.vLastFP2, m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[0][1] : m_measures.m_fire_point2_offset);
		m_item_transform.transform_tiny(fd.vLastFP2);
		fd.vLastFD.set(m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[1][0] : m_measures.m_fire_direction);
		VERIFY(_valid(fd.vLastFP2));
	}

	if (m_measures.m_prop_flags.test(hud_item_measures::e_shell_point))
	{
		if (m_measures.m_shell_bone == BI_NONE)
		{
			return;
		}
		Fmatrix& fire_mat = m_model->LL_GetTransform(m_measures.m_shell_bone);
		fire_mat.transform_tiny(fd.vLastSP, m_parent->m_adjust_mode ? m_parent->m_adjust_firepoint_shell[1][1] : m_measures.m_shell_point_offset);
		m_item_transform.transform_tiny(fd.vLastSP);
		VERIFY(_valid(fd.vLastSP));
	}
}

bool attachable_hud_item::need_renderable()
{
	return m_parent_hud_item->need_renderable();
}

void attachable_hud_item::render(IDSGraphManager* DM)
{
	m_parent_hud_item->render_hud_mode();
	if (m_parent_hud_item->m_instance_holder_hud && !m_parent_hud_item->m_instance_holder_hud->ModelInstanceMultirender()) return;
	DM->add_Dynamic(m_model->dcast_RenderVisual(), &m_item_transform);
	if (!m_parent_hud_item->has_object()) return;

		for (auto& pair : *m_parent_hud_item->object().GetAttachments())
		{
			if (pair.second->GetType() == eSA_HUD)
			pair.second->renderable_Render(DM);
	}
}

bool attachable_hud_item::render_item_ui_query()
{
	return m_parent_hud_item->render_item_3d_ui_query();
}

void attachable_hud_item::render_item_ui()
{
	m_parent_hud_item->render_item_3d_ui();

	if (!m_parent_hud_item->has_object()) return;

		for (auto& pair : *m_parent_hud_item->object().GetAttachments())
		{
			if (pair.second->GetType() == eSA_HUD)
				pair.second->RenderUI();
	}
}

void hud_item_measures::load(const shared_str& sect_name, IKinematics* K)
{
	bool is_16x9 = UI().is_widescreen();
	string64 _prefix;
	xr_sprintf(_prefix, "%s", is_16x9 ? "_16x9" : "");
	string128 val_name;

	strconcat(sizeof(val_name), val_name, "hands_position", _prefix);
	m_hands_attach[0] = pSettings->r_fvector3(sect_name, val_name);
	strconcat(sizeof(val_name), val_name, "hands_orientation", _prefix);
	m_hands_attach[1] = pSettings->r_fvector3(sect_name, val_name);

	m_item_attach[0] = pSettings->r_fvector3(sect_name, "item_position");
	m_item_attach[1] = pSettings->r_fvector3(sect_name, "item_orientation");

	shared_str bone_name;
	m_prop_flags.set(e_fire_point, pSettings->line_exist(sect_name, "fire_bone"));
	if (m_prop_flags.test(e_fire_point))
	{
		// demonized: replacing r_string with READ_IF_EXISTS
		bone_name = READ_IF_EXISTS(pSettings, r_string, sect_name, "fire_bone", "wpn_body");
		//bone_name = pSettings->r_string(sect_name, "fire_bone");
		m_fire_bone = K->LL_BoneID(bone_name);

		// Print warning if bone doesn't exist
		if (m_fire_bone == BI_NONE)
		{
			Msg("![%s] Invalid or not found fire_bone %s", sect_name.c_str(), bone_name.c_str());
		}

		m_fire_point_offset = pSettings->r_fvector3(sect_name, "fire_point");
		m_fire_direction = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, "fire_direction",
			Fvector().set(0.f, 0.f, 1.0f));
	}
	else
		m_fire_point_offset.set(0, 0, 0);

	m_prop_flags.set(e_fire_point2, pSettings->line_exist(sect_name, "fire_bone2"));
	if (m_prop_flags.test(e_fire_point2))
	{
		bone_name = READ_IF_EXISTS(pSettings, r_string, sect_name, "fire_bone2", "wpn_body");
		//bone_name = pSettings->r_string(sect_name, "fire_bone2");
		m_fire_bone2 = K->LL_BoneID(bone_name);

		// Print warning if bone doesn't exist
		if (m_fire_bone2 == BI_NONE)
		{
			Msg("![%s] Invalid or not found fire_bone2 %s", sect_name.c_str(), bone_name.c_str());
		}

		m_fire_point2_offset = pSettings->r_fvector3(sect_name, "fire_point2");
	}
	else
		m_fire_point2_offset.set(0, 0, 0);

	// demonized: fire point for silencer
	m_prop_flags.set(e_fire_point_silencer, pSettings->line_exist(sect_name, "fire_bone_silencer"));
	bone_name = READ_IF_EXISTS(pSettings, r_string, sect_name, "fire_bone_silencer", READ_IF_EXISTS(pSettings, r_string, sect_name, "fire_bone", "wpn_body"));
	m_fire_bone_silencer = K->LL_BoneID(bone_name);
	m_fire_point_silencer.set(pSettings->line_exist(sect_name, "fire_point_silencer") ? pSettings->r_fvector3(sect_name, "fire_point_silencer") : m_fire_point_offset);

	m_prop_flags.set(e_shell_point, pSettings->line_exist(sect_name, "shell_bone"));
	if (m_prop_flags.test(e_shell_point))
	{
		bone_name = READ_IF_EXISTS(pSettings, r_string, sect_name, "shell_bone", "wpn_body");
		//bone_name = pSettings->r_string(sect_name, "shell_bone");
		m_shell_bone = K->LL_BoneID(bone_name);

		// Print warning if bone doesn't exist
		if (m_shell_bone == BI_NONE)
		{
			Msg("![%s] Invalid or not found shell_bone %s", sect_name.c_str(), bone_name.c_str());
		}

		m_shell_point_offset = pSettings->r_fvector3(sect_name, "shell_point");
	}
	else
		m_shell_point_offset.set(0, 0, 0);

	m_hands_offset[0][0].set(0, 0, 0);
	m_hands_offset[1][0].set(0, 0, 0);

	//DaimeneX: base_hud_offset_pos and base_hud_offset_rot. Editable variables that allow weapon position adjustements that don't require aim tweaks
	strconcat(sizeof(val_name), val_name, "base_hud_offset_pos", _prefix);
	if (pSettings->line_exist(sect_name, val_name))
		m_hands_offset[0][5] = pSettings->r_fvector3(sect_name, val_name);
	else
		m_hands_offset[0][5].set(0, 0, 0);

	strconcat(sizeof(val_name), val_name, "base_hud_offset_rot", _prefix);
	if (pSettings->line_exist(sect_name, val_name))
		m_hands_offset[1][5] = pSettings->r_fvector3(sect_name, val_name);
	else
		m_hands_offset[1][5].set(0, 0, 0);

	strconcat(sizeof(val_name), val_name, "aim_hud_offset_pos", _prefix);
	m_hands_offset[0][1] = pSettings->r_fvector3(sect_name, val_name);
	strconcat(sizeof(val_name), val_name, "aim_hud_offset_rot", _prefix);
	m_hands_offset[1][1] = pSettings->r_fvector3(sect_name, val_name);

	strconcat(sizeof(val_name), val_name, "gl_hud_offset_pos", _prefix);
	m_hands_offset[0][2] = pSettings->r_fvector3(sect_name, val_name);
	strconcat(sizeof(val_name), val_name, "gl_hud_offset_rot", _prefix);
	m_hands_offset[1][2] = pSettings->r_fvector3(sect_name, val_name);

	// demonized: removing asserts
	/*R_ASSERT2(pSettings->line_exist(sect_name,"fire_point")==pSettings->line_exist(sect_name,"fire_bone"),
			  sect_name.c_str());
	R_ASSERT2(pSettings->line_exist(sect_name,"fire_point2")==pSettings->line_exist(sect_name,"fire_bone2"),
			  sect_name.c_str());
	R_ASSERT2(pSettings->line_exist(sect_name,"shell_point")==pSettings->line_exist(sect_name,"shell_bone"),
			  sect_name.c_str());*/

	m_prop_flags.set(e_16x9_mode_now, is_16x9);

	////////////////////////////////////////////
	//--#SM+# Begin--
	const Fvector vZero = { 0.f, 0.f, 0.f };

	// Альтернативное прицеливание
	strconcat(sizeof(val_name), val_name, "aim_hud_offset_alt_pos", _prefix);
	m_hands_offset[0][3] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);
	strconcat(sizeof(val_name), val_name, "aim_hud_offset_alt_rot", _prefix);
	m_hands_offset[1][3] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);

	// Safemode / lowered weapon position
	strconcat(sizeof(val_name), val_name, "lowered_hud_offset_pos", _prefix);
	m_hands_offset[0][4] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);
	strconcat(sizeof(val_name), val_name, "lowered_hud_offset_rot", _prefix);
	m_hands_offset[1][4] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);

	// Настройки стрейфа (боковая ходьба)
	Fvector vDefStrafeValue;
	vDefStrafeValue.set(vZero);

	//--> Смещение в стрейфе
	strconcat(sizeof(val_name), val_name, "strafe_hud_offset_pos", _prefix);
	m_strafe_offset[0][0] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vDefStrafeValue);
	strconcat(sizeof(val_name), val_name, "strafe_hud_offset_rot", _prefix);
	m_strafe_offset[1][0] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vDefStrafeValue);

	//--> Поворот в стрейфе
	strconcat(sizeof(val_name), val_name, "strafe_aim_hud_offset_pos", _prefix);
	m_strafe_offset[0][1] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vDefStrafeValue);
	strconcat(sizeof(val_name), val_name, "strafe_aim_hud_offset_rot", _prefix);
	m_strafe_offset[1][1] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vDefStrafeValue);

	//--> Параметры стрейфа
	bool bStrafeEnabled = READ_IF_EXISTS(pSettings, r_bool, sect_name, "strafe_enabled", false);
	bool bStrafeEnabled_aim = READ_IF_EXISTS(pSettings, r_bool, sect_name, "strafe_aim_enabled", false);
	float fFullStrafeTime = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_transition_time", .5f);
	float fFullStrafeTime_aim = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_aim_transition_time", .5f);
	float fStrafeCamLFactor = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_cam_limit_factor", 0.5f);
	float fStrafeCamLFactor_aim = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_cam_limit_aim_factor", 1.0f);
	float fStrafeMinAngle = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_cam_min_angle", 0.0f);
	float fStrafeMinAngle_aim = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_cam_aim_min_angle", 7.0f);

	//--> (Data 1)
	m_strafe_offset[2][0].set((bStrafeEnabled ? 1.0f : 0.0f), fFullStrafeTime, NULL); // normal
	m_strafe_offset[2][1].set((bStrafeEnabled_aim ? 1.0f : 0.0f), fFullStrafeTime_aim, NULL); // aim-GL

	//--> (Data 2)
	m_strafe_offset[3][0].set(fStrafeCamLFactor, fStrafeMinAngle, NULL); // normal
	m_strafe_offset[3][1].set(fStrafeCamLFactor_aim, fStrafeMinAngle_aim, NULL); // aim-GL

	// Загрузка параметров смещения / инерции
	m_inertion_params.m_tendto_speed = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_tendto_speed",
		TENDTO_SPEED);
	m_inertion_params.m_tendto_speed_aim = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_tendto_aim_speed",
		TENDTO_SPEED_AIM);
	m_inertion_params.m_tendto_ret_speed = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_tendto_ret_speed",
		TENDTO_SPEED_RET);
	m_inertion_params.m_tendto_ret_speed_aim = READ_IF_EXISTS(pSettings, r_float, sect_name,
		"inertion_tendto_ret_aim_speed", TENDTO_SPEED_RET_AIM);

	m_inertion_params.m_min_angle =
		READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_min_angle", INERT_MIN_ANGLE);
	m_inertion_params.m_min_angle_aim = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_min_angle_aim",
		INERT_MIN_ANGLE_AIM);

	m_inertion_params.m_offset_LRUD = READ_IF_EXISTS(pSettings, r_fvector4, sect_name, "inertion_offset_LRUD",
		Fvector4().set(ORIGIN_OFFSET));
	m_inertion_params.m_offset_LRUD_aim = READ_IF_EXISTS(pSettings, r_fvector4, sect_name, "inertion_offset_LRUD_aim",
		Fvector4().set(ORIGIN_OFFSET_AIM));

	// Загрузка параметров смещения при стрельбе
	m_shooting_params.bShootShake = READ_IF_EXISTS(pSettings, r_bool, sect_name, "shooting_hud_effect", false);
	m_shooting_params.m_shot_max_offset_LRUD = READ_IF_EXISTS(pSettings, r_fvector4, sect_name, "shooting_max_LRUD",
		Fvector4().set(0, 0, 0, 0));
	m_shooting_params.m_shot_max_offset_LRUD_aim = READ_IF_EXISTS(pSettings, r_fvector4, sect_name,
		"shooting_max_LRUD_aim", Fvector4().set(0, 0, 0, 0));
	m_shooting_params.m_shot_offset_BACKW = READ_IF_EXISTS(pSettings, r_fvector2, sect_name, "shooting_backward_offset",
		Fvector2().set(0, 0));
	m_shooting_params.m_ret_speed = READ_IF_EXISTS(pSettings, r_float, sect_name, "shooting_ret_speed", 1.0f);
	m_shooting_params.m_ret_speed_aim = READ_IF_EXISTS(pSettings, r_float, sect_name, "shooting_ret_aim_speed", 1.0f);
	m_shooting_params.m_min_LRUD_power = READ_IF_EXISTS(pSettings, r_float, sect_name, "shooting_min_LRUD_power", 0.0f);

	//--#SM+# End--

	strconcat(sizeof(val_name), val_name, "attach_base_hud_offset_pos", _prefix);
	m_hands_offset[0][6] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);
	strconcat(sizeof(val_name), val_name, "attach_base_hud_offset_rot", _prefix);
	m_hands_offset[1][6] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);

	strconcat(sizeof(val_name), val_name, "attach_mount_hud_offset_pos", _prefix);
	m_hands_offset[0][7] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);
	strconcat(sizeof(val_name), val_name, "attach_mount_hud_offset_rot", _prefix);
	m_hands_offset[1][7] = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, vZero);

    //custom HUD offset
    m_hands_offset[0][8] = Fvector().set(0, 0, 0);
    m_hands_offset[1][8] = Fvector().set(0, 0, 0);

	m_fFreelookZOffset = READ_IF_EXISTS(pSettings, r_float, sect_name, "freelook_z_offset_mul", 0.f);
	m_bLeadGunLeftHand = READ_IF_EXISTS(pSettings, r_bool, sect_name, "lh_lead_gun", false);

	m_attach_scale = READ_IF_EXISTS(pSettings, r_float, sect_name, "attach_scale", 1);
}

attachable_hud_item::~attachable_hud_item()
{
	if (m_parent_hud_item->m_instance_holder_hud) m_parent_hud_item->m_instance_holder_hud->ClearModelInstance();

	IRenderVisual* v = m_model->dcast_RenderVisual();
	::Render->model_Delete(v);
	m_model = nullptr;
}

void attachable_hud_item::load(const shared_str& sect_name)
{
	m_sect_name = sect_name;

	// Visual
	LPCSTR visual_name = pSettings->r_string(sect_name, "item_visual");
	::Render->hud_loading = true;
	IKinematicsAnimated* visual = ::Render->model_Create(visual_name)->dcast_PKinematicsAnimated();
	::Render->hud_loading = false;
	R_ASSERT2(visual, make_string("item visual %s has no motions, section %s", visual_name, sect_name.c_str()));
	m_model = smart_cast<IKinematics*>(visual);
    if (m_model)
    {
        IRenderVisual* pVisual = m_model->dcast_RenderVisual();
        if (pVisual)
            pVisual->MarkIgnoreOptimization(TRUE);
    }    

	m_attach_place_idx = pSettings->r_u16(sect_name, "attach_place_idx");
	m_measures.load(sect_name, m_model);
	m_hand_motions = m_parent->get_hand_motions(*sect_name);

    // demonized: shell particles for hud
    // An explicitly empty setting disables particles instead of using the weapon default.
    m_shell_particles_override = pSettings->line_exist(sect_name, "shell_particles");
    m_shell_particles = m_shell_particles_override ? pSettings->r_string(sect_name, "shell_particles") : nullptr;
}

player_hud_motion* attachable_hud_item::find_motion(const shared_str& anm_name)
{
	R_ASSERT(strstr(anm_name.c_str(), "anm_") == anm_name.c_str());
	string256 anim_name_r;
	bool is_16x9 = UI().is_widescreen();
	xr_sprintf(anim_name_r, "%s%s", anm_name.c_str(), ((m_attach_place_idx == 1) && is_16x9) ? "_16x9" : "");

	player_hud_motion* anm = m_hand_motions->find_motion(anim_name_r);

	if (!anm)
		anm = m_hand_motions->find_motion(anm_name);

	R_ASSERT2(anm, make_string("model [%s] has no motion alias defined [%s]", m_sect_name.c_str(), anm_name).c_str())
		;
	VERIFY2(anm->m_animations.size(),
		make_string("model [%s] has no motion defined in motion_alias [%s]", pSettings->r_string(m_sect_name,
			"item_visual"), anim_name_r).c_str());

	return anm;
}

u32 attachable_hud_item::anim_play(const shared_str& anm_name_b, BOOL bMixIn, const CMotionDef*& md, u8& rnd_idx,
                                   float& speed, bool bMixIn2)
{
	player_hud_motion* anm = find_motion(anm_name_b);
	rnd_idx = (u8)Random.randI(anm->m_animations.size());
	const motion_descr& M = anm->m_animations[rnd_idx];
	if (speed == 1.f)
		speed = anm->m_anim_speed != 0.f ? anm->m_anim_speed : 1.f;

	u32 ret = 0;
	if (m_attach_place_idx != SCOPE_ATTACH_IDX) {
		ret = g_player_hud->anim_play(m_attach_place_idx, M.mid, bMixIn, md, speed);
	}

	if (m_model->dcast_PKinematicsAnimated())
	{
		IKinematicsAnimated* ka = m_model->dcast_PKinematicsAnimated();

		shared_str item_anm_name;
		if (anm->m_base_name != anm->m_additional_name)
			item_anm_name = anm->m_additional_name;
		else
			item_anm_name = M.name;

		MotionID M2 = ka->ID_Cycle_Safe(item_anm_name);
		if (!M2.valid())
			M2 = ka->ID_Cycle_Safe("idle");
		else if (bDebug)
			Msg("playing item animation [%s]", item_anm_name.c_str());

		R_ASSERT3(M2.valid(), make_string("model has no motion [idle], section %s", m_sect_name.c_str()).c_str(), pSettings->r_string(m_sect_name, "item_visual"));

		u16 root_id = m_model->LL_GetBoneRoot();
		CBoneInstance& root_binst = m_model->LL_GetBoneInstance(root_id);
		root_binst.set_callback_overwrite(TRUE);
		root_binst.mTransform.identity();
		if (m_attach_place_idx == SCOPE_ATTACH_IDX) {
			float s = m_parent->attached_item(0)->attach_scale();
			root_binst.mTransform.scale(s, s, s);
		}

		u16 pc = ka->partitions().count();
		for (u16 pid = 0; pid < pc; ++pid)
			CBlend* B = ka->PlayCycle(pid, M2, (!!bMixIn && bMixIn2), 0, 0, 0, speed);

		m_model->CalculateBones_Invalidate();
	}

	if (m_attach_place_idx == SCOPE_ATTACH_IDX) {
		return ret;
	}

	R_ASSERT2(m_parent_hud_item, "parent hud item is NULL");
	if (m_parent_hud_item->has_object()) {
		CPhysicItem& parent_object = m_parent_hud_item->object();
		//R_ASSERT2		(parent_object, "object has no parent actor");
		//CObject*		parent_object = static_cast_checked<CObject*>(&m_parent_hud_item->object());

		if (IsGameTypeSingle() && parent_object.H_Parent() == Level().CurrentControlEntity())
		{
			CActor* current_actor = static_cast_checked<CActor*>(Level().CurrentControlEntity());
			VERIFY(current_actor);

			string_path ce_path;
			string_path anm_name;
			strconcat(sizeof(anm_name), anm_name, "camera_effects\\weapon\\", M.name.c_str(), ".anm");
			if (FS.exist(ce_path, "$game_anims$", anm_name))
			{
				int rand = ::Random.randI(5000, 10000);
				CAnimatorCamEffector* e = xr_new<CHudMotionCamEffector>();
				e->SetType(ECamEffectorType(rand));
				e->SetHudAffect(false);
				e->SetCyclic(false);
				e->Start(anm_name);
				current_actor->Cameras().AddCamEffector(e);
			}
		}
	}
	return ret;
}

u16 attachable_hud_item::get_motion_flag(const shared_str &anm_name_b)
{

    if (m_model->dcast_PKinematicsAnimated())
    {
        IKinematicsAnimated *ka = m_model->dcast_PKinematicsAnimated();

        MotionID M2 = ka->ID_Cycle_Safe(anm_name_b);
        if (!M2.valid())
            return 65535;

        R_ASSERT3(M2.valid(), make_string("model has no motion [idle], section %s", m_sect_name.c_str()).c_str(), pSettings->r_string(m_sect_name, "item_visual"));
        CMotionDef *m_def = ka->LL_GetMotionDef(M2);
        return m_def->flags;
    }
    return 65535;
}

BOOL attachable_hud_item::set_motion_flag(const shared_str &anm_name_b, u16 fl, BOOL Override)
{

    if (m_model->dcast_PKinematicsAnimated())
    {
        IKinematicsAnimated *ka = m_model->dcast_PKinematicsAnimated();

        MotionID M2 = ka->ID_Cycle_Safe(anm_name_b);
        if (!M2.valid())
            return FALSE;

        R_ASSERT3(M2.valid(), make_string("model has no motion [idle], section %s", m_sect_name.c_str()).c_str(), pSettings->r_string(m_sect_name, "item_visual"));
        CMotionDef *m_def = ka->LL_GetMotionDef(M2);
        if (Override)
            m_def->flags = fl;
        else
        {
            m_def->flags |= fl;
        }
        return TRUE;
    }
    return FALSE;
}

xr_vector<shared_str> attachable_hud_item::ListMotions()
{
    xr_vector<shared_str> ret = {};
    if (m_model->dcast_PKinematicsAnimated())
    {
        IKinematicsAnimated *ka = m_model->dcast_PKinematicsAnimated();
        ret = ka->ListCycles();
    }
    return ret;
}

u32 attachable_hud_item::add_anim_play(const shared_str &anm_name_b, BOOL bMixIn, const CMotionDef *&md, u8 &rnd_idx,
                                       float &speed, bool bMixIn2, anim_play_returns* returns)
{
    player_hud_motion *anm = find_motion(anm_name_b);
    rnd_idx = (u8)Random.randI(anm->m_animations.size());
    const motion_descr &M = anm->m_animations[rnd_idx];
    if (speed == 1.f)
        speed = anm->m_anim_speed != 0.f ? anm->m_anim_speed : 1.f;

    anim_play_returns foo;
    anim_play_returns *temp = &foo;

    u16 mode = 0;
    if (returns != nullptr)
    {
        mode = returns->mode;
    }

    u32 ret = 0;
    if (m_attach_place_idx != SCOPE_ATTACH_IDX)
    {
        if (mode != 2)
            temp->anim_time_hands = g_player_hud->add_anim_play(m_attach_place_idx, M.mid, bMixIn, md, speed, u16(-1), temp);
    }

    if (m_model->dcast_PKinematicsAnimated() && (mode != 3))
    {
        IKinematicsAnimated *ka = m_model->dcast_PKinematicsAnimated();

        shared_str item_anm_name;
        if (anm->m_base_name != anm->m_additional_name)
            item_anm_name = anm->m_additional_name;
        else
            item_anm_name = M.name;

        MotionID M2 = ka->ID_Cycle_Safe(item_anm_name);
        if (!M2.valid())
            M2 = ka->ID_Cycle_Safe("idle");
        else if (bDebug)
            Msg("playing item animation [%s]", item_anm_name.c_str());

        R_ASSERT3(M2.valid(), make_string("model has no motion [idle], section %s", m_sect_name.c_str()).c_str(), pSettings->r_string(m_sect_name, "item_visual"));

        u16 root_id = m_model->LL_GetBoneRoot();
        CBoneInstance &root_binst = m_model->LL_GetBoneInstance(root_id);
        root_binst.set_callback_overwrite(TRUE);
        root_binst.mTransform.identity();
        if (m_attach_place_idx == SCOPE_ATTACH_IDX)
        {
            float s = m_parent->attached_item(0)->attach_scale();
            root_binst.mTransform.scale(s, s, s);
        }

        u16 pc = ka->partitions().count();
        for (u16 pid = 0; pid < pc; ++pid)
            {
                CBlend *B = ka->PlayCycle(pid, M2, (!!bMixIn && bMixIn2), 0, 0, 2, speed);
                u16 Add_ID = B ? B->Add_ID : 0;
                temp->Item_BlendID.push_back(Add_ID);
                //Msg("adding blend id [%d], new size of vec is [%d]", B->Add_ID, temp->Item_BlendID.size());
            }

        m_model->CalculateBones_Invalidate();

        md = ka->LL_GetMotionDef(M2);
        VERIFY(md);
        if (md->flags & esmStopAtEnd)
        {
            CMotion *_M = ka->LL_GetRootMotion(M2);
            temp->anim_time_item = iFloor(0.5f + 1000.f * _M->GetLength() / (md->Dequantize(md->speed) * speed));
        }
        else
            temp->anim_time_item = 0;
    }

    if (returns != nullptr)
    {
        *returns = *temp;
    }

    if (m_attach_place_idx == SCOPE_ATTACH_IDX)
    {
        return ret;
    }

    R_ASSERT2(m_parent_hud_item, "parent hud item is NULL");
    if (m_parent_hud_item->has_object())
    {
        CPhysicItem &parent_object = m_parent_hud_item->object();
        //R_ASSERT2		(parent_object, "object has no parent actor");
        //CObject*		parent_object = static_cast_checked<CObject*>(&m_parent_hud_item->object());

        if (IsGameTypeSingle() && parent_object.H_Parent() == Level().CurrentControlEntity())
        {
            CActor *current_actor = static_cast_checked<CActor *>(Level().CurrentControlEntity());
            VERIFY(current_actor);

            string_path ce_path;
            string_path anm_name;
            strconcat(sizeof(anm_name), anm_name, "camera_effects\\weapon\\", M.name.c_str(), ".anm");
            if (FS.exist(ce_path, "$game_anims$", anm_name))
            {
                int rand = ::Random.randI(5000, 10000);
                CAnimatorCamEffector *e = xr_new<CHudMotionCamEffector>();
                e->SetType(ECamEffectorType(rand));
                e->SetHudAffect(false);
                e->SetCyclic(false);
                e->Start(anm_name);
                current_actor->Cameras().AddCamEffector(e);
            }
        }
    }
    return ret;
}

void attachable_hud_item::ClearAddBlends(anim_play_returns *returns)
{
    IKinematicsAnimated *ka = m_model->dcast_PKinematicsAnimated();
    // clear blends for each partition
    anim_play_returns *ret = returns;
    bool empty = false;
    anim_play_returns temp;
    if (ret == nullptr)
    {
        IntVec item_id;
        item_id.resize(ka->partitions().count());
        IntVec m_model_id;
        m_model_id.resize(g_player_hud->m_model->partitions().count());
        IntVec m_model_2_id;
        m_model_2_id.resize(g_player_hud->m_model_2->partitions().count());
        temp = {0, 0, m_model_id, m_model_2_id, item_id, 0};
        ret = &temp;
        empty = true;
    }
    u16 pcI = ka->partitions().count();
    for (u16 pid = 0; pid < pcI; ++pid)
    {
        u16 blend_id = 0;
        if ((ret->Item_BlendID.size() == 0) && !empty)
        {
            break;
        }
        else
        {
            if (pid < ret->Item_BlendID.size())
                blend_id = ret->Item_BlendID[pid];
            else
                if (!empty)
                    break;
        }

        if (!blend_id && !empty)
            continue;

        if (ret->mode != 3)
            ka->CloseAddCycles(pid, blend_id); // visual model
    }

    u16 pcR = g_player_hud->m_model->partitions().count();
    for (u16 pid = 0; pid < pcR; ++pid)
    {
        if ((ret->m_model_blend_id.size() == 0) && !empty)
            break;
        // not too sure if this is the best idea for this but oh well
        u16 blend_id = 0;

        if ((pid+1) > (ret->m_model_blend_id.size()))
        {
            if (!empty)
                break;
        }
        else
            blend_id = ret->m_model_blend_id[pid];

        if (!blend_id && !empty)
            continue;

        if (ret->mode != 2)
            g_player_hud->m_model->CloseAddCycles(pid, blend_id); // right arm
    }

    u16 pcL = g_player_hud->m_model_2->partitions().count();
    for (u16 pid = 0; pid < pcL; ++pid)
    {
        if ((ret->m_model_2_blend_id.size() == 0) && !empty)
            break;
        // not too sure if this is the best idea for this but oh well
        u16 blend_id = 0;
        if ((pid+1) > (ret->m_model_2_blend_id.size()))
        {
            if (!empty)
                break;
        }
        else
            blend_id = ret->m_model_2_blend_id[pid];

        if (!blend_id && !empty)
            continue;

        if (ret->mode != 2)
            g_player_hud->m_model_2->CloseAddCycles(pid, blend_id); // left arm
    }
}

BOOL attachable_hud_item::load_single_motion(shared_str sect_name, shared_str alias, shared_str hand_anim, shared_str item_anim)
{
    if (m_parent->create_hand_motion(sect_name, alias, hand_anim, item_anim))
        return TRUE;
    return FALSE;
}

BOOL player_hud::create_hand_motion(shared_str section, shared_str alias, shared_str hand_anim, shared_str item_anim)
{
    // load a new motion for an already initiated item section
    for (hand_motions *phm : m_hand_motions)
    {
        if (phm->section == section)
        {
            return phm->pm.load_single_motion(m_model, alias, hand_anim, item_anim);
        }
    }

    // otherwise create a new container for the section
   	hand_motions *res = xr_new<hand_motions>();
    res->section = section;
    res->pm.load(m_model, section);
    m_hand_motions.push_back(res);
    return res->pm.load_single_motion(m_model, alias, hand_anim, item_anim);
}

player_hud::player_hud()
{
	m_model = nullptr;
	m_model_2 = nullptr;

	m_attached_items[0] = nullptr;
	m_attached_items[1] = nullptr;
	m_attached_items[SCOPE_ATTACH_IDX] = nullptr;
	m_attach_offset.identity();
	m_attach_offset_2.identity();
	m_transform.identity();
	m_transform_prev.identity();
	m_transform_2.identity();
	m_ik_shoulder_reference[0].identity();
	m_ik_shoulder_reference[1].identity();
	m_transform_2_prev.identity();
	m_adjust_mode = false;
	script_anim_part = u8(-1);
	script_anim_last_part = u8(-1);
	script_anim_keep_freelook[0] = false;
	script_anim_keep_freelook[1] = false;
	script_anim_offset_factor = 0.f;
	script_anim_lock_camera = 0.f;
	script_anim_offset[0].set(0.f, 0.f, 0.f);
	script_anim_offset[1].set(0.f, 0.f, 0.f);
	m_item_pos.identity();
	script_override_arms = false;
	script_anim_item_model = nullptr;
	override_hand_pose[0] = false;
	override_hand_pose[1] = false;
	for (int side = 0; side != 2; ++side)
	{
		m_parkour_ik[side] = parkour_ik_arm();
		m_parkour_ik_palm_offset[side].set(0.f, 0.f, 0.f);
	}
	m_bare_hands_motions = nullptr;
	m_bare_hands_idle = u8(-1);
	m_bare_hands_live = false;
	m_bare_hands_replay = false;

	//Bone Callback Params
	m_bone_callback_params.insert(mk_pair(r_finger0, xr_new<BoneCallbackParams>()));
	m_bone_callback_params.insert(mk_pair(r_finger01, xr_new<BoneCallbackParams>()));
	m_bone_callback_params.insert(mk_pair(r_finger02, xr_new<BoneCallbackParams>()));
	//m_bone_callback_params.insert(mk_pair(bip01_r_finger1, xr_new<BoneCallbackParams>()));
	//m_bone_callback_params.insert(mk_pair(bip01_r_finger11, xr_new<BoneCallbackParams>()));
	//m_bone_callback_params.insert(mk_pair(bip01_r_finger12, xr_new<BoneCallbackParams>()));

	for (int i = 0; i < 8; ++i)
	{
		m_ik_transforms[i].first.identity();
		m_ik_transforms[i].second = false;
	}

	//Movement Layers
	m_movement_layers.reserve(move_anms_end);

	for (int i = 0; i < move_anms_end; i++)
	{
		movement_layer* anm = xr_new<movement_layer>();

		char temp[20];
		string512 tmp;
		strconcat(sizeof(temp), temp, "movement_layer_", std::to_string(i).c_str());

		if (pSettings->line_exist("hud_movement_layers", temp))
		{
			LPCSTR layer_def = pSettings->r_string("hud_movement_layers", temp);
			R_ASSERT2(_GetItemCount(layer_def) > 0, make_string("Wrong definition for [hud_movement_layers] %s", temp));

			_GetItem(layer_def, 0, tmp);
			anm->Load(tmp);
			_GetItem(layer_def, 1, tmp);
			anm->anm->Speed() = (atof(tmp) ? atof(tmp) : 1.f);
			_GetItem(layer_def, 2, tmp);
			anm->m_power = (atof(tmp) ? atof(tmp) : 1.f);
		}

		m_movement_layers.push_back(anm);
	}
}

player_hud::~player_hud()
{
	IRenderVisual* v = m_model->dcast_RenderVisual();
	::Render->model_Delete(v);
	m_model = nullptr;

	v = m_model_2->dcast_RenderVisual();
	::Render->model_Delete(v);
	m_model_2 = nullptr;

	delete_script_anim_item_model();

	delete_data(m_hand_motions);
	delete_data(m_script_layers);
	delete_data(m_movement_layers);
	delete_data(m_bone_callback_params);

	g_blend_move_anims_override = -1;
}

void player_hud::FingerCallback(CBoneInstance* B)
{
	BoneCallbackParams* params = static_cast<BoneCallbackParams*>(B->callback_param());

	Fvector& target = params->m_target;
	Fvector& current = params->m_current;

	if (!target.similar(current))
	{
		Fvector diff[2];
		diff[0] = target;
		diff[0].sub(current);
		diff[0].mul(Device.fTimeDelta / .1f);
		current.add(diff[0]);
	}
	else
		current.set(target);

	Fmatrix rotation;
	rotation.identity();
	rotation.rotateX(current.x);

	Fmatrix rotation_y;
	rotation_y.identity();
	rotation_y.rotateY(current.y);
	rotation.mulA_43(rotation_y);

	rotation_y.identity();
	rotation_y.rotateZ(current.z);
	rotation.mulA_43(rotation_y);

	B->mTransform.mulB_43(rotation);
}

static void ApplyHandIK(CBoneInstance* B, xr_pair<Fmatrix, bool>* pair)
{
	if (g_player_hud->attached_item(1) && pair < &g_player_hud->m_ik_transforms[4]) return;
	const int arm = int(pair - g_player_hud->m_ik_transforms) / 4;
	if (!g_player_hud->m_arm_ik[arm].enabled) return;
	if (!pair->second) return;

	B->mTransform = pair->first;
}

void IKHandCallback(CBoneInstance* B)
{
	ApplyHandIK(B, static_cast<xr_pair<Fmatrix, bool>*>(B->callback_param()));
}

bool force_hands_bone_parts = false;

void player_hud::ParkourIKCallback(CBoneInstance* B)
{
	parkour_ik_bone* cb = static_cast<parkour_ik_bone*>(B->callback_param());
	if (cb && cb->hand_ik)
		ApplyHandIK(B, cb->hand_ik);
	if (!cb || !cb->hud || !cb->hud->m_parkour_ik_applying)
		return;
	parkour_ik_arm& arm = cb->hud->m_parkour_ik[cb->left ? 1 : 0];
	if (!arm.valid || arm.weight <= 0.001f)
		return;

	IKinematics* K = cb->left ? cb->hud->m_model_2->dcast_PKinematics() : cb->hud->m_model->dcast_PKinematics();
	if (!K)
		return;
	if (cb->wrist)
	{
        if (!arm.orient) return;
        Fquaternion current, target, blended;
        current.set(B->mTransform);target.set(arm.hand_rotation);
        blended.slerp(current,target,arm.weight);
        Fmatrix rotation;rotation.rotation(blended);
        B->mTransform.i=rotation.i;B->mTransform.j=rotation.j;B->mTransform.k=rotation.k;
		return;
	}
	// Bone callbacks receive model-space matrices, including the parent.
	// Rotate the actual child offset, not an assumed local +Z bone axis.
	Fvector current, desired;
	B->mTransform.transform_dir(current, cb->upper ? arm.upper_axis : arm.lower_axis);
	desired.sub(cb->upper ? arm.elbow : arm.target, B->mTransform.c);
	Fmatrix delta;
	if (parkour_ik_from_to(delta, current, desired))
	{
		delta.transform_dir(B->mTransform.i);
		delta.transform_dir(B->mTransform.j);
		delta.transform_dir(B->mTransform.k);
	}
}

void player_hud::sync_parkour_motion()
{
    auto* actor=Actor();
    if (!m_parkour_phase_sync || !ParkourMotionPlaying() || !actor || !actor->Parkour().Active()) return;
    const auto& parkour=actor->Parkour();
    const float reach=clampr(float(Device.dwTimeGlobal-m_parkour_reach_started) /
        (1000.f*m_parkour_reach_duration),0.f,1.f);
    m_parkour_reach_weight=reach*reach*(3.f-2.f*reach);
    // Reach uses real time; support follows traversal.
    const float phase=parkour.Reaching() ? m_parkour_reach_fraction*m_parkour_reach_weight :
        m_parkour_reach_fraction+(1.f-m_parkour_reach_fraction)*parkour.Progress();
    IKinematicsAnimated* models[2]={m_model,m_model_2};
    for (int side=0;side<2;++side)
    {
        auto& arm=m_parkour_ik[side];
        arm.motion_phase=phase;
        auto* model=models[side];
        for (u16 part=0;part<model->partitions().count();++part)
            for (u32 index=0;index<model->LL_PartBlendsCount(part);++index)
            {
                CBlend* blend=model->LL_PartBlend(part,index);
                if (!blend || blend->motionID!=m_parkour_motion) continue;
                blend->speed=0.f;
                blend->timeCurrent=blend->timeTotal*clampr(arm.motion_phase,0.f,.999f);
            }
    }
}

float player_hud::parkour_entry_offset() const
{
    // 1 at clip start (arms held down below the view) -> 0 once raised to the ledge.
    const float t=clampr(float(Device.dwTimeGlobal-m_parkour_reach_started)/(1000.f*m_parkour_entry_duration),0.f,1.f);
    return 1.f-t*t*(3.f-2.f*t);
}

void player_hud::StopParkourMotion()
{
    if (ParkourMotionPlaying() && !m_parkour_exit_started) m_parkour_exit_started=_max(1u,Device.dwTimeGlobal);
}

bool player_hud::update_parkour_exit()
{
    // A move that ended with hands still in view (missed grab, slip, cancel) lowers
    // them from their last held pose down and back out of sight, then stops the clip.
    if (!ParkourMotionPlaying()) { m_parkour_exit_started=0; return false; }
    const float t=clampr(float(Device.dwTimeGlobal-m_parkour_exit_started)/(1000.f*m_parkour_exit_duration),0.f,1.f);
    const float u=t*t*(3.f-2.f*t);
    Fmatrix* transforms[2]={&m_transform,&m_transform_2};
    IKinematics* models[2]={m_model->dcast_PKinematics(),m_model_2->dcast_PKinematics()};
    for (int side=0;side<2;++side)
    {
        if (!parkour_arm(side)) continue;
        const auto& arm=m_parkour_ik[side];
        const float away=arm.applied_release+(1.f-arm.applied_release)*u;
        Fvector worldShift;transforms[side]->transform_dir(worldShift,arm.applied_shift);
        transforms[side]->c.add(worldShift);
        transforms[side]->c.mad(Device.vCameraTop,-m_parkour_release_tuck.x*away);
        transforms[side]->c.mad(Device.vCameraDirection,-m_parkour_release_tuck.y*away);
    }
    m_parkour_ik_applying=true;
    for (auto* k : models) { k->CalculateBones_Invalidate(); k->CalculateBones(TRUE); }
    m_parkour_ik_applying=false;
    if (t>=1.f) { m_parkour_exit_started=0; StopScriptAnim(); }
    return true;
}

void player_hud::update_parkour_ik()
{
    CActor* actor = Actor();
    // Whatever ended the move, hands still playing leave view downwards.
    if (ParkourMotionPlaying() && !(actor && actor->Parkour().Active())) StopParkourMotion();
    if (m_parkour_exit_started && update_parkour_exit()) return;
    if (!actor || !ParkourMotionPlaying() || !actor->Parkour().Active() || !actor->Parkour().HandsEnabled())
    {
        // A clip without hand IK still rises from below and pushes off out of view.
        const bool unguided=actor && ParkourMotionPlaying() && actor->Parkour().Active();
        const float away=unguided ? _max(parkour_entry_offset(),actor->Parkour().HandRelease()) : 0.f;
        Fmatrix* transforms[2]={&m_transform,&m_transform_2};
        for (int side=0;side<2;++side)
        {
            auto& arm=m_parkour_ik[side];
            arm.valid=false;arm.weight=0.f;arm.palm_calibrated=false;arm.shoulder_shift.set(0.f,0.f,0.f);
            arm.applied_shift.set(0.f,0.f,0.f);arm.applied_release=away;
            if (away<=0.f || !parkour_arm(side)) continue;
            transforms[side]->c.mad(Device.vCameraTop,-m_parkour_release_tuck.x*away);
            transforms[side]->c.mad(Device.vCameraDirection,-m_parkour_release_tuck.y*away);
        }
        return;
    }
    const float entry=parkour_entry_offset();
    auto& parkour = actor->Parkour();
    IKinematics* models[2] = {m_model->dcast_PKinematics(), m_model_2->dcast_PKinematics()};
    Fmatrix* transforms[2] = {&m_transform, &m_transform_2};
    Fvector contactTargets[2];
    float reachExcess[2]={-1.f,-1.f};
    for (int side = 0; side < 2; ++side)
    {
        auto& arm = m_parkour_ik[side];
        Fvector world, normal;
        auto* k = models[side];
        if (!parkour_arm(side) || !arm.callbacks_owned || arm.wrist_bone == BI_NONE ||
            k->LL_GetBoneInstance(arm.upper).callback() != ParkourIKCallback ||
            k->LL_GetBoneInstance(arm.lower).callback() != ParkourIKCallback ||
            !parkour.HandTarget(side == 1, world, normal))
        { arm.valid = false; arm.weight = 0.f; continue; }

        // HUD and world render at different FOVs. Preserve the world contact's
        // screen position at its depth before converting to arm model space.
        // Scaling the whole arm instead shrinks it and exposes the sleeve ends.
        Fvector view;
        Device.mView.transform_tiny(view, world);
        const float depth=view.z, aboveEyes=view.y;
        if (!_valid(view) || _abs(Device.mProjectHud._11) < EPS || _abs(Device.mProjectHud._22) < EPS)
        { arm.valid = false; arm.weight = 0.f; continue; }
        const float sx=Device.mProject._11/Device.mProjectHud._11;
        const float sy=Device.mProject._22/Device.mProjectHud._22;
        view.x*=sx;view.y*=sy;
        Fmatrix inverseView;inverseView.invert(Device.mView);
        inverseView.transform_tiny(world,view);
        Fmatrix inverseHud; inverseHud.invert(*transforms[side]);
        Fvector target; inverseHud.transform_tiny(target,world);
        Fvector facing=parkour.HandDirection(side==1);
        Device.mView.transform_dir(normal);Device.mView.transform_dir(facing);
        normal.x/=sx;normal.y/=sy;facing.x*=sx;facing.y*=sy;
        inverseView.transform_dir(normal);inverseView.transform_dir(facing);
        inverseHud.transform_dir(normal);inverseHud.transform_dir(facing);
        normal.normalize_safe();facing.mad(normal,-facing.dotproduct(normal));facing.normalize_safe();
        Fvector across;across.crossproduct(normal,facing).normalize_safe();
        const Fvector& offset=m_parkour_ik_palm_offset[side];
        target.mad(across,offset.x);target.mad(normal,offset.y);target.mad(facing,offset.z);

        const Fmatrix& upper = k->LL_GetTransform(arm.upper);
        const Fmatrix& lower = k->LL_GetTransform(arm.lower);
        const Fvector shoulder = upper.c, elbow = lower.c, wrist = k->LL_GetTransform(arm.wrist_bone).c;
        Fvector upperOffset, lowerOffset;
        upperOffset.sub(elbow, shoulder); lowerOffset.sub(wrist, elbow);
        const float a = upperOffset.magnitude(), b = lowerOffset.magnitude();
        if (a < .01f || b < .01f) { arm.valid = false; continue; }
        // Settle a bounded shoulder reach before contact, then keep that offset
        // attached to the torso. Chasing the target every frame detaches sleeves.
        Fvector shoulderToTarget; shoulderToTarget.sub(target,shoulder);
        const float targetDistance=shoulderToTarget.magnitude();
        reachExcess[side]=targetDistance-(a+b);
        if (parkour.Reaching())
        {
            arm.shoulder_shift.set(0.f,0.f,0.f);
            if (targetDistance>a+b-.02f)
            {
                arm.shoulder_shift=shoulderToTarget;
                arm.shoulder_shift.mul(_min(parkour.ShoulderAdjustment(),
                    targetDistance-(a+b-.02f))/targetDistance);
            }
        }
        Fvector shift=arm.shoulder_shift;
        float release=0.f;
        if (!parkour.Reaching())
        {
            // The palm stays planted while the body travels past it. Beyond arm
            // length the arm is carried with the planted hand (down and back as
            // the body rises over the edge) instead of letting go mid-traversal.
            Fvector free;free.sub(target,shoulder);free.sub(shift);
            const float over=free.magnitude()-(a+b-.01f);
            if (over>0.f) shift.mad(free,_min(over,.8f)/free.magnitude());
            // Push off when the body's arms can no longer hold (planned on the path),
            // so first-person hands leave the edge exactly when the body's do.
            release=parkour.HandRelease(side==1 ? 0 : 1); // HUD [1] is the left hand
            // As the body goes up and over, the edge passes under the eyes: a hand
            // pinned to it would sweep back around the camera. It lets go first. An
            // edge still above the eyes (hanging, or grabbed overhead against a fence)
            // is held, however close.
            if (m_parkour_release_depth>0.f && aboveEyes<-.05f)
                arm.early_release=_max(arm.early_release,clampr((m_parkour_release_depth-depth)/.2f,0.f,1.f));
            release=_max(release,arm.early_release);
        }
        Fvector worldShift;transforms[side]->transform_dir(worldShift,shift);
        transforms[side]->c.add(worldShift);target.sub(shift);
        // Entry: the arms rise from below the view while reaching (up for high
        // ledges, forward for low ones). Push-off: the hand leaves the edge with
        // its arm, down and back along the view, out of sight behind the body.
        const float away=_max(release,entry);
        arm.applied_shift=shift;arm.applied_release=away;
        if (away>0.f)
        {
            transforms[side]->c.mad(Device.vCameraTop,-m_parkour_release_tuck.x*away);
            transforms[side]->c.mad(Device.vCameraDirection,-m_parkour_release_tuck.y*away);
        }
        contactTargets[side] = target;
        Fmatrix inverseBone;
        arm.orient=false;
        if (arm.finger_bone!=BI_NONE && arm.index_bone!=BI_NONE && arm.little_bone!=BI_NONE &&
            k->LL_GetBoneInstance(arm.wrist_bone).callback()==ParkourIKCallback)
        {
            if (!arm.palm_calibrated)
            {
                Fvector fingers, width, palm;
                fingers.sub(k->LL_GetTransform(arm.finger_bone).c,wrist);
                width.sub(k->LL_GetTransform(arm.little_bone).c,k->LL_GetTransform(arm.index_bone).c);
                palm.crossproduct(fingers,width);
                if (side==1) palm.invert();
                if (fingers.square_magnitude()>EPS_S && palm.square_magnitude()>EPS_S*EPS_S)
                {
                    inverseBone.invert(k->LL_GetTransform(arm.wrist_bone));
                    inverseBone.transform_dir(arm.finger_axis,fingers);arm.finger_axis.normalize();
                    inverseBone.transform_dir(arm.palm_axis,palm);arm.palm_axis.normalize();
                    arm.palm_calibrated=true;
                }
            }
            if (arm.palm_calibrated && across.square_magnitude()>EPS_S)
            {
                Fvector localAcross;localAcross.crossproduct(arm.palm_axis,arm.finger_axis).normalize();
                arm.hand_rotation.identity();
                auto axis = [&](Fvector& out,float x,float y,float z)
                {out.set(across);out.mul(x);out.mad(normal,y);out.mad(facing,z);};
                axis(arm.hand_rotation.i,localAcross.x,arm.palm_axis.x,arm.finger_axis.x);
                axis(arm.hand_rotation.j,localAcross.y,arm.palm_axis.y,arm.finger_axis.y);
                axis(arm.hand_rotation.k,localAcross.z,arm.palm_axis.z,arm.finger_axis.z);
                arm.orient=true;
            }
        }
        inverseBone.invert(upper); inverseBone.transform_dir(arm.upper_axis, upperOffset);
        inverseBone.invert(lower); inverseBone.transform_dir(arm.lower_axis, lowerOffset);
        Fvector correction; correction.sub(target, wrist);
        // Bone lengths already constrain reach. Clamping this correction after
        // contact pulls both wrists back toward the clip's centered hand pose.
        // Released hands keep their planted pose while the push-off carries them
        // away; fading to the clip would raise them into the air mid-traversal.
        float desiredWeight=parkour.HandWeight();
        if (m_parkour_phase_sync)
            desiredWeight=parkour.Reaching() ? m_parkour_reach_weight : 1.f;
        const bool smoothRelease=m_parkour_phase_sync && m_parkour_release_smoothing>0.f;
        const float response=1.f-expf(-Device.fTimeDelta/
            (smoothRelease ? m_parkour_release_smoothing : .06f));
        if (parkour.Reaching()) arm.weight = desiredWeight;
        else arm.weight += (desiredWeight - arm.weight)*response;
        target.mad(wrist, correction, arm.weight);
        Fvector direction; direction.sub(target, shoulder);
        float distance = direction.magnitude();
        if (distance < EPS) { arm.valid = false; continue; }
        direction.div(distance);
        distance = clampr(distance, _abs(a - b) + .001f, a + b - .001f);
        target.mad(shoulder, direction, distance);
        // Keep the authored elbow side; normal/side axes only resolve a straight
        // arm's degenerate plane. No right-arm sign inversion or elbow flipping.
        Fvector pole = upperOffset;
        pole.mad(direction, -pole.dotproduct(direction));
        if (pole.square_magnitude() < .00001f)
        {
            pole = normal; pole.mad(direction, -pole.dotproduct(direction));
        }
        if (pole.square_magnitude() < .00001f)
        {
            pole.set(1.f, 0.f, 0.f);
            if (_abs(direction.x) > .9f) pole.set(0.f, 0.f, 1.f);
            pole.mad(direction, -pole.dotproduct(direction));
        }
        pole.normalize();
        const float along = (a*a - b*b + distance*distance) / (2.f*distance);
        const float height = sqrtf(_max(0.f, a*a - along*along));
        arm.elbow.mad(shoulder, direction, along);
        arm.elbow.mad(pole, height);
        arm.target = target;
        arm.valid = true;
    }
    // Temporary reach/FOV/bone failures must not permanently stop both hands.
    // The controller validates real ledge contacts; IK recovers on later frames.
    m_parkour_ik_applying = true;
    for (auto* k : models) { k->CalculateBones_Invalidate(); k->CalculateBones(TRUE); }
    m_parkour_ik_applying = false;
    if(parkour.Reaching())
    {
        // The pull waits until the arms have risen into view and touched.
        bool touching=entry<=.05f;
        float worstError=0.f, worstExcess=-flt_max;
        for(int side=0;side<2;++side)
        {
            if (!parkour_arm(side)) continue; // that arm keeps its item, it touches nothing
            const auto& arm=m_parkour_ik[side];
            // 9 marks an arm whose IK did not run this frame.
            const float error=arm.valid ?
                models[side]->LL_GetTransform(arm.wrist_bone).c.distance_to(contactTargets[side]) : 9.f;
            worstError=_max(worstError,error);worstExcess=_max(worstExcess,reachExcess[side]);
            // The grab was decided in world space; this only times the pull to the
            // rendered reach. Wrist error is diagnostics, not a pass/fail gate.
            if(!arm.valid || arm.weight<.90f)
                touching=false;
        }
        ParkourReportReach(worstError,worstExcess);
        parkour.ConfirmHandContact(touching);
    }
}

void player_hud::load(const shared_str& player_hud_sect, bool force)
{
	if (!force && player_hud_sect == m_sect_name) return;

	shared_str prev_sect = m_sect_name;
	m_sect_name = player_hud_sect;

	if (script_override_arms)
	{
		notify_hands_changed(prev_sect);
		return;
	}

	if (m_model)
	{
		IRenderVisual* v = m_model->dcast_RenderVisual();
		::Render->model_Delete(v);
	}
	if (m_model_2)
	{
		IRenderVisual* v = m_model_2->dcast_RenderVisual();
		::Render->model_Delete(v);
	}

	const shared_str& model_name = pSettings->r_string(player_hud_sect, "visual");
	::Render->hud_loading = true;
	force_hands_bone_parts = true;
	m_model = smart_cast<IKinematicsAnimated*>(::Render->model_Create(model_name.c_str()));
	m_model_2 = smart_cast<IKinematicsAnimated*>(::Render->model_Create(pSettings->line_exist(player_hud_sect, "visual_2") ? pSettings->r_string(player_hud_sect, "visual_2") : model_name.c_str()));

    if (m_model)
    {
        IRenderVisual* pVisual = m_model->dcast_RenderVisual();
        if (pVisual)
        {
            pVisual->MarkIgnoreOptimization(TRUE);
            pVisual->setashand();
        }
    }
    if (m_model_2)
    {
        IRenderVisual* pVisual = m_model_2->dcast_RenderVisual();
        if (pVisual)
        {
            pVisual->MarkIgnoreOptimization(TRUE);
            pVisual->setashand();
        }
    }

	bool b_reload = (m_attached_items[0] != nullptr || m_attached_items[1] != nullptr);
	force_hands_bone_parts = false;
	::Render->hud_loading = false;
	setup_hands(player_hud_sect, b_reload);
	notify_hands_changed(prev_sect);
}

void player_hud::setup_hands(const shared_str& player_hud_sect, bool b_reload)
{
	u16 l_arm = m_model->dcast_PKinematics()->LL_BoneID("l_clavicle");
	u16 r_arm = m_model_2->dcast_PKinematics()->LL_BoneID("r_clavicle");

	u16 l_upperarm = m_model_2->dcast_PKinematics()->LL_BoneID("l_upperarm");
	u16 r_upperarm = m_model->dcast_PKinematics()->LL_BoneID("r_upperarm");

	u16 l_forearm = m_model_2->dcast_PKinematics()->LL_BoneID("l_forearm");
	u16 r_forearm = m_model->dcast_PKinematics()->LL_BoneID("r_forearm");

	u16 l_forearm_twist = m_model_2->dcast_PKinematics()->LL_BoneID("l_forearm_twist");
	u16 r_forearm_twist = m_model->dcast_PKinematics()->LL_BoneID("r_forearm_twist");

	u16 l_hand = m_model_2->dcast_PKinematics()->LL_BoneID("l_hand");
	u16 r_hand = m_model->dcast_PKinematics()->LL_BoneID("r_hand");

	m_arm_ik[0].initialized = false;
	m_arm_ik[1].initialized = false;
	m_ik_frame = u32(-1);
	m_arm_ik[0].bones[0] = l_upperarm;
	m_arm_ik[0].bones[1] = l_forearm;
	m_arm_ik[0].bones[2] = l_forearm_twist;
	m_arm_ik[0].bones[3] = l_hand;
	m_arm_ik[1].bones[0] = r_upperarm;
	m_arm_ik[1].bones[1] = r_forearm;
	m_arm_ik[1].bones[2] = r_forearm_twist;
	m_arm_ik[1].bones[3] = r_hand;

	u16 bone_r_finger0 = m_model->dcast_PKinematics()->LL_BoneID("r_finger0");
	u16 bone_r_finger01 = m_model->dcast_PKinematics()->LL_BoneID("r_finger01");
	u16 bone_r_finger02 = m_model->dcast_PKinematics()->LL_BoneID("r_finger02");

	//u16 bone_r_triggerfinger0 = m_model->dcast_PKinematics()->LL_BoneID("bip01_r_finger1");
	//u16 bone_r_triggerfinger01 = m_model->dcast_PKinematics()->LL_BoneID("bip01_r_finger11");
	//u16 bone_r_triggerfinger02 = m_model->dcast_PKinematics()->LL_BoneID("bip01_r_finger12");

	m_model->dcast_PKinematics()->LL_GetBoneInstance(bone_r_finger0).set_callback(bctCustom, FingerCallback, m_bone_callback_params[r_finger0]);
	m_model->dcast_PKinematics()->LL_GetBoneInstance(bone_r_finger01).set_callback(bctCustom, FingerCallback, m_bone_callback_params[r_finger01]);
	m_model->dcast_PKinematics()->LL_GetBoneInstance(bone_r_finger02).set_callback(bctCustom, FingerCallback, m_bone_callback_params[r_finger02]);

	//m_model->dcast_PKinematics()->LL_GetBoneInstance(bone_r_triggerfinger0).set_callback(bctCustom, FingerCallback, m_bone_callback_params[bip01_r_finger1]);
	//m_model->dcast_PKinematics()->LL_GetBoneInstance(bone_r_triggerfinger01).set_callback(bctCustom, FingerCallback, m_bone_callback_params[bip01_r_finger11]);
	//m_model->dcast_PKinematics()->LL_GetBoneInstance(bone_r_triggerfinger02).set_callback(bctCustom, FingerCallback, m_bone_callback_params[bip01_r_finger12]);

	m_model_2->dcast_PKinematics()->LL_GetBoneInstance(l_upperarm).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[0]);
	m_model_2->dcast_PKinematics()->LL_GetBoneInstance(l_forearm).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[1]);
	m_model_2->dcast_PKinematics()->LL_GetBoneInstance(l_forearm_twist).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[2]);
	m_model_2->dcast_PKinematics()->LL_GetBoneInstance(l_hand).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[3]);

	m_model->dcast_PKinematics()->LL_GetBoneInstance(r_upperarm).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[4]);
	m_model->dcast_PKinematics()->LL_GetBoneInstance(r_forearm).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[5]);
	m_model->dcast_PKinematics()->LL_GetBoneInstance(r_forearm_twist).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[6]);
	m_model->dcast_PKinematics()->LL_GetBoneInstance(r_hand).set_callback(bctCustom, IKHandCallback, &m_ik_transforms[7]);

	const LPCSTR names[2][3] = {
		{ "parkour_ik_right_upper", "parkour_ik_right_lower", "parkour_ik_right_wrist" },
		{ "parkour_ik_left_upper", "parkour_ik_left_lower", "parkour_ik_left_wrist" }
	};
	// Parkour arm IK is set up when a traversal mod ships its hands section.
	LPCSTR ik_section = nullptr;
	for (LPCSTR section : {"tt_hands", "item_anm_ledge_grabbing"})
		if (pSettings->section_exist(section)) { ik_section = section; break; }
	const bool parkourConfigured = ik_section != nullptr;
	if (!ik_section) ik_section = player_hud_sect.c_str();
	m_parkour_ik_palm_offset[0] = READ_IF_EXISTS(pSettings, r_fvector3, ik_section, "parkour_ik_right_palm_offset", Fvector().set(0.f, 0.f, 0.f));
	m_parkour_ik_palm_offset[1] = READ_IF_EXISTS(pSettings, r_fvector3, ik_section, "parkour_ik_left_palm_offset", Fvector().set(0.f, 0.f, 0.f));
	IKinematics* ik_models[2] = { m_model->dcast_PKinematics(), m_model_2->dcast_PKinematics() };
	for (int side = 0; side != 2; ++side)
	{
		m_parkour_ik[side] = parkour_ik_arm();
		if (!parkourConfigured) continue;
		for (int bone = 0; bone != 3; ++bone)
		{
			LPCSTR fallback[2][3] = {
				{ "r_upperarm", "r_forearm", "r_hand" },
				{ "l_upperarm", "l_forearm", "l_hand" }
			};
			shared_str configured = READ_IF_EXISTS(pSettings, r_string, ik_section, names[side][bone], fallback[side][bone]);
			u16 id = ik_models[side]->LL_BoneID(configured);
			if (id == BI_NONE)
				id = ik_models[side]->LL_BoneID(fallback[side][bone]);
			if (bone == 0) m_parkour_ik[side].upper = id;
			if (bone == 1) m_parkour_ik[side].lower = id;
			if (bone == 2) m_parkour_ik[side].wrist_bone = id;
		}
        auto finger = [&](LPCSTR shortName,LPCSTR stockName)
        {
            u16 id=ik_models[side]->LL_BoneID(stockName);
            return id==BI_NONE ? ik_models[side]->LL_BoneID(shortName) : id;
        };
        m_parkour_ik[side].index_bone=finger(side==0?"r_finger1":"l_finger1",side==0?"bip01_r_finger1":"bip01_l_finger1");
        m_parkour_ik[side].little_bone=finger(side==0?"r_finger4":"l_finger4",side==0?"bip01_r_finger4":"bip01_l_finger4");
        m_parkour_ik[side].finger_bone=finger(side==0?"r_finger2":"l_finger2",side==0?"bip01_r_finger2":"bip01_l_finger2");
        if(m_parkour_ik[side].finger_bone==BI_NONE)
            m_parkour_ik[side].finger_bone=m_parkour_ik[side].index_bone;
		m_parkour_ik_bones[side * 3] = { this, side == 1, true, false };
		m_parkour_ik_bones[side * 3 + 1] = { this, side == 1, false, false };
		m_parkour_ik_bones[side * 3 + 2] = { this, side == 1, false, true };
		// A bone is free, or carries the game's arm IK, which the parkour callback applies first.
		auto chainable = [&](u16 id) { BoneCallback c = ik_models[side]->LL_GetBoneInstance(id).callback(); return !c || c == IKHandCallback; };
		auto own = [&](u16 id, parkour_ik_bone& bone)
		{
			CBoneInstance& instance = ik_models[side]->LL_GetBoneInstance(id);
			bone.hand_ik = instance.callback() == IKHandCallback ? static_cast<xr_pair<Fmatrix, bool>*>(instance.callback_param()) : nullptr;
			instance.set_callback(bctCustom, ParkourIKCallback, &bone);
		};
		bool can_own_callbacks = m_parkour_ik[side].upper != BI_NONE && m_parkour_ik[side].lower != BI_NONE &&
			m_parkour_ik[side].wrist_bone != BI_NONE &&
			chainable(m_parkour_ik[side].upper) && chainable(m_parkour_ik[side].lower);
		if (can_own_callbacks)
		{
			own(m_parkour_ik[side].upper, m_parkour_ik_bones[side * 3]);
			own(m_parkour_ik[side].lower, m_parkour_ik_bones[side * 3 + 1]);
            if (chainable(m_parkour_ik[side].wrist_bone))
                own(m_parkour_ik[side].wrist_bone, m_parkour_ik_bones[side * 3 + 2]);
        }
        m_parkour_ik[side].callbacks_owned = can_own_callbacks;
	}

	// hides the unused arm meshes
	m_model->dcast_PKinematics()->LL_SetBoneVisible(l_arm, FALSE, TRUE);
	m_model_2->dcast_PKinematics()->LL_SetBoneVisible(r_arm, FALSE, TRUE);

	CInifile::Sect& _sect = pSettings->r_section(player_hud_sect);
	CInifile::SectCIt _b = _sect.Data.begin();
	CInifile::SectCIt _e = _sect.Data.end();
	for (; _b != _e; ++_b)
	{
		if (strstr(_b->first.c_str(), "ancor_") == _b->first.c_str())
		{
			const shared_str& _bone = _b->second;
			m_ancors.push_back(m_model->dcast_PKinematics()->LL_BoneID(_bone));
		}
	}

	for (hand_motions* phm : m_hand_motions)
	{
		phm->pm.m_anims.clear();
		if (pSettings->section_exist(phm->section.c_str()))
			phm->pm.load(m_model, phm->section);
	}

	m_hud_offsets[0].clear();
	m_hud_offsets[1].clear();
	m_bare_hands_idle = u8(-1);

	if (!b_reload)
	{
		m_model->PlayCycle("hand_idle_doun");
		m_model_2->PlayCycle("hand_idle_doun");
	}
	else
	{
		if (m_attached_items[1])
			m_attached_items[1]->m_parent_hud_item->on_outfit_changed();

		if (m_attached_items[0])
			m_attached_items[0]->m_parent_hud_item->on_outfit_changed();
	}

	m_model->dcast_PKinematics()->CalculateBones_Invalidate();
	m_model->dcast_PKinematics()->CalculateBones(TRUE);
	m_model_2->dcast_PKinematics()->CalculateBones_Invalidate();
	m_model_2->dcast_PKinematics()->CalculateBones(TRUE);

	//--DSR-- HeatVision_start
	m_model->dcast_RenderVisual()->MarkAsHot(true);
	m_model_2->dcast_RenderVisual()->MarkAsHot(true);
	//--DSR-- HeatVision_end
}

void player_hud::notify_hands_changed(const shared_str& prev_sect)
{
	if (prev_sect == m_sect_name)
		return;

	LPCSTR now = m_sect_name.size() ? m_sect_name.c_str() : "";
	LPCSTR prev = prev_sect.size() ? prev_sect.c_str() : "";

	::luabind::functor<void> on_hands_changed;
	if (ai().script_engine().functor("_G.CActorHudOnHandsChanged", on_hands_changed))
		on_hands_changed(now, prev);
}

static bool hud_visual_exists(LPCSTR visual)
{
	string_path fn, name;

	if (0 == strext(visual))
		strconcat(sizeof(name), name, visual, ".ogf");
	else
		xr_strcpy(name, sizeof(name), visual);

	return !!FS.exist(visual) || !!FS.exist(fn, "$level$", name) || !!FS.exist(fn, "$game_meshes$", name);
}

static LPCSTR hands_visual_missing_part(IKinematicsAnimated* model, const LPCSTR* bones, u32 bone_count)
{
	IKinematics* kin = model->dcast_PKinematics();

	for (u32 i = 0; i < bone_count; ++i)
	{
		if (kin->LL_BoneID(bones[i]) == BI_NONE)
			return bones[i];
	}

	if (!model->ID_Cycle_Safe("hand_idle_doun").valid())
		return "hand_idle_doun";

	return nullptr;
}

bool player_hud::set_hands_visuals(LPCSTR right_visual, LPCSTR left_visual)
{
	if (!m_sect_name.size())
	{
		Msg("!player_hud::set_hands_visuals called before a hud section is loaded");
		return false;
	}

	if (!right_visual || !right_visual[0])
	{
		Msg("!player_hud::set_hands_visuals called without a right hand visual");
		return false;
	}

	if (!left_visual || !left_visual[0])
		left_visual = right_visual;

	if (!hud_visual_exists(right_visual) || !hud_visual_exists(left_visual))
	{
		Msg("!player_hud::set_hands_visuals cannot find [%s] or [%s]", right_visual, left_visual);
		return false;
	}

	::Render->hud_loading = true;
	force_hands_bone_parts = true;
	IRenderVisual* visual = ::Render->model_Create(right_visual);
	IRenderVisual* visual_2 = ::Render->model_Create(left_visual);
	force_hands_bone_parts = false;
	::Render->hud_loading = false;

	IKinematicsAnimated* model = smart_cast<IKinematicsAnimated*>(visual);
	IKinematicsAnimated* model_2 = smart_cast<IKinematicsAnimated*>(visual_2);

	if (!model || !model_2)
	{
		Msg("!player_hud::set_hands_visuals [%s] or [%s] is not an animated visual", right_visual, left_visual);

		if (visual)
			::Render->model_Delete(visual);

		if (visual_2)
			::Render->model_Delete(visual_2);

		return false;
	}

	// setup_hands binds these bones and plays that idle so a visual without them never replaces the hands
	static const LPCSTR right_parts[] = {"l_clavicle", "r_finger0", "r_finger01", "r_finger02", "r_upperarm", "r_forearm", "r_forearm_twist", "r_hand"};
	static const LPCSTR left_parts[] = {"r_clavicle", "l_upperarm", "l_forearm", "l_forearm_twist", "l_hand"};

	LPCSTR bad_visual = right_visual;
	LPCSTR missing = hands_visual_missing_part(model, right_parts, sizeof(right_parts) / sizeof(right_parts[0]));

	if (!missing)
	{
		bad_visual = left_visual;
		missing = hands_visual_missing_part(model_2, left_parts, sizeof(left_parts) / sizeof(left_parts[0]));
	}

	if (missing)
	{
		Msg("!player_hud::set_hands_visuals [%s] has no [%s], hud section [%s] keeps its hands", bad_visual, missing, m_sect_name.size() ? m_sect_name.c_str() : "");

		::Render->model_Delete(visual);
		::Render->model_Delete(visual_2);

		return false;
	}

	if (m_model)
	{
		IRenderVisual* v = m_model->dcast_RenderVisual();
		::Render->model_Delete(v);
	}
	if (m_model_2)
	{
		IRenderVisual* v = m_model_2->dcast_RenderVisual();
		::Render->model_Delete(v);
	}

	m_model = model;
	m_model_2 = model_2;

	setup_hands(m_sect_name, (m_attached_items[0] != nullptr || m_attached_items[1] != nullptr));

	return true;
}

void player_hud::load_script(LPCSTR section)
{
	script_override_arms = false;
	load(section, true);
	script_override_arms = true;
}

bool player_hud::render_item_ui_query()
{
    if (m_attached_items[0] && m_attached_items[0]->render_item_ui_query()) return true;
    if (m_attached_items[1] && m_attached_items[1]->render_item_ui_query()) return true;

    if (m_attached_items[SCOPE_ATTACH_IDX] && m_attached_items[SCOPE_ATTACH_IDX]->render_item_ui_query()) return true;

    for (auto& pair : *g_actor->GetAttachments())
    {
        script_attachment* att = pair.second;
        if (att->GetType() == eSA_HUD && att->HasUI()) return true;
    }

	return false;
}

void player_hud::render_item_ui()
{
	IUIRender::ePointType bk = UI().m_currentPointType;
	UI().m_currentPointType = IUIRender::pttLIT;
	UIRender->CacheSetCullMode(IUIRender::cmNONE);

	if (m_attached_items[0])
		m_attached_items[0]->render_item_ui();

	if (m_attached_items[1])
		m_attached_items[1]->render_item_ui();

	if (m_attached_items[SCOPE_ATTACH_IDX])
		m_attached_items[SCOPE_ATTACH_IDX]->render_item_ui();

	UIRender->CacheSetCullMode(IUIRender::cmCCW);
	UI().m_currentPointType = bk;

	for (auto& pair : *g_actor->GetAttachments())
	{
		script_attachment* att = pair.second;
		if (att->GetType() == eSA_HUD)
			att->RenderUI();
	}
}

// IK helper: takes an animated bone and direction/position resolved by IK, returns transform that matches
// the IK direction/position and having the closest possible rotation to the animated bone, to avoid twists
static Fmatrix apply_ik_pos_dir(const Fmatrix& animated, const Fvector& from, const Fvector& to, const Fvector& position)
{
	Fvector axis;
	axis.crossproduct(from, to);
	const float cosine = clampr(from.dotproduct(to), -1.f, 1.f);
	float sine = axis.magnitude();
	if (sine > EPS_S)
		axis.div(sine);
	else if (cosine < 0.f)
	{
		Fvector fallback;
		fallback.set(_abs(from.y) < .9f ? 0.f : 1.f, _abs(from.y) < .9f ? 1.f : 0.f, 0.f);
		axis.crossproduct(from, fallback).normalize_safe();
		sine = 0.f;
	}
	else
	{
		Fmatrix result = animated;
		result.c = position;
		return result;
	}

	auto rotate = [&](const Fvector& v)
	{
		Fvector cross, result;
		cross.crossproduct(axis, v);
		result.mul(v, cosine);
		result.mad(cross, sine);
		result.mad(axis, axis.dotproduct(v) * (1.f - cosine));
		return result;
	};
	Fmatrix result = animated;
	result.i = rotate(animated.i);
	result.j = rotate(animated.j);
	result.k = rotate(animated.k);
	result.c = position;
	return result;
}

// IK helper: build pole target from the current animated shoulder, elbow and hand.
static bool animation_ik_pole(const Fmatrix* animated, Fvector& cached_direction,
	bool& direction_valid, Fvector& pole)
{
	Fvector axis, upper;
	axis.sub(animated[3].c, animated[0].c);
	const float distance = axis.magnitude();
	if (distance < EPS_S) return false;
	axis.div(distance);
	upper.sub(animated[1].c, animated[0].c);
	Fvector origin, bend;
	origin.mad(animated[0].c, axis, upper.dotproduct(axis));
	bend.sub(animated[1].c, origin);
	// Near extension the measured bend is unreliable; retain the last valid direction.
	if (bend.magnitude() > _max(EPS_S, upper.magnitude() * .001f))
	{
		cached_direction = bend.normalize_safe();
		direction_valid = true;
	}
	else
	{
		if (!direction_valid) return false;
		bend = cached_direction;
		bend.mad(axis, -bend.dotproduct(axis));
		if (bend.square_magnitude() < EPS_S * EPS_S) return false;
		bend.normalize_safe();
	}
	pole.mad(origin, bend, 1.5f);
	return true;
}

void player_hud::set_arm_ik_enabled(u8 hand, bool enabled)
{
	if (hand > 2) return;
	for (int arm = 0; arm < 2; ++arm)
	{
		if (hand != 2 && arm != 1 - hand) continue;
		ArmIK& state = m_arm_ik[arm];
		if (state.enabled == enabled) continue;
		state.enabled = enabled;
		state.initialized = false;
		for (int bone = 0; bone < 4; ++bone)
			m_ik_transforms[arm * 4 + bone].second = false;
		IKinematicsAnimated* model = arm == 0 ? m_model_2 : m_model;
		if (model) model->dcast_PKinematics()->CalculateBones_Invalidate();
	}
}

// IK helper: solve one arm and apply its bone transforms to the skeleton.
void player_hud::solve_hand_ik(int arm)
{
	ArmIK& state = m_arm_ik[arm];
	const int first = arm * 4;
	IKinematics* K = (arm == 0 ? m_model_2 : m_model)->dcast_PKinematics();
	for (int i = 0; i < 3; ++i)
		m_ik_transforms[first + i].second = false;

	if (ParkourMotionPlaying() && parkour_arm(1 - arm))
		m_ik_transforms[first + 3].second = false;
	else if (state.enabled && m_attached_items[0] && (arm == 1 || !m_attached_items[1]))
	{
		for (int i = 0; i < 4; ++i)
			if (state.bones[i] == BI_NONE)
				return;

		Fmatrix animated[4];
		for (int i = 0; i < 4; ++i)
			K->Bone_GetAnimPos(animated[i], state.bones[i], u8(-1), true);

		const Fmatrix animated_hand = animated[3];

		if (!state.initialized)
		{
			// Fixed bone-frame relationships must not follow the animation under an IK target.
			xr_vector<Fmatrix> bind_pose;
			K->LL_GetBindTransform(bind_pose);
			Fmatrix inverse_bind_forearm;
			inverse_bind_forearm.invert(bind_pose[state.bones[1]]);
			state.wrist_from_forearm.mul_43(inverse_bind_forearm, bind_pose[state.bones[2]]);
			state.hand_from_forearm.mul_43(inverse_bind_forearm, bind_pose[state.bones[3]]);
			state.animation_pole_direction_valid = false;
			state.lengths[0] = animated[0].c.distance_to(animated[1].c);
			state.lengths[1] = animated[1].c.distance_to(animated[3].c);
			state.lengths[2] = animated[1].c.distance_to(animated[2].c);
			if (state.lengths[0] < EPS_S || state.lengths[1] < EPS_S)
				return;

			state.pole.set(0.f, -1.f, 0.f);
			state.initialized = true;
		}

		Fvector animation_pole;
		const bool animation_pole_valid = animation_ik_pole(animated, state.animation_pole_direction,
			state.animation_pole_direction_valid, animation_pole);

		if (ps_hud_ik_compensation)
		{
			// Hand targets follow the final HUD transform; shoulders follow the camera and idle offset.
			const Fmatrix& hud_transform = arm == 0 ? m_transform_2 : m_transform;
			Fmatrix inverse_hud, reference;
			inverse_hud.invert(hud_transform);
			reference.mul_43(inverse_hud, m_ik_shoulder_reference[arm]);
			for (auto& bone : animated) bone.mulA_43(reference);
			if (animation_pole_valid) reference.transform_tiny(animation_pole);
		}

		const Fmatrix target = m_ik_transforms[first + 3].second ? m_ik_transforms[first + 3].first : animated_hand;
		Fvector shoulder = animated[0].c;
		const float upper = state.lengths[0], lower = state.lengths[1];

		Fvector direction, pole, normal;
		direction.sub(target.c, shoulder);
		float distance = direction.magnitude();
		if (distance < EPS_S)
			return;
		direction.div(distance);
		if (ps_hud_ik_tolerance > 0.f && distance + ps_hud_ik_tolerance_offset > upper + lower)
		{
			const float reach = _max(upper + lower - ps_hud_ik_tolerance_offset, _abs(upper - lower) + EPS_S);
			const float shift = _min(distance - reach, ps_hud_ik_tolerance);
			shoulder.mad(direction, shift);
			if (animation_pole_valid)
				animation_pole.mad(direction, shift);
			distance -= shift;
		}
		// Use the animated pole directly. Degenerate poses retain the previous bend plane.
		pole = state.pole;
		if (animation_pole_valid)
			pole.sub(animation_pole, shoulder);
		normal.crossproduct(direction, pole);
		if (normal.square_magnitude() < EPS_S * EPS_S)
		{
			normal.crossproduct(direction, state.pole);
			if (normal.square_magnitude() < EPS_S * EPS_S)
			{
				pole.set(_abs(direction.y) < .9f ? 0.f : 1.f, _abs(direction.y) < .9f ? 1.f : 0.f, 0.f);
				normal.crossproduct(direction, pole);
			}
		}
		normal.normalize_safe();
		state.pole.crossproduct(normal, direction).normalize_safe();

		Fvector elbow, hand;
		if (distance > upper + lower - 1e-5f)
		{
			elbow.mad(shoulder, direction, upper);
			hand.mad(elbow, direction, lower);
		}
		else
		{
			const float cosine = clampr((distance * distance + upper * upper - lower * lower) / (2.f * upper * distance), -1.f, 1.f);
			const float angle = acosf(cosine);
			Fvector cross, rotated;
			cross.crossproduct(normal, direction);
			rotated.mul(direction, cosf(angle));
			rotated.mad(cross, sinf(angle));
			rotated.mad(normal, normal.dotproduct(direction) * (1.f - cosf(angle)));
			rotated.normalize_safe();
			elbow.mad(shoulder, rotated, upper);
			hand = target.c;
		}

		Fmatrix pose[4];
		Fvector directions[2];
		directions[0].sub(elbow, shoulder).normalize_safe();
		directions[1].sub(hand, elbow).normalize_safe();
		Fvector original_upper, original_forearm;
		original_upper.sub(animated[1].c, animated[0].c).normalize_safe();
		original_forearm.sub(animated[3].c, animated[1].c).normalize_safe();
		pose[0] = apply_ik_pos_dir(animated[0], original_upper, directions[0], shoulder);
		pose[1] = apply_ik_pos_dir(animated[1], original_forearm, directions[1], elbow);
		pose[3] = target;
		pose[3].c = hand;

		Fvector wrist;
		wrist.mad(elbow, directions[1], state.lengths[2]);
		// Use the skeleton's fixed wrist/hand frames, not the underlying animation's
		// magazine-grab or reload pose, as the reference for target-driven roll.
		Fmatrix reference_hand;
		pose[2].mul_43(pose[1], state.wrist_from_forearm);
		pose[2].c = wrist;
		reference_hand.mul_43(pose[1], state.hand_from_forearm);
		reference_hand.c = hand;
		const Fvector reference_axes[3] = {reference_hand.i, reference_hand.j, reference_hand.k};
		const Fvector target_axes[3] = {target.i, target.j, target.k};
		float sine = 0.f, cosine = 0.f;
		for (int axis = 0; axis < 3; ++axis)
		{
			Fvector cross;
			cross.crossproduct(reference_axes[axis], target_axes[axis]);
			sine += directions[1].dotproduct(cross);
			cosine += reference_axes[axis].dotproduct(target_axes[axis])
				- directions[1].dotproduct(reference_axes[axis]) * directions[1].dotproduct(target_axes[axis]);
		}
		// atan2 wraps the hand's extra roll to [-PI, PI]; the twist bone receives half.
		const float roll = sine * sine + cosine * cosine > EPS_S * EPS_S
			? atan2f(sine, cosine) * .5f : 0.f;
		auto roll_axis = [&](Fvector& axis)
		{
			Fvector cross, rotated;
			cross.crossproduct(directions[1], axis);
			rotated.mul(axis, cosf(roll));
			rotated.mad(cross, sinf(roll));
			rotated.mad(directions[1], directions[1].dotproduct(axis) * (1.f - cosf(roll)));
			axis = rotated;
		};
		roll_axis(pose[2].i);
		roll_axis(pose[2].j);
		roll_axis(pose[2].k);

		for (int i = 0; i < 4; ++i)
		{
			m_ik_transforms[first + i].first = pose[i];
			m_ik_transforms[first + i].second = true;
		}
	}

	// Re-evaluate without advancing tracks: callbacks update descendants and render matrices.
	K->CalculateBones_Invalidate();
	K->CalculateBones(TRUE);
}

void player_hud::finalize_hands_ik()
{
	if (m_ik_frame == Device.dwFrame)
		return;
	m_ik_frame = Device.dwFrame;

	// Lua registers this after game start; lookup must not auto-load IK scripts during loading.
	::luabind::functor<void> update_target;
	if (ai().script_engine().functor("_G.COnHudIKTarget", update_target))
		update_target();

	// The arms are recalculated with this frame's parkour poses kept.
	m_parkour_ik_applying = true;
	solve_hand_ik(0);
	solve_hand_ik(1);
	m_parkour_ik_applying = false;
}

void player_hud::render_hud(IDSGraphManager* DM)
{
	bool b_r0 = ((m_attached_items[0] && m_attached_items[0]->need_renderable()) || script_anim_part == 0 || script_anim_part == 2);
	bool b_r1 = ((m_attached_items[1] && m_attached_items[1]->need_renderable()) || script_anim_part == 1 || script_anim_part == 2);
	// bare hands are drawn with nothing attached, the cached flag lags one tick behind a motion that just ended
	if (m_bare_hands_live || bare_hands_active())
		b_r0 = b_r1 = true;

	if (!b_r0 && !b_r1) return;

	DM->set_BusTag(ShaderBus::hud_arms);
	DM->add_Dynamic(m_model->dcast_RenderVisual(), &m_transform);
	DM->set_BusTag(ShaderBus::hud_arms2);
	DM->add_Dynamic(m_model_2->dcast_RenderVisual(), &m_transform_2);

	DM->set_BusTag(ShaderBus::hud_item0);
	if (m_attached_items[0])
		m_attached_items[0]->render(DM);

	DM->set_BusTag(ShaderBus::hud_item1);
	if (m_attached_items[1])
		m_attached_items[1]->render(DM);

	DM->set_BusTag(ShaderBus::hud_scope);
	if (m_attached_items[SCOPE_ATTACH_IDX])
		m_attached_items[SCOPE_ATTACH_IDX]->render(DM);

	if (script_anim_item_model)
	{
		DM->set_BusTag(ShaderBus::hud_prop);
		DM->add_Dynamic(script_anim_item_model->dcast_RenderVisual(), &m_item_pos);
	}

	auto& actor_hud_attachments = *g_actor->GetAttachments();
	for (auto& pair : actor_hud_attachments)
		{
			script_attachment* att = pair.second;

			if (att->GetType() == eSA_HUD)
			{
				DM->set_BusTag(att->GetParentBone() < 21 ? ShaderBus::hud_arms2 : ShaderBus::hud_arms);
				att->renderable_Render(DM);
			}
	}
}

#include "../xrEngine/motion.h"

u32 player_hud::motion_length_script(LPCSTR section, LPCSTR anm_name, float speed)
{
	if (!pSettings->section_exist(section))
	{
		Msg("!script motion section [%s] does not exist", section);
		return 0;
	}

	player_hud_motion_container* pm = get_hand_motions(section);
	if (!pm)
		return 0;

	player_hud_motion* phm = pm->find_motion(anm_name);
	if (!phm)
	{
		Msg("!script motion [%s] not found in section [%s]", anm_name, section);
		return 0;
	}

	if (phm->m_animations.empty())
	{
		Msg("!script motion [%s] in section [%s] has no animations", anm_name, section);
		return 0;
	}

	const CMotionDef* temp;
	return motion_length(phm->m_animations[0].mid, temp, speed);
}

bool player_hud::motion_is_stop_at_end(const shared_str& anim_name, const shared_str& hud_name)
{
	player_hud_motion_container* pc = get_hand_motions(*hud_name);
	if (!pc) return true;
	player_hud_motion* pm = pc->find_motion(anim_name);
	if (!pm || !pm->m_animations.size())
		return true;

	CMotionDef* md = m_model->LL_GetMotionDef(pm->m_animations[0].mid);
	return md->flags & esmStopAtEnd;
}

u32 player_hud::motion_length(const shared_str& anim_name, const shared_str& hud_name, const CMotionDef*& md, u8 anim_idx, bool ignore_stop_at_end)
{
	player_hud_motion_container* pc = get_hand_motions(*hud_name);
	if (!pc) return 0;
	player_hud_motion* pm = pc->find_motion(anim_name);
	if (!pm || !pm->m_animations.size())
		return 100; // ms UNTEMPORARY

	return motion_length(pm->m_animations[anim_idx].mid, md, 1.f, ignore_stop_at_end);
}

u32 player_hud::motion_length(const MotionID& M, const CMotionDef*& md, float speed, bool ignore_stop_at_end)
{
	md = m_model->LL_GetMotionDef(M);
	VERIFY(md);
	if (md != nullptr && (ignore_stop_at_end || md->flags & esmStopAtEnd))
	{
		CMotion* motion = m_model->LL_GetRootMotion(M);
		return iFloor(0.5f + 1000.f * motion->GetLength() / (md->Dequantize(md->speed) * speed));
	}
	return 0;
}

const Fvector player_hud::attach_rot(u8 part) const
{
	if (m_attached_items[part])
		return m_attached_items[part]->hands_attach_rot();
	else if (m_attached_items[!part])
		return m_attached_items[!part]->hands_attach_rot();

	return { 0.f, 0.f, 0.f };
}

const Fvector player_hud::attach_pos(u8 part) const
{
	if (m_attached_items[part])
		return m_attached_items[part]->hands_attach_pos();
	else if (m_attached_items[!part])
		return m_attached_items[!part]->hands_attach_pos();

	return { 0.f, 0.f, 0.f };
}

#include "Inventory.h"
extern float g_freelook_z_offset;
extern float psHUD_FOV;

// Build an independent reference before inertia, recoil, script layers and near-wall offsets.
void player_hud::update_ik_shoulder_reference(const Fmatrix& camera)
{
	for (int slot = 0; slot < 2; ++slot)
	{
		const attachable_hud_item* item = m_attached_items[slot] ? m_attached_items[slot] : m_attached_items[!slot];
		Fmatrix reference = camera;
		if (item && smart_cast<CWeapon*>(item->m_parent_hud_item))
		{
			const Fvector& rotation = m_adjust_mode ? m_adjust_offset[1][5] : item->m_measures.m_hands_offset[1][5];
			const Fvector& position = m_adjust_mode ? m_adjust_offset[0][5] : item->m_measures.m_hands_offset[0][5];
			Fmatrix offset, axis;
			offset.rotateX(rotation.x);
			axis.rotateY(rotation.y);
			offset.mulA_43(axis);
			axis.rotateZ(rotation.z);
			offset.mulA_43(axis);
			offset.translate_over(position);
			reference.mulB_43(offset);
		}

		Fvector rotation = attach_rot(slot);
		rotation.mul(PI / 180.f);
		Fmatrix attachment;
		attachment.setHPB(rotation.x, rotation.y, rotation.z);
		attachment.translate_over(attach_pos(slot));
		// HUD slots are right/left; the IK array is left/right.
		m_ik_shoulder_reference[1 - slot].mul_43(reference, attachment);
	}
}

void player_hud::update(const Fmatrix& cam_trans)
{
	update_bare_hands();

	if (ps_hud_ik_compensation)
		update_ik_shoulder_reference(cam_trans);
	Fmatrix trans = cam_trans;
	Fmatrix trans_b = cam_trans;
	CWeapon* wep = smart_cast<CWeapon*>(Actor()->inventory().ActiveItem());

	float& control_factor = Actor()->freelook_cam_control;
	u8 cam_freelook = Actor()->cam_freelook;
	float sub_z = 0.f;

	if (control_factor > 0)
	{
		Fvector new_k;
		float old_pitch = trans.k.getP();
		float new_pitch = old_pitch > 0.f ? old_pitch * (1.f - psHUD_FOV) : old_pitch * (1.f - (psHUD_FOV / 2.f));
		float final_pitch = angle_lerp(old_pitch, new_pitch, control_factor);

		float body_yaw = -angle_normalize_signed(Actor()->old_torso_yaw);
		float cam_yaw = -angle_normalize_signed(Actor()->cam_FirstEye()->yaw);
		float diff_yaw = angle_difference_signed(body_yaw, cam_yaw);

		if (final_pitch < 0.f)
			sub_z += final_pitch * .35f;

		sub_z -= abs(diff_yaw) * .1f;
		clamp(sub_z, -.2f, 0.f);

		float new_yaw = trans.k.getH() + diff_yaw * psHUD_FOV;
		float final_yaw = angle_lerp(body_yaw, new_yaw, control_factor);

		new_k.setHP(final_yaw, final_pitch);
		trans.k.lerp(trans.k, new_k, control_factor);
		Fvector::generate_orthonormal_basis_normalized(trans.k, trans.j, trans.i);
	}

	if (cam_freelook == eflEnabling || cam_freelook == eflEnabled)
		control_factor += Device.fTimeDelta / .3f;
	else
		control_factor -= Device.fTimeDelta / .3f;

	clamp(control_factor, 0.f, 1.f);

	Fvector m1pos = attach_pos(0);
	Fvector m2pos = attach_pos(1);

	Fvector m1rot = attach_rot(0);
	Fvector m2rot = attach_rot(1);

	// freelook pitch compensation (avoid seeing missing arm parts or weapon parts that are not meant to be visible)
	if ((m_attached_items[0] || m_attached_items[1]) && control_factor > 0 && sub_z < 0)
	{
		float z1, z2, z_factor;
		z_factor = (sub_z * control_factor);
		z1 = (g_freelook_z_offset ? g_freelook_z_offset : m_attached_items[m_attached_items[0] ? 0 : 1]->m_measures.m_fFreelookZOffset);
		z2 = (g_freelook_z_offset ? g_freelook_z_offset : m_attached_items[m_attached_items[1] ? 1 : 0]->m_measures.m_fFreelookZOffset);

		if (Actor()->is_safemode())
		{
			z1 = fmaxf(z1, .5f);
			if (!m_attached_items[1])
				z2 = fmaxf(z2, .5f);
		}

		z1 *= z_factor;
		z2 *= z_factor;

		m1pos.z += z1;
		m2pos.z += z2;
		m1pos.y += z1 / 2.f;
		m2pos.y += z2 / 2.f;
	}

	Fmatrix trans_2 = trans;

	// kept script hands sway from the freelook turned camera
	const bool sway_hands[2] = { hud_sway_active(0), hud_sway_active(1) };
	Fmatrix sway_base;
	if (sway_hands[0] || sway_hands[1])
		sway_base = trans;

	if (m_attached_items[0])
		m_attached_items[0]->m_parent_hud_item->UpdateHudAdditional(trans);

	if (m_attached_items[1])
	{
		m_attached_items[1]->m_parent_hud_item->UpdateHudAdditional(trans_2);
		if (wep && wep->IsZoomed())
			trans_2.mulB_43(wep->m_shoot_shake_mat);
	}

	if (m_attached_items[0] && !m_attached_items[1])
		trans_2 = trans;
	else if (m_attached_items[1] && !m_attached_items[0])
		trans = trans_2;

	if (sway_hands[0] || sway_hands[1])
		update_hud_sway(sway_base, sway_hands, trans, trans_2);

	// override hand offset for single hand animation
	if (script_anim_part == 2 || (script_anim_part && script_anim_part != u8(-1) && !m_attached_items[0] && !m_attached_items[1]))
	{
		m1pos = script_anim_offset[0];
		m2pos = script_anim_offset[0];
		m1rot = script_anim_offset[1];
		m2rot = script_anim_offset[1];

		if (!script_anim_keep_freelook[0])
			trans = trans_b;

		if (!script_anim_keep_freelook[1])
			trans_2 = trans_b;
	}
	else if (script_anim_offset_factor != 0.f)
	{
		// the live part is already cleared when a motion ends so the blend follows the part that played
		const u8 blend_part = script_anim_last_part;
		const bool blend_hand_0 = (blend_part == 0 || blend_part == 2);
		const bool blend_hand_1 = (blend_part != 0);

		if (blend_hand_0)
		{
			m1pos.lerp(m1pos, script_anim_offset[0], script_anim_offset_factor);
			m1rot.lerp(m1rot, script_anim_offset[1], script_anim_offset_factor);

			if (!script_anim_keep_freelook[0])
			{
				Fmatrix base = trans_b;
				base.inertion(trans, script_anim_offset_factor);
				trans = base;
			}
		}

		if (blend_hand_1)
		{
			m2pos.lerp(m2pos, script_anim_offset[0], script_anim_offset_factor);
			m2rot.lerp(m2rot, script_anim_offset[1], script_anim_offset_factor);

			if (!script_anim_keep_freelook[1])
			{
				Fmatrix base = trans_b;
				base.inertion(trans_2, script_anim_offset_factor);
				trans_2 = base;
			}
		}
	}

    // Apply after the two-hand script override, which resets BOTH transforms
    // to trans_b. Locking only trans earlier had no effect during this clip.
    if (ParkourMotionPlaying() && Actor() && Actor()->Parkour().Active())
    {
        // Only the arms the clip drives face the edge; an arm holding a weapon keeps the view.
        Fmatrix edge = trans;
        edge.k = Actor()->Parkour().Result().direction;
        Fvector::generate_orthonormal_basis_normalized(edge.k, edge.j, edge.i);
        if (parkour_arm(0)) { trans.i = edge.i; trans.j = edge.j; trans.k = edge.k; }
        if (parkour_arm(1)) { trans_2.i = edge.i; trans_2.j = edge.j; trans_2.k = edge.k; }
    }
	m1rot.mul(PI / 180.f);
	m_attach_offset.setHPB(m1rot.x, m1rot.y, m1rot.z);
	m_attach_offset.translate_over(m1pos);

	m2rot.mul(PI / 180.f);
	m_attach_offset_2.setHPB(m2rot.x, m2rot.y, m2rot.z);
	m_attach_offset_2.translate_over(m2pos);

	m_transform_prev = m_transform;
	m_transform.mul(trans, m_attach_offset);
	m_transform_2_prev = m_transform_2;
	m_transform_2.mul(trans_2, m_attach_offset_2);

	for (int i = 0; i < 8; ++i)
		m_ik_transforms[i].second = false;
	m_parkour_ik_applying = false;
	m_model->UpdateTracks();
	m_model_2->UpdateTracks();
    sync_parkour_motion();
	m_model->dcast_PKinematics()->CalculateBones_Invalidate();
	m_model->dcast_PKinematics()->CalculateBones(TRUE);

	m_model_2->dcast_PKinematics()->CalculateBones_Invalidate();
	m_model_2->dcast_PKinematics()->CalculateBones(TRUE);

	for (script_layer* anm : m_script_layers)
	{
		if (!anm || !anm->anm || (!anm->active && anm->blend_amount == 0.f))
			continue;

		if (anm->active)
			anm->blend_amount += Device.fTimeDelta / anm->m_fade_time;
		else
			anm->blend_amount -= Device.fTimeDelta / anm->m_fade_time;

		clamp(anm->blend_amount, 0.f, 1.f);

		if (anm->blend_amount > 0.f)
		{
			if (anm->anm->bLoop || anm->anm->anim_param().t_current < anm->anm->anim_param().max_t)
				anm->anm->Update(Device.fTimeDelta);
			else
				anm->Stop(false);
		}
		else
		{
			anm->Stop(true);
			continue;
		}

		Fmatrix blend = anm->XFORM();
		if (anm->m_pivot_bone.size())
		{
			const bool left = anm->m_part == 1 || (anm->m_part == 2 && !m_attached_items[0] && m_attached_items[1]);
			IKinematics* model = (left ? m_model_2 : m_model)->dcast_PKinematics();
			const u16 bone_id = model ? model->LL_BoneID(anm->m_pivot_bone) : u16(-1);
			if (bone_id != u16(-1))
			{
				const Fmatrix& pivot = model->LL_GetTransform(bone_id);
				Fmatrix inverse;
				inverse.invert(pivot);
				blend.mulA_43(pivot);
				blend.mulB_43(inverse);
			}
		}

		if (anm->m_part == 0 || anm->m_part == 2)
			m_transform.mulB_43(blend);
		if (anm->m_part == 1 || anm->m_part == 2)
			m_transform_2.mulB_43(blend);
	}

	for (u8 part = 0; part < 2; ++part)
	{
		hud_offset& off = m_hud_offsets[part];

		if (off.active)
			off.blend_amount += Device.fTimeDelta / off.m_fade_time;
		else
			off.blend_amount -= Device.fTimeDelta / off.m_fade_time;

		clamp(off.blend_amount, 0.f, 1.f);

		if (off.blend_amount == 0.f)
			continue;

		if (part == 0)
			m_transform.mulB_43(off.XFORM());
		else
			m_transform_2.mulB_43(off.XFORM());
	}

	bool need_blend[2];
	need_blend[0] = need_blend_anm(0);
	need_blend[1] = need_blend_anm(1);

	for (movement_layer* anm : m_movement_layers)
	{
		if (!anm || !anm->anm || (!anm->active && anm->blend_amount[0] == 0.f && anm->blend_amount[1] == 0.f))
			continue;

		if (anm->active && (need_blend[0] || need_blend[1]))
		{
			if (need_blend[0])
			{
				anm->blend_amount[0] += Device.fTimeDelta / .4f;

				if (!m_attached_items[1])
					anm->blend_amount[1] += Device.fTimeDelta / .4f;
				else if (!need_blend[1])
					anm->blend_amount[1] -= Device.fTimeDelta / .4f;
			}

			if (need_blend[1])
			{
				anm->blend_amount[1] += Device.fTimeDelta / .4f;

				if (!m_attached_items[0])
					anm->blend_amount[0] += Device.fTimeDelta / .4f;
				else if (!need_blend[0])
					anm->blend_amount[0] -= Device.fTimeDelta / .4f;
			}
		}
		else
		{
			anm->blend_amount[0] -= Device.fTimeDelta / .4f;
			anm->blend_amount[1] -= Device.fTimeDelta / .4f;
		}

		clamp(anm->blend_amount[0], 0.f, 1.f);
		clamp(anm->blend_amount[1], 0.f, 1.f);

		if (anm->blend_amount[0] == 0.f && anm->blend_amount[1] == 0.f)
		{
			anm->Stop(true);
			continue;
		}

		anm->anm->Update(Device.fTimeDelta);

		if (anm->blend_amount[0] == anm->blend_amount[1])
		{
			Fmatrix blend = anm->XFORM(0);
			m_transform.mulB_43(blend);
			m_transform_2.mulB_43(blend);
		}
		else
		{
			if (anm->blend_amount[0] > 0.f)
				m_transform.mulB_43(anm->XFORM(0));

			if (anm->blend_amount[1] > 0.f)
				m_transform_2.mulB_43(anm->XFORM(1));
		}
	}

	if (script_anim_lock_camera > 0.f) // lock_to_camera, animated arm(s) blend toward render camera without script and movement layers.
	{
		Fmatrix cam, locked;
		Actor()->Cameras().camera_Matrix(cam);
		if (script_anim_part == 0 || script_anim_part == 2)
			m_transform.inertion(locked.mul(cam, m_attach_offset), 1.f - script_anim_lock_camera);
		if (script_anim_part == 1 || script_anim_part == 2)
			m_transform_2.inertion(locked.mul(cam, m_attach_offset_2), 1.f - script_anim_lock_camera);
	}

	if (m_attached_items[0])
		m_attached_items[0]->update(true);

	if (m_attached_items[1])
		m_attached_items[1]->update(true);

	if (m_attached_items[SCOPE_ATTACH_IDX])
		m_attached_items[SCOPE_ATTACH_IDX]->update(true);

	if (script_anim_item_attached && script_anim_item_model)
		update_script_item();

	// single hand offset smoothing + syncing back to other hand animation on end
	const float prev_offset_factor = script_anim_offset_factor;

	if (script_anim_part != u8(-1))
	{
		script_anim_offset_factor += Device.fTimeDelta * 2.5f;
		float lock_step = script_anim_lock_camera_time > 0.f ? Device.fTimeDelta / script_anim_lock_camera_time : 1.f;
		script_anim_lock_camera += clampr(script_anim_lock_camera_target - script_anim_lock_camera, -lock_step, lock_step);

		// Parkour clips end by progress or by lowering the hands out of view.
		if (m_bStopAtEndAnimIsRunning && Device.dwTimeGlobal >= script_anim_end &&
            !ParkourMotionPlaying())
			StopScriptAnim();
	}
	else
		script_anim_offset_factor -= Device.fTimeDelta * 5.f;

	clamp(script_anim_offset_factor, 0.f, 1.f);
	update_parkour_ik();
    CActor* actor = Actor();
    if (ParkourMotionPlaying() && actor && actor->Parkour().Active())
    {
        // The arms have pushed off out of view by now (update_parkour_ik); stop
        // the clip before its raised-hands tail could ever be shown.
        if (actor->Parkour().HandRelease() >= 1.f) StopScriptAnim();
    }

	// the freelook keep lasts through the blend out and ends once the hands are back on their item pose
	if (prev_offset_factor > 0.f && script_anim_offset_factor == 0.f && script_anim_part == u8(-1))
	{
		script_anim_keep_freelook[0] = false;
		script_anim_keep_freelook[1] = false;
	}
}

void player_hud::updateMovementLayerState()
{
	CActor* pActor = g_actor;

	if (!pActor)
		return;

	for (movement_layer* anm : m_movement_layers)
	{
		anm->Stop(false);
	}

	bool need_blend = (script_anim_part != u8(-1) || bare_hands_active() || (m_attached_items[0] && m_attached_items[0]->m_parent_hud_item->NeedBlendAnm()) || (m_attached_items[1] && m_attached_items[1]->m_parent_hud_item->NeedBlendAnm()));

	if (need_blend)
	{
		CWeapon* wep = nullptr;

		if (m_attached_items[0] && m_attached_items[0]->m_parent_hud_item->has_object() && m_attached_items[0]->m_parent_hud_item->object().cast_weapon())
			wep = m_attached_items[0]->m_parent_hud_item->object().cast_weapon();

		if (wep && wep->IsZoomed()) {
			m_movement_layers[eAimIdle]->Play();
		}
		else {
			m_movement_layers[eIdle]->Play();
		}

		if (pActor->AnyMove())
		{
			CEntity::SEntityState state;
			pActor->g_State(state);

			if (wep && wep->IsZoomed()) {
				state.bCrouch ? m_movement_layers[eAimCrouch]->Play() : m_movement_layers[eAimWalk]->Play();
			}
			else if (state.bCrouch) {
				m_movement_layers[eCrouch]->Play();
			}
			else if (state.bSprint) {
				m_movement_layers[eSprint]->Play();
			}
			else if (!isActorAccelerated(pActor->MovingState(), false)) {
				m_movement_layers[eWalk]->Play();
			}
			else {
				m_movement_layers[eRun]->Play();
			}
		}
	}
}

void player_hud::PlayBlendAnm(LPCSTR name, u8 part, float speed, float power, bool bLooped, bool no_restart, LPCSTR pivot_bone)
{
	for (script_layer* anm : m_script_layers)
	{
		if (!xr_strcmp(*anm->m_name, name))
		{
			if (!no_restart)
			{
				anm->anm->Stop();
				anm->blend_amount = 0.f;
				anm->blend.identity();
			}

			if (!anm->anm->IsPlaying())
				anm->anm->Play(bLooped);

			anm->anm->bLoop = bLooped;
			anm->m_part = part;
			anm->anm->Speed() = speed;
			anm->m_power = power;
			anm->active = true;
			anm->m_fade_time = .4f;
            anm->m_pivot_bone = pivot_bone;
			return;
		}
	}

	script_layer* anm = xr_new<script_layer>(name, part, speed, power, bLooped, pivot_bone);
	m_script_layers.push_back(anm);
}

void player_hud::StopBlendAnm(LPCSTR name, bool bForce)
{
	StopBlendAnmFade(name, bForce, 0.f);
}

void player_hud::StopBlendAnmFade(LPCSTR name, bool bForce, float fade_time)
{
	for (script_layer* anm : m_script_layers)
	{
		if (!xr_strcmp(*anm->m_name, name))
		{
			if (fade_time > 0.f)
				anm->m_fade_time = _max(fade_time, .001f);

			anm->Stop(bForce);
			return;
		}
	}
}

bool player_hud::BlendAnmState(LPCSTR name, bool& active, float& blend)
{
	for (script_layer* anm : m_script_layers)
	{
		if (!xr_strcmp(*anm->m_name, name))
		{
			active = anm->active;
			blend = anm->blend_amount;
			return true;
		}
	}

	active = false;
	blend = 0.f;
	return false;
}

void player_hud::SetHudOffset(u8 part, const Fvector& pos, const Fvector& rot, float fade_time)
{
	if (part == 2)
	{
		SetHudOffset(0, pos, rot, fade_time);
		SetHudOffset(1, pos, rot, fade_time);
		return;
	}

	if (part > 1)
		return;

	hud_offset& off = m_hud_offsets[part];
	off.m_pos = pos;
	off.m_rot = rot;
	off.m_fade_time = _max(fade_time, .001f);
	off.active = true;
}

void player_hud::ClearHudOffset(u8 part, float fade_time)
{
	if (part == 2)
	{
		ClearHudOffset(0, fade_time);
		ClearHudOffset(1, fade_time);
		return;
	}

	if (part > 1)
		return;

	hud_offset& off = m_hud_offsets[part];
	off.m_fade_time = _max(fade_time, .001f);
	off.active = false;
}

void player_hud::SetScriptAnimFreelook(u8 part, bool keep)
{
	if (part == 2)
	{
		SetScriptAnimFreelook(0, keep);
		SetScriptAnimFreelook(1, keep);
		return;
	}

	if (part > 1)
		return;

	// a newly kept hand starts its sway from rest
	if (keep && !script_anim_keep_freelook[part])
		m_hud_sway[part].reset();

	script_anim_keep_freelook[part] = keep;
}

hud_sway_params::hud_sway_params()
{
	m_tendto_speed = TENDTO_SPEED;
	m_tendto_ret_speed = TENDTO_SPEED_RET;
	m_min_angle = INERT_MIN_ANGLE;
	m_offset_LRUD.set(ORIGIN_OFFSET);

	m_strafe_pos.set(0.f, 0.f, 0.f);
	m_strafe_rot.set(0.f, 0.f, 0.f);
	m_strafe_enabled = 0.f;
	m_strafe_time = .5f;
	m_strafe_cam_limit = 0.5f;
	m_strafe_cam_min_angle = 0.0f;
}

// reads the hip keys the way hud_item_measures::load does, missing keys keep their defaults
void hud_sway_params::load(const shared_str& sect_name)
{
	*this = hud_sway_params();

	if (!sect_name.size() || !pSettings->section_exist(sect_name))
		return;

	string64 _prefix;
	xr_sprintf(_prefix, "%s", UI().is_widescreen() ? "_16x9" : "");
	string128 val_name;

	strconcat(sizeof(val_name), val_name, "strafe_hud_offset_pos", _prefix);
	m_strafe_pos = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, m_strafe_pos);
	strconcat(sizeof(val_name), val_name, "strafe_hud_offset_rot", _prefix);
	m_strafe_rot = READ_IF_EXISTS(pSettings, r_fvector3, sect_name, val_name, m_strafe_rot);

	m_strafe_enabled = READ_IF_EXISTS(pSettings, r_bool, sect_name, "strafe_enabled", false) ? 1.f : 0.f;
	m_strafe_time = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_transition_time", m_strafe_time);
	m_strafe_cam_limit = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_cam_limit_factor", m_strafe_cam_limit);
	m_strafe_cam_min_angle = READ_IF_EXISTS(pSettings, r_float, sect_name, "strafe_cam_min_angle", m_strafe_cam_min_angle);

	m_tendto_speed = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_tendto_speed", m_tendto_speed);
	m_tendto_ret_speed = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_tendto_ret_speed", m_tendto_ret_speed);
	m_min_angle = READ_IF_EXISTS(pSettings, r_float, sect_name, "inertion_min_angle", m_min_angle);
	m_offset_LRUD = READ_IF_EXISTS(pSettings, r_fvector4, sect_name, "inertion_offset_LRUD", m_offset_LRUD);
}

void hud_sway_params::load(const hud_item_measures& measures)
{
	m_tendto_speed = measures.m_inertion_params.m_tendto_speed;
	m_tendto_ret_speed = measures.m_inertion_params.m_tendto_ret_speed;
	m_min_angle = measures.m_inertion_params.m_min_angle;
	m_offset_LRUD = measures.m_inertion_params.m_offset_LRUD;

	m_strafe_pos = measures.m_strafe_offset[0][0];
	m_strafe_rot = measures.m_strafe_offset[1][0];
	m_strafe_enabled = measures.m_strafe_offset[2][0].x;
	m_strafe_time = measures.m_strafe_offset[2][0].y;
	m_strafe_cam_limit = measures.m_strafe_offset[3][0].x;
	m_strafe_cam_min_angle = measures.m_strafe_offset[3][0].y;
}

// adds a weighted source, a source with strafe off adds no strafe offsets
void hud_sway_params::blend(const hud_sway_params& src, float weight)
{
	m_tendto_speed += src.m_tendto_speed * weight;
	m_tendto_ret_speed += src.m_tendto_ret_speed * weight;
	m_min_angle += src.m_min_angle * weight;
	m_offset_LRUD.x += src.m_offset_LRUD.x * weight;
	m_offset_LRUD.y += src.m_offset_LRUD.y * weight;
	m_offset_LRUD.z += src.m_offset_LRUD.z * weight;
	m_offset_LRUD.w += src.m_offset_LRUD.w * weight;

	const float strafe_weight = src.m_strafe_enabled != 0.f ? weight : 0.f;
	m_strafe_pos.mad(src.m_strafe_pos, strafe_weight);
	m_strafe_rot.mad(src.m_strafe_rot, strafe_weight);
	m_strafe_enabled += strafe_weight;
	m_strafe_time += src.m_strafe_time * weight;
	m_strafe_cam_limit += src.m_strafe_cam_limit * weight;
	m_strafe_cam_min_angle += src.m_strafe_cam_min_angle * weight;
}

void player_hud::SetHudSway(u8 part, float hands, float item, float own)
{
	if (part == 2)
	{
		SetHudSway(0, hands, item, own);
		SetHudSway(1, hands, item, own);
		return;
	}

	if (part > 1)
		return;

	m_hud_sway[part].m_weights.set(hands, item, own);
	m_hud_sway[part].m_custom = true;
}

void player_hud::SetHudSwaySection(u8 part, LPCSTR section)
{
	if (part == 2)
	{
		SetHudSwaySection(0, section);
		SetHudSwaySection(1, section);
		return;
	}

	if (part > 1)
		return;

	m_hud_sway[part].m_own.load(section);
	m_hud_sway[part].m_own_valid = true;
}

void player_hud::ClearHudSway(u8 part)
{
	if (part == 2)
	{
		ClearHudSway(0);
		ClearHudSway(1);
		return;
	}

	if (part > 1)
		return;

	m_hud_sway[part].clear();
}

// a kept hand held by a script motion sways when a script set its sway or both hands are empty
bool player_hud::hud_sway_active(u8 hand) const
{
	if (!script_anim_keep_freelook[hand])
		return false;

	const u8 part = script_anim_part != u8(-1) ? script_anim_part : (script_anim_offset_factor > 0.f ? script_anim_last_part : u8(-1));
	if (part != 2 && part != hand)
		return false;

	return m_hud_sway[hand].m_custom || (!m_attached_items[0] && !m_attached_items[1]);
}

// hip branch of CHudItem::UpdateHudAdditional on the hand's own factors
static void apply_hud_sway(const hud_sway_params& p, hud_sway& s, CActor* pActor, float fAvgTimeDelta, Fmatrix& trans)
{
	float fYMag = pActor->fFPCamYawMagnitude;
	float fPMag = pActor->fFPCamPitchMagnitude;

	float fStrafeMaxTime = p.m_strafe_time;
	if (fStrafeMaxTime <= EPS)
		fStrafeMaxTime = 0.01f;

	float fStepPerUpd = fAvgTimeDelta / fStrafeMaxTime;
	float fCamReturnSpeedMod = 1.5f;
	float fStrafeMinAngle = p.m_strafe_cam_min_angle;
	float fCamLimitBlend = p.m_strafe_cam_limit;

	// strafe tilt from the camera turn
	if (abs(fYMag) > (s.m_fLR_CameraFactor == 0.0f ? fStrafeMinAngle : 0.0f))
	{
		s.m_fLR_CameraFactor -= (fYMag * fAvgTimeDelta * 0.75f);
		clamp(s.m_fLR_CameraFactor, -fCamLimitBlend, fCamLimitBlend);
	}
	else
	{
		if (s.m_fLR_CameraFactor < 0.0f)
		{
			s.m_fLR_CameraFactor += fStepPerUpd * fCamReturnSpeedMod;
			clamp(s.m_fLR_CameraFactor, -fCamLimitBlend, 0.0f);
		}
		else
		{
			s.m_fLR_CameraFactor -= fStepPerUpd * fCamReturnSpeedMod;
			clamp(s.m_fLR_CameraFactor, 0.0f, fCamLimitBlend);
		}
	}

	// strafe tilt from walking sideways
	float fChangeDirSpeedMod = 3;
	u32 iMovingState = pActor->MovingState();
	if ((iMovingState & mcLStrafe) != 0)
	{
		float fVal = (s.m_fLR_MovingFactor > 0.f ? fStepPerUpd * fChangeDirSpeedMod : fStepPerUpd);
		s.m_fLR_MovingFactor -= fVal;
	}
	else if ((iMovingState & mcRStrafe) != 0)
	{
		float fVal = (s.m_fLR_MovingFactor < 0.f ? fStepPerUpd * fChangeDirSpeedMod : fStepPerUpd);
		s.m_fLR_MovingFactor += fVal;
	}
	else
	{
		if (s.m_fLR_MovingFactor < 0.0f)
		{
			s.m_fLR_MovingFactor += fStepPerUpd;
			clamp(s.m_fLR_MovingFactor, -1.0f, 0.0f);
		}
		else
		{
			s.m_fLR_MovingFactor -= fStepPerUpd;
			clamp(s.m_fLR_MovingFactor, 0.0f, 1.0f);
		}
	}
	clamp(s.m_fLR_MovingFactor, -1.0f, 1.0f);

	float fLR_Factor = s.m_fLR_MovingFactor;

	if (pActor->cam_freelook == eflDisabled)
		fLR_Factor += s.m_fLR_CameraFactor;

	clamp(fLR_Factor, -1.0f, 1.0f);

	Fvector curr_offs, curr_rot;
	Fmatrix hud_rotation;
	Fmatrix hud_rotation_y;

	if (p.m_strafe_enabled > 0.f)
	{
		curr_offs = p.m_strafe_pos;
		curr_offs.mul(fLR_Factor);

		curr_rot = p.m_strafe_rot;
		curr_rot.mul(-PI / 180.f);
		curr_rot.mul(fLR_Factor);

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

	// turn inertia
	float fInertiaSpeedMod = p.m_tendto_speed;
	float fInertiaReturnSpeedMod = p.m_tendto_ret_speed;
	float fInertiaMinAngle = p.m_min_angle;
	const Fvector4& vIOffsets = p.m_offset_LRUD;

	bool bIsInertionPresent = s.m_fLR_InertiaFactor != 0.0f || s.m_fUD_InertiaFactor != 0.0f;
	if (abs(fYMag) > fInertiaMinAngle || bIsInertionPresent)
	{
		float fSpeed = fInertiaSpeedMod;
		if (fYMag > 0.0f && s.m_fLR_InertiaFactor > 0.0f ||
			fYMag < 0.0f && s.m_fLR_InertiaFactor < 0.0f)
		{
			fSpeed *= 2.f;
		}

		s.m_fLR_InertiaFactor -= (fYMag * fAvgTimeDelta * fSpeed);
	}

	if (abs(fPMag) > fInertiaMinAngle || bIsInertionPresent)
	{
		float fSpeed = fInertiaSpeedMod;
		if (fPMag > 0.0f && s.m_fUD_InertiaFactor > 0.0f ||
			fPMag < 0.0f && s.m_fUD_InertiaFactor < 0.0f)
		{
			fSpeed *= 2.f;
		}

		s.m_fUD_InertiaFactor -= (fPMag * fAvgTimeDelta * fSpeed);
	}

	clamp(s.m_fLR_InertiaFactor, -1.0f, 1.0f);
	clamp(s.m_fUD_InertiaFactor, -1.0f, 1.0f);

	s.m_fLR_InertiaFactor *= clampr(1.f - fAvgTimeDelta * fInertiaReturnSpeedMod, 0.0f, 1.0f);
	s.m_fUD_InertiaFactor *= clampr(1.f - fAvgTimeDelta * fInertiaReturnSpeedMod, 0.0f, 1.0f);

	if (fYMag == 0.0f)
	{
		float fRetSpeedMod = (fYMag == 0.0f ? 1.0f : 0.75f) * (fInertiaReturnSpeedMod * 0.075f);
		if (s.m_fLR_InertiaFactor < 0.0f)
		{
			s.m_fLR_InertiaFactor += fAvgTimeDelta * fRetSpeedMod;
			clamp(s.m_fLR_InertiaFactor, -1.0f, 0.0f);
		}
		else
		{
			s.m_fLR_InertiaFactor -= fAvgTimeDelta * fRetSpeedMod;
			clamp(s.m_fLR_InertiaFactor, 0.0f, 1.0f);
		}
	}

	if (fPMag == 0.0f)
	{
		float fRetSpeedMod = (fPMag == 0.0f ? 1.0f : 0.75f) * (fInertiaReturnSpeedMod * 0.075f);
		if (s.m_fUD_InertiaFactor < 0.0f)
		{
			s.m_fUD_InertiaFactor += fAvgTimeDelta * fRetSpeedMod;
			clamp(s.m_fUD_InertiaFactor, -1.0f, 0.0f);
		}
		else
		{
			s.m_fUD_InertiaFactor -= fAvgTimeDelta * fRetSpeedMod;
			clamp(s.m_fUD_InertiaFactor, 0.0f, 1.0f);
		}
	}

	float fLR_lim = (s.m_fLR_InertiaFactor < 0.0f ? vIOffsets.x : vIOffsets.y);
	float fUD_lim = (s.m_fUD_InertiaFactor < 0.0f ? vIOffsets.z : vIOffsets.w);

	curr_offs = { fLR_lim * -1.f * s.m_fLR_InertiaFactor, fUD_lim * s.m_fUD_InertiaFactor, 0.0f };

	hud_rotation.identity();
	hud_rotation.translate_over(curr_offs);
	trans.mulB_43(hud_rotation);
}

// replaces the borrowed item transform of each swaying hand, eased with the script motion offset
void player_hud::update_hud_sway(const Fmatrix& base, const bool* hands, Fmatrix& trans, Fmatrix& trans_2)
{
	if (m_hud_sway_hands_sect != m_sect_name)
	{
		m_hud_sway_hands.load(m_sect_name);
		m_hud_sway_hands_sect = m_sect_name;
	}

	const bool allowed = inertion_allowed();

	static float fAvgTimeDelta = Device.fTimeDelta;
	if (allowed)
		fAvgTimeDelta = _inertion(fAvgTimeDelta, Device.fTimeDelta, 0.8f);

	for (u8 hand = 0; hand < 2; ++hand)
	{
		if (!hands[hand])
			continue;

		hud_sway& s = m_hud_sway[hand];
		Fmatrix swayed = base;

		if (allowed)
		{
			attachable_hud_item* item = m_attached_items[hand] ? m_attached_items[hand] : m_attached_items[1 - hand];

			// absent sources drop out and the rest are renormalised, with none left the hands values run
			float w_hands = s.m_weights.x;
			float w_item = item ? s.m_weights.y : 0.f;
			float w_own = s.m_own_valid ? s.m_weights.z : 0.f;
			float total = w_hands + w_item + w_own;
			if (total <= 0.f)
			{
				w_hands = 1.f;
				total = 1.f;
			}

			hud_sway_params params;
			if (w_item > 0.f || w_own > 0.f)
			{
				params.m_tendto_speed = params.m_tendto_ret_speed = params.m_min_angle = 0.f;
				params.m_offset_LRUD.set(0.f, 0.f, 0.f, 0.f);
				params.m_strafe_time = params.m_strafe_cam_limit = params.m_strafe_cam_min_angle = 0.f;

				params.blend(m_hud_sway_hands, w_hands / total);
				if (w_item > 0.f)
				{
					hud_sway_params item_params;
					item_params.load(item->m_measures);
					params.blend(item_params, w_item / total);
				}
				if (w_own > 0.f)
					params.blend(s.m_own, w_own / total);
			}
			else
				params = m_hud_sway_hands;

			apply_hud_sway(params, s, Actor(), fAvgTimeDelta, swayed);
		}

		Fmatrix& dest = hand ? trans_2 : trans;
		dest.inertion(swayed, 1.f - script_anim_offset_factor);
	}
}

void player_hud::StopAllBlendAnms(bool bForce)
{
	for (script_layer* anm : m_script_layers)
	{
		anm->Stop(bForce);
	}
}

float player_hud::SetBlendAnmTime(LPCSTR name, float time)
{
	for (script_layer* anm : m_script_layers)
	{
		if (!xr_strcmp(*anm->m_name, name))
		{
			if (!anm->anm->IsPlaying())
				return 0;

			float speed = (anm->anm->anim_param().max_t - anm->anm->anim_param().t_current) / time;
			anm->anm->Speed() = speed;
			return speed;
		}
	}

	return 0;
}

//0 = both, 1 = left, 2 = right
void play_blend(player_hud* hud, u8 pid, const MotionID& M, BOOL bMixIn, float speed, bool script_anim = false)
{
	switch (pid)
	{
	case 0:
	{
		if (!script_anim && hud->script_anim_part == 2) return;
		play_blend(hud, 1, M, bMixIn, speed);
		play_blend(hud, 2, M, bMixIn, speed);
		break;
	}
	case 1:
		if (!script_anim && hud->script_anim_part == 1) return;
		hud->m_model_2->PlayCycle(0, M, bMixIn, 0, 0, 0, speed);
		hud->m_model_2->PlayCycle(1, M, bMixIn, 0, 0, 0, speed);
		hud->m_model_2->PlayCycle(2, M, bMixIn, 0, 0, 0, speed);
		if (!hud->override_hand_pose[0] || g_player_hud->attached_item(1))
			hud->m_model_2->PlayCycle(3, M, bMixIn, 0, 0, 0, speed);
		hud->m_model_2->dcast_PKinematics()->CalculateBones_Invalidate();
		break;
	case 2:
		if (!script_anim && hud->script_anim_part == 0) return;
		hud->m_model->PlayCycle(0, M, bMixIn, 0, 0, 0, speed);
		hud->m_model->PlayCycle(2, M, bMixIn, 0, 0, 0, speed);
		if (!hud->override_hand_pose[1] || g_player_hud->attached_item(1))
			hud->m_model->PlayCycle(4, M, bMixIn, 0, 0, 0, speed);
		hud->m_model->dcast_PKinematics()->CalculateBones_Invalidate();
		break;
	}
}

//0 = both, 1 = left, 2 = right
// additive animations
void play_add_blend(player_hud *hud, u8 pid, const MotionID &M, BOOL bMixIn, float speed, bool script_anim, anim_play_returns* returns)
{
    CBlend *B;
    switch (pid)
    {
    case 0: {
        if (!script_anim && hud->script_anim_part == 2)
            return;
        play_add_blend(hud, 1, M, bMixIn, speed, false, returns);
        play_add_blend(hud, 2, M, bMixIn, speed, false, returns);
        break;
    }
    case 1:
        if (!script_anim && hud->script_anim_part == 1)
            return;

        returns->m_model_2_blend_id.resize(MAX_PARTS);
        B = hud->m_model_2->PlayCycle(0, M, bMixIn, 0, 0, 2, speed);
        returns->m_model_2_blend_id[0] = B ? B->Add_ID : 0;
        B = hud->m_model_2->PlayCycle(1, M, bMixIn, 0, 0, 2, speed);
        returns->m_model_2_blend_id[1] = B ? B->Add_ID : 0;
        B = hud->m_model_2->PlayCycle(2, M, bMixIn, 0, 0, 2, speed);
        returns->m_model_2_blend_id[2] = B ? B->Add_ID : 0;
        if (!hud->override_hand_pose[0] || g_player_hud->attached_item(1))
        {
            B = hud->m_model_2->PlayCycle(3, M, bMixIn, 0, 0, 2, speed);
            returns->m_model_2_blend_id[3] = B ? B->Add_ID : 0;
        }
        hud->m_model_2->dcast_PKinematics()->CalculateBones_Invalidate();
        break;
    case 2:
        if (!script_anim && hud->script_anim_part == 0)
            return;
        returns->m_model_blend_id.resize(MAX_PARTS);

        B = hud->m_model->PlayCycle(0, M, bMixIn, 0, 0, 2, speed);
        returns->m_model_blend_id[0] = B ? B->Add_ID : 0;
        B = hud->m_model->PlayCycle(2, M, bMixIn, 0, 0, 2, speed);
        returns->m_model_blend_id[2] = B ? B->Add_ID : 0;
        if (!hud->override_hand_pose[1] || g_player_hud->attached_item(1))
        {
            // special guard for this since some hand models dont have a fourth partition apparently(??)
            // doesnt affect the PlayCycle call though, just how the result is interpreted
            CBlend* temp = hud->m_model->PlayCycle(4, M, bMixIn, 0, 0, 2, speed);
            if (temp == nullptr)
                returns->m_model_blend_id[4] = 0;
            else
                returns->m_model_blend_id[4] = temp->Add_ID;
        }
        hud->m_model->dcast_PKinematics()->CalculateBones_Invalidate();
        break;
    }
}

void player_hud::create_script_anim_item_model(LPCSTR section)
{
	::Render->hud_loading = true;
	script_anim_item_model = ::Render->model_Create(pSettings->r_string(section, "item_visual"))->dcast_PKinematicsAnimated();
	::Render->hud_loading = false;

	::luabind::functor<void> funct;
	if (ai().script_engine().functor("_G.player_hud__OnCreateHudMotionItem", funct))
		funct(section);
}

void player_hud::delete_script_anim_item_model()
{
	if (!script_anim_item_model)
		return;

	IRenderVisual* v = script_anim_item_model->dcast_RenderVisual();
	::Render->model_Delete(v);
	script_anim_item_model = nullptr;
}

// 0 = right hand, 1 = left hand, 2 = both
void player_hud::set_hand_pose(u8 hand, LPCSTR sect, LPCSTR anm, float accrue, float falloff, bool mixin)
{
	if (!pSettings->section_exist(sect))
	{
		Msg("!script motion section [%s] does not exist", sect);
		return;
	}

	player_hud_motion_container* pm = get_hand_motions(sect);
	player_hud_motion* phm = pm->find_motion(anm);

	if (!phm)
	{
		Msg("!script motion [%s] not found in section [%s]", anm, sect);
		return;
	}

	const motion_descr& M = phm->m_animations[Random.randI(phm->m_animations.size())];

	switch (hand)
	{
	case 0:
	{
		CBlend* B = m_model->PlayCycle(4, M.mid, mixin);
		if (falloff) set_current_blend_falloff(4, falloff);
		if (accrue)
			B->blendAccrue = accrue;
		override_hand_pose[1] = true;
	}
	break;
	case 1:
	{
		CBlend* B = m_model_2->PlayCycle(3, M.mid, mixin);
		if (falloff) set_current_blend_falloff(3, falloff);
		if (accrue)
			B->blendAccrue = accrue;
		override_hand_pose[0] = true;
	}
	break;
	case 2:
	{
		CBlend* B = m_model->PlayCycle(4, M.mid, mixin);
		if (falloff) set_current_blend_falloff(4, falloff);
		if (accrue)
			B->blendAccrue = accrue;
		override_hand_pose[1] = true;

		B = m_model_2->PlayCycle(3, M.mid, mixin);
		if (falloff) set_current_blend_falloff(3, falloff);
		if (accrue)
			B->blendAccrue = accrue;
		override_hand_pose[0] = true;
	}
	break;
	}
}

// 0 = right hand, 1 = left hand, 2 = both
void player_hud::clear_hand_pose(u8 hand, float accrue, float falloff)
{
	// Clearing an already released pose must not enqueue another set of blends.
	if ((hand == 0 || hand == 2) && override_hand_pose[1])
	{
		override_hand_pose[1] = false;
		re_sync_hand(false, accrue, falloff);
	}
	if ((hand == 1 || hand == 2) && override_hand_pose[0])
	{
		override_hand_pose[0] = false;
		re_sync_hand(true, accrue, falloff);
	}
}

bool player_hud::bare_hands_active() const
{
	return m_bare_hands_sect.size() && !m_attached_items[0] && !m_attached_items[1] && script_anim_part == u8(-1);
}

// 0 = idle, 1 = moving, 2 = sprint
u8 player_hud::bare_hands_idle_kind()
{
	CActor* actor = g_actor;
	if (!actor || !actor->AnyMove())
		return 0;

	// the movement layers play the walk when they are on, the same check a hud item uses
	if (blend_move_anims_enabled())
		return 0;

	CEntity::SEntityState state;
	actor->g_State(state);

	if (state.bSprint)
		return 2;

	if (!state.bCrouch)
		return 1;

	return 0;
}

void player_hud::update_bare_hands()
{
	bool live = bare_hands_active();

	// anything that took the hands has to replay the idle once they are free again
	if (!live)
		m_bare_hands_replay = true;

	if (live != m_bare_hands_live)
	{
		m_bare_hands_live = live;
		updateMovementLayerState();
	}
	else if (live && m_bare_hands_replay)
	{
		// one update past the flip so a script's next clip goes first
		m_bare_hands_replay = false;
		m_bare_hands_idle = u8(-1);
	}

	if (!live || !m_bare_hands_motions)
		return;

	u8 kind = bare_hands_idle_kind();
	if (kind == m_bare_hands_idle)
		return;

	m_bare_hands_idle = kind;

	LPCSTR name = kind == 2 ? "anm_idle_sprint" : kind == 1 ? "anm_idle_moving" : "anm_idle";
	player_hud_motion* pm = m_bare_hands_motions->find_motion(name);

	if (!pm || pm->m_animations.empty())
		pm = m_bare_hands_motions->find_motion("anm_idle");

	if (!pm || pm->m_animations.empty())
		return;

	const motion_descr& M = pm->m_animations[Random.randI(pm->m_animations.size())];
	play_blend(this, 0, M.mid, TRUE, 1.f);
}

bool player_hud::SetBareHands(LPCSTR section)
{
	if (!section || !section[0])
	{
		m_bare_hands_sect = nullptr;
		m_bare_hands_motions = nullptr;
		update_bare_hands();

		return true;
	}

	if (!m_model)
	{
		Msg("!player_hud::SetBareHands called with no hands model loaded");
		return false;
	}

	if (!pSettings->section_exist(section))
	{
		Msg("!player_hud::SetBareHands section [%s] does not exist", section);
		return false;
	}

	player_hud_motion_container* pm = get_hand_motions(section);
	player_hud_motion* idle = pm ? pm->find_motion("anm_idle") : nullptr;

	if (!idle || idle->m_animations.empty() || !m_model->ID_Cycle_Safe(idle->m_base_name).valid())
	{
		Msg("!player_hud::SetBareHands section [%s] has no anm_idle on the hands model", section);
		return false;
	}

	m_bare_hands_sect = section;
	m_bare_hands_motions = pm;
	m_bare_hands_idle = u8(-1);
	update_bare_hands();

	return true;
}

extern BOOL print_bone_warnings;
void player_hud::StopScriptAnim(bool forced)
{
	// Stopping an already stopped animation is valid (e.g. first-update cleanup).
	if (script_anim_part == u8(-1)) return;
	u8 part = script_anim_part;
	shared_str section = script_anim_section;
	shared_str anm_name = script_anim_name;

	script_anim_part = u8(-1);
	m_script_anim_section = nullptr;
    m_parkour_owned=m_parkour_phase_sync=false;
    m_parkour_arms=0;
    m_parkour_exit_started=0;
	delete_script_anim_item_model();
	script_anim_lead_gun = false;
	script_anim_lock_camera = 0.f;
	script_anim_section = nullptr;
	script_anim_name = nullptr;

	updateMovementLayerState();

    if (part > 2)
    {
        if (print_bone_warnings)
        {
            Msg("![player_hud::StopScriptAnim()] invalid script_anim_part %d, must be < 3", part);
            ai().script_engine().print_stack();
        }
    }
        
	// bare hands keep their last frame, the bare hands update restarts the idle itself
	if (part < 2 && !bare_hands_active())
		re_sync_anim(part + 1);

	if (part > 1 || m_attached_items[part])
		OnMovementChanged((ACTOR_DEFS::EMoveCommand)0);

	// fires last so a handler that starts the next motion is not overwritten by the resync
	// reason 0 = the motion reached its end, 1 = something stopped it early
	if (part < 3 && section.size())
	{
		::luabind::functor<void> on_anim_end;
		if (ai().script_engine().functor("_G.CActorHudOnScriptAnimEnd", on_anim_end))
			on_anim_end(int(part), section.c_str(), anm_name.c_str(), forced ? 1 : 0);
	}
}

//part: 0 = right arm; 1 = left arm
u32 player_hud::anim_play(u16 part, const MotionID& M, BOOL bMixIn, const CMotionDef*& md, float speed, u16 override_part)
{
	u16 part_id = u16(-1);
	if (attached_item(0) && attached_item(1))
		part_id = ((part == 0) ? 2 : 1);
	else
		part_id = 0;

	if (override_part != u16(-1))
		part_id = override_part;

	play_blend(this, part_id, M, bMixIn, speed);

	return motion_length(M, md, speed);
}

//part: 0 = right arm; 1 = left arm
u32 player_hud::add_anim_play(u16 part, const MotionID &M, BOOL bMixIn, const CMotionDef *&md, float speed, u16 override_part, anim_play_returns* returns)
{
    u16 part_id = u16(-1);
    if (attached_item(0) && attached_item(1))
        part_id = ((part == 0) ? 2 : 1);
    else
        part_id = 0;

    if (override_part != u16(-1))
        part_id = override_part;

    play_add_blend(this, part_id, M, bMixIn, speed, false, returns);

    return motion_length(M, md, speed);
}

player_hud_motion_container* player_hud::get_hand_motions(LPCSTR section)
{
	for (hand_motions* phm : m_hand_motions)
	{
		if (phm->section == section)
			return &phm->pm;
	}

	hand_motions* res = xr_new<hand_motions>();
	res->section = section;
	res->pm.load(m_model, section);
	m_hand_motions.push_back(res);

	return &res->pm;
}

void player_hud::update_script_item()
{
	Fvector ypr = item_pos[1];
	ypr.mul(PI / 180.f);
	m_attach_offset.setHPB(ypr.x, ypr.y, ypr.z);
	m_attach_offset.translate_over(item_pos[0]);

	calc_transform(m_attach_idx, m_attach_offset, m_item_pos, script_anim_lead_gun);

	if (script_anim_item_model)
	{
		script_anim_item_model->UpdateTracks();
		script_anim_item_model->dcast_PKinematics()->CalculateBones_Invalidate();
		script_anim_item_model->dcast_PKinematics()->CalculateBones(TRUE);
	}
}

// 0 = right arm + hand, 1 = left arm + hand, 2 = both
u32 player_hud::script_anim_play(u8 hand, LPCSTR section, LPCSTR anm_name, bool bMixIn, float speed)
{
	// a new play replaces the running motion, which then reports no end
	script_anim_section = nullptr;
	script_anim_name = nullptr;

	if (!pSettings->section_exist(section))
	{
		Msg("!script motion section [%s] does not exist", section);
		m_parkour_owned = m_parkour_phase_sync = false; // as below: it ends by its deadline
		m_bStopAtEndAnimIsRunning = true;
		script_anim_end = Device.dwTimeGlobal;

		return 0;
	}

	xr_string pos = "hands_position";
	xr_string rot = "hands_orientation";

	if (UI().is_widescreen())
	{
		pos.append("_16x9");
		rot.append("_16x9");
	}

	Fvector def = { 0.f, 0.f, 0.f };
	Fvector offs = READ_IF_EXISTS(pSettings, r_fvector3, section, pos.c_str(), def);
	Fvector rrot = READ_IF_EXISTS(pSettings, r_fvector3, section, rot.c_str(), def);

	if (pSettings->line_exist(section, "item_visual"))
	{
		delete_script_anim_item_model();
		create_script_anim_item_model(section);

		item_pos[0] = READ_IF_EXISTS(pSettings, r_fvector3, section, "item_position", def);
		item_pos[1] = READ_IF_EXISTS(pSettings, r_fvector3, section, "item_orientation", def);
		script_anim_item_attached = READ_IF_EXISTS(pSettings, r_bool, section, "item_attached", true);
		m_attach_idx = READ_IF_EXISTS(pSettings, r_u8, section, "attach_place_idx", 0);
		script_anim_lead_gun = READ_IF_EXISTS(pSettings, r_bool, section, "lh_lead_gun", false);

		if (!script_anim_item_attached)
		{
			Fmatrix attach_offs;
			Fvector ypr = item_pos[1];
			ypr.mul(PI / 180.f);
			attach_offs.setHPB(ypr.x, ypr.y, ypr.z);
			attach_offs.translate_over(item_pos[0]);
			m_item_pos = attach_offs;
		}
	}

	script_anim_offset[0] = offs;
	script_anim_offset[1] = rrot;
	script_anim_lock_camera_target = clampr(READ_IF_EXISTS(pSettings, r_float, section, "lock_to_camera", 0.f), 0.f, 1.f); // lock_to_camera target strength, 0 = normal hud, 1 = locked to render
	script_anim_lock_camera_time = READ_IF_EXISTS(pSettings, r_float, section, "lock_to_camera_time", 0.f); // seconds for a 0-1 ramp, starting from 0.
	script_anim_lock_camera = script_anim_lock_camera_time > 0.f ? 0.f : script_anim_lock_camera_target;
	if (script_anim_lock_camera > 0.f)
		script_anim_offset_factor = 1.f;
	script_anim_part = hand;
	m_script_anim_section = section;

	player_hud_motion_container* pm = get_hand_motions(section);
	player_hud_motion* phm = pm->find_motion(anm_name);

	// a failed play ends by its deadline, not with the parkour motion it replaced
	if (!phm || phm->m_animations.empty())
		m_parkour_owned = m_parkour_phase_sync = false;

	if (!phm)
	{
		Msg("!script motion [%s] not found in section [%s]", anm_name, section);
		m_bStopAtEndAnimIsRunning = true;
		script_anim_end = Device.dwTimeGlobal;

		return 0;
	}

	if (phm->m_animations.empty())
	{
		Msg("!script motion [%s] in section [%s] has no animations", anm_name, section);
		m_bStopAtEndAnimIsRunning = true;
		script_anim_end = Device.dwTimeGlobal;

		return 0;
	}

	// set once the motion is known to exist so a failed play reports nothing
	script_anim_section = section;
	script_anim_name = anm_name;

	const motion_descr& M = phm->m_animations[Random.randI(phm->m_animations.size())];

	// the loader replaces a missing cycle with the idle down pose under the requested name, so check the picked entry by its name
	const bool cycle_resolved = m_model->ID_Cycle_Safe(M.name).valid();

	// set after the checks so a failed play leaves the blend out on the hand that played
	script_anim_last_part = hand;

	if (script_anim_item_model)
	{
		shared_str item_anm_name;
		if (phm->m_base_name != phm->m_additional_name)
			item_anm_name = phm->m_additional_name;
		else
			item_anm_name = M.name;

		MotionID M2 = script_anim_item_model->ID_Cycle_Safe(item_anm_name);
		if (!M2.valid())
			M2 = script_anim_item_model->ID_Cycle_Safe("idle");

		R_ASSERT3(M2.valid(), "model %s has no motion [idle] ", pSettings->r_string(m_sect_name, "item_visual"));

		u16 root_id = script_anim_item_model->dcast_PKinematics()->LL_GetBoneRoot();
		CBoneInstance& root_binst = script_anim_item_model->dcast_PKinematics()->LL_GetBoneInstance(root_id);
		root_binst.set_callback_overwrite(TRUE);
		root_binst.mTransform.identity();

		u16 pc = script_anim_item_model->partitions().count();
		for (u16 pid = 0; pid < pc; ++pid)
			CBlend* B = script_anim_item_model->PlayCycle(pid, M2, bMixIn, 0, 0, 0, speed);

		script_anim_item_model->dcast_PKinematics()->CalculateBones_Invalidate();
	}

    m_parkour_owned=hand<=2 && cycle_resolved && Actor() && Actor()->Parkour().Active() &&
        (!xr_strcmp(section,"item_anm_ledge_grabbing") ||
            READ_IF_EXISTS(pSettings,r_bool,section,"parkour_phase_sync",false));
    m_parkour_arms=!m_parkour_owned ? 0 : hand==2 ? 3 : hand==0 ? 1 : 2;
    m_parkour_phase_sync=m_parkour_owned &&
        READ_IF_EXISTS(pSettings,r_bool,section,"parkour_phase_sync",false);
    if (m_parkour_phase_sync)
    {
        m_parkour_ik_palm_offset[0]=READ_IF_EXISTS(pSettings,r_fvector3,section,"parkour_ik_right_palm_offset",m_parkour_ik_palm_offset[0]);
        m_parkour_ik_palm_offset[1]=READ_IF_EXISTS(pSettings,r_fvector3,section,"parkour_ik_left_palm_offset",m_parkour_ik_palm_offset[1]);
        m_parkour_reach_started=Device.dwTimeGlobal;
        m_parkour_reach_weight=0.f;
        m_parkour_reach_duration=READ_IF_EXISTS(pSettings,r_float,section,"parkour_reach_duration",.035f);
        if (!_valid(m_parkour_reach_duration) || m_parkour_reach_duration<=EPS) m_parkour_reach_duration=.035f;
        m_parkour_release_smoothing=READ_IF_EXISTS(pSettings,r_float,section,"parkour_release_smoothing",0.f);
        if (!_valid(m_parkour_release_smoothing) || m_parkour_release_smoothing<0.f) m_parkour_release_smoothing=0.f;
        m_parkour_reach_fraction=READ_IF_EXISTS(pSettings,r_float,section,"parkour_reach_fraction",.12f);
        if (!_valid(m_parkour_reach_fraction) || m_parkour_reach_fraction<=0.f ||
            m_parkour_reach_fraction>=1.f) m_parkour_reach_fraction=.12f;
        m_parkour_motion=M.mid;
    }
    // Push-off distance (down, back along the view) for released hands; the same
    // offset hides the arms below the view while they enter and after a miss.
    m_parkour_release_tuck=READ_IF_EXISTS(pSettings,r_fvector2,section,"parkour_release_tuck",Fvector2().set(.55f,.35f));
    if (!_valid(m_parkour_release_tuck.x) || !_valid(m_parkour_release_tuck.y)) m_parkour_release_tuck.set(.55f,.35f);
    m_parkour_release_depth=READ_IF_EXISTS(pSettings,r_float,section,"parkour_release_depth",0.f);
    if (!_valid(m_parkour_release_depth) || m_parkour_release_depth<0.f) m_parkour_release_depth=0.f;
    m_parkour_entry_duration=READ_IF_EXISTS(pSettings,r_float,section,"parkour_entry_duration",.22f);
    if (!_valid(m_parkour_entry_duration) || m_parkour_entry_duration<=EPS) m_parkour_entry_duration=.22f;
    m_parkour_exit_duration=READ_IF_EXISTS(pSettings,r_float,section,"parkour_exit_duration",.25f);
    if (!_valid(m_parkour_exit_duration) || m_parkour_exit_duration<=EPS) m_parkour_exit_duration=.25f;
    m_parkour_reach_started=Device.dwTimeGlobal;
    m_parkour_exit_started=0;
    for (auto& arm : m_parkour_ik)
    {
        arm.palm_calibrated=false;arm.motion_phase=0.f;arm.shoulder_shift.set(0.f,0.f,0.f);
        arm.applied_shift.set(0.f,0.f,0.f);arm.applied_release=1.f;arm.early_release=0.f;
    }
	play_blend(this, (hand == 2 ? 0 : hand == 0 ? 2 : 1), M.mid, bMixIn, speed, true);
    sync_parkour_motion();

	const CMotionDef* md;
	u32 length = motion_length(M.mid, md, speed);

	if (length > 0)
	{
		m_bStopAtEndAnimIsRunning = true;
		script_anim_end = Device.dwTimeGlobal + length;
	}
	else if (!cycle_resolved)
	{
		m_bStopAtEndAnimIsRunning = true;
		script_anim_end = Device.dwTimeGlobal;
	}
	else
	{
		m_bStopAtEndAnimIsRunning = false;
	}

	updateMovementLayerState();

	return length;
}

bool player_hud::allow_activation(CHudItem* item)
{
	if (script_anim_part != u8(-1))
		return false;
	else if (m_attached_items[1])
		return m_attached_items[1]->m_parent_hud_item->CheckCompatibility(item);
	else
		return true;
}

shared_str current_player_hud_sect;
void player_hud::attach_item(CHudItem* item)
{
	attachable_hud_item* pi = item->HudItemData();
	int item_idx = pi->m_attach_place_idx;

	if (m_attached_items[item_idx] != pi)
	{
		if (m_attached_items[item_idx])
			m_attached_items[item_idx]->m_parent_hud_item->on_b_hud_detach();

		m_attached_items[item_idx] = pi;

		if (item_idx == 0 && m_attached_items[1])
			m_attached_items[1]->m_parent_hud_item->CheckCompatibility(item);

		item->on_a_hud_attach();

		updateMovementLayerState();
	}
}

static void sync_part_cycle(IKinematicsAnimated* model, u16 pid, const MotionID& M, const CBlend* src)
{
	CBlend* B = model->PlayCycle(pid, M, TRUE);
	if (!B)
		return;

	B->timeCurrent = src->timeCurrent;
	B->speed = src->speed;
}

//sync anim of other part to selected part (1 = sync to left hand anim; 2 = sync to right hand anim)
void player_hud::re_sync_anim(u8 part)
{
	if (part != 1 && part != 2)
		return;

	IKinematicsAnimated* src = part == 1 ? m_model_2 : m_model;

	// a held hand pose keeps its partition the same way play_blend skips it
	const bool hold_pose[2] = { override_hand_pose[0] && !attached_item(1), override_hand_pose[1] && !attached_item(1) };

	u32 bc = src->LL_PartBlendsCount(part);
	for (u32 bidx = 0; bidx < bc; ++bidx)
	{
		CBlend* BR = src->LL_PartBlend(part, bidx);
		if (!BR)
			continue;

		MotionID M = BR->motionID;

		u16 pc = m_model->partitions().count(); //same on both armatures
		for (u16 pid = 0; pid < pc; ++pid)
		{
			// the right arm armature never drives its left hand partition, the source already plays
			if (pid != 1 && !(src == m_model && pid == part) && !(pid == 4 && hold_pose[1]))
				sync_part_cycle(m_model, pid, M, BR);

			if (!(src == m_model_2 && pid == part) && !(pid == 3 && hold_pose[0]))
				sync_part_cycle(m_model_2, pid, M, BR);
		}
	}
}

void player_hud::set_current_blend_falloff(u8 part, float falloff)
{
	IKinematicsAnimated* target = (part == 1 || part == 3) ? m_model_2 : m_model;

	if (falloff)
	{
		u32 bc = target->LL_PartBlendsCount(part);
		for (u32 bidx = 0; bidx < bc; ++bidx)
		{
			CBlend* BR = target->LL_PartBlend(part, bidx);
			if (!BR)
				continue;

			BR->blendFalloff = falloff;
		}
	}
}

//sync hand animation back to the animation currently playing on that arm
void player_hud::re_sync_hand(bool left, float accrue, float falloff)
{
	IKinematicsAnimated* target = left ? m_model_2 : m_model;

	// PlayCycle may update tracks and retire source blends; snapshot before creating any.
	struct SourceBlend
	{
		MotionID motion;
		float time;
		float speed;
	};
	xr_vector<SourceBlend> sources;
	const u32 count = target->LL_PartBlendsCount(left ? 1 : 2);
	for (u32 i = 0; i < count; ++i)
	{
		const CBlend* blend = target->LL_PartBlend(left ? 1 : 2, i);
		if (blend && blend->motionID.valid())
			sources.push_back({blend->motionID, blend->timeCurrent, blend->speed});
	}
	for (const SourceBlend& source : sources)
	{
		CBlend* blend = target->PlayCycle(left ? 3 : 4, source.motion, TRUE);
		if (!blend)
			continue;
		blend->timeCurrent = source.time;
		blend->speed = source.speed;
		if (accrue)
			blend->blendAccrue = accrue;
	}

	if (falloff) set_current_blend_falloff(left ? 3 : 4, falloff);
}

//set cycle time (0...1) part: 0 = root; 1 = left hand; 2 = right hand
void player_hud::set_part_cycle_time(u8 part, float time, float set_time)
{
	if (part == 0)
	{
		IKinematicsAnimated* target = m_attached_items[0] && m_attached_items[0]->m_model
			? m_attached_items[0]->m_model->dcast_PKinematicsAnimated() : nullptr;
		if (target)
		{
			const u32 count = target->LL_PartBlendsCount(0);
			for (u32 i = 0; i < count; ++i)
			{
				CBlend* blend = target->LL_PartBlend(0, i);
				if (blend)
					blend->timeCurrent = set_time ? set_time : blend->timeTotal * time;
			}
		}

		set_part_cycle_time(1, time, set_time);
		set_part_cycle_time(2, time, set_time);
		return;
	}

	IKinematicsAnimated* target = part == 1 ? m_model_2 : m_model;

	u32 bc = target->LL_PartBlendsCount(part);
	for (u32 bidx = 0; bidx < bc; ++bidx)
	{
		CBlend* BR = target->LL_PartBlend(part, bidx);
		if (!BR)
			continue;

		if (set_time)
			BR->timeCurrent = set_time;
		else
			BR->timeCurrent = BR->timeTotal * time;
	}

	bc = target->LL_PartBlendsCount(part == 1 ? 3 : 4);
	for (u32 bidx = 0; bidx < bc; ++bidx)
	{
		CBlend* BR = target->LL_PartBlend(part == 1 ? 3 : 4, bidx);
		if (!BR)
			continue;

		if (set_time)
			BR->timeCurrent = set_time;
		else
			BR->timeCurrent = BR->timeTotal * time;
	}
}

//part: 0 = root; 1 = left hand; 2 = right hand
void player_hud::set_part_cycle_speed(u8 part, float speed)
{
	if (part == 0)
	{
		set_part_cycle_speed(1, speed);
		set_part_cycle_speed(2, speed);
	}
	u32 bc = part == 1 ? m_model_2->LL_PartBlendsCount(part) : m_model->LL_PartBlendsCount(part);
	for (u32 bidx = 0; bidx < bc; ++bidx)
	{
		CBlend* BR = part == 1 ? m_model_2->LL_PartBlend(part, bidx) : m_model->LL_PartBlend(part, bidx);
		if (!BR)
			continue;

		BR->speed = speed;
	}
}

void player_hud::detach_item_idx(u16 idx)
{
	if (NULL == m_attached_items[idx]) return;

	m_attached_items[idx]->m_parent_hud_item->on_b_hud_detach();
	m_attached_items[idx] = NULL;

	if (idx == 1)
	{
		if (m_attached_items[0])
			re_sync_anim(2);
		else
		{
			m_model_2->PlayCycle("hand_idle_doun");
		}
	}
	else if (idx == 0)
	{
		if (m_attached_items[1])
		{
			//fix for a rare case where the right hand stays visible on screen after detaching the right hand's attached item
			player_hud_motion* pm = m_attached_items[1]->m_hand_motions->find_motion("anm_idle");
			const motion_descr& M = pm->m_animations[0];
			m_model->PlayCycle(0, M.mid, false);
			m_model->PlayCycle(2, M.mid, false);
		}
		else
		{
			m_model->PlayCycle("hand_idle_doun");
		}
	}

	if (!m_attached_items[0] && !m_attached_items[1])
	{
		m_model->PlayCycle("hand_idle_doun");
		m_model_2->PlayCycle("hand_idle_doun");
	}
}

void player_hud::detach_item(CHudItem* item)
{
	if (!item->IsAttachedToHUD()) return;
	u16 item_idx = item->HudItemData()->m_attach_place_idx;

	if (m_attached_items[item_idx] == item->HudItemData())
	{
		detach_item_idx(item_idx);
	}
}

bool player_hud::allow_script_anim()
{
	return script_anim_blocked_reason() == 0;
}

// 0 = allowed, 1/2 = right hand item pending/bore, 3/4 = left hand item, 5 = a script anim holds the hands
int player_hud::script_anim_blocked_reason()
{
	if (m_attached_items[0])
	{
		if (m_attached_items[0]->m_parent_hud_item->IsPending())
			return 1;
		if (m_attached_items[0]->m_parent_hud_item->GetState() == CHudItem::EHudStates::eBore)
			return 2;
	}

	if (m_attached_items[1])
	{
		if (m_attached_items[1]->m_parent_hud_item->IsPending())
			return 3;
		if (m_attached_items[1]->m_parent_hud_item->GetState() == CHudItem::EHudStates::eBore)
			return 4;
	}

	if (script_anim_part != u8(-1))
		return 5;

	return 0;
}

bool player_hud::need_blend_anm(u8 part)
{
	if (part > 1)
		return false;

	if (bare_hands_active())
		return true;

	return ((script_anim_part == part || script_anim_part == 2) ||
		(m_attached_items[part] && m_attached_items[part]->m_parent_hud_item->NeedBlendAnm()));
}

void player_hud::calc_transform(u16 attach_slot_idx, const Fmatrix& offset, Fmatrix& result, bool leadGun)
{
	IKinematics* kin = (attach_slot_idx == 0) ? m_model->dcast_PKinematics() : m_model_2->dcast_PKinematics();
	Fmatrix ancor_m = kin->LL_GetTransform(m_ancors[(leadGun ? 0 : attach_slot_idx)]);
	result.mul((attach_slot_idx == 0) ? m_transform : m_transform_2, ancor_m);
	result.mulB_43(offset);
}

bool player_hud::inertion_allowed()
{
	attachable_hud_item* hi = m_attached_items[0];
	if (hi)
	{
		bool res = (hi->m_parent_hud_item->HudInertionEnabled() && hi->m_parent_hud_item->HudInertionAllowed());
		return res;
	}
	return true;
}

void player_hud::OnMovementChanged(ACTOR_DEFS::EMoveCommand cmd)
{
	if (cmd == 0)
	{
		if (m_attached_items[0])
		{
			if (m_attached_items[0]->m_parent_hud_item->GetState() == CHUDState::eIdle)
				m_attached_items[0]->m_parent_hud_item->PlayAnimIdle();
		}
		if (m_attached_items[1])
		{
			if (m_attached_items[1]->m_parent_hud_item->GetState() == CHUDState::eIdle)
				m_attached_items[1]->m_parent_hud_item->PlayAnimIdle();
		}
		if (m_attached_items[SCOPE_ATTACH_IDX])
		{
			if (m_attached_items[SCOPE_ATTACH_IDX]->m_parent_hud_item->GetState() == CHUDState::eIdle)
				m_attached_items[SCOPE_ATTACH_IDX]->m_parent_hud_item->PlayAnimIdle();
		}
	}
	else
	{
		if (m_attached_items[0])
			m_attached_items[0]->m_parent_hud_item->OnMovementChanged(cmd);

		if (m_attached_items[1])
			m_attached_items[1]->m_parent_hud_item->OnMovementChanged(cmd);

		if (m_attached_items[SCOPE_ATTACH_IDX])
			m_attached_items[SCOPE_ATTACH_IDX]->m_parent_hud_item->OnMovementChanged(cmd);
	}

	::luabind::functor<void> func;
	if (ai().script_engine().functor("_g.player_hud__OnMovementChanged", func))
	{
		func(cmd);
	}

	updateMovementLayerState();
}

bool nearwall_callback(int target, float ofs, const Fvector& dir, Fmatrix& mat)
{
	::luabind::functor<void> on_nearwall;
	if (!ai().script_engine().functor("_G.CActorHudOnNearWall", on_nearwall))
	{
		return false;
	}

	::luabind::object table = ::luabind::newtable(ai().script_engine().lua());
	table["target"] = target;
	table["offset"] = ofs;
	table["direction"] = dir;
	table["matrix"] = mat;
	table["override"] = false;
	on_nearwall(table);
	mat = ::luabind::object_cast<Fmatrix>(table["matrix"]);
	return ::luabind::object_cast<bool>(table["override"]);
}

void update_nearwall(int target, const attachable_hud_item* item, Fmatrix& nearwall)
{
	CHudItem* parent = item->m_parent_hud_item;
	const SPickParam& pp = parent->GetPick();
	float ofs = parent->GetNearWallOffset();
	nearwall = Fmatrix().identity();
	Fvector dir = Fvector().mul(pp.barrel_matrix.k, -1);
	Device.mView.transform_dir(dir);

	if (!nearwall_callback(target, ofs, dir, nearwall))
	{
		dir.mul(ofs);
		nearwall.translate_add(dir);
	}
}

void apply_nearwall(Fmatrix& transform, Fmatrix& nearwall, attachable_hud_item* item)
{
	transform.mulB_43(nearwall);

	Fmatrix mInv = transform;
	mInv.invert();

	Fmatrix delta = mInv;
	delta.mulB_43(item->m_item_transform);
	Fmatrix deltaInv = delta;
	deltaInv.invert();

	nearwall.mulA_43(deltaInv);
	nearwall.mulB_43(delta);
	item->m_item_transform.mulB_43(nearwall);
	item->m_parent_hud_item->UpdatePick();
}

void player_hud::OnFrame()
{
	// If we have a main-hand item...
	if (m_attached_items[0])
		// Delegate control
		m_attached_items[0]->m_parent_hud_item->OnFrame();

	// If we have an off-hand item...
	if (m_attached_items[1])
		// Delegate control
		m_attached_items[1]->m_parent_hud_item->OnFrame();

	// If near-wall is in position mode...
	if (g_nearwall == NW_POS)
	{
		Fmatrix nearwall_0;

		// If we have a main-hand item...
		if (m_attached_items[0])
		{
			update_nearwall(1, m_attached_items[0], nearwall_0);

			// If we have no off-hand item
			if (!m_attached_items[1])
			{
				// Apply the main hand item's nearwall to the left arm
				m_transform_2.mulB_43(nearwall_0);
			}

			apply_nearwall(m_transform, nearwall_0, m_attached_items[0]);
		}

		// If we have an off-hand item...
		if (m_attached_items[1])
		{
			Fmatrix nearwall_1 = Fmatrix().identity();
			update_nearwall(2, m_attached_items[1], nearwall_1);

			// If we have a main-hand item...
			if (m_attached_items[0])
			{
				// And it is a weapon...
				CWeapon* pWeapon = smart_cast<CWeapon*>(m_attached_items[0]->m_parent_hud_item);
				if (pWeapon)
				{
					// Interpolate between main and off -hand transforms based on aim factor
					float fac = pWeapon->GetZRotatingFactor();
					nearwall_1.i.lerp(nearwall_1.i, nearwall_0.i, fac);
					nearwall_1.i.normalize();
					nearwall_1.j.lerp(nearwall_1.j, nearwall_0.j, fac);
					nearwall_1.j.normalize();
					nearwall_1.k.lerp(nearwall_1.k, nearwall_0.k, fac);
					nearwall_1.k.normalize();
					nearwall_1.c.lerp(nearwall_1.c, nearwall_0.c, fac);
				}
			}

			// Apply nearwall to left arm
			apply_nearwall(m_transform_2, nearwall_1, m_attached_items[1]);
		}

		if (m_attached_items[SCOPE_ATTACH_IDX])
		{
			CHudItem* parent = m_attached_items[SCOPE_ATTACH_IDX]->m_parent_hud_item;
			m_attached_items[SCOPE_ATTACH_IDX]->m_item_transform.mulB_43(nearwall_0);
		}
	}

	if (g_actor && g_actor->IsFocused() && m_model && m_model_2)
	{
        // Update weapon transforms
		if (m_attached_items[0])
			m_attached_items[0]->update_attachments_xform();

		if (m_attached_items[1])
			m_attached_items[1]->update_attachments_xform();

        // Call Lua to update targets and solve IK
		finalize_hands_ik();

        // Update hud attachments transforms
		xr_map<shared_str, script_attachment*>& actor_hud_attachments = *g_actor->GetAttachments();
		for (auto& pair : actor_hud_attachments)
		{
			script_attachment* att = pair.second;
			if (att->GetType() == eSA_HUD)
			{
				bool m2 = att->GetParentBone() < 21;
				att->UpdateXFORM(m2 ? m_model_2->dcast_PKinematics() : m_model->dcast_PKinematics(), m2 ? &m_transform_2 : &m_transform);
			}
		}
	}
}

void player_hud::net_Relcase(CObject* obj)
{
	if (m_attached_items[0])
		m_attached_items[0]->m_parent_hud_item->net_Relcase(obj);

	if (m_attached_items[1])
		m_attached_items[1]->m_parent_hud_item->net_Relcase(obj);

	if (m_attached_items[SCOPE_ATTACH_IDX])
		m_attached_items[SCOPE_ATTACH_IDX]->m_parent_hud_item->net_Relcase(obj);
}
