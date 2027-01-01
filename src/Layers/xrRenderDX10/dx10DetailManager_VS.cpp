#include "stdafx.h"
#include "../xrRender/DetailManager.h"
#include "../xrRender/r__dsgraph_manager.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRender/xrRender_console.h"

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"

#include "../xrRenderDX10/dx10BufferUtils.h"

// Some shaders declare only the position rows. Clear unused rows on the
// bound backend so a reduced bender count also reaches idle contexts on reuse.
void upload_benders(CBackend& cmd_list, shared_str& name, int count,
                    const Fvector4* positions, const Fvector4* directions)
{
    R_constant* constant = cmd_list.get_c(name);
    if (!constant || !(constant->destination & RC_dest_vertex))
        return;

    const u32 rows = _min(32u, u32(constant->vs.size / sizeof(Fvector4)));
    if (!rows)
        return;

    void* data = nullptr;
    cmd_list.get_ConstantDirect(name, rows * sizeof(Fvector4), &data, nullptr, nullptr);
    if (!data)
        return;

    VERIFY(count >= 0 && count <= 16);
    auto* dst = static_cast<Fvector4*>(data);
    for (u32 offset = 0; offset < rows; offset += 16)
    {
        const u32 capacity = _min(16u, rows - offset);
        const u32 used = _min(capacity, u32(count));
        CopyMemory(dst + offset, offset ? directions : positions, used * sizeof(Fvector4));
        ZeroMemory(dst + offset + used, (capacity - used) * sizeof(Fvector4));
    }
}

const int quant = 16384;
extern int r2_detail_instancing_buffer_size;
#ifndef USE_DX11
const int c_hdr = 10;
const int c_size = 4;

static D3DVERTEXELEMENT9 dwDecl[] =
    {
        {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},  // pos
        {0, 12, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}, // uv
        D3DDECL_END()};

#pragma pack(push, 1)
struct vertHW
{
    float x, y, z;
    short u, v, t, mid;
};
#pragma pack(pop)
#endif

#ifndef USE_DX11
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

    // Uploads recorded on different D3D contexts must not share a dynamic buffer.
    for (u32 context_id = 0; context_id < RenderContext::ContextCount; ++context_id)
    {
        // The opaque scene contexts never record detail instances.
        if (context_id >= RenderContext::SceneStaticFirst && context_id <= RenderContext::SceneDynamic)
            continue;

        for (u32 size : bufferSizes)
        {
            bufferDesc.ByteWidth = size * sizeof(InstanceData);
            ID3D11Buffer* buffer = nullptr;
            R_CHK(HW.pDevice->CreateBuffer(&bufferDesc, nullptr, &buffer));
            if (buffer)
                detailBuffer_map[context_id].insert({size, buffer});

            srvDesc.Buffer.NumElements = size;
            ID3D11ShaderResourceView* srv = nullptr;
            R_CHK(HW.pDevice->CreateShaderResourceView(buffer, &srvDesc, &srv));
            if (srv)
                detailSRV_map[context_id].insert({size, srv});
        }
    }

    detail_shadow_elem[0] = nullptr;
    detail_shadow_elem[1] = nullptr;
    if (!objects.empty() && objects.front()->shader)
    {
        ref_ps shadow_ps = DEV->_CreatePS("bus_mask_cutout");
        // A missing file compiles stub_default, which does not clip; keep the full shader then.
        if (shadow_ps && shadow_ps->ps && shadow_ps->bus_base && shadow_ps->bus_base_t == 0 && shadow_ps->bus_base_s == 0)
        {
            for (u32 lod = 0; lod < 2; ++lod)
            {
                const ref_selement& src = objects.front()->shader->E[lod];
                if (!src || src->passes.empty() || !src->passes[0])
                    continue;
                const SPass& p0 = *src->passes[0];
                if (!p0.vs || !p0.vs->bus_uv_first || !p0.ps || !p0.ps->bus_base || p0.ps->bus_base_s != 0 ||
                    !p0.state || !p0.state->bus_zwrite || p0.state->bus_alpha_blend || p0.state->bus_additive || !p0.T)
                    continue;

                STextureList shadow_textures;
                bool found_base = false;
                for (const auto& entry : *p0.T)
                {
                    if (entry.first >= CTexture::rstVertex)
                        shadow_textures.push_back(entry);
                    else if (entry.first == p0.ps->bus_base_t && entry.second)
                    {
                        shadow_textures.push_back({0, entry.second});
                        found_base = true;
                    }
                }
                if (!found_base)
                    continue;

                auto code = p0.state->state_code;
                code.set_RS(D3DRS_STENCILENABLE, FALSE);
                code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
                code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
                code.set_RS(D3DRS_COLORWRITEENABLE, 0);
                code.set_RS(D3DRS_COLORWRITEENABLE1, 0);
                code.set_RS(D3DRS_COLORWRITEENABLE2, 0);
                code.set_RS(D3DRS_COLORWRITEENABLE3, 0);

                SPass proto = p0;
                proto.ps = shadow_ps;
                proto.state = DEV->_CreateState(code);
                proto.T = DEV->_CreateTextureList(shadow_textures);

                ShaderElement elem;
                elem.flags = src->flags;
                elem.passes.push_back(DEV->_CreatePass(proto));
                detail_shadow_elem[lod] = DEV->_CreateElement(elem);
            }
        }
    }

