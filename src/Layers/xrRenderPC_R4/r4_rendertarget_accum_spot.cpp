#include "stdafx.h"
#include "../xrRender/du_cone.h"
#include "..\xrRender\CHudInitializer.h"

// Keep the worker eligibility check and the draw on the same shader permutation.
struct CRenderTarget::SpotShader
{
    Shader* shader;
    ref_shader* msaa;
    u32 element;

    SpotShader(CRenderTarget& target, light* L)
    {
        const bool omni = L->flags.type == IRender_Light::OMNIPART;
        shader = (omni ? L->s_point : L->s_spot)._get();
        msaa = omni ? L->s_point_msaa : L->s_spot_msaa;
        if (!shader)
        {
            shader = (omni ? target.s_accum_point : target.s_accum_spot)._get();
            msaa = omni ? target.s_accum_point_msaa : target.s_accum_spot_msaa;
        }

        if (!L->flags.bShadow)
            element = SE_L_UNSHADOWED;
        else if (L->X.S.transluent)
            element = SE_L_TRANSLUENT;
        else
            element = L->X.S.size == RImplementation.o.smapsize ? SE_L_FULLSIZE : SE_L_NORMAL;
    }
};

static bool spot_textures_ready(Shader* shader, u32 element)
{
    if (!shader || !shader->E[element])
        return false;
    const auto& passes = shader->E[element]->passes;
    if (passes.empty() || !passes[0] || !passes[0]->T)
        return false;
    for (const auto& entry : *passes[0]->T)
        if (auto* texture = entry.second._get(); texture && !texture->can_bind_async())
            return false;
    return true;
}

bool CRenderTarget::use_peak_volumetrics() const
{
    return ps_pfx_volumetric_mode == 1 && s_combine->E[5];
}

bool CRenderTarget::can_record_spot(light* L, bool volumetric)
{
    // Initial clear, stencil recompression and blend-copy stay on the render thread.
    const auto& options = RImplementation.o;
    if (dwAccumulatorClearMark != Device.dwFrame || options.nvstencil || !options.fp16_blend ||
        !spot_textures_ready(s_accum_mask._get(), SE_MASK_SPOT))
        return false;
    const SpotShader spot(*this, L);
    if (!spot_textures_ready(spot.shader, spot.element))
        return false;
    if (options.dx10_msaa)
    {
        const u32 samples = options.dx10_msaa_opt ? 1 : options.dx10_msaa_samples;
        for (u32 i = 0; i < samples; ++i)
            if (!spot_textures_ready(spot.msaa[i]._get(), spot.element))
                return false;
    }
    if (volumetric)
        return use_peak_volumetrics() ? spot_textures_ready(s_combine._get(), 5) : spot_textures_ready(s_accum_volume._get(), 0);
    return true;
}

void CRenderTarget::accum_spot(CBackend& cmd_list, light* L)
{
    phase_accumulator(cmd_list);
    enable_scissor(L);
    draw_spot(cmd_list, L, dwLightMarkerID);
    ++RImplementation.stats.l_visible;
    increment_light_marker(cmd_list);
}

