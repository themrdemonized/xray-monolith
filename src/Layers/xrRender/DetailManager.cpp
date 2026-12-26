// DetailManager.cpp: implementation of the CDetailManager class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#include "DetailManager.h"
#include "cl_intersect.h"

#include "../../xrCore/profiler.h"

#ifdef _EDITOR
#	include "ESceneClassList.h"
#	include "Scene.h"
#	include "SceneObject.h"
#	include "igame_persistent.h"
#	include "environment.h"
#else
#	include "../../xrEngine/igame_persistent.h"
#	include "../../xrEngine/environment.h"
#   include <xmmintrin.h>
#endif


const float dbgOffset = 0.f;
const int dbgItems = 128;

//--------------------------------------------------- Decompression
static int magic4x4[4][4] =
{
	{0, 14, 3, 13},
	{11, 5, 8, 6},
	{12, 2, 15, 1},
	{7, 9, 4, 10}
};

void bwdithermap(int levels, int magic[16][16])
{
	/* Get size of each step */
	float N = 255.0f / (levels - 1);

	/*
	* Expand 4x4 dither pattern to 16x16.  4x4 leaves obvious patterning,
	* and doesn't give us full intensity range (only 17 sublevels).
	*
	* magicfact is (N - 1)/16 so that we get numbers in the matrix from 0 to
	* N - 1: mod N gives numbers in 0 to N - 1, don't ever want all
	* pixels incremented to the next level (this is reserved for the
	* pixel value with mod N == 0 at the next level).
	*/

	float magicfact = (N - 1) / 16;
	for (int i = 0; i < 4; i++)
		for (int j = 0; j < 4; j++)
			for (int k = 0; k < 4; k++)
				for (int l = 0; l < 4; l++)
					magic[4 * k + i][4 * l + j] =
						(int)(0.5 + magic4x4[i][j] * magicfact +
							(magic4x4[k][l] / 16.) * magicfact);
}

//--------------------------------------------------- Decompression

void CDetailManager::SSwingValue::lerp(const SSwingValue& A, const SSwingValue& B, float f)
{
	float fi = 1.f - f;
	amp1 = fi * A.amp1 + f * B.amp1;
	amp2 = fi * A.amp2 + f * B.amp2;
	rot1 = fi * A.rot1 + f * B.rot1;
	rot2 = fi * A.rot2 + f * B.rot2;
	speed = fi * A.speed + f * B.speed;
}

//---------------------------------------------------

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CDetailManager::CDetailManager()
{
	dtFS = 0;
	dtSlots = 0;
	hw_BatchSize = 0;
#if !defined(USE_DX11)
	hw_Geom = 0;
	hw_VB = 0;
	hw_IB = 0;
#endif
	m_time_rot_1 = 0;
	m_time_rot_2 = 0;
	m_time_pos = 0;
	m_global_time_old = 0;
	m_detail_camera_position.set(0.f, 0.f, 0.f);
	m_detail_full_transform.identity();
	m_detail_wind_strength = .3f;
	m_detail_benders_count = 1;
	m_detail_animation_frame = u32(-1);
	m_detail_prev_time = 0.f;
	m_detail_prev_dir1.set(0.f, 0.f, 0.f, 0.f);
	m_detail_prev_dir2.set(0.f, 0.f, 0.f, 0.f);

    m_frame_calc = 0;
    m_frame_rendered.store(0, std::memory_order_relaxed);

#ifdef DETAIL_RADIUS
	// KD: variable detail radius
	dm_size = dm_current_size;
	dm_cache_line = dm_current_cache_line;
	dm_cache1_line = dm_current_cache1_line;
	dm_cache_size = dm_current_cache_size;
	dm_fade = dm_current_fade;
	ps_r__Detail_density = ps_current_detail_density;
	ps_r__Detail_height = ps_current_detail_height;
	cache_level1 = (CacheSlot1**)Memory.mem_alloc(dm_cache1_line * sizeof(CacheSlot1*)
#ifdef USE_MEMORY_MONITOR
        , "CDetailManager::cache_level1"
#endif
	);
	for (u32 i = 0; i < dm_cache1_line; ++i)
	{
		cache_level1[i] = (CacheSlot1*)Memory.mem_alloc(dm_cache1_line * sizeof(CacheSlot1)
#ifdef USE_MEMORY_MONITOR
            , "CDetailManager::cache_level1 " + i
#endif
		);
		for (u32 j = 0; j < dm_cache1_line; ++j)
			new(&(cache_level1[i][j])) CacheSlot1();
	}

	cache = (Slot***)Memory.mem_alloc(dm_cache_line * sizeof(Slot**)
#ifdef USE_MEMORY_MONITOR
        , "CDetailManager::cache"
#endif
	);
	for (u32 i = 0; i < dm_cache_line; ++i)
		cache[i] = (Slot**)Memory.mem_alloc(dm_cache_line * sizeof(Slot*)
#ifdef USE_MEMORY_MONITOR
        , "CDetailManager::cache " + i
#endif
		);

	cache_pool = (Slot *)Memory.mem_alloc(dm_cache_size * sizeof(Slot)
#ifdef USE_MEMORY_MONITOR
        , "CDetailManager::cache_pool"
#endif
	);
	for (u32 i = 0; i < dm_cache_size; ++i)
		new(&(cache_pool[i])) Slot();
	/*
	CacheSlot1 						cache_level1[dm_cache1_line][dm_cache1_line];
	Slot*							cache		[dm_cache_line][dm_cache_line];	// grid-cache itself
	Slot							cache_pool	[dm_cache_size];				// just memory for slots */
#endif
}

