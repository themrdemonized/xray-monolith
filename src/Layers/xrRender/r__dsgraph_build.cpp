#include "stdafx.h"

#include "fhierrarhyvisual.h"
#include "SkeletonCustom.h"
#include "../../xrEngine/fmesh.h"
#include "../../xrEngine/irenderable.h"

#include "flod.h"
#include "particlegroup.h"
#include "FTreeVisual.h"

using namespace R_dsgraph;

////////////////////////////////////////////////////////////////////////////////////////////////////
// Scene graph actual insertion and sorting ////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////
float r_ssaDISCARD;
float r_ssaDONTSORT;
float r_ssaLOD_A, r_ssaLOD_B;
float r_ssaGLOD_start, r_ssaGLOD_end;
float r_ssaHZBvsTEX;

ICF float CalcSSA(float& distSQ, Fvector& C, float R)
{
    distSQ = Device.vCameraPosition.distance_to_sqr(C) + EPS;
    return (R * R / distSQ);
}

ICF float CalcSSA(float& distSQ, Fvector& C, dxRender_Visual* V)
{
    return CalcSSA(distSQ, C, V->vis.sphere.R);
}

// Shadow graphs use the viewer's distance even when their own origin is a light.
ICF float StaticSSA(const CDSGraphManager& graph, float& distSQ, dxRender_Visual* visual)
{
#if RENDER == R_R4
    if (graph.staged_view)
    {
        distSQ = graph.staged_view->eye.distance_to_sqr(visual->vis.sphere.P) + EPS;
        return _sqr(visual->vis.sphere.R) / distSQ;
    }
#endif
    return CalcSSA(distSQ, visual->vis.sphere.P, visual);
}

ICF bool R4FullDetailRejectStatic(const CDSGraphManager& graph, dxRender_Visual* pVisual, bool normalPhase)
{
#if RENDER == R_R4
    if (ps_r4_full_detail_distance_scale >= 1.f || !normalPhase ||
        pVisual->flags.test(IRenderVisualFlags::eIgnoreOptimization) || !g_pGamePersistent ||
        !g_pGamePersistent->Environment().CurrentEnv)
        return false;

    // Keep the engine's normal LOD selection alive beyond the full-detail range.
    if (pVisual->Type == MT_LOD)
        return false;

    const float farPlane = graph.staged_view ? graph.staged_view->far_plane : g_pGamePersistent->Environment().CurrentEnv->far_plane;
    const float fullDetailDistance = std::max(100.f, farPlane * ps_r4_full_detail_distance_scale);
    float distanceSquared;
    const float ssa = StaticSSA(graph, distanceSquared, pVisual);
    const float nearestDistance = _sqrt(distanceSquared) - pVisual->vis.sphere.R;
    if (nearestDistance <= fullDetailDistance)
        return false;

    const float transitionRange = std::max(1.f, farPlane - fullDetailDistance);
    const float transition = clampr((nearestDistance - fullDetailDistance) / transitionRange, 0.f, 1.f);
    return ssa <= r_ssaDISCARD * (1.f + transition * 11.f);
#else
    return false;
#endif
}