void CRenderTarget::draw_spot(CBackend& cmd_list, light* L, u32 marker)
{
    PROF_EVENT("CRenderTarget::accum_spot", PROF_CAT(Rendering));
    const SpotShader spot(*this, L);
    auto* shader = spot.shader;
    auto* shader_msaa = spot.msaa;
    const u32 _id = spot.element;
    {
        // setup xform
        cmd_list.set_xform_world(L->m_xform);
        cmd_list.set_xform_view(Device.mView);
        cmd_list.set_xform_project(Device.mProject);
        enable_dbt_bounds(L);

        // *** similar to "Carmack's reverse", but assumes convex, non intersecting objects,
        // *** thus can cope without stencil clear with 127 lights
        // *** in practice, 'cause we "clear" it back to 0x1 it usually allows us to > 200 lights :)
        //	Done in blender!
        //cmd_list.set_ColorWriteEnable		(FALSE);
        cmd_list.set_Element(s_accum_mask->E[SE_MASK_SPOT]); // masker

        // backfaces: if (stencil>=1 && zfail)			stencil = light_id
        cmd_list.set_CullMode(CULL_CW);
        if (!RImplementation.o.dx10_msaa)
            cmd_list.set_Stencil(TRUE, D3DCMP_LESSEQUAL, marker, 0x01, 0xff, D3DSTENCILOP_KEEP,
                                 D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE);
        else
            cmd_list.set_Stencil(TRUE, D3DCMP_LESSEQUAL, marker, 0x01, 0x7f, D3DSTENCILOP_KEEP,
                                 D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE);
        draw_volume(cmd_list, L);

        // frontfaces: if (stencil>=light_id && zfail)	stencil = 0x1
        cmd_list.set_CullMode(CULL_CCW);
        if (!RImplementation.o.dx10_msaa)
            cmd_list.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0xff, D3DSTENCILOP_KEEP, D3DSTENCILOP_KEEP,
                                 D3DSTENCILOP_REPLACE);
        else
            cmd_list.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0x7f, 0x7f, D3DSTENCILOP_KEEP, D3DSTENCILOP_KEEP,
                                 D3DSTENCILOP_REPLACE);
        draw_volume(cmd_list, L);
    }

    // nv-stencil recompression
    if (RImplementation.o.nvstencil)
        u_stencil_optimize(cmd_list);

    // *****************************	Minimize overdraw	*************************************
    // Select shader (front or back-faces), *** back, if intersect near plane
    cmd_list.set_ColorWriteEnable();
    cmd_list.set_CullMode(CULL_CW); // back

    // 2D texgens
    Fmatrix m_Texgen;
    u_compute_texgen_screen(cmd_list, m_Texgen);
    Fmatrix m_Texgen_J;
    u_compute_texgen_jitter(cmd_list, m_Texgen_J);

    // Shadow xform (+texture adjustment matrix)
    Fmatrix m_Shadow, m_Lmap;
    {
        float smapsize = float(RImplementation.o.smapsize);
        float fTexelOffs = (.5f / smapsize);
        float view_dim = float(L->X.S.size - 2) / smapsize;
        float view_sx = float(L->X.S.posX + 1) / smapsize;
        float view_sy = float(L->X.S.posY + 1) / smapsize;
        float fRange = float(1.f) * ps_r2_ls_depth_scale;
        float fBias = ps_r2_ls_depth_bias;
        Fmatrix m_TexelAdjust = {
            view_dim / 2.f, 0.0f, 0.0f, 0.0f,
            0.0f, -view_dim / 2.f, 0.0f, 0.0f,
            0.0f, 0.0f, fRange, 0.0f,
            view_dim / 2.f + view_sx + fTexelOffs, view_dim / 2.f + view_sy + fTexelOffs, fBias, 1.0f};

        // compute xforms
        Fmatrix xf_view = L->X.S.view;
        Fmatrix xf_project;
        xf_project.mul(m_TexelAdjust, L->X.S.project);
        m_Shadow.mul(xf_view, Device.mInvView);
        m_Shadow.mulA_44(xf_project);

        // lmap
        view_dim = 1.f;
        view_sx = 0.f;
        view_sy = 0.f;
        Fmatrix m_TexelAdjust2 = {
            view_dim / 2.f, 0.0f, 0.0f, 0.0f,
            0.0f, -view_dim / 2.f, 0.0f, 0.0f,
            0.0f, 0.0f, fRange, 0.0f,
            view_dim / 2.f + view_sx + fTexelOffs, view_dim / 2.f + view_sy + fTexelOffs, fBias, 1.0f};

        // compute xforms
        xf_project.mul(m_TexelAdjust2, L->X.S.project);
        m_Lmap.mul(xf_view, Device.mInvView);
        m_Lmap.mulA_44(xf_project);
    }

    // Common constants
    Fvector L_clr, L_pos; // L_dir
    float L_spec;
    L_clr.set(L->color.r, L->color.g, L->color.b);
    L_clr.mul(L->get_LOD());
    L_spec = u_diffuse2s(L_clr);
    Device.mView.transform_tiny(L_pos, L->position);
    //Device.mView.transform_dir(L_dir, L->direction);
    //L_dir.normalize();

    // Draw volume with projective texgen
    {
        if (!L->flags.bShadow)
            m_Shadow = m_Lmap;
        cmd_list.set_Element(shader->E[_id]);

        cmd_list.set_CullMode(CULL_CW); // back

        // Constants
        float att_R = L->range * .95f;
        float att_factor = 1.f / (att_R * att_R);
        cmd_list.set_c("Ldynamic_pos", L_pos.x, L_pos.y, L_pos.z, att_factor);
        cmd_list.set_c("Ldynamic_color", L_clr.x, L_clr.y, L_clr.z, L_spec);
        cmd_list.set_c("m_texgen", m_Texgen);
        cmd_list.set_c("m_texgen_J", m_Texgen_J);
        cmd_list.set_c("m_shadow", m_Shadow);
        cmd_list.set_ca("m_lmap", 0, m_Lmap._11, m_Lmap._21, m_Lmap._31, m_Lmap._41);
        cmd_list.set_ca("m_lmap", 1, m_Lmap._12, m_Lmap._22, m_Lmap._32, m_Lmap._42);

        if (!Device.m_SecondViewport.IsSVPFrame())
            cmd_list.set_c("sss_id", L->sss_id);
        else
            cmd_list.set_c("sss_id", -1);

        // Fetch4 : enable
        //		if (RImplementation.o.HW_smap_FETCH4)	{
        //. we hacked the shader to force smap on S0
        //#			define FOURCC_GET4  MAKEFOURCC('G','E','T','4')
        //			HW.pDevice->SetSamplerState	( 0, D3DSAMP_MIPMAPLODBIAS, FOURCC_GET4 );
        //		}

        if (!RImplementation.o.dx10_msaa)
        {
            cmd_list.set_Stencil(TRUE, D3DCMP_LESSEQUAL, marker, 0xff, 0x00);
            draw_volume(cmd_list, L);
        }
        else
        {
            // per pixel
            cmd_list.set_Element(shader->E[_id]);
            cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker, 0xff, 0x00);
            cmd_list.set_CullMode(D3DCULL_CW);
            draw_volume(cmd_list, L);
            // per sample
            if (RImplementation.o.dx10_msaa_opt)
            {
                cmd_list.set_Element(shader_msaa[0]->E[_id]);
                cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker | 0x80, 0xff, 0x00);
                cmd_list.set_CullMode(D3DCULL_CW);
                draw_volume(cmd_list, L);
            }
            else // checked Holger
            {
                for (u32 i = 0; i < RImplementation.o.dx10_msaa_samples; ++i)
                {
                    cmd_list.set_Element(shader_msaa[i]->E[_id]);
                    cmd_list.StateManager.SetSampleMask(u32(1) << i);
                    cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker | 0x80, 0xff, 0x00);
                    cmd_list.set_CullMode(D3DCULL_CW);
                    draw_volume(cmd_list, L);
                }
                cmd_list.StateManager.SetSampleMask(0xffffffff);
            }
            cmd_list.set_Stencil(TRUE, D3DCMP_LESSEQUAL, marker, 0xff, 0x00);
        }

        // Fetch4 : disable
        //		if (RImplementation.o.HW_smap_FETCH4)	{
        //. we hacked the shader to force smap on S0
        //#			define FOURCC_GET1  MAKEFOURCC('G','E','T','1')
        //			HW.pDevice->SetSamplerState	( 0, D3DSAMP_MIPMAPLODBIAS, FOURCC_GET1 );
        //		}
    }

    // blend-copy
    if (!RImplementation.o.fp16_blend)
    {
        if (!RImplementation.o.dx10_msaa)
            u_setrt(cmd_list, rt_Accumulator, NULL, NULL, HW.pBaseZB);
        else
            u_setrt(cmd_list, rt_Accumulator, NULL, NULL, rt_MSAADepth->pZRT);
        cmd_list.set_Element(s_accum_mask->E[SE_MASK_ACCUM_VOL]);
        cmd_list.set_c("m_texgen", m_Texgen);
        cmd_list.set_c("m_texgen_J", m_Texgen_J);
        if (!RImplementation.o.dx10_msaa)
        {
            cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker, 0xff, 0x00);
            draw_volume(cmd_list, L);
        }
        else // checked Holger
        {
            // per pixel
            cmd_list.set_Element(s_accum_mask->E[SE_MASK_ACCUM_VOL]);
            cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker, 0xff, 0x00);
            draw_volume(cmd_list, L);
            // per sample
            if (RImplementation.o.dx10_msaa_opt)
            {
                cmd_list.set_Element(s_accum_mask_msaa[0]->E[SE_MASK_ACCUM_VOL]);
                cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker | 0x80, 0xff, 0x00);
                draw_volume(cmd_list, L);
            }
            else // checked Holger
            {
                for (u32 i = 0; i < RImplementation.o.dx10_msaa_samples; ++i)
                {
                    cmd_list.set_Element(s_accum_mask_msaa[i]->E[SE_MASK_ACCUM_VOL]);
                    cmd_list.StateManager.SetSampleMask(u32(1) << i);
                    cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker | 0x80, 0xff, 0x00);
                    draw_volume(cmd_list, L);
                }
                cmd_list.StateManager.SetSampleMask(0xffffffff);
            }
            cmd_list.set_Stencil(TRUE, D3DCMP_EQUAL, marker, 0xff, 0x00);
        }
    }

    cmd_list.set_Scissor(0);
    //CHK_DX		(HW.pDevice->SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));
    u_DBT_disable();
}