#endif
}

void CDetailManager::UpdateWind()
{
    if (m_detail_animation_frame != Device.dwFrame)
    {
        m_detail_prev_time = m_time_pos;
        m_detail_prev_dir1.set(_sin(m_time_rot_1), 0, _cos(m_time_rot_1), 0).normalize().mul(swing_current.amp1);
        m_detail_prev_dir2.set(_sin(m_time_rot_2), 0, _cos(m_time_rot_2), 0).normalize().mul(swing_current.amp2);

        // Can't use Device.fTimeDelta since it is smoothed. The unsmoothed global
        // time produces less choppy detail animation.
        float fDelta = Device.fTimeGlobal - m_global_time_old;
        if ((fDelta < 0) || (fDelta > 1))
            fDelta = 0.03f;
        m_global_time_old = Device.fTimeGlobal;

        m_time_rot_1 += PI_MUL_2 * fDelta / swing_current.rot1;
        m_time_rot_2 += PI_MUL_2 * fDelta / swing_current.rot2;
        m_time_pos += fDelta * swing_current.speed;
        m_detail_animation_frame = Device.dwFrame;
    }
}

#ifdef USE_DX11
void CRender::GrassBenders::capture()
{
    const auto& grass = g_pGamePersistent->grass_shader_data;
    count = ps_ssfx_grass_interactive.y > 0 ? _min(16, int(ps_ssfx_grass_interactive.y) + 1) : 0;
    setup = ps_ssfx_int_grass_params_1;
    if (!count)
        return;

    pos[0].set(0.f, 0.f, 0.f, 0.f);
    if (ps_ssfx_grass_interactive.x > 0)
        pos[0].set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1.f);
    dir[0].set(0.f, -99.f, 0.f, 1.f);
    for (int i = 1; i < count; ++i)
    {
        pos[i].set(grass.pos[i].x, grass.pos[i].y, grass.pos[i].z, grass.radius_curr[i]);
        dir[i].set(grass.dir[i].x, grass.dir[i].y, grass.dir[i].z, grass.str[i]);
    }
    for (int i = 0; i < count; ++i)
    {
        prev_pos[i] = grass.prev_pos[i];
        prev_dir[i] = grass.prev_dir[i];
    }
}

