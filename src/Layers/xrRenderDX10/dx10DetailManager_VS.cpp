#include "stdafx.h"
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"

#include "../xrRenderDX10/dx10BufferUtils.h"

// Vars to store wind prev frame data ( Motion vectors )
static u32 prev_frame = -1;
static float prev_time = 0;
static Fvector4	prev_dir1 = { 0, 0, 0 }, prev_dir2 = { 0, 0, 0 };

const int quant = 16384;
extern int r2_detail_instancing_buffer_size;
#ifndef USE_DX11
const int c_hdr = 10;
const int c_size = 4;

static D3DVERTEXELEMENT9 dwDecl[] =
{
	{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, // pos
	{0, 12, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}, // uv
	D3DDECL_END()
};

#pragma pack(push,1)
struct vertHW
{
	float x, y, z;
	short u, v, t, mid;
};
#pragma pack(pop)
#endif

#ifdef USE_DX11
struct InstanceData
{
	Fvector hpb;
	float scale;
	Fvector pos;
	float hemi;
    Fvector4 exdata;
};
static_assert(sizeof(InstanceData) == 48, "DX11 detail instances must match the existing shader layout");
#else
// Matches one float2x4 entry in the DX10 detail shaders' array constant.
struct InstanceDataDX10
{
	Fvector hpb;
	float scale;
	Fvector pos;
	float hemi;
};
static_assert(sizeof(InstanceDataDX10) == 32, "DX10 detail instances must occupy two float4 rows");

short QC(float v);
#endif
constexpr const xr_array<u32, 8> bufferSizes = {64, 128, 256, 512, 1024, 2048, 4096, 8192};

float GoToValue(float& current, float go_to)
{
	float diff = abs(current - go_to);

	float r_value = Device.fTimeDelta;

	if (diff - r_value <= 0)
	{
		current = go_to;
		return 0;
	}

	return current < go_to ? r_value : -r_value;
}

void CDetailManager::hw_Load_Shaders()
{
	// Create shader to access constant storage
	ref_shader S;
	S.create("details\\set");
	R_constant_table& T0 = *(S->E[0]->passes[0]->constants);
	R_constant_table& T1 = *(S->E[1]->passes[0]->constants);
	hwc_consts = T0.get("consts");
	hwc_wave = T0.get("wave");
	hwc_wind = T0.get("dir2D");
	hwc_array = T0.get("array");
	hwc_s_consts = T1.get("consts");
	hwc_s_xform = T1.get("xform");
	hwc_s_array = T1.get("array");

	//Prepare descs
#ifdef USE_DX11
	D3D11_BUFFER_DESC bufferDesc = {};
	bufferDesc.Usage = D3D11_USAGE_DYNAMIC;
	bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	bufferDesc.StructureByteStride = sizeof(InstanceData);

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = DXGI_FORMAT_UNKNOWN;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;

	//Create the buffers & SRV
    for (int i = 0; i < bufferSizes.size(); ++i)
    {
		//Buffer
		bufferDesc.ByteWidth = bufferSizes[i] * sizeof(InstanceData);

		ID3D11Buffer* buffer = NULL;
        R_CHK(HW.pDevice->CreateBuffer(&bufferDesc, NULL, &buffer));

        if (buffer)
            detailBuffer_map.insert({ bufferSizes[i], buffer });

        //SRV
        srvDesc.Buffer.ElementWidth = bufferSizes[i];

        ID3D11ShaderResourceView* srv = NULL;
        R_CHK(HW.pDevice->CreateShaderResourceView(buffer, &srvDesc, &srv));

		if(srv)
			detailSRV_map.insert({bufferSizes[i], srv});
	}
#endif
}

void CDetailManager::hw_Render(light* L)
{
	PROF_EVENT("CDetailManager::hw_Render", PROF_CAT(Rendering));
	PROF_TAG("Grass render phase", static_cast<u32>(RImplementation.phase));
	PROF_TAG("Grass local light", static_cast<u32>(L != nullptr));
	// Render-prepare
	//	Update timer
	//	Can't use Device.fTimeDelta since it is smoothed! Don't know why, but smoothed value looks more choppy!
	float fDelta = Device.fTimeGlobal - m_global_time_old;
	if ((fDelta < 0) || (fDelta > 1)) fDelta = 0.03;
	m_global_time_old = Device.fTimeGlobal;

	m_time_rot_1 += (PI_MUL_2 * fDelta / swing_current.rot1);
	m_time_rot_2 += (PI_MUL_2 * fDelta / swing_current.rot2);
	m_time_pos += fDelta * swing_current.speed;

	//float		tm_rot1		= (PI_MUL_2*Device.fTimeGlobal/swing_current.rot1);
	//float		tm_rot2		= (PI_MUL_2*Device.fTimeGlobal/swing_current.rot2);
	float tm_rot1 = m_time_rot_1;
	float tm_rot2 = m_time_rot_2;

	Fvector4 dir1, dir2;
	dir1.set(_sin(tm_rot1), 0, _cos(tm_rot1), 0).normalize().mul(swing_current.amp1);
	dir2.set(_sin(tm_rot2), 0, _cos(tm_rot2), 0).normalize().mul(swing_current.amp2);

	// Setup geometry and DMA
	RCache.set_CullMode(CULL_NONE);
	RCache.set_xform_world(Fidentity);
#ifndef USE_DX11
	RCache.set_Geometry(hw_Geom);
#endif
	float scale = 1.f / float(quant);
	Fvector4 wave, prev_wave;
	Fvector4 consts;

	// Wave0
	consts.set(scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient);
	//wave.set				(1.f/5.f,		1.f/7.f,	1.f/3.f,	Device.fTimeGlobal*swing_current.speed);
	wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos);
	prev_wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, prev_time);
	//RCache.set_c			(&*hwc_consts,	scale,		scale,		ps_r__Detail_l_aniso,	ps_r__Detail_l_ambient);				// consts
	//RCache.set_c			(&*hwc_wave,	wave.div(PI_MUL_2));	// wave
	//RCache.set_c			(&*hwc_wind,	dir1);																					// wind-dir
	//hw_Render_dump			(&*hwc_array,	1, 0, c_hdr );
	{
		PROF_EVENT("Grass waving 1", PROF_CAT(Rendering));
		hw_Render_dump(consts, wave.div(PI_MUL_2), dir1, prev_wave.div(PI_MUL_2), prev_dir1, 1, 0, L);
	}

	// Wave1
	//wave.set				(1.f/3.f,		1.f/7.f,	1.f/5.f,	Device.fTimeGlobal*swing_current.speed);
	wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos);
	prev_wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, prev_time);
	//RCache.set_c			(&*hwc_wave,	wave.div(PI_MUL_2));	// wave
	//RCache.set_c			(&*hwc_wind,	dir2);																					// wind-dir
	//hw_Render_dump			(&*hwc_array,	2, 0, c_hdr );
	{
		PROF_EVENT("Grass waving 2", PROF_CAT(Rendering));
		hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 2, 0, L);
	}

	// Still
	consts.set(scale, scale, scale, 1.f);
	//RCache.set_c			(&*hwc_s_consts,scale,		scale,		scale,				1.f);
	//RCache.set_c			(&*hwc_s_xform,	Device.mFullTransform);
	//hw_Render_dump			(&*hwc_s_array,	0, 1, c_hdr );
	{
		PROF_EVENT("Grass still", PROF_CAT(Rendering));
		hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 0, 1, L);
	}

	if (prev_frame != Device.dwFrame) 
	{
		prev_frame = Device.dwFrame;
		
		// Prev Frame swing time
		prev_time = m_time_pos;

		// Prev frame dir
		prev_dir1.set(dir1);
		prev_dir2.set(dir2);
	}

	RCache.set_CullMode(CULL_CCW);
}