CDetailManager::~CDetailManager()
{
	if (dtFS)
	{
		FS.r_close(dtFS);
		dtFS = 0;
	}

#ifdef DETAIL_RADIUS
	for (u32 i = 0; i < dm_cache_size; ++i)
		cache_pool[i].~Slot();
	Memory.mem_free(cache_pool);

	for (u32 i = 0; i < dm_cache_line; ++i)
		Memory.mem_free(cache[i]);
	Memory.mem_free(cache);

	for (u32 i = 0; i < dm_cache1_line; ++i)
	{
		for (u32 j = 0; j < dm_cache1_line; ++j)
			cache_level1[i][j].~CacheSlot1();
		Memory.mem_free(cache_level1[i]);
	}
	Memory.mem_free(cache_level1);
#endif
}

/*
*/
#ifndef _EDITOR

/*
void dump	(CDetailManager::vis_list& lst)
{
	for (int i=0; i<lst.size(); i++)
	{
		Msg("%8x / %8x / %8x",	lst[i]._M_start, lst[i]._M_finish, lst[i]._M_end_of_storage._M_data);
	}
}
*/
void CDetailManager::Load()
{
	// Open file stream
	if (!FS.exist("$level$", "level.details"))
	{
		dtFS = NULL;
		return;
	}

	string_path fn;
	FS.update_path(fn, "$level$", "level.details");
	dtFS = FS.r_open(fn);

	// Header
	dtFS->r_chunk_safe(0, &dtH, sizeof(dtH));
	R_ASSERT(dtH.version == DETAIL_VERSION_3 || dtH.version == DETAIL_VERSION_4);
	u32 m_count = dtH.object_count;
	R_ASSERT(m_count <= (u32)dm_max_objects);

	// Models
	IReader* m_fs = dtFS->open_chunk(1);
	for (u32 m_id = 0; m_id < m_count; m_id++)
	{
		CDetail* dt = xr_new<CDetail>();
		IReader* S = m_fs->open_chunk(m_id);
		dt->Load(S);
		objects.push_back(dt);
		S->close();
	}
	m_fs->close();

	// Slots: copy into a heap-owned wide (v4) array, expanding v3 slots on the fly.
	u32 slot_count = dtH.size_x * dtH.size_z;
	dtSlots = xr_alloc<DetailSlot>(slot_count);
	IReader* m_slots = dtFS->open_chunk(2);
	if (dtH.version == DETAIL_VERSION_4)
	{
		R_ASSERT(m_slots->length() >= slot_count * sizeof(DetailSlot));
		memcpy(dtSlots, m_slots->pointer(), slot_count * sizeof(DetailSlot));
	}
	else // DETAIL_VERSION_3: 16-byte slots -> expand into 20-byte working slots
	{
		R_ASSERT(m_slots->length() >= slot_count * sizeof(DetailSlot_v3));
		const DetailSlot_v3* src = (const DetailSlot_v3*)m_slots->pointer();
		for (u32 i = 0; i < slot_count; ++i) expand_v3(dtSlots[i], src[i]);
	}
	m_slots->close();

	// Release details
	FS.r_close(dtFS);

	// Initialize 'vis' and 'cache'
	for (u32 i = 0; i < 3; ++i) m_visibles[i].resize(objects.size());
	cache_Initialize();

	// Make dither matrix
	bwdithermap(2, dither);

	// Hardware specific optimizations
	hw_Load();

	// swing desc
	// normal
	swing_desc[0].amp1 = pSettings->r_float("details", "swing_normal_amp1");
	swing_desc[0].amp2 = pSettings->r_float("details", "swing_normal_amp2");
	swing_desc[0].rot1 = pSettings->r_float("details", "swing_normal_rot1");
	swing_desc[0].rot2 = pSettings->r_float("details", "swing_normal_rot2");
	swing_desc[0].speed = pSettings->r_float("details", "swing_normal_speed");
	// fast
	swing_desc[1].amp1 = pSettings->r_float("details", "swing_fast_amp1");
	swing_desc[1].amp2 = pSettings->r_float("details", "swing_fast_amp2");
	swing_desc[1].rot1 = pSettings->r_float("details", "swing_fast_rot1");
	swing_desc[1].rot2 = pSettings->r_float("details", "swing_fast_rot2");
	swing_desc[1].speed = pSettings->r_float("details", "swing_fast_speed");

	if (ps_r2_ls_flags.test(R2FLAG_EXP_MT_CALC))
	{
		// MT-details (@front)
		Device.seqParallelRender.push_back(xr_make_delegate(this, &CDetailManager::MT_CALC));
	}
}
#endif
void CDetailManager::Unload()
{
	auto I = std::find(Device.seqParallelRender.begin(), Device.seqParallelRender.end(), xr_make_delegate(this, &CDetailManager::MT_CALC));

	if (I != Device.seqParallelRender.end())
		Device.seqParallelRender.erase(I);

	hw_Unload();

	for (DetailIt it = objects.begin(); it != objects.end(); it++)
	{
		(*it)->Unload();
		xr_delete(*it);
	}
	objects.clear();
	m_visibles[0].clear();
	m_visibles[1].clear();
	m_visibles[2].clear();
	FS.r_close(dtFS);
	dtFS = 0;

#if defined(USE_DX11)
	m_detail_frame.instances.clear();
	for (auto& models : m_detail_frame.models)
		models.clear();
	m_detail_frame.outdoor_visible = false;
    for (u32 context_id = 0; context_id < RenderContext::ContextCount; ++context_id)
    {
        for (auto& entry : detailSRV_map[context_id])
            _RELEASE(entry.second);
        detailSRV_map[context_id].clear();
        for (auto& entry : detailBuffer_map[context_id])
            _RELEASE(entry.second);
        detailBuffer_map[context_id].clear();
    }
#endif
	xr_free(dtSlots); // heap-owned wide slot array (was a VFS alias pre-v4)
}