bool CDetailManager::BeginFrame()
{
    // A second view can publish a different set of instances in the same frame.
    m_local_grass.used = 0;
    // Capture main-view inputs before recording overlaps scene draws. MT_CALC
    // owns the separate instance/model arrays until PrepareFrame joins it.
    auto& frame = m_detail_frame;
    frame.outdoor_visible = false;
    if (!dtSlots || !psDeviceFlags.is(rsDetails))
        return false;

    frame.blender_mode = g_pGamePersistent->m_pGShaderConstants->m_blender_mode;
    frame.blender_mode.w = 1.f;
    const auto& env = g_pGamePersistent->Environment();
    frame.wind_anim = env.wind_anim;
    frame.wind_anim_prev = Device.wind_anim_prev;
    frame.wind_setup = ps_ssfx_wind_grass;
    frame.wind_params.set(env.CurrentEnv->wind_direction, env.CurrentEnv->wind_velocity, 0.f, 0.f);
    frame.grass_align = ps_ssfx_terrain_grass_align;
    // Wind is advanced only for a consumed view, never for a discarded prediction.
    const float wind_step = _max(0.f, Device.fTimeDelta) * .5f;
    if (m_detail_animation_frame == u32(-1))
        m_detail_wind_strength = env.wind_strength_factor;
    else if (m_detail_animation_frame != Device.dwFrame)
        m_detail_wind_strength += clampr(env.wind_strength_factor - m_detail_wind_strength, -wind_step, wind_step);
    frame.outdoor_visible = RImplementation.GMBase.is_sector_visible(RImplementation.pOutdoorSector);
    return true;
}

bool CDetailManager::CanRecordAsync() const
{
    return m_detail_frame.outdoor_visible && CanBindTexturesAsync();
}

bool CDetailManager::CanBindTexturesAsync() const
{
    // Sun capture can run before BeginFrame publishes the main view's visibility.
    if (objects.empty())
        return false;

    // Both detail variants bind the first model's shader. First-use uploads
    // and animated textures can touch the immediate context during binding.
    for (u32 lod = 0; lod < 2; ++lod)
    {
        const auto& element = objects.front()->shader->E[lod];
        if (!element || element->passes.empty() || !element->passes[0])
            return false;
        const auto& textures = element->passes[0]->T;
        if (!textures)
            continue;
        for (const auto& entry : *textures)
        {
            CTexture* texture = entry.second._get();
            if (texture && !texture->can_bind_async())
                return false;
        }
    }
    return true;
}

bool CDetailManager::PrepareFrame()
{
    PROF_EVENT("Prepare grass frame", PROF_CAT(Rendering));
    auto& frame = m_detail_frame;
    // Join the worker or build fresh instances on the first scene frame after a gap.
    PrepareVisibility();
    m_frame_rendered.store(Device.dwFrame, std::memory_order_release);
    if (m_frame_calc != Device.dwFrame)
    {
        frame.outdoor_visible = false;
        return false;
    }

    swing_current.lerp(swing_desc[0], swing_desc[1], m_detail_wind_strength);
    UpdateWind();
    frame.wind[0].set(_sin(m_time_rot_1), 0, _cos(m_time_rot_1), 0).normalize().mul(swing_current.amp1);
    frame.wind[1].set(_sin(m_time_rot_2), 0, _cos(m_time_rot_2), 0).normalize().mul(swing_current.amp2);
    frame.wave[0].set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos).div(PI_MUL_2);
    frame.wave[1].set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos).div(PI_MUL_2);
    frame.prev_wave[0].set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_detail_prev_time).div(PI_MUL_2);
    frame.prev_wave[1].set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_detail_prev_time).div(PI_MUL_2);

    constexpr float scale = 1.f / quant;
    frame.wave_consts.set(scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient);
    return frame.outdoor_visible && !frame.instances.empty();
}

const CDetailManager::LocalGrass* CDetailManager::PrepareLocalGrass(const light& source, bool retain)
{
    if (!m_detail_frame.outdoor_visible || objects.empty())
        return nullptr;

    CStatTimer timer;
    timer.Begin();
    const auto& grass = m_local_grass.get(m_detail_frame, source, retain);
    timer.End();
    // Count filtering once on the render thread. Each draw is timed on its own backend.
    Device.Statistic->RenderDUMP_DT_Render.accum += timer.accum;
    return &grass;
}