void CDSGraphManager::r_dsgraph_insert_dynamic(dxRender_Visual* pVisual, Fmatrix* xform)
{
    Fvector Center;
    xform->transform_tiny(Center, pVisual->vis.sphere.P);
    // Attachments can submit the same visual at several instance transforms in one pass.
    if (!get_UI3D() && val_pObject && !val_pObject->dcast_CObject())
    {
        owned_transforms.push_back(*xform);
        xform = &owned_transforms.back();
    }
    if (get_UI3D())
    {
        VERIFY(pVisual->shader._get());
        const float distance_squared = Device.vCameraPosition.distance_to_sqr(Center);
#if RENDER == R_R4
        // Match main's DX11 icon classification and SSA test, outside world HOM culling.
        const float icon_ssa = pVisual->vis.sphere.R / (distance_squared + EPS);
        if (icon_ssa <= r_ssaDISCARD)
            return;
        ShaderElement* shader = RImplementation.rimp_select_sh_dynamic(pVisual, distance_squared + EPS, i_phase);
        if (!shader)
            return;
#endif
        owned_transforms.push_back(*xform);
        Fmatrix* icon_transform = &owned_transforms.back();
#if RENDER == R_R4
        if (shader->flags.bStrictB2F)
            RGraph.mapUI3DSorted.emplace_back(distance_squared + EPS, icon_ssa, nullptr, pVisual, icon_transform, shader, false);
        else
        {
            RGraph.mapUI3D.emplace_back(distance_squared + EPS, icon_ssa, nullptr, pVisual, icon_transform, shader, false);
            if (shader->flags.bEmissive)
                RGraph.mapUI3DEmissive.emplace_back(distance_squared + EPS, icon_ssa, nullptr, pVisual,
                                                    icon_transform, pVisual->shader->E[4]._get(), false);
        }
#else
        // DX8/9/10 use the dedicated icon shader for every mesh, far to near.
        RGraph.mapUI3DSorted.emplace_back(distance_squared, 1.f, nullptr, pVisual, icon_transform, nullptr, false);
#endif
        return;
    }

    float distSQ;
    float SSA = CalcSSA(distSQ, Center, pVisual);
    Flags16& flags = pVisual->flags;
    ShaderElement* sh_d = &*pVisual->shader->E[4];
    if (!(flags.test(IRenderVisualFlags::eIgnoreOptimization) || (sh_d && sh_d->flags.bEmissive)))
    {
        if (SSA < r_ssaDISCARD)
        {
            //Msg("SSA %.2f discarded", SSA);
            return;
        }
    }

    // HOM occlusion culling for dynamic objects
    if (ps_r__common_flags.test(RFLAG_HOM_DYNAMIC))
    {
#if RENDER != R_R1
        if (i_mask[CDSGraphManager::fl_normal])
#endif
        {
            Fbox world_bb;
            world_bb.xform(pVisual->vis.box, *xform);
            if (!RImplementation.HOM.visible(world_bb) && !(bus_layer_bits && ((val_busTag & bus_layer_bits) || ShaderBus::layer_root(val_pObject)) && !pVisual->dcast_ParticleCustom()))
                return;
        }
    }

    // an object the game does not draw goes to the object mask alone
    if (bus_mask_only)
    {
        if (ShaderElement* sh = RImplementation.rimp_select_sh_dynamic(pVisual, distSQ, i_phase))
            bus_hidden.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, false, val_fCustomFOV, val_busTag);
        return;
    }

    // Distortive geometry should be marked and R2 special-cases it
    // a) Allow to optimize RT order
    // b) Should be rendered to special distort buffer in another pass
    VERIFY(pVisual->shader._get());

    if (sh_d && sh_d->flags.bDistort && i_mask[sh_d->flags.iPriority / 2])
    {
        if (val_fCustomFOV != 0.f)
            RGraph.mapCustomFOVSorted.Distort.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, false, val_fCustomFOV);
        else if (i_mask[CDSGraphManager::fl_hud])
            RGraph.mapHUDSorted.Distort.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, i_mask[CDSGraphManager::fl_hud]);
        else
            RGraph.mapDynamicSorted.Distort.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, i_mask[CDSGraphManager::fl_hud]);
    }

    // Select shader
    ShaderElement* sh = RImplementation.rimp_select_sh_dynamic(pVisual, distSQ, i_phase);

    if (0 == sh)
        return;
    u32 shader_priority = sh->flags.iPriority / 2;
    if (!i_mask[shader_priority])
        return;

    // Create common node
    // NOTE: Invisible elements exist only in R1

#if defined(USE_DX11) //  Redotix99: for 3D Shader Based Scopes
    switch (sh->flags.iScopeLense)
    {
    case 0:
        break;

    case 1: {
        (get_CamAttached() ? RGraph.mapCamAttached : RGraph.mapHUD).emplace_back(EPS, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV, val_busTag | (get_HUD() ? ShaderBus::hud_lens : 0));

        // SSS: Deprecated
        /*if (!sh->passes[0]->ps->hud_disabled)
            {
                HUDMask_Node* N2 = HUDMask.insertInAnyWay(EPS);
                N2->val.ssa = SSA;
                N2->val.pObject = RI.val_pObject;
                N2->val.pVisual = pVisual;
                N2->val.Matrix = *RI.val_pTransform;
                N2->val.se = sh;
            }*/
        return;
    }

    case 2: {
        (get_CamAttached() ? RGraph.mapScopeCamAttached : RGraph.mapScopeHUD).emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV, val_busTag | (get_HUD() ? ShaderBus::hud_lens : 0));
        return;
    }

    case 3: {
        if (get_CamAttached())
            RGraph.mapScopeCamAttachedSorted.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV);
        else
            RGraph.mapScopeHUDSorted.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV);

        if (RImplementation.o.ssfx_core)
            RGraph.mapScopeHUDFix.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_hud]);
        return;
    }
    }

    if (sh->flags.afterUpscaling > 0)
    {
        RGraph.afterUpscaling.emplace_back(EPS, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_hud]);
        return;
    }