#ifndef _EDITOR
// Rebuild details with current values
void details_reload(CDetailManager*& D)
{
	if (!D) return;
	D->Unload();
	xr_delete(D);
	D = xr_new<CDetailManager>();
	D->Load();
	if (D->dtSlots)
		Msg("* details_reload: %u mesh(es), v%u", u32(D->objects.size()), u32(D->dtH.version));
	else
		Log("! details_reload: no level.details");
}
#endif

extern ECORE_API float r_ssaDISCARD;
extern float ps_r__ssaDISCARD_exp;
extern float ps_r__ssaDISCARD_fade_k;
void CDetailManager::UpdateVisibleM()
{
	const Fvector& EYE = m_detail_camera_position;

	CFrustum View;
	View.CreateFromMatrix(m_detail_full_transform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);

	float fade_limit = dm_fade;
	fade_limit = fade_limit * fade_limit;
	float fade_start = 1.f;
	fade_start = fade_start * fade_start;
	float fade_range = fade_limit - fade_start;
	float r_ssaCHEAP = 16 * r_ssaDISCARD;
    float fade_start_ssa = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;

	// Initialize 'vis' and 'cache'
	// Collect objects for rendering
	RDEVICE.Statistic->RenderDUMP_DT_VIS.Begin();
	for (u32 _mz = 0; _mz < dm_cache1_line; _mz++)
	{
		for (u32 _mx = 0; _mx < dm_cache1_line; _mx++)
		{
			CacheSlot1& MS = cache_level1[_mz][_mx];
			if (MS.empty)
			{
				continue;
			}
			u32 mask = 0xff;
			u32 res = View.testSphere(MS.vis.sphere.P, MS.vis.sphere.R, mask);
			if (fcvNone == res)
			{
				continue; // invisible-view frustum
			}
			// test slots

			u32 dwCC = dm_cache1_count * dm_cache1_count;

			for (u32 _i = 0; _i < dwCC; _i++)
			{
				Slot* PS = *MS.slots[_i];
				Slot& S = *PS;

				//				if ( ( _i + 1 ) < dwCC );
				//					_mm_prefetch( (char *) *MS.slots[ _i + 1 ]  , _MM_HINT_T1 );

				// if slot empty - continue
				if (S.empty)
				{
					continue;
				}

				// if upper test = fcvPartial - test inner slots
				if (fcvPartial == res)
				{
					u32 _mask = mask;
					u32 _res = View.testSphere(S.vis.sphere.P, S.vis.sphere.R, _mask);
					if (fcvNone == _res)
					{
						continue; // invisible-view frustum
					}
				}
#ifndef _EDITOR
				if (!RImplementation.HOM.visible(S.vis))
				{
					continue; // invisible-occlusion
				}
#endif
				// Add to visibility structures
				if (RDEVICE.dwFrame > S.frame)
				{
					// Calc fade factor	(per slot)
					float dist_sq = EYE.distance_to_sqr(S.vis.sphere.P);
					if (dist_sq > fade_limit)
					{
						S.hidden = true;
						continue;
					}
					if (dist_sq > fade_limit) continue;
					float alpha = (dist_sq < fade_start) ? 0.f : (dist_sq - fade_start) / fade_range;
					float alpha_i = 1.f - alpha;
					float dist_sq_rcp = 1.f / dist_sq;

					if(ps_r2_ls_flags.test(R2FLAG_FAST_DETAILS_UPDATE))
						S.frame			= RDEVICE.dwFrame+1;
					else
						S.frame			= RDEVICE.dwFrame+Random.randI(15,30);

                    u32 slot_hash = GetFvectorHash(S.vis.sphere.P);
					for (int sp_id = 0; sp_id < dm_obj_in_slot; sp_id++)
					{
						SlotPart& sp = S.G[sp_id];
						if (sp.id == DetailSlot::ID_Empty) continue;

						sp.r_items[0].clear_not_free();
						sp.r_items[1].clear_not_free();
						sp.r_items[2].clear_not_free();

						float R = objects[sp.id]->bv_sphere.R;
						float Rq_drcp = R * R * dist_sq_rcp; // reordered expression for 'ssa' calc

						SlotItem **siIT = &(*sp.items.begin()), **siEND = &(*sp.items.end());
						for (; siIT != siEND; siIT++)
						{
							SlotItem& Item = *(*siIT);
							float scale = psDeviceFlags2.test(rsNoScale)
								              ? (Item.scale)
								              : (Item.scale * alpha_i);
							Item.scale_calculated = scale;
							float ssa = psDeviceFlags2.test(rsNoScale) ? scale : scale * scale * Rq_drcp;
							if (ssa < r_ssaDISCARD)
							{
								Item.alpha_target = 0;
								continue;
							}

                            // demonized: same logic as in r_dsgraph_insert_static
                            if (ssa < fade_start_ssa)
                            {
                                // Base probability of survival
                                float survival_chance = (ssa - r_ssaDISCARD) / (fade_start_ssa - r_ssaDISCARD);

                                // Get the index of this specific grass blade inside the slot
                                u32 item_index = (u32)(siIT - &(*sp.items.begin()));

                                // Mix the Slot's world position with the Item's index using a prime multiplier
                                // This ensures every blade of grass in the level has a unique, stable seed
                                u32 blade_hash = slot_hash ^ (item_index * 0x9E3779B9u);

                                // Convert to [0.0, 1.0) float
                                constexpr float hash_to_float = 1.0f / 4294967296.0f;
                                float val = blade_hash * hash_to_float;

                                // If the object's hash value is higher than its survival chance, cull it
                                if (val > _powf(survival_chance, ps_r__ssaDISCARD_exp))
                                {
                                    Item.alpha_target = 0;
                                    continue;
                                }
                            }

							u32 vis_id = 0;
							if (ssa > r_ssaCHEAP) vis_id = Item.vis_ID;

							sp.r_items[vis_id].push_back(*siIT);
							
							if (S.hidden)
							{
								Item.alpha = 0;
								S.hidden = false;
							}
							Item.alpha_target = 1;
							Item.distance = dist_sq;
							Item.position = S.vis.sphere.P;
							//2							visible[vis_id][sp.id].push_back(&Item);
						}
					}
				}
				for (int sp_id = 0; sp_id < dm_obj_in_slot; sp_id++)
				{
					SlotPart& sp = S.G[sp_id];
					if (sp.id == DetailSlot::ID_Empty) continue;
					for (u32 variant = 0; variant < 3; ++variant)
						m_visibles[variant][sp.id].add(sp.r_items[variant]);
				}
			}
		}
	}
	RDEVICE.Statistic->RenderDUMP_DT_VIS.End();
}