void clear_unused_benders(shared_str& array)
{
	static int most = 0;
	const int used = ps_ssfx_grass_interactive.y > 0 ? _min(16, ps_ssfx_grass_interactive.y + 1) : 0;
	most = _max(most, used);
	if (used == most)
		return;

	// Old shaders declare 16 rows and have no room for the directions
	R_constant* C = RCache.get_c(array);
	if (!C || C->vs.size < 32 * sizeof(Fvector4))
		return;

	for (int Bend = used; Bend < most; Bend++)
	{
		RCache.set_ca(C, Bend, 0.f, 0.f, 0.f, 0.f);
		RCache.set_ca(C, Bend + 16, 0.f, 0.f, 0.f, 0.f);
	}
}

void CDetailManager::hw_Render_dump(const Fvector4& consts, const Fvector4& wave, const Fvector4& wind, 
									const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id, light* L)
{
	if (RImplementation.phase == CRender::PHASE_SMAP && var_id == 0)
		return;

	static shared_str strConsts("consts");
	static shared_str strWave("wave");
	static shared_str strDir2D("dir2D");
	static shared_str strArray("array");
	static shared_str strXForm("xform");

	// Vanilla grass/trees wind
	static shared_str strWavePrev("wave_prev");
	static shared_str strDir2DPrev("dir2D_prev");

	// Grass Benders
	static shared_str strPrevPos("benders_prevpos");
	static shared_str strPos("benders_pos");
	static shared_str strGrassSetup("benders_setup");

	static shared_str strGrassAlign("grass_align");

	// Grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;
	Fvector4 player_pos = { 0, 0, 0, 0 };
	int BendersQty = _min(16, ps_ssfx_grass_interactive.y + 1);

	// Add Player?
	if (ps_ssfx_grass_interactive.x > 0)
		player_pos.set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);