#endif
    if (get_HUD() && val_fCustomFOV != 0.f)
    {
        if (sh->flags.bStrictB2F)
            RGraph.mapCustomFOVSorted.Sorted.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, false, val_fCustomFOV);
        else
            RGraph.mapCustomFOV.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, false, val_fCustomFOV, val_busTag);
#if RENDER != R_R1
        if (sh->flags.bEmissive)
            RGraph.mapCustomFOVSorted.Emissive.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, false, val_fCustomFOV);
#endif
        return;
    }

    // HUD rendering
    if (i_mask[CDSGraphManager::fl_hud])
    {
        if (sh->flags.bStrictB2F)
        {
#if RENDER != R_R1
            if (sh->flags.bEmissive)
            {
                if (i_mask[CDSGraphManager::fl_cam])
                    RGraph.mapCamAttachedSorted.Emissive.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, i_mask[CDSGraphManager::fl_cam]);
                else
                    RGraph.mapHUDSorted.Emissive.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, i_mask[CDSGraphManager::fl_hud]);
            }
#endif // RENDER!=R_R1
            if (i_mask[CDSGraphManager::fl_cam])
                RGraph.mapCamAttachedSorted.Sorted.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_cam]);
            else
                RGraph.mapHUDSorted.Sorted.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_hud]);
            return;
        }
        else
        {
            if (i_mask[CDSGraphManager::fl_cam])
                RGraph.mapCamAttached.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_cam], 0.f, val_busTag);
            else
            {
                RGraph.mapHUD.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_hud], 0.f, val_busTag);

#if RENDER == R_R4
                RGraph.HUDMask.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, i_mask[CDSGraphManager::fl_hud], 0.f, val_busTag);
#endif
            }

            /*
#if RENDER==R_R4
            if (RImplementation.o.ssfx_core && !sh->passes[0]->ps->hud_disabled)
            {
                HUDMask_Node* N2 = val_bCamAttached ? HUDMaskCamAttached.insertInAnyWay(distSQ) : HUDMask.insertInAnyWay(distSQ);
                N2->val.ssa = SSA;
                N2->val.pObject = RI.val_pObject;
                N2->val.pVisual = pVisual;
                N2->val.Matrix = *RI.val_pTransform;
                N2->val.se = sh;
            }
#endif*/

#if RENDER != R_R1
            if (sh->flags.bEmissive)
            {
                if (i_mask[CDSGraphManager::fl_cam])
                    RGraph.mapCamAttachedSorted.Emissive.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, i_mask[CDSGraphManager::fl_cam]);
                else
                    RGraph.mapHUDSorted.Emissive.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, i_mask[CDSGraphManager::fl_hud]);
            }

#endif //	RENDER!=R_R1

            return;
        }
    }

    // Shadows registering
#if RENDER == R_R1
    DSGraphItem<u32, false> item = {0, SSA, val_pObject, pVisual, xform, nullptr, get_HUD(), val_fCustomFOV};
    R_dsgraph::mapDSGraphItemsMap<u32, false>::TNode N = {0, item};
    RImplementation.L_Shadows->add_element(N);
#endif
    if (i_mask[CDSGraphManager::fl_invisible])
        return;

    // strict-sorting selection
    if (sh->flags.bStrictB2F && !pVisual->dcast_ParticleCustom())
    {
        auto& graph = val_fCustomFOV != 0.f ? RGraph.mapCustomFOVSorted.Sorted : RGraph.mapDynamicSorted.Sorted;
        graph.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV, val_busTag);
        return;
    }

#if RENDER != R_R1
    // Emissive geometry should be marked and R2 special-cases it
    // a) Allow to skeep already lit pixels
    // b) Allow to make them 100% lit and really bright
    // c) Should not cast shadows
    // d) Should be rendered to accumulation buffer in the second pass
    if (sh->flags.bEmissive)
    {
        auto& graph = val_fCustomFOV != 0.f ? RGraph.mapCustomFOVSorted.Emissive : RGraph.mapDynamicSorted.Emissive;
        graph.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh_d, get_HUD(), val_fCustomFOV);
    }

    if (sh->flags.bWmark && i_mask[CDSGraphManager::fl_wmarks])
    {
        if (i_mask[CDSGraphManager::fl_hud])
            RGraph.mapHUDSorted.Wmark.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV);
        else
            RGraph.mapDynamicSorted.Wmark.emplace_back(distSQ, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV);
        return;
    }