CRenderTarget::SpotVolume CRenderTarget::spot_volume(const light* L) const
{
    if (!L->flags.bVolumetric || !RImplementation.o.advancedpp || !ps_r2_ls_flags.is(R2FLAG_VOLUMETRIC_LIGHTS))
        return {};

    float intensity = L->m_volumetric_intensity;
    if (ps_ssfx_volumetric.x > 0)
    {
        const float fade = std::min(std::max((L->vis.distance - 20) * 0.01f, 0.0f), 1.0f);
        intensity = ps_ssfx_volumetric.y - fade * ps_ssfx_volumetric.y;
    }
    // The LV shader skips faded lights. The slice shader still draws at zero intensity.
    const bool faded = ps_ssfx_volumetric.x > 0 && intensity <= 0;
    return {intensity, true, !use_peak_volumetrics() || !faded};
}

void CRenderTarget::prepare_spot_volume(CBackend& immediate, light* L, const SpotVolume& volume)
{
    VERIFY(immediate.context_id == CHW::IMM_CTX_ID);
    if (!volume.enabled)
        return;

    // Commit light state in playback order, after shadow and spot workers finish.
    if (ps_ssfx_volumetric.x > 0)
    {
        L->m_volumetric_intensity = volume.intensity;
        L->flags.bVolumetric = volume.intensity > 0;
    }
    if (!volume.draw)
        return;

#ifdef DEBUG
    if (!use_peak_volumetrics())
        enable_scissor(L);
#endif
    // A batch can follow inline draws or another atlas. Clear only on the
    // first actual use, preserving any sun contribution in the shared target.
    const bool ssfx = RImplementation.o.ssfx_volumetric;
    bool& active = ssfx ? m_bHasActiveVolumetric_spot : m_bHasActiveVolumetric;
    if (!active)
    {
        const FLOAT black[4] = {};
        immediate.ClearRT(ssfx ? rt_ssfx_volumetric->pRT : rt_Generic_2->pRT, black);
        active = true;
    }
}