void CDetailManager::FinalizeVisibleDetails()
{
	const float step = RDEVICE.fTimeDelta;

#ifdef USE_DX11
	PROF_EVENT("Pack grass instances", PROF_CAT(Visibility));
	auto& instances = m_detail_frame.instances;
	instances.clear_not_free();
#endif
	for (u32 variant = 0; variant < 3; ++variant)
	{
		vis_list& list = m_visibles[variant];
#ifdef USE_DX11
		auto& models = m_detail_frame.models[variant];
		models.clear_not_free();
#endif
		for (u32 model = 0; model < list.size(); ++model)
		{
			VisibleSlotList& visible_object = list[model];
			if (visible_object.empty())
				continue;
#ifdef USE_DX11
			models.push_back({model, u32(instances.size()), visible_object.total_items(),
				u32(visible_object.end() - visible_object.begin())});
#endif
			for (const SlotItemVec* items : visible_object)
			{
				for (SlotItem* item : *items)
				{
					const float difference = _abs(item->alpha - item->alpha_target);
					if (difference <= step)
						item->alpha = item->alpha_target;
					else
						item->alpha += item->alpha < item->alpha_target ? step : -step;
#ifdef USE_DX11
					// Keep the DX11 shader's opaque exdata.w and the unfaded scale.
					instances.push_back({{item->hpb, item->scale_calculated, item->pos, item->c_hemi,
						{item->normal.x, item->normal.y, item->normal.z, 1.f}}, item->distance});
#endif
				}
			}
#ifdef USE_DX11
			// No draw retains pointers into the decompression cache.
			visible_object.clear_not_free();
#endif
		}
	}
}