#endif

    for (u32 iPass = 0; iPass < sh->passes.size(); ++iPass)
    {
        // the most common node

        if (sh->passes[iPass] == nullptr)
        {
            continue;
        }

        SPass& pass = *sh->passes[iPass];

#if RENDER == R_R1
        AddToRenderQueue(RGraph.mapDynamicPasses[shader_priority][iPass], item, pass);
#else
        AddToRenderQueue(RGraph.mapDynamicPasses[shader_priority][iPass], {0, SSA, val_pObject, pVisual, xform, sh, get_HUD(), val_fCustomFOV, val_busTag}, pass);
#endif
    }
}

extern float ps_r__ssaDISCARD_exp;
extern float ps_r__ssaDISCARD_fade_k;
void CDSGraphManager::r_dsgraph_insert_static(dxRender_Visual* pVisual)
{
    if (m_static_seen.find(pVisual) != m_static_seen.end())
    {
        if (PortalTraverseDbg_Enabled())
        {
            PortalTraverseDebugStats& dbg = PortalTraverseDbg_Get();
            const bool opt_bucket = PortalTraverseDbg_IsOptions(i_options);
            ++dbg.static_dedup_skipped;
            if (opt_bucket)
                ++dbg.static_dedup_skipped_opt;
            else
                ++dbg.static_dedup_skipped_noopt;
        }
        return;
    }
    m_static_seen.insert(pVisual);
    if (PortalTraverseDbg_Enabled())
    {
        PortalTraverseDebugStats& dbg = PortalTraverseDbg_Get();
        const bool opt_bucket = PortalTraverseDbg_IsOptions(i_options);
        ++dbg.static_dedup_seen;
        if (opt_bucket)
            ++dbg.static_dedup_seen_opt;
        else
            ++dbg.static_dedup_seen_noopt;
    }

    float distSQ;
    float SSA = StaticSSA(*this, distSQ, pVisual);
    Flags16& flags = pVisual->flags;
    ShaderElement* sh_d = &*pVisual->shader->E[4];
    if (!(flags.test(IRenderVisualFlags::eIgnoreOptimization) || (sh_d && sh_d->flags.bEmissive)))
    {
        if (SSA < r_ssaDISCARD)
            return;

        // demonized: Replace hard cutoff with gradient cutoff
        // Smaller objects that fail the SSA test will still render depending on how much smaller they are than the discard limit.
        // Reduces the "rendering radius" effect and makes pop-in less noticeable
        // Allows to increase the discard limit for better performance without making pop-in much worse
        // Define where the "thinning" begins.
        // E.g., objects 4x the size of the discard limit start fading.
        float fade_start = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;

        // The Gradient Zone
        if (SSA < fade_start)
        {
            // Calculate a linear survival probability between 0.0 and 1.0
            float survival_chance = (SSA - r_ssaDISCARD) / (fade_start - r_ssaDISCARD);

            // Convert the 32-bit hash to a float between 0.0 and 1.0
            // Multiplying by 1.0 / 2^32 is faster than float division
            u32 hash = GetFvectorHash(pVisual->vis.sphere.P);
            constexpr float hash_to_float = 1.0f / 4294967296.0f;
            float val = hash * hash_to_float;

            // If the object's hash value is higher than its survival chance, cull it
            if (val > _powf(survival_chance, ps_r__ssaDISCARD_exp))
                return;
        }
    }

    // Distortive geometry should be marked and R2 special-cases it
    // a) Allow to optimize RT order
    // b) Should be rendered to special distort buffer in another pass
    VERIFY(pVisual->shader._get());
    if (sh_d && sh_d->flags.bDistort && i_mask[sh_d->flags.iPriority / 2])
        RGraph.mapStaticSorted.Distort.emplace_back(distSQ, SSA, nullptr, pVisual, &Fidentity, sh_d, false);

    // Select shader
    ShaderElement* sh = RImplementation.rimp_select_sh_static(pVisual, distSQ, i_phase);

    if (0 == sh)
        return;
    u32 shader_priority = sh->flags.iPriority / 2;
    if (!i_mask[shader_priority])
        return;

    // Water rendering
#if RENDER == R_R4
    if (sh->flags.isWater && (RImplementation.o.ssfx_water || RImplementation.o.ssfx_ice))
    {
        RGraph.mapWater.emplace_back(distSQ, SSA, nullptr, pVisual, &Fidentity, sh, false);
        return;
    }
#endif

    // strict-sorting selection
    if (sh->flags.bStrictB2F)
    {
        RGraph.mapStaticSorted.Sorted.emplace_back(distSQ, SSA, nullptr, pVisual, &Fidentity, sh, false);
        return;
    }

#if RENDER != R_R1
    // Emissive geometry should be marked and R2 special-cases it
    // a) Allow to skeep already lit pixels
    // b) Allow to make them 100% lit and really bright
    // c) Should not cast shadows
    // d) Should be rendered to accumulation buffer in the second pass
    if (sh->flags.bEmissive)
        RGraph.mapStaticSorted.Emissive.emplace_back(distSQ, SSA, nullptr, pVisual, &Fidentity, sh_d, false);

    if (sh->flags.bWmark && i_mask[CDSGraphManager::fl_wmarks])
    {
        RGraph.mapStaticSorted.Wmark.emplace_back(distSQ, SSA, nullptr, pVisual, &Fidentity, sh, false);
        return;
    }
#endif

    for (u32 iPass = 0; iPass < sh->passes.size(); ++iPass)
    {
        // the most common node
        if (sh->passes[iPass] == nullptr)
            continue;

        SPass& pass = *sh->passes[iPass];

        AddToRenderQueue(RGraph.mapStaticPasses[shader_priority][iPass], {0, SSA, nullptr, pVisual, nullptr, nullptr, false}, pass);
    }
}