void CRenderTarget::draw_spot_volume(CBackend& cmd_list, light* L, float intensity)
{
    PIX_EVENT_CTX(cmd_list, ACCUM_VOLUMETRIC);
    const auto& options = RImplementation.o;
    if (options.ssfx_volumetric)
    {
        // set_viewport_size uses shared scratch storage. Keep this viewport local.
        cmd_list.SetViewport({0, 0, float(Device.dwWidth) / options.volsize,
                              float(Device.dwHeight) / options.volsize, 0, 1});
        u_setrt(cmd_list, rt_ssfx_volumetric, NULL, NULL, NULL);
    }
    else
    {
        u_setrt(cmd_list, rt_Generic_2, NULL, NULL, options.dx10_msaa ? rt_MSAADepth->pZRT : HW.pBaseZB);
    }
    cmd_list.set_Stencil(FALSE);
    cmd_list.set_CullMode(CULL_NONE);
    cmd_list.set_ColorWriteEnable();

    if (use_peak_volumetrics())
        accum_volumetric_lv(cmd_list, L, intensity);
    else
        accum_volumetric(cmd_list, L, intensity);

    if (options.ssfx_volumetric)
        cmd_list.SetViewport({0, 0, float(Device.dwWidth), float(Device.dwHeight), 0, 1});
}