#ifdef USE_DX11
    const bool clearVisibilityAfterRender = ps_ssfx_grass_shadows.x <= 0 &&
        (!psDeviceFlags2.test(rsGrassShadow) || RImplementation.phase == CRender::PHASE_NORMAL);

    {
        PROF_EVENT("Grass sector visibility", PROF_CAT(Rendering));
        bool sectorVisible = RImplementation.GMBase.is_sector_visible(RImplementation.pOutdoorSector);

        if (sectorVisible && RImplementation.phase == CRender::PHASE_SMAP && L)
            sectorVisible = L->GMLight.is_sector_visible(RImplementation.pOutdoorSector);

        if (!sectorVisible)
        {
            // Visibility updates append every frame, even when this pass skips drawing.
            // Apply the usual cleanup so hidden sectors cannot accumulate duplicate slots.
            if (clearVisibilityAfterRender)
            {
                PROF_EVENT("Grass visibility clear", PROF_CAT(Rendering));
                for (VisibleSlotList& vis : m_visibles[var_id])
                    vis.clear_not_free();
            }
            return;
        }
    }

    //Render state, shaders & so on [only 1st pass]
    {
        PROF_EVENT("Grass shader binding", PROF_CAT(Rendering));
        CDetail& Object = *objects[0];
        RCache.set_Element(Object.shader->E[lod_id], 0);
    }
    
    //Bind CBuffers
    {
        PROF_EVENT("Grass constant setup", PROF_CAT(Rendering));
        RImplementation.apply_lmaterial(); //Material ID

        RCache.set_c(strConsts, consts);
        RCache.set_c(strWave, wave);
        RCache.set_c(strDir2D, wind);
        RCache.set_c(strXForm, Device.mFullTransform);
        RCache.set_c(strGrassAlign, ps_ssfx_terrain_grass_align);

        RCache.set_c(strWavePrev, prev_wave);
        RCache.set_c(strDir2DPrev, prev_wind);
    }

    if (ps_ssfx_grass_interactive.y > 0)
    {
        PROF_EVENT("Grass bender constants", PROF_CAT(Rendering));
        RCache.set_c(strGrassSetup, ps_ssfx_int_grass_params_1);

        Fvector4* c_grass;
        {
            void* GrassData;
            RCache.get_ConstantDirect(strPos, BendersQty * sizeof(Fvector4) * 2, &GrassData, 0, 0);
            c_grass = (Fvector4*)GrassData;
        }
        VERIFY(c_grass);

        if (c_grass)
        {
            c_grass[0].set(player_pos);
            c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

            for (int Bend = 1; Bend < BendersQty; Bend++)
            {
                c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z, GData.radius_curr[Bend]);
                c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z, GData.str[Bend]);
            }
        }

        Fvector4* c_prev_grass;
        {
            void* prev_GrassData;
            RCache.get_ConstantDirect(strPrevPos, BendersQty * sizeof(Fvector4) * 2, &prev_GrassData, 0, 0);
            c_prev_grass = (Fvector4*)prev_GrassData;
        }
        VERIFY(c_prev_grass);

        if (c_prev_grass)
        {
            for (int Bend = 0; Bend < BendersQty; Bend++)
            {
                c_prev_grass[Bend].set(GData.prev_pos[Bend]);
                c_prev_grass[Bend + 16].set(GData.prev_dir[Bend]);
            }
        }
    }
    clear_unused_benders(strPos);
    clear_unused_benders(strPrevPos);

    vis_list& list = m_visibles[var_id];

    u32 largestBufferSize = detailBuffer_map.rbegin()->first;
    auto it = detailBuffer_map.lower_bound(static_cast<u32>(r2_detail_instancing_buffer_size));
    if (it != detailBuffer_map.end())
        largestBufferSize = it->first;

    // Pre-calculate SMAP culling variables outside the loop
    const bool isShadowPass = RImplementation.phase == CRender::PHASE_SMAP;
    bool bIsSMAP = (isShadowPass && L != nullptr);
    float cull_sqr_range = bIsSMAP ? _sqr(L->range) : 0.0f;
    Fvector L_pos = bIsSMAP ? L->position : Fvector();

    // Iterate
    for (u32 O = 0; O < objects.size(); O++)
    {
        CDetail& Object = *objects[O];
        VisibleSlotList& vis = list[O];
        if (vis.empty())  
            continue;

        PROF_EVENT("Grass model", PROF_CAT(Rendering));
        PROF_TAG("Grass model index", O);
        PROF_TAG("Grass candidates", vis.total_items());
        PROF_TAG("Grass slot lists", static_cast<u32>(vis.end() - vis.begin()));

        // Visibility construction already counted the candidate blades.
        const u32 candidates = _min(vis.total_items(), largestBufferSize);
        const auto buffer = detailBuffer_map.lower_bound(candidates);
        const u32 currentSize = buffer->first;
        ID3D11Buffer* currentBuffer = buffer->second;
        PROF_TAG("Grass buffer capacity", currentSize);

        {
            PROF_EVENT("Grass geometry binding", PROF_CAT(Rendering));
            SRVSManager.SetVSResource(0, detailSRV_map.find(currentSize)->second);

            //Set IB, VB and decls
            RCache.set_Geometry(Object.hw_Geom);
        }

        u32 instanceCount = 0;
#if XRCORE_PROFILER == PROFILER_OPTICK
        u32 submittedInstances = 0;
        u32 batchCount = 0;
#endif

        D3D11_MAPPED_SUBRESOURCE pSubRes = {};
        InstanceData* c_storage = nullptr;
        bool uploadFailed = false;

        {
            // Nested upload/draw scopes separate driver time from CPU traversal.
            PROF_EVENT("Grass cull and fill", PROF_CAT(Rendering));
            for (const SlotItemVec* items : vis)
            {
                if (uploadFailed)
                    break;
                for (SlotItem* pInstance : *items)
                {
                    SlotItem& Instance = *pInstance;

                    if (bIsSMAP && L_pos.distance_to_sqr(Instance.pos) >= cull_sqr_range)
                        continue;

                    float shadow_scale = 1.f;
                    if (isShadowPass)
                    {
                        // Shadow cutoff using fade_distance
                        if (fade_distance <= -1.f)
                            shadow_scale -= Instance.pos.distance_to_xz_sqr(light_position) * 0.005f;
                        else if (Instance.distance > fade_distance)
                            shadow_scale -= (Instance.distance - fade_distance) * 0.005f;

                        // Later blades in this list can still be inside a local light's cutoff.
                        if (shadow_scale <= 0.f)
                            continue;
                    }

                    if (instanceCount == 0)
                    {
                        PROF_EVENT("Grass instance Map", PROF_CAT(Rendering));
                        const HRESULT result = HW.pContext->Map(currentBuffer, 0, D3D_MAP_WRITE_DISCARD, 0, &pSubRes);
                        if (FAILED(result))
                        {
                            Msg("! Detail instance buffer Map failed: 0x%08x", static_cast<u32>(result));
                            PROF_TAG("Grass Map failure", static_cast<u32>(result));
                            uploadFailed = true;
                            break;
                        }
                        c_storage = reinterpret_cast<InstanceData*>(pSubRes.pData);
                    }

                    c_storage[instanceCount].hpb = Instance.hpb;
                    c_storage[instanceCount].scale = Instance.scale_calculated * shadow_scale;
                    c_storage[instanceCount].pos = Instance.pos;
                    c_storage[instanceCount].hemi = Instance.c_hemi;
                    c_storage[instanceCount].exdata.set(Instance.normal.x, Instance.normal.y, Instance.normal.z, 1);

                    //Increment
                    instanceCount++;

                    if (instanceCount == currentSize)
                    {
                        {
                            PROF_EVENT("Grass instance Unmap", PROF_CAT(Rendering));
                            HW.pContext->Unmap(currentBuffer, 0);
                        }
                        {
                            PROF_EVENT("Grass draw submission", PROF_CAT(Rendering));
                            RCache.RenderInstancedIndexed(D3DPT_TRIANGLELIST, 0, 0, Object.number_vertices, 0, Object.number_indices / 3, instanceCount, 0);
                        }
#if XRCORE_PROFILER == PROFILER_OPTICK
                        submittedInstances += instanceCount;
                        ++batchCount;
#endif
                        instanceCount = 0; //Reset
                        c_storage = nullptr;
                    }
                }
            }
        }

        //Render remaining instances
        if (instanceCount > 0)
        {
            {
                PROF_EVENT("Grass instance Unmap", PROF_CAT(Rendering));
                HW.pContext->Unmap(currentBuffer, 0);
            }
            {
                PROF_EVENT("Grass draw submission", PROF_CAT(Rendering));
                RCache.RenderInstancedIndexed(D3DPT_TRIANGLELIST, 0, 0, Object.number_vertices, 0, Object.number_indices / 3, instanceCount, 0);
            }
#if XRCORE_PROFILER == PROFILER_OPTICK
            submittedInstances += instanceCount;
            ++batchCount;
#endif
        }

        PROF_TAG("Grass submitted instances", submittedInstances);
        PROF_TAG("Grass batches", batchCount);

        if (clearVisibilityAfterRender)
        {
            PROF_EVENT("Grass visibility clear", PROF_CAT(Rendering));
            vis.clear_not_free();
        }
    }