void CDSGraphManager::AddToRenderQueue(R_dsgraph::RenderQueue& queue, const R_dsgraph::DSGraphItem<u32, false>& item, const SPass& pass)
{
    if (PortalTraverseDbg_Enabled())
    {
        PortalTraverseDebugStats& dbg = PortalTraverseDbg_Get();
        const bool opt_bucket = PortalTraverseDbg_IsOptions(i_options);
        // Static items use nullptr matrix/object in current pipeline.
        if (item.pMatrix == nullptr && item.pObject == nullptr)
        {
            ++dbg.queue_static_packets;
            if (opt_bucket)
                ++dbg.queue_static_packets_opt;
            else
                ++dbg.queue_static_packets_noopt;
        }
        else
        {
            ++dbg.queue_dynamic_packets;
            if (opt_bucket)
                ++dbg.queue_dynamic_packets_opt;
            else
                ++dbg.queue_dynamic_packets_noopt;
        }
    }

#if RENDER == R_R4
    if (shadow_textures_ready)
    {
        const auto* textures = pass.T._get();
        if (textures && (queue.empty() || queue.back().pTextures != textures))
        {
            for (const auto& entry : *textures)
            {
                if (auto* texture = entry.second._get(); texture && !texture->can_bind_async())
                {
                    shadow_textures_ready = false;
                    break;
                }
            }
        }
    }
    const bool compact = compact_leaf_shadows && pass.leaf_shadow_state && !item.pMatrix && !item.pObject &&
                         !item.fov && item.pVisual->Type == MT_TREE_ST &&
                         static_cast<const FTreeVisual_ST*>(item.pVisual)->leaf_shadow_start != u32(-1);
    const bool defer_aref = pass.bus_aref && (i_phase == IRender_interface::PHASE_SMAP ||
                                              (ps_r4_gbuffer_aref_sort && i_phase == IRender_interface::PHASE_NORMAL));
    queue.emplace_back(item, pass, compact, defer_aref);
#else
    queue.emplace_back(item, pass);
#endif
}