void CRenderTarget::accum_volumetric_lv(CBackend& cmd_list, light* L, float intensity)
{
    // light::export_ prepares the transform for spots and all six point-light faces.
    cmd_list.set_xform_world(L->m_xform);
    cmd_list.set_xform_view(Device.mView);
    cmd_list.set_xform_project(Device.mProject);

    //Shadow xform (+texture adjustment matrix)
    Fmatrix m_Shadow, m_Lmap;
    {
        float smapsize = float(RImplementation.o.smapsize);
        float fTexelOffs = (.5f / smapsize);
        float view_dim = float(L->X.S.size - 2) / smapsize;
        float view_sx = float(L->X.S.posX + 1) / smapsize;
        float view_sy = float(L->X.S.posY + 1) / smapsize;
        float fRange = float(1.f) * ps_r2_ls_depth_scale;
        float fBias = ps_r2_ls_depth_bias;

        Fmatrix m_TexelAdjust = {
            view_dim / 2.f, 0.0f, 0.0f, 0.0f,
            0.0f, -view_dim / 2.f, 0.0f, 0.0f,
            0.0f, 0.0f, fRange, 0.0f,
            view_dim / 2.f + view_sx + fTexelOffs, view_dim / 2.f + view_sy + fTexelOffs, fBias, 1.0f};

        //Compute xforms
        Fmatrix xf_world;
        xf_world.invert(Device.mView);
        Fmatrix xf_view = L->X.S.view;
        Fmatrix xf_project;
        xf_project.mul(m_TexelAdjust, L->X.S.project);

        m_Shadow.set(xf_view);
        m_Shadow.mulA_44(xf_project);
    }

    //Light direction (spot), color, and position. All in world space
    Fvector L_dir, L_clr, L_pos;
    L_clr.set(L->color.r, L->color.g, L->color.b);
    L_clr.mul(intensity);
    L_clr.mul(L->m_volumetric_distance);
    L_clr.mul(L->get_LOD());

    // Lower intensity to be comparable to SSS
    L_clr.mul(0.33f);

    L_pos.set(L->position);
    L_dir.set(L->direction);
    L_dir.normalize();

    //Attenuation
    float att_R = L->m_volumetric_distance * L->range * .95f;
    float att_factor = 1.f / (att_R * att_R);

    //Set the shader
    cmd_list.set_Element(s_combine->E[5]);
    cmd_list.set_CullMode(CULL_CW);
    cmd_list.set_Stencil(FALSE);

    cmd_list.set_ColorWriteEnable();
    //Set constants
    cmd_list.set_c("Ldynamic_pos", L_pos.x, L_pos.y, L_pos.z, att_factor);
    cmd_list.set_c("Ldynamic_dir", L_dir.x, L_dir.y, L_dir.z, -cos(L->cone * 0.5));
    cmd_list.set_c("Ldynamic_color", L_clr.x, L_clr.y, L_clr.z, L->get_LOD());

    cmd_list.set_c("m_shadow", m_Shadow);

    //Render, no IB/VB - geometry in VS
    draw_volume(cmd_list, L);
}