const CDetailManager::LocalGrass& CDetailManager::LocalGrassCache::get(const DetailFrame& frame,
                                                                       const light& source, bool retain)
{
    // Cube faces may be split across atlases. Only the light's sphere affects
    // the instance filter, so reuse it even when the faces are not consecutive.
    const bool cube_face = source.flags.type == IRender_Light::OMNIPART;
    const Fvector& position = source.position;
    const float range_sqr = _sqr(source.range);
    if (cube_face)
    {
        for (u32 i = 0; i < used; ++i)
        {
            const auto& entry = entries[i];
            if (entry.range_sqr == range_sqr && entry.position.x == position.x &&
                entry.position.y == position.y && entry.position.z == position.z)
            {
                PROF_TAG("Grass local cache hit", 1u);
                return entry;
            }
        }
    }

    PROF_EVENT("Grass local filter", PROF_CAT(Rendering));
    PROF_TAG("Grass local candidates", u32(frame.instances.size()));
    // Only inline spots may reuse the spare entry. A queued spot must stay
    // immutable even if a later light needs scratch space before the join.
    if (used == entries.size())
        entries.emplace_back();
    auto& result = entries[used];
    if (cube_face || retain)
        ++used;
    result.position = position;
    result.range_sqr = range_sqr;
    result.instances.clear_not_free();
    for (u32 variant = 0; variant < 3; ++variant)
    {
        auto& models = result.models[variant];
        models.clear_not_free();
        for (const ModelRange& model : frame.models[variant])
        {
            const u32 first = result.instances.size();
            const InstanceData* instances = frame.instances.data() + model.first;
            for (u32 i = 0; i < model.count; ++i)
            {
                const InstanceData& instance = instances[i];
                if (position.distance_to_sqr(instance.pos) >= range_sqr)
                    continue;
                const float scale = 1.f - instance.pos.distance_to_xz_sqr(position) * 0.005f;
                if (scale <= 0.f)
                    continue;
                result.instances.push_back(instance);
                result.instances.back().scale *= scale;
            }
            const u32 count = result.instances.size() - first;
            if (count)
                models.push_back({model.model, first, count, model.slots});
        }
    }
    PROF_TAG("Grass local accepted", u32(result.instances.size()));
    return result;
}

u32 CDetailManager::Render(CBackend& cmd_list, u32 phase, float fade_distance, const LocalGrass* local) const
{
    PROF_EVENT("Render details", PROF_CAT(Rendering));
    PROF_TAG("Grass render phase", phase);
    PROF_TAG("Grass local light", static_cast<u32>(local != nullptr));
    if (!m_detail_frame.outdoor_visible || objects.empty())
        return 0;

    CStatTimer timer;
    timer.Begin();
    const DetailPass pass{phase == CRender::PHASE_SMAP, fade_distance, local};
    const u32 submitted = render_pass(cmd_list, pass);
    timer.End();
    if (cmd_list.context_id == CHW::IMM_CTX_ID)
    {
        Device.Statistic->RenderDUMP_DT_Render.accum += timer.accum;
        Device.Statistic->RenderDUMP_DT_Render.count += timer.count;
    }
    else
    {
        cmd_list.stat.detail_render_ticks += timer.accum;
        cmd_list.stat.detail_render_count += timer.count;
    }
    return submitted;
}