#ifndef USE_DX11
void CDetailManager::Render(CBackend& cmd_list, u32 phase, float pass_fade_distance,
	light* L, CDSGraphManager* shadow_graph)
{
	PROF_EVENT("Render details", PROF_CAT(Rendering));

#ifndef _EDITOR
	if (0 == dtSlots) return;
	if (!psDeviceFlags.is(rsDetails)) return;
#endif

	// Detail rendering updates shared animation/instance state. It must not be
	// recorded by the immediate and deferred passes at the same time.
	xrCriticalSectionGuard render_guard(m_render_guard);
	fade_distance = pass_fade_distance;
	if (L)
		light_position.set(L->position);

	// Always ensure per-frame detail visibility/cache are prepared before drawing.
	// In MT mode this acts as a synchronization point with the worker task.
	MT_CALC();

	RDEVICE.Statistic->RenderDUMP_DT_Render.Begin();

#ifndef _EDITOR
	float factor = m_detail_wind_strength;
#else
	float factor			= 0.3f;
#endif
	swing_current.lerp(swing_desc[0], swing_desc[1], factor);

	cmd_list.set_CullMode(CULL_NONE);
	cmd_list.set_xform_world(Fidentity);
	hw_Render(cmd_list, phase, L, shadow_graph);
	cmd_list.set_CullMode(CULL_CCW);

	RDEVICE.Statistic->RenderDUMP_DT_Render.End();
	m_frame_rendered.store(RDEVICE.dwFrame, std::memory_order_release);
}
#endif