////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////
void CDSGraphManager::add_Dynamic(IRenderVisual* piVisual, Fmatrix* xform)
{

    dxRender_Visual* pVisual = (dxRender_Visual*)piVisual;
    if (!pVisual)
        return;

    Flags16& flags = piVisual->flags;

    if (!i_mask[CDSGraphManager::fl_normal] && !!flags.test(IRenderVisualFlags::eNoShadow))
        return;

    // Visual is 100% visible - simply add it
    switch (pVisual->Type)
    {
    case MT_PARTICLE_GROUP: {
        // Add all children, doesn't perform any tests
        PS::CParticleGroup* pG = (PS::CParticleGroup*)pVisual->dcast_ParticleCustom();
        xrCriticalSectionGuard guard(&pG->onframe_lock);
        for (PS::CParticleGroup::SItem& I_ : pG->items)
        {
            add_Dynamic(I_._effect, xform);
            add_leafs_Dynamic(I_._children_related, xform);
            add_leafs_Dynamic(I_._children_free, xform);
        }
    }
        return;

    case MT_HIERRARHY: {
        // Add all children, doesn't perform any tests
        FHierrarhyVisual* pV = (FHierrarhyVisual*)pVisual;
        add_leafs_Dynamic(pV->children, xform);
    }
        return;

    case MT_SKELETON_ANIM:
    case MT_SKELETON_RIGID: {
        // Add all children, doesn't perform any tests
        CKinematics* pV = (CKinematics*)pVisual;
        BOOL _use_lod = FALSE;
        if (pV->m_lod && !get_UI3D())
        {
            Fvector Tpos;
            float D;
            xform->transform_tiny(Tpos, pV->vis.sphere.P);
            float ssa = CalcSSA(D, Tpos, pV->vis.sphere.R * 0.5f); // assume dynamics never consume full sphere
            if (ssa < r_ssaLOD_A)
                _use_lod = TRUE;
        }
        if (_use_lod)
            add_Dynamic(pV->m_lod, xform);
        else
        {
            // R1 redraws the same pose for local lights after the base pass.
            if (
#if RENDER == R_R1
                i_phase == CRender::PHASE_NORMAL ||
#endif
                get_UI3D() || ((val_busTag & ~ShaderBus::hud_mask_bits) && bus_mask_runs()))
                pV->CalculateBones(TRUE);
            if (!get_UI3D() && i_mask[CDSGraphManager::fl_normal] && !bus_mask_only)
                pV->CalculateWallmarks();
            add_leafs_Dynamic(pV->children, xform);
        }
    }
        return;

    default: {
        // General type of visual
        // Calculate distance to it's center
        r_dsgraph_insert_dynamic(pVisual, xform);
    }
        return;
    }
}

void CDSGraphManager::add_Dynamic(dxRender_Visual* pVisual, Fmatrix* xform)
{
    if (!pVisual)
        return;

    Flags16& flags = pVisual->dcast_RenderVisual()->flags;

    if (!i_mask[CDSGraphManager::fl_normal] && !!flags.test(IRenderVisualFlags::eNoShadow))
        return;

    // Visual is 100% visible - simply add it
    switch (pVisual->Type)
    {
    case MT_PARTICLE_GROUP: {
        // Add all children, doesn't perform any tests
        PS::CParticleGroup* pG = (PS::CParticleGroup*)pVisual->dcast_ParticleCustom();
        xrCriticalSectionGuard guard(&pG->onframe_lock);
        for (PS::CParticleGroup::SItem& I_ : pG->items)
        {
            add_Dynamic(I_._effect, xform);
            add_leafs_Dynamic(I_._children_related, xform);
            add_leafs_Dynamic(I_._children_free, xform);
        }
    }
    break;

    case MT_HIERRARHY: {
        // Add all children, doesn't perform any tests
        FHierrarhyVisual* pV = (FHierrarhyVisual*)pVisual;
        add_leafs_Dynamic(pV->children, xform);
    }
    break;

    case MT_SKELETON_ANIM:
    case MT_SKELETON_RIGID: {
        // Add all children, doesn't perform any tests
        CKinematics* pV = (CKinematics*)pVisual;
        BOOL _use_lod = FALSE;
        if (pV->m_lod && !get_UI3D())
        {
            Fvector Tpos;
            float D;
            xform->transform_tiny(Tpos, pV->vis.sphere.P);
            float ssa = CalcSSA(D, Tpos, pV->vis.sphere.R * 0.5f); // assume dynamics never consume full sphere
            if (ssa < r_ssaLOD_A)
                _use_lod = TRUE;
        }
        if (_use_lod)
            add_Dynamic(pV->m_lod, xform);
        else
        {
            // R1 redraws the same pose for local lights after the base pass.
            if (
#if RENDER == R_R1
                i_phase == CRender::PHASE_NORMAL ||
#endif
                get_UI3D() || ((val_busTag & ~ShaderBus::hud_mask_bits) && bus_mask_runs()))
                pV->CalculateBones(TRUE);
            if (!get_UI3D() && i_mask[CDSGraphManager::fl_normal] && !bus_mask_only)
                pV->CalculateWallmarks();
            add_leafs_Dynamic(pV->children, xform);
        }
    }
    break;

    default: {
        // General type of visual
        // Calculate distance to it's center
        r_dsgraph_insert_dynamic(pVisual, xform);
    }
    break;
    }
}

void CDSGraphManager::add_leafs_Dynamic(xr_vector<dxRender_Visual*>& children, Fmatrix* xform)
{
    for (dxRender_Visual* pVisual : children)
    {
        add_Dynamic(pVisual, xform);
    }
}

void CDSGraphManager::add_leafs_Dynamic(xr_vector<IRenderVisual*>& children, Fmatrix* xform)
{
    for (IRenderVisual* pVisual : children)
    {
        add_Dynamic(pVisual, xform);
    }
}