u32 CDetailManager::render_pass(CBackend& cmd_list, const DetailPass& pass) const
{
    if (pass.local && pass.local->instances.empty())
        return 0;

    const auto& frame = m_detail_frame;
    cmd_list.set_CullMode(CULL_NONE);
    cmd_list.set_xform_world(Fidentity);
    u32 submitted = 0;
    {
        PROF_EVENT("Grass waving 1", PROF_CAT(Rendering));
        submitted += hw_Render_dump(cmd_list, frame.wave_consts, frame.wave[0], frame.wind[0],
                                    frame.prev_wave[0], m_detail_prev_dir1, 1, 0, pass);
    }
    {
        PROF_EVENT("Grass waving 2", PROF_CAT(Rendering));
        submitted += hw_Render_dump(cmd_list, frame.wave_consts, frame.wave[1], frame.wind[1],
                                    frame.prev_wave[1], m_detail_prev_dir2, 2, 0, pass);
    }
    {
        PROF_EVENT("Grass still", PROF_CAT(Rendering));
        constexpr float scale = 1.f / quant;
        const Fvector4 consts = {scale, scale, scale, 1.f};
        // Preserve the still shader's second wave normalization.
        Fvector4 wave = frame.wave[1], prev_wave = frame.prev_wave[1];
        submitted += hw_Render_dump(cmd_list, consts, wave.div(PI_MUL_2), frame.wind[1],
                                    prev_wave.div(PI_MUL_2), m_detail_prev_dir2, 0, 1, pass);
    }
    cmd_list.set_CullMode(CULL_CCW);
    return submitted;
}

u32 CDetailManager::hw_Render_dump(CBackend& cmd_list, const Fvector4& consts, const Fvector4& wave, const Fvector4& wind,
                                   const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id, const DetailPass& pass) const
#else
void CDetailManager::hw_Render(CBackend& cmd_list, u32 phase, light* L, CDSGraphManager* shadow_graph)
{
    PROF_EVENT("CDetailManager::hw_Render", PROF_CAT(Rendering));
    PROF_TAG("Grass render phase", phase);
    PROF_TAG("Grass local light", static_cast<u32>(L != nullptr));
    UpdateWind();
    //float		tm_rot1		= (PI_MUL_2*Device.fTimeGlobal/swing_current.rot1);
    //float		tm_rot2		= (PI_MUL_2*Device.fTimeGlobal/swing_current.rot2);
    float tm_rot1 = m_time_rot_1;
    float tm_rot2 = m_time_rot_2;

    Fvector4 dir1, dir2;
    dir1.set(_sin(tm_rot1), 0, _cos(tm_rot1), 0).normalize().mul(swing_current.amp1);
    dir2.set(_sin(tm_rot2), 0, _cos(tm_rot2), 0).normalize().mul(swing_current.amp2);

    // Setup geometry and DMA
    cmd_list.set_CullMode(CULL_NONE);
    cmd_list.set_xform_world(Fidentity);
#ifndef USE_DX11
    cmd_list.set_Geometry(hw_Geom);
#endif
    float scale = 1.f / float(quant);
    Fvector4 wave, prev_wave;
    Fvector4 consts;

    // Wave0
    consts.set(scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient);
    //wave.set				(1.f/5.f,		1.f/7.f,	1.f/3.f,	Device.fTimeGlobal*swing_current.speed);
    wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos);
    prev_wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_detail_prev_time);
    //cmd_list.set_c			(&*hwc_consts,	scale,		scale,		ps_r__Detail_l_aniso,	ps_r__Detail_l_ambient);				// consts
    //cmd_list.set_c			(&*hwc_wave,	wave.div(PI_MUL_2));	// wave
    //cmd_list.set_c			(&*hwc_wind,	dir1);																					// wind-dir
    //hw_Render_dump			(&*hwc_array,	1, 0, c_hdr );
    {
        PROF_EVENT("Grass waving 1", PROF_CAT(Rendering));
        hw_Render_dump(cmd_list, consts, wave.div(PI_MUL_2), dir1, prev_wave.div(PI_MUL_2), m_detail_prev_dir1, 1, 0, phase, L, shadow_graph);
    }

    // Wave1
    //wave.set				(1.f/3.f,		1.f/7.f,	1.f/5.f,	Device.fTimeGlobal*swing_current.speed);
    wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos);
    prev_wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_detail_prev_time);
    //cmd_list.set_c			(&*hwc_wave,	wave.div(PI_MUL_2));	// wave
    //cmd_list.set_c			(&*hwc_wind,	dir2);																					// wind-dir
    //hw_Render_dump			(&*hwc_array,	2, 0, c_hdr );
    {
        PROF_EVENT("Grass waving 2", PROF_CAT(Rendering));
        hw_Render_dump(cmd_list, consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), m_detail_prev_dir2, 2, 0, phase, L, shadow_graph);
    }

    // Still
    consts.set(scale, scale, scale, 1.f);
    //cmd_list.set_c			(&*hwc_s_consts,scale,		scale,		scale,				1.f);
    //cmd_list.set_c			(&*hwc_s_xform,	Device.mFullTransform);
    //hw_Render_dump			(&*hwc_s_array,	0, 1, c_hdr );
    {
        PROF_EVENT("Grass still", PROF_CAT(Rendering));
        hw_Render_dump(cmd_list, consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), m_detail_prev_dir2, 0, 1, phase, L, shadow_graph);
    }

    cmd_list.set_CullMode(CULL_CCW);
}