void __stdcall CDetailManager::MT_CALC()
{
	// Avoid speculative work while scene rendering is suspended.
	if (m_frame_rendered.load(std::memory_order_acquire) + 1 == RDEVICE.dwFrame)
		PrepareVisibility();
}

void CDetailManager::PrepareVisibility()
{
	PROF_EVENT("MT_CALC details", PROF_CAT(Visibility));

#ifndef _EDITOR
	if (0 == RImplementation.Details) return; // possibly deleted
	if (0 == dtSlots) return;
	if (!psDeviceFlags.is(rsDetails)) return;
#endif

	xrCriticalSectionGuard guard(m_mt_calc_guard);
	const u32 current_frame = RDEVICE.dwFrame;
	if (m_frame_calc != current_frame)
	{
		PROF_EVENT("details_cache_update", PROF_CAT(Visibility));
		m_detail_camera_position.set(RDEVICE.vCameraPosition_saved);
		m_detail_full_transform.set(RDEVICE.mFullTransform_saved);

#ifndef _EDITOR
		const float wind_target = g_pGamePersistent->Environment().wind_strength_factor;
		const float wind_step = _max(0.f, Device.fTimeDelta) * .5f;
		if (m_frame_calc == 0)
			m_detail_wind_strength = wind_target;
		else
			m_detail_wind_strength += clampr(wind_target - m_detail_wind_strength, -wind_step, wind_step);
		m_detail_benders_count = _min(16, ps_ssfx_grass_interactive.y + 1);

		m_detail_grass_pos[0].set(0.f, 0.f, 0.f, 0.f);
		if (ps_ssfx_grass_interactive.x > 0.f)
			m_detail_grass_pos[0].set(m_detail_camera_position.x, m_detail_camera_position.y,
				m_detail_camera_position.z, -1.f);
		m_detail_grass_dir[0].set(0.f, -99.f, 0.f, 1.f);

		const IGame_Persistent::grass_data& grass = g_pGamePersistent->grass_shader_data;
		for (int bend = 1; bend < m_detail_benders_count; ++bend)
		{
			m_detail_grass_pos[bend].set(grass.pos[bend].x, grass.pos[bend].y, grass.pos[bend].z,
				grass.radius_curr[bend]);
			m_detail_grass_dir[bend].set(grass.dir[bend].x, grass.dir[bend].y, grass.dir[bend].z,
				grass.str[bend]);
		}

		for (int bend = 0; bend < m_detail_benders_count; ++bend)
		{
			m_detail_grass_prev_pos[bend].set(grass.prev_pos[bend]);
			m_detail_grass_prev_dir[bend].set(grass.prev_dir[bend]);
		}
#endif

		Fvector& EYE = m_detail_camera_position;

		int s_x = iFloor(EYE.x / dm_slot_size + .5f);
		int s_z = iFloor(EYE.z / dm_slot_size + .5f);

		RDEVICE.Statistic->RenderDUMP_DT_Cache.Begin();
		cache_Update(s_x, s_z, EYE, dm_max_decompress);
		RDEVICE.Statistic->RenderDUMP_DT_Cache.End();

#ifndef _EDITOR
		RImplementation.HOM.MT_RENDER();
#endif
		UpdateVisibleM();
		FinalizeVisibleDetails();
		m_frame_calc = current_frame;
	}
}

#ifndef USE_DX11
void CDetailManager::details_clear()
{
    PROF_EVENT("details_clear", PROF_CAT(Rendering));
	xrCriticalSectionGuard render_guard(m_render_guard);

	// Disable fade, next render will be scene
	fade_distance = 99999;

#if RENDER!=R_R2
	if (ps_ssfx_grass_shadows.x <= 0)
		return;
#endif

	for (u32 x = 0; x < 3; x++)
	{
		vis_list& list = m_visibles[x];

		for (u32 O = 0; O < objects.size(); O++)
		{
			CDetail& Object = *objects[O];
			VisibleSlotList& vis = list[O];
			if (!vis.empty())
			{
				vis.clear_not_free();
			}
		}
	}
}
#endif