////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////
static bool StaticHOMVisible(CDSGraphManager& graph, dxRender_Visual* visual)
{
    if (RImplementation.HOM.visible(visual->vis))
        return true;
#if RENDER == R_R4 && XRCORE_PROFILER == PROFILER_OPTICK
    if (visual->Type == MT_HIERRARHY || visual->Type == MT_LOD)
        ++graph.hom_hierarchy_rejected;
    else
        ++graph.hom_visuals_rejected;
#endif
    return false;
}

#if RENDER == R_R4
static bool can_use_tree_billboard(const FLOD& lod)
{
    if (lod.flags.test(IRenderVisualFlags::eIgnoreOptimization) || lod.children.empty() ||
        !lod.shader || !lod.shader->E[SE_R1_LMODELS] || lod.shader->E[SE_R1_LMODELS]->passes.empty())
        return false;

    for (auto* child : lod.children)
    {
        const auto* mesh = static_cast<const dxRender_Visual*>(child);
        if (!mesh || (mesh->Type != MT_TREE_ST && mesh->Type != MT_TREE_PM) ||
            mesh->flags.test(IRenderVisualFlags::eIgnoreOptimization))
            return false;
    }
    return true;
}
#endif

void CDSGraphManager::add_static_lod(dxRender_Visual* visual)
{
    auto* lod = static_cast<FLOD*>(visual);
    float distance_sq;
    float ssa = StaticSSA(*this, distance_sq, lod) * lod->lod_factor;
    // Discard only on projected size. A distance override must never remove both representations.
    if (ssa < r_ssaLOD_A && ssa < r_ssaDISCARD)
        return;

#if RENDER == R_R4
    if (tree_lod_distance > 0.f && i_mask[fl_normal] && !i_mask[fl_shmap] && ssa >= r_ssaLOD_B &&
        distance_sq >= _sqr(tree_lod_distance * 0.9f + lod->vis.sphere.R) && can_use_tree_billboard(*lod))
    {
        const float nearest = _sqrt(distance_sq) - lod->vis.sphere.R;
        if (nearest >= tree_lod_distance)
            ssa = 0.f;
        else if (r_ssaLOD_A > r_ssaLOD_B)
        {
            // Reuse the authored fade in the last tenth of the range. Equal A/B is a hard switch.
            const float remaining = (tree_lod_distance - nearest) / (0.1f * tree_lod_distance);
            ssa = std::min(ssa, r_ssaLOD_B + (r_ssaLOD_A - r_ssaLOD_B) * remaining);
        }
    }
#endif

    if (ssa < r_ssaLOD_A)
        RGraph.mapLOD.emplace_back(distance_sq, ssa, nullptr, visual, nullptr, nullptr, false);

#if RENDER != R_R1
    if (ssa > r_ssaLOD_B || i_mask[fl_shmap])
#else
    if (ssa > r_ssaLOD_B)
#endif
        add_leafs_Static(lod->children);
}

void CDSGraphManager::add_Static(IRenderVisual* piVisual, CFrustum& frustum, u32 planes)
{
    dxRender_Visual* pVisual = (dxRender_Visual*)piVisual;
    if (!pVisual)
        return;

    Flags16& flags = piVisual->flags;
    if (!i_mask[CDSGraphManager::fl_normal] && !!flags.test(IRenderVisualFlags::eNoShadow))
        return;

    // Check frustum visibility and calculate distance to visual's center
    vis_data& vis = pVisual->vis;
    EFC_Visible VIS = frustum.testSAABB(vis.sphere.P, vis.sphere.R, vis.box.data(), planes);

    if (fcvNone == VIS)
        return;

    if (R4FullDetailRejectStatic(*this, pVisual, i_mask[CDSGraphManager::fl_normal]))
        return;

#if RENDER != R_R1
    if (i_mask[CDSGraphManager::fl_normal]) //phase normal
#endif
        if (!StaticHOMVisible(*this, pVisual))
            return;

    // If we get here visual is visible or partially visible
    switch (pVisual->Type)
    {
    case MT_HIERRARHY: {
        // Add all children
        FHierrarhyVisual* pV = (FHierrarhyVisual*)pVisual;
        if (fcvPartial == VIS)
        {
            for (auto V : pV->children)
                add_Static(V, frustum, planes);
        }
        else
            add_leafs_Static(pV->children);
    }
    break;

    case MT_LOD:
        add_static_lod(pVisual);
        break;

    case MT_TREE_ST:
    case MT_TREE_PM:
    default: {
        // General type of visual
        r_dsgraph_insert_static(pVisual);
    }
        return;
    }
}

