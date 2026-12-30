#include "stdafx.h"
#pragma hdrstop

#include "LightTrack.h"
#include "xrRender_console.h"
#include "../../xrEngine/IRenderable.h"

CBackend& GetRCache()
{
    return RImplementation.get_imm_command_list();
}

void CBackend::apply_lmaterial()
{
    bus_object.apply_static();
    // Only the material immediately following this object's setup keeps its
    // own hotness on surfaces that do not have a hot texture.
#if RENDER == R_R3 || RENDER == R_R4
    const bool hotness_own = o_hotness_own;
#endif
    o_hotness_own = false;
#if RENDER == R_R1
    return;
#else
    R_constant* C = get_c(c_sbase); // get sampler
    if (!C)
        return;

    VERIFY(RC_dest_sampler == C->destination);
#if RENDER == R_R2
    VERIFY(RC_sampler == C->type);
#elif RENDER == R_R3 || RENDER == R_R4
    VERIFY(RC_dx10texture == C->type);
#endif

    CTexture* T = get_ActiveTexture(u32(C->samp.index));
    VERIFY(T);

    float mtl = T ? T->m_material : 0.f;
#ifdef DEBUG
    if (ps_r2_ls_flags.test(R2FLAG_GLOBALMATERIAL))
        mtl = ps_r2_gmaterial;
#endif

#if RENDER == R_R3 || RENDER == R_R4
    if (!hotness_own && !(T && T->m_is_hot)) //--DSR-- HeatVision
        hemi.set_hotness(0.f, 0.f, 0.f, 0.f);
    if (!(T && T->m_is_glowing)) //--DSR-- SilencerOverheat
        hemi.set_glowing(0.f, 0.f, 0.f, 0.f);
#endif

    hemi.set_material(o_hemi, o_sun, 0, (mtl < 5 ? (mtl + .5f) / 4.f : mtl));
    hemi.set_pos_faces(o_hemi_cube[CROS_impl::CUBE_FACE_POS_X],
                       o_hemi_cube[CROS_impl::CUBE_FACE_POS_Y],
                       o_hemi_cube[CROS_impl::CUBE_FACE_POS_Z]);
    hemi.set_neg_faces(o_hemi_cube[CROS_impl::CUBE_FACE_NEG_X],
                       o_hemi_cube[CROS_impl::CUBE_FACE_NEG_Y],
                       o_hemi_cube[CROS_impl::CUBE_FACE_NEG_Z]);
#endif
}

// Device dependance
void CBackend::OnDeviceCreate()
{
#if defined(USE_DX10) || defined(USE_DX11)
    const u32 current_context_id = context_id;
#endif

#ifdef USE_DX11
    _RELEASE(pAnnotation);
    ID3DDeviceContext* context = HW.get_context(context_id);
    if (context)
        context->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), reinterpret_cast<void**>(&pAnnotation));
#endif

    InitDebugDraw();

    // invalidate caching
    Invalidate();

#if defined(USE_DX10) || defined(USE_DX11)
    context_id = current_context_id;
#endif
}

void CBackend::OnDeviceDestroy()
{
    DestroyDebugDraw();

#if defined(USE_DX10) || defined(USE_DX11)
    // Destroy per-backend state managers. Device-wide immutable state caches
    // are owned by CHW and cleared with the D3D device.
    StateManager.Reset();
#endif

#ifdef USE_DX11
    _RELEASE(pAnnotation);
#endif
}

void R_bus_object::map(R_constant* C, ShaderBus::lane* l)
{
    cmd_list.set_c(C, l->bound.x, l->bound.y, l->bound.z, l->bound.w);
    if (count < ShaderBus::max_object_lanes)
    {
        c[count] = C;
        lanes[count++] = l;
    }
}

void R_bus_object::write_object(IRenderable* O)
{
    const ShaderBus::object_values* block = O ? O->renderable.bus_values : nullptr;
    for (u32 i = 0; i < count; ++i)
    {
        const Fvector4& v = ShaderBus::object_bound(lanes[i], block);
        cmd_list.set_c(c[i], v.x, v.y, v.z, v.w);
    }
    object_applied = true;
}

void R_bus_object::write_defaults()
{
    // the material step right after an object draw keeps that object's values
    if (object_applied)
    {
        object_applied = false;
        return;
    }

    for (u32 i = 0; i < count; ++i)
        cmd_list.set_c(c[i], lanes[i]->bound.x, lanes[i]->bound.y, lanes[i]->bound.z, lanes[i]->bound.w);
}