#else
	static shared_str strExData("exdata");
	Device.Statistic->RenderDUMP_DT_Count = 0;

	// Matrices and offsets
	u32 vOffset = 0;
	u32 iOffset = 0;

	vis_list& list = m_visibles[var_id];

	// Iterate
	for (u32 O = 0; O < objects.size(); O++)
	{
		CDetail& Object = *objects[O];
		VisibleSlotList& vis = list[O];
		if (!vis.empty())
		{
			for (u32 iPass = 0; iPass < Object.shader->E[lod_id]->passes.size(); ++iPass)
			{
				// Setup matrices + colors (and flush it as necessary)
				//RCache.set_Element				(Object.shader->E[lod_id]);
				RCache.set_Element(Object.shader->E[lod_id], iPass);
				RImplementation.apply_lmaterial();

				//	This could be cached in the corresponding consatant buffer
				//	as it is done for DX9
				RCache.set_c(strConsts, consts);
				RCache.set_c(strWave, wave);
				RCache.set_c(strDir2D, wind);
				RCache.set_c(strXForm, Device.mFullTransform);
				RCache.set_c(strGrassAlign, ps_ssfx_terrain_grass_align);

				RCache.set_c(strWavePrev, prev_wave);
				RCache.set_c(strDir2DPrev, prev_wind);

				if (ps_ssfx_grass_interactive.y > 0)
				{
					RCache.set_c(strGrassSetup, ps_ssfx_int_grass_params_1);

					Fvector4* c_grass;
					{
						void* GrassData;
						RCache.get_ConstantDirect(strPos, BendersQty * sizeof(Fvector4) * 2, &GrassData, 0, 0);
						c_grass = (Fvector4*)GrassData;
					}
					VERIFY(c_grass);

					if (c_grass)
					{
						c_grass[0].set(player_pos);
						c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

						for (int Bend = 1; Bend < BendersQty; Bend++)
						{
							c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z, GData.radius_curr[Bend]);
							c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z, GData.str[Bend]);
						}
					}

					Fvector4* c_prev_grass;
					{
						void* prev_GrassData;
						RCache.get_ConstantDirect(strPrevPos, BendersQty * sizeof(Fvector4) * 2, &prev_GrassData, 0, 0);
						c_prev_grass = (Fvector4*)prev_GrassData;
					}
					VERIFY(c_prev_grass);

					if (c_prev_grass)
					{
						for (int Bend = 0; Bend < BendersQty; Bend++)
						{
							c_prev_grass[Bend].set(GData.prev_pos[Bend]);
							c_prev_grass[Bend + 16].set(GData.prev_dir[Bend]);
						}
					}
				}
				clear_unused_benders(strPos);
				clear_unused_benders(strPrevPos);

				Fvector4* c_ExData = 0;
				{
					void* pExtraData;
					RCache.get_ConstantDirect(strExData, hw_BatchSize * sizeof(Fvector4), &pExtraData, 0, 0);
					c_ExData = (Fvector4*)pExtraData;
				}
				VERIFY(c_ExData);
				u32 dwBatch = 0;

				auto _vI = vis.begin();
				auto _vE = vis.end();
				for (; _vI != _vE; _vI++)
				{
					const SlotItemVec* items = *_vI;
					auto _iI = items->begin();
					auto _iE = items->end();
					for (; _iI != _iE; _iI++)
					{
						SlotItem& Instance = **_iI;

						if (!RImplementation.GMBase.is_sector_visible(RImplementation.pOutdoorSector))
							continue;

						if (RImplementation.phase == CRender::PHASE_SMAP && L)
						{
							if (!L->GMLight.is_sector_visible(RImplementation.pOutdoorSector))
								continue;

							if (L->position.distance_to_sqr(Instance.pos) >= _sqr(L->range))
								continue;
						}

						static InstanceDataDX10* c_storage = NULL;
						if (dwBatch == 0)
							RCache.get_ConstantDirect(strArray, hw_BatchSize * sizeof(InstanceDataDX10), (void**)&c_storage, 0, 0);
						if (!c_storage) continue;

						Instance.alpha += GoToValue(Instance.alpha, Instance.alpha_target);

						float scale = 1.f;

						// Sort of fade using the scale
						// fade_distance == -1 use light_position to define "fade", anything else uses fade_distance
						if (fade_distance <= -1)
							scale *= 1.0f - Instance.pos.distance_to_xz_sqr(light_position) * 0.005f;
						else if (Instance.distance > fade_distance)
							scale *= 1.0f - abs(Instance.distance - fade_distance) * 0.005f;

						if (scale <= 0 || Instance.alpha <= 0)
							continue;

						if (c_ExData)
							c_ExData[dwBatch].set(Instance.normal.x, Instance.normal.y, Instance.normal.z, Instance.alpha);
						c_storage[dwBatch] = {Instance.hpb, Instance.scale_calculated * scale, Instance.pos, Instance.c_hemi};
						dwBatch ++;

						if (dwBatch == hw_BatchSize)
						{
							// flush
							Device.Statistic->RenderDUMP_DT_Count += dwBatch;
							u32 dwCNT_verts = dwBatch * Object.number_vertices;
							u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
							RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
							RCache.stat.r.s_details.add(dwCNT_verts);

							// restart
							dwBatch = 0;
						}
					}
				}

				// flush if nessecary
				if (dwBatch > 0)
				{
					Device.Statistic->RenderDUMP_DT_Count += dwBatch;
					u32 dwCNT_verts = dwBatch * Object.number_vertices;
					u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
					RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
					RCache.stat.r.s_details.add(dwCNT_verts);
					dwBatch = 0;
				}
			}
			// Clean up
			// KD: we must not clear vis on r2 since we want details shadows
			if (ps_ssfx_grass_shadows.x <= 0)
			{
				if (!psDeviceFlags2.test(rsGrassShadow) || RImplementation.PHASE_NORMAL == RImplementation.phase) // phase normal without shadows
					vis.clear_not_free();
			}
		}
		vOffset += hw_BatchSize * Object.number_vertices;
		iOffset += hw_BatchSize * Object.number_indices;
	}
#endif
}