void CDetailManager::hw_Render_dump(CBackend& cmd_list, const Fvector4& consts, const Fvector4& wave, const Fvector4& wind,
                                    const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id,
                                    u32 phase, light* L, CDSGraphManager* shadow_graph)
#endif
{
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
    static shared_str strBlenderMode("m_blender_mode");

#ifdef USE_DX11
    static shared_str strWindAnim("ssfx_wind_anim");
    static shared_str strWindAnimPrev("ssfx_wind_anim_prev");
    static shared_str strWindSetup("ssfx_wsetup_grass");
    static shared_str strWindParams("wind_params");
    const auto& frame = m_detail_frame;
    const auto& models = pass.local ? pass.local->models[var_id] : frame.models[var_id];
    if (models.empty())
        return 0;
    const auto& items = pass.local ? pass.local->instances : frame.instances;

    const auto& benders = RImplementation.benders;
    PIX_EVENT_CTX(cmd_list, HW_RENDER_DUMP);
    //Render state, shaders & so on [only 1st pass]
    {
        PROF_EVENT("Grass shader binding", PROF_CAT(Rendering));
        CDetail& Object = *objects[0];
        const ref_selement& elem = (pass.shadow && ps_r4_fast_detail_shadows && detail_shadow_elem[lod_id])
                                       ? detail_shadow_elem[lod_id]
                                       : Object.shader->E[lod_id];
        cmd_list.set_Element(elem._get(), 0);
    }

    //Bind CBuffers
    {
        PROF_EVENT("Grass constant setup", PROF_CAT(Rendering));
        cmd_list.apply_lmaterial(); //Material ID
        cmd_list.set_c(strBlenderMode, frame.blender_mode);

        cmd_list.set_c(strConsts, consts);
        cmd_list.set_c(strWave, wave);
        cmd_list.set_c(strDir2D, wind);
        cmd_list.set_c(strXForm, m_detail_full_transform);
        cmd_list.set_c(strGrassAlign, frame.grass_align);
        cmd_list.set_c(strWindAnim, frame.wind_anim);
        cmd_list.set_c(strWindAnimPrev, frame.wind_anim_prev);
        cmd_list.set_c(strWindSetup, frame.wind_setup);
        cmd_list.set_c(strWindParams, frame.wind_params);

        cmd_list.set_c(strWavePrev, prev_wave);
        cmd_list.set_c(strDir2DPrev, prev_wind);
    }

    {
        PROF_EVENT("Grass bender constants", PROF_CAT(Rendering));
        if (benders.count)
            cmd_list.set_c(strGrassSetup, benders.setup);
        upload_benders(cmd_list, strPos, benders.count, benders.pos, benders.dir);
        upload_benders(cmd_list, strPrevPos, benders.count, benders.prev_pos, benders.prev_dir);
    }

    const auto& buffers = detailBuffer_map[cmd_list.context_id];
    u32 largestBufferSize = buffers.rbegin()->first;
    auto it = buffers.lower_bound(static_cast<u32>(r2_detail_instancing_buffer_size));
    if (it != buffers.end())
        largestBufferSize = it->first;

    u32 submitted = 0;
    for (const ModelRange& model : models)
    {
        CDetail& Object = *objects[model.model];
        PROF_EVENT("Grass model", PROF_CAT(Rendering));
        PROF_TAG("Grass model index", model.model);
        PROF_TAG("Grass candidates", model.count);
        PROF_TAG("Grass slot lists", model.slots);

        const u32 candidates = _min(model.count, largestBufferSize);
        const auto buffer = buffers.lower_bound(candidates);
        const u32 currentSize = buffer->first;
        ID3D11Buffer* currentBuffer = buffer->second;
        PROF_TAG("Grass buffer capacity", currentSize);

        {
            PROF_EVENT("Grass geometry binding", PROF_CAT(Rendering));
            cmd_list.SRVSManager.SetVSResource(0, detailSRV_map[cmd_list.context_id].find(currentSize)->second);

            //Set IB, VB and decls
            cmd_list.set_Geometry(Object.hw_Geom);
        }

        u32 instanceCount = 0;
        [[maybe_unused]] const u32 before = submitted;
        InstanceData* storage = nullptr;
        const auto flush = [&]()
        {
            {
                PROF_EVENT("Grass instance Unmap", PROF_CAT(Rendering));
                HW.get_context(cmd_list.context_id)->Unmap(currentBuffer, 0);
            }
            {
                PROF_EVENT("Grass draw submission", PROF_CAT(Rendering));
                cmd_list.RenderInstancedIndexed(D3DPT_TRIANGLELIST, 0, 0, Object.number_vertices,
                                                0, Object.number_indices / 3, instanceCount, 0);
                cmd_list.stat.geometry(pass.shadow).s_details.add(Object.number_vertices * instanceCount);
            }
            submitted += instanceCount;
            instanceCount = 0;
            storage = nullptr;
        };

        const auto map_buffer = [&]()
        {
            PROF_EVENT("Grass instance Map", PROF_CAT(Rendering));
            D3D11_MAPPED_SUBRESOURCE mapped = {};
            const HRESULT result = HW.get_context(cmd_list.context_id)->Map(currentBuffer, 0, D3D_MAP_WRITE_DISCARD, 0, &mapped);
            if (FAILED(result))
            {
                Msg("! Detail instance buffer Map failed: 0x%08x", static_cast<u32>(result));
                PROF_TAG("Grass Map failure", static_cast<u32>(result));
                return false;
            }
            storage = static_cast<InstanceData*>(mapped.pData);
            return true;
        };

        const InstanceData* instances = items.data() + model.first;
        if (!pass.shadow || pass.local)
        {
            PROF_EVENT("Grass bulk upload", PROF_CAT(Rendering));
            for (u32 offset = 0; offset < model.count;)
            {
                if (!map_buffer())
                    break;
                instanceCount = _min(currentSize, model.count - offset);
                memcpy(storage, instances + offset, instanceCount * sizeof(InstanceData));
                offset += instanceCount;
                flush();
            }
        }
        else
        {
            PROF_EVENT("Grass cull and fill", PROF_CAT(Rendering));
            const float* distances = frame.distances.data() + model.first;
            for (u32 i = 0; i < model.count; ++i)
            {
                const InstanceData& instance = instances[i];
                float shadow_scale = 1.f;
                if (distances[i] > pass.fade_distance)
                    shadow_scale -= (distances[i] - pass.fade_distance) * 0.005f;

                if (shadow_scale <= 0.f)
                    continue;

                if (!storage && !map_buffer())
                    break;

                InstanceData data = instance;
                data.scale *= shadow_scale;
                storage[instanceCount++] = data;
                if (instanceCount == currentSize)
                    flush();
            }
        }
        if (instanceCount)
            flush();

        PROF_TAG("Grass submitted instances", submitted - before);
        PROF_TAG("Grass batches", (submitted - before + currentSize - 1) / currentSize);
    }
    return submitted;
#else
    Fvector4 blender_mode = g_pGamePersistent->m_pGShaderConstants->m_blender_mode;
    blender_mode.w = 1.f;

    const int BendersQty = m_detail_benders_count;
    Device.Statistic->RenderDUMP_DT_Count = 0;

    static shared_str strExData("exdata");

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
                //cmd_list.set_Element				(Object.shader->E[lod_id]);
                cmd_list.set_Element(Object.shader->E[lod_id], iPass);
                cmd_list.apply_lmaterial();
                // Keep grass mode local to this backend. Changing the global value here
                // races with constant binding on the immediate render thread.
                cmd_list.set_c(strBlenderMode, blender_mode);

                //	This could be cached in the corresponding consatant buffer
                //	as it is done for DX9
                cmd_list.set_c(strConsts, consts);
                cmd_list.set_c(strWave, wave);
                cmd_list.set_c(strDir2D, wind);
                cmd_list.set_c(strXForm, m_detail_full_transform);
                cmd_list.set_c(strGrassAlign, ps_ssfx_terrain_grass_align);

                cmd_list.set_c(strWavePrev, prev_wave);
                cmd_list.set_c(strDir2DPrev, prev_wind);

                if (BendersQty > 1)
                    cmd_list.set_c(strGrassSetup, ps_ssfx_int_grass_params_1);
                const int used = BendersQty > 1 ? BendersQty : 0;
                upload_benders(cmd_list, strPos, used, m_detail_grass_pos, m_detail_grass_dir);
                upload_benders(cmd_list, strPrevPos, used, m_detail_grass_prev_pos, m_detail_grass_prev_dir);

                // A shader pack can declare arrays shorter than a full batch
                u32 dwCapacity = hw_BatchSize;
                if (R_constant* C = cmd_list.get_c(strArray))
                    dwCapacity = _min(dwCapacity, C->vs.size / u32(sizeof(InstanceDataDX10)));
                if (R_constant* C = cmd_list.get_c(strExData))
                    if (C->vs.size)
                        dwCapacity = _min(dwCapacity, C->vs.size / u32(sizeof(Fvector4)));
                if (!dwCapacity)
                    continue;

                Fvector4* c_ExData = nullptr;
                InstanceDataDX10* c_storage = nullptr;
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

                        if (phase == CRender::PHASE_SMAP && L)
                        {
                            CDSGraphManager& light_graph = shadow_graph ? *shadow_graph : L->GMLight;
                            if (!light_graph.is_sector_visible(RImplementation.pOutdoorSector))
                                continue;

                            if (L->position.distance_to_sqr(Instance.pos) >= _sqr(L->range))
                                continue;
                        }

                        if (dwBatch == 0)
                        {
                            cmd_list.get_ConstantDirect(strExData, dwCapacity * sizeof(Fvector4), (void**)&c_ExData, 0, 0);
                            cmd_list.get_ConstantDirect(strArray, dwCapacity * sizeof(InstanceDataDX10), (void**)&c_storage, 0, 0);
                        }
                        if (!c_storage)
                            continue;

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
                        dwBatch++;

                        if (dwBatch == dwCapacity)
                        {
                            // flush
                            Device.Statistic->RenderDUMP_DT_Count += dwBatch;
                            u32 dwCNT_verts = dwBatch * Object.number_vertices;
                            u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
                            cmd_list.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
                            cmd_list.stat.geometry(phase == IRender_interface::PHASE_SMAP).s_details.add(dwCNT_verts);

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
                    cmd_list.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
                    cmd_list.stat.geometry(phase == IRender_interface::PHASE_SMAP).s_details.add(dwCNT_verts);
                    dwBatch = 0;
                }
            }
            // Clean up
            // KD: we must not clear vis on r2 since we want details shadows
            if (ps_ssfx_grass_shadows.x <= 0)
            {
                if (!psDeviceFlags2.test(rsGrassShadow) || phase == CRender::PHASE_NORMAL) // phase normal without shadows
                    vis.clear_not_free();
            }
        }
        vOffset += hw_BatchSize * Object.number_vertices;
        iOffset += hw_BatchSize * Object.number_indices;
    }
#endif
}