void CRenderTarget::accum_volumetric(CBackend& cmd_list, light* L, float intensity)
{
    PROF_EVENT("CRenderTarget::accum_volumetric", PROF_CAT(Rendering));
    cmd_list.set_xform_world(L->m_xform);
    cmd_list.set_xform_view(Device.mView);
    cmd_list.set_xform_project(Device.mProject);

    cmd_list.set_ColorWriteEnable();
    cmd_list.set_CullMode(CULL_NONE); // back

    // 2D texgens
    /*Fmatrix m_Texgen;
    u_compute_texgen_screen(cmd_list, m_Texgen);
    Fmatrix m_Texgen_J;
    u_compute_texgen_jitter(cmd_list, m_Texgen_J);*/

    // Shadow xform (+texture adjustment matrix)
    Fmatrix m_Shadow, m_Lmap;
    Fmatrix mFrustumSrc;
    CFrustum ClipFrustum;
    {
        float smapsize = float(RImplementation.o.smapsize);
        float fTexelOffs = (.5f / smapsize);
        float view_dim = float(L->X.S.size - 2) / smapsize;
        float view_sx = float(L->X.S.posX + 1) / smapsize;
        float view_sy = float(L->X.S.posY + 1) / smapsize;
        float fRange = float(1.f) * ps_r2_ls_depth_scale;
        float fBias = ps_r2_ls_depth_bias;
        Fmatrix m_TexelAdjust = {
            view_dim / 2.f, 0.0f, 0.0f, 0.0f,
            0.0f, -view_dim / 2.f, 0.0f, 0.0f,
            0.0f, 0.0f, fRange, 0.0f,
            view_dim / 2.f + view_sx + fTexelOffs, view_dim / 2.f + view_sy + fTexelOffs, fBias, 1.0f};

        // compute xforms
        Fmatrix xf_view = L->X.S.view;
        Fmatrix xf_project;
        xf_project.mul(m_TexelAdjust, L->X.S.project);
        m_Shadow.mul(xf_view, Device.mInvView);
        m_Shadow.mulA_44(xf_project);

        // lmap
        view_dim = 1.f;
        view_sx = 0.f;
        view_sy = 0.f;
        Fmatrix m_TexelAdjust2 = {
            view_dim / 2.f, 0.0f, 0.0f, 0.0f,
            0.0f, -view_dim / 2.f, 0.0f, 0.0f,
            0.0f, 0.0f, fRange, 0.0f,
            view_dim / 2.f + view_sx + fTexelOffs, view_dim / 2.f + view_sy + fTexelOffs, fBias, 1.0f};

        // compute xforms
        xf_project.mul(m_TexelAdjust2, L->X.S.project);
        m_Lmap.mul(xf_view, Device.mInvView);
        m_Lmap.mulA_44(xf_project);

        // Compute light frustum in world space
        mFrustumSrc.mul(L->X.S.project, xf_view);
        ClipFrustum.CreateFromMatrix(mFrustumSrc, FRUSTUM_P_ALL);
        //	Adjust frustum far plane
        //	4 - far, 5 - near
        ClipFrustum.planes[4].d -=
            (ClipFrustum.planes[4].d + ClipFrustum.planes[5].d) * (1 - L->m_volumetric_distance);
    }

    //	Calculate camera space AABB
    // xform BB
    /*
    Fbox	BB;
    Fvector	rr; rr.set(L->spatial.sphere.R,L->spatial.sphere.R,L->spatial.sphere.R);
    BB.setb	(L->spatial.sphere.P, rr);

    Fbox	bbp; bbp.invalidate();
    for (u32 i=0; i<8; i++)		{
        Fvector		pt;
        BB.getpoint	(i,pt);
        //Device.mFullTransform.transform	(pt);
        Device.mFullTransform.transform	(mView);
        bbp.modify	(pt);
    }
    */

    //	Calculate camera space AABB
    //	Adjust AABB according to the adjusted distance for the light volume
    Fbox aabb;

    //float	scaledRadius = L->spatial.sphere.R * (1+L->m_volumetric_distance)*0.5f;
    float scaledRadius = L->SpatialComponent->spatial.sphere.R * L->m_volumetric_distance;
    Fvector rr = Fvector().set(scaledRadius, scaledRadius, scaledRadius);
    Fvector pt = L->SpatialComponent->spatial.sphere.P;
    pt.sub(L->position);
    pt.mul(L->m_volumetric_distance);
    pt.add(L->position);
    //	Don't adjust AABB
    //float	scaledRadius = L->spatial.sphere.R;
    //Fvector	rr = Fvector().set(scaledRadius,scaledRadius,scaledRadius);
    //Fvector pt = L->spatial.sphere.P;
    Device.mView.transform(pt);
    aabb.setb(pt, rr);
    /*
        //	Calculate presise AABB assuming we are drawing for the spot light
        {
            aabb.invalidate();
            Fmatrix	transform;
            transform.mul( Device.mView, L->m_xform);
            for (u32 i=0; i<DU_CONE_NUMVERTEX; ++i)
            {
                Fvector		pt = du_cone_vertices[i];
                transform.transform(pt);
                aabb.modify(pt);
            }

        }
    */
    // Common vars
    float fQuality = 0;
    int iNumSlices = 0;

    // Color and intensity vars
    Fvector L_clr, L_pos;
    float L_spec;
    float IntensityMod = 1.0f;
    L_clr.set(L->color.r, L->color.g, L->color.b);
    L_clr.mul(L->m_volumetric_distance);

    if (ps_ssfx_volumetric.x <= 0)
    {
        // Vanilla Method
        fQuality = L->m_volumetric_quality;
        iNumSlices = (int)(VOLUMETRIC_SLICES * fQuality);
        //			min 10 surfaces
        iNumSlices = _max(10, iNumSlices);

        // Set Intensity
        fQuality = ((float)iNumSlices) / VOLUMETRIC_SLICES;
        L_clr.mul(intensity);
        L_clr.mul(1 / fQuality);
        L_clr.mul(L->get_LOD());
    }
    else
    {
        // SSS Method
        fQuality = ps_ssfx_volumetric.z;
        iNumSlices = (int)(24 * fQuality);

        // Intensity mod to OMNIPART && Player Light
        if (L->flags.type == IRender_Light::OMNIPART || L->sss_is_playerlight)
            IntensityMod = 0.2f;

        // Set Intensity
        L_clr.mul(intensity * IntensityMod);
        L_clr.mul(1.0f / fQuality);
        L_clr.mul(L->get_LOD());
        fQuality = ((float)iNumSlices) / 120; // Max setting ( 24 * 5 )
    }

    L_spec = u_diffuse2s(L_clr);
    Device.mView.transform_tiny(L_pos, L->position);
    //Device.mView.transform_dir(L_dir, L->direction);
    //L_dir.normalize();

    // Draw volume with projective texgen
    {
        /*
        // Select shader
        u32		_id					= 0;
        if (L->flags.bShadow)		{
            bool	bFullSize			= (L->X.S.size == RImplementation.o.smapsize);
            if (L->X.S.transluent)	_id	= SE_L_TRANSLUENT;
            else if		(bFullSize)	_id	= SE_L_FULLSIZE;
            else					_id	= SE_L_NORMAL;
        } else {
            _id						= SE_L_UNSHADOWED;
            m_Shadow				= m_Lmap;
        }
        cmd_list.set_Element			(shader->E[ _id ]	);
        */

        cmd_list.set_Element(s_accum_volume->E[0]);

        // Constants
        float att_R = L->m_volumetric_distance * L->range * .95f;
        float att_factor = 1.f / (att_R * att_R);
        cmd_list.set_c("Ldynamic_pos", L_pos.x, L_pos.y, L_pos.z, att_factor);
        cmd_list.set_c("Ldynamic_color", L_clr.x, L_clr.y, L_clr.z, L_spec);
        //cmd_list.set_c("m_texgen", m_Texgen);
        //cmd_list.set_c("m_texgen_J", m_Texgen_J);
        cmd_list.set_c("m_shadow", m_Shadow);
        cmd_list.set_ca("m_lmap", 0, m_Lmap._11, m_Lmap._21, m_Lmap._31, m_Lmap._41);
        cmd_list.set_ca("m_lmap", 1, m_Lmap._12, m_Lmap._22, m_Lmap._32, m_Lmap._42);
        cmd_list.set_c("vMinBounds", aabb.x1, aabb.y1, aabb.z1, 0);
        //	Increase camera-space aabb z size to compensate decrease of slices number
        cmd_list.set_c("vMaxBounds", aabb.x2, aabb.y2, aabb.z1 + (aabb.z2 - aabb.z1) / fQuality, 0);

        //	Set up user clip planes
        {
            static shared_str strFrustumClipPlane("FrustumClipPlane");
            //	TODO: DX10: Check if it's equivalent to the previouse code.
            //cmd_list.set_ClipPlanes (TRUE,ClipFrustum.planes,ClipFrustum.p_count);

            //	Transform frustum to clip space
            Fmatrix PlaneTransform;
            PlaneTransform.transpose(Device.mInvFullTransform);
            //HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE, 0x3F);

            for (int i = 0; i < 6; ++i)
            {
                Fvector4& ClipPlane = *(Fvector4*)&ClipFrustum.planes[i].n.x;
                Fvector4 TransformedPlane;
                PlaneTransform.transform(TransformedPlane, ClipPlane);
                TransformedPlane.mul(-1.0f);
                cmd_list.set_ca(strFrustumClipPlane, i, TransformedPlane);
                //HW.pDevice->SetClipPlane( i, &TransformedPlane.x);
            }
            /*
            for ( int i=0; i<6; ++i)
            {
                Fvector4	TransformedPlane;
                ClipTransform.transform(TransformedPlane, UnitClipPlanes[i]);
                TransformedPlane.normalize_as_plane();
                cmd_list.set_ca(strOOBBClipPlane, i, TransformedPlane);
            }
            */

            /*
            //	Transform frustum to clip space
            Fmatrix PlaneTransform;
            PlaneTransform.transpose(Device.mInvFullTransform);
            HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE, 0x3F);

            for ( int i=0; i<6; ++i)
            {
                Fvector4	&ClipPlane = *(Fvector4*)&ClipFrustum.planes[i].n.x;
                Fvector4	TransformedPlane;
                PlaneTransform.transform(TransformedPlane, ClipPlane);
                TransformedPlane.mul(-1.0f);
                HW.pDevice->SetClipPlane( i, &TransformedPlane.x);
            }
            */
        }

        /*
        float	clip[4];
        clip[0] = 1;
        clip[1] =
        clip[2] =
        clip[3] = 0;
        HW.pDevice->SetClipPlane( 0, clip);
        */

        // Fetch4 : enable
        //		if (RImplementation.o.HW_smap_FETCH4)	{
        //. we hacked the shader to force smap on S0
        //#			define FOURCC_GET4  MAKEFOURCC('G','E','T','4')
        //			HW.pDevice->SetSamplerState	( 0, D3DSAMP_MIPMAPLODBIAS, FOURCC_GET4 );
        //		}

        cmd_list.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);

        cmd_list.set_Geometry(g_accum_volumetric);
        //	Igor: no need to do it per sub-sample. Plain AA will go just fine.
        cmd_list.Render(D3DPT_TRIANGLELIST, 0, 0, iNumSlices * 4, 0, iNumSlices * 2);

        /*
        if( !RImplementation.o.dx10_msaa )
            cmd_list.Render(D3DPT_TRIANGLELIST,0,0,iNumSlises*4,0,iNumSlises*2);
        else
        {
            // per pixel
            cmd_list.set_Element(shader->E[0]);
            cmd_list.set_Stencil(TRUE,D3DCMP_EQUAL,dwLightMarkerID,0xff,0x00);
            cmd_list.Render(D3DPT_TRIANGLELIST,0,0,iNumSlises*4,0,iNumSlises*2);

            // per sample
            if( RImplementation.o.dx10_msaa_opt )
            {
                // per sample
                cmd_list.set_Element	(shader_msaa[0]->E[0]);
                cmd_list.set_Stencil(TRUE,D3DCMP_EQUAL,dwLightMarkerID|0x80,0xff,0x00);
                cmd_list.Render(D3DPT_TRIANGLELIST,0,0,iNumSlises*4,0,iNumSlises*2);
            }
            else
            {
                for( u32 i = 0; i < RImplementation.o.dx10_msaa_samples; ++i )
                {
                    cmd_list.set_Element	      (shader_msaa[i]->E[0]);
                    cmd_list.StateManager.SetSampleMask ( u32(1) << i );
                    cmd_list.set_Stencil         (TRUE,D3DCMP_EQUAL,dwLightMarkerID|0x80,0xff,0x00);
                    cmd_list.Render(D3DPT_TRIANGLELIST,0,0,iNumSlises*4,0,iNumSlises*2);
                }
                cmd_list.StateManager.SetSampleMask( 0xffffffff );
            }
        }*/

        cmd_list.set_ColorWriteEnable();

        // Fetch4 : disable
        //		if (RImplementation.o.HW_smap_FETCH4)	{
        //. we hacked the shader to force smap on S0
        //#			define FOURCC_GET1  MAKEFOURCC('G','E','T','1')
        //			HW.pDevice->SetSamplerState	( 0, D3DSAMP_MIPMAPLODBIAS, FOURCC_GET1 );
        //		}

        //	Restore clip planes
        //HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
        cmd_list.set_ClipPlanes(FALSE, (Fmatrix*)0, 0);
    }
    //CHK_DX		(HW.pDevice->SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));
    cmd_list.set_Scissor(0);

    /*if (RImplementation.o.ssfx_volumetric)
        set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);*/
}