void CDSGraphManager::add_Static_MultiFrustum(IRenderVisual* piVisual, const xr_vector<CFrustum>& frustums, const u32* masks)
{
    constexpr u32 FULLY_VISIBLE_MASK = u32(-1);

    dxRender_Visual* pVisual = (dxRender_Visual*)piVisual;
    if (!pVisual)
        return;

    Flags16& flags = piVisual->flags;
    if (!i_mask[CDSGraphManager::fl_normal] && !!flags.test(IRenderVisualFlags::eNoShadow))
        return;

    // Check visibility against all active frustums and propagate per-frustum masks.
    vis_data& vis = pVisual->vis;
    bool anyVisible = false;
    bool hasFullyVisibleFrustum = false;
    const u32 count = u32(frustums.size());
    u32* childMasks = (u32*)_alloca(count * sizeof(u32));
    ZeroMemory(childMasks, count * sizeof(u32));

    for (u32 i = 0; i < count; ++i)
    {
        u32 planeMask = masks[i];
        if (!planeMask)
            continue;

        // Propagated from parent: this visual is fully visible in this frustum.
        if (planeMask == FULLY_VISIBLE_MASK)
        {
            anyVisible = true;
            hasFullyVisibleFrustum = true;
            childMasks[i] = FULLY_VISIBLE_MASK;
            continue;
        }

        EFC_Visible VIS = frustums[i].testSAABB(vis.sphere.P, vis.sphere.R, vis.box.data(), planeMask);
        if (VIS == fcvNone)
        {
            continue;
        }

        anyVisible = true;
        if (VIS == fcvFully)
        {
            // In original per-frustum traversal this path immediately adds leafs.
            // Preserve union semantics by marking this frustum as fully visible.
            hasFullyVisibleFrustum = true;
            childMasks[i] = FULLY_VISIBLE_MASK;
        }
        else
        {
            childMasks[i] = planeMask;
        }
    }

    if (!anyVisible)
        return;

    if (R4FullDetailRejectStatic(*this, pVisual, i_mask[CDSGraphManager::fl_normal]))
        return;

#if RENDER != R_R1
    if (i_mask[CDSGraphManager::fl_normal]) //phase normal
#endif
        if (!StaticHOMVisible(*this, pVisual))
            return;

    // If we get here visual is visible in at least one frustum
    switch (pVisual->Type)
    {
    case MT_HIERRARHY: {
        FHierrarhyVisual* pV = (FHierrarhyVisual*)pVisual;
        if (hasFullyVisibleFrustum)
            add_leafs_Static(pV->children);
        else
        {
            for (auto V : pV->children)
                add_Static_MultiFrustum(V, frustums, childMasks);
        }
    }
    break;

    case MT_LOD:
        add_static_lod(pVisual);
        break;

    case MT_TREE_ST:
    case MT_TREE_PM:
    default: {
        r_dsgraph_insert_static(pVisual);
    }
        return;
    }
}

void CDSGraphManager::add_leaf_Static(dxRender_Visual* pVisual)
{
    if (R4FullDetailRejectStatic(*this, pVisual, i_mask[CDSGraphManager::fl_normal]))
        return;

#if RENDER != R_R1
    if (i_mask[CDSGraphManager::fl_normal]) //phase normal
#endif
        if (!StaticHOMVisible(*this, pVisual))
            return;

    // Visual is 100% visible - simply add it
    switch (pVisual->Type)
    {
    case MT_HIERRARHY: {
        FHierrarhyVisual* pV = (FHierrarhyVisual*)pVisual;
        add_leafs_Static(pV->children);
    }
    break;

    case MT_LOD:
        add_static_lod(pVisual);
        break;

    case MT_TREE_PM:
    case MT_TREE_ST:
    default: {
        // General type of visual
        r_dsgraph_insert_static(pVisual);
    }
    break;
    }
}

void CDSGraphManager::add_leafs_Static(xr_vector<dxRender_Visual*>& children)
{
    for (dxRender_Visual* pVisual : children)
    {
        add_leaf_Static(pVisual);
    }
}

void CDSGraphManager::add_leafs_Static(xr_vector<IRenderVisual*>& children)
{
    for (IRenderVisual* pVisual : children)
    {
        dxRender_Visual* pV = (dxRender_Visual*)pVisual;
        if (!pV)
            continue;
        add_leaf_Static(pV);
    }
}
