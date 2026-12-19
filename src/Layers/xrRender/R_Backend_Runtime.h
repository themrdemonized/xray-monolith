#ifndef R_BACKEND_RUNTIMEH
#define R_BACKEND_RUNTIMEH
#pragma once

#include "sh_texture.h"
#include "sh_matrix.h"
#include "sh_constant.h"
#include "sh_rt.h"

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/dx10R_Backend_Runtime.h"
#include "../xrRenderDX10/StateManager/dx10State.h"
#elif defined(USE_VK)
#include "../xrRenderVK/vkR_Backend_Runtime.h"
#else	//	USE_DX10
#include "../xrRenderDX9/dx9R_Backend_Runtime.h"
#endif	//	USE_DX10

IC void R_xforms::set_c_w(R_constant* C)
{
	c_w = C;
	RCache.set_c(C, m_w);
};
IC void R_xforms::set_c_invw(R_constant* C)
{
	c_invw = C;
	apply_invw();
};
IC void R_xforms::set_c_v(R_constant* C)
{
	c_v = C;
	RCache.set_c(C, m_v);
};
IC void R_xforms::set_c_p(R_constant* C)
{
	c_p = C;
	RCache.set_c(C, m_p);
};
IC void R_xforms::set_c_wv(R_constant* C)
{
	c_wv = C;
	RCache.set_c(C, m_wv);
};
IC void R_xforms::set_c_vp(R_constant* C)
{
	c_vp = C;
	RCache.set_c(C, m_vp);
};
IC void R_xforms::set_c_wvp(R_constant* C)
{
	c_wvp = C;
	RCache.set_c(C, m_wvp);
};

IC void R_xforms::set_c_w_prev(R_constant* C) 
{ 
	c_w_prev = C; 
	RCache.set_c(C, m_w_prev); 
};

IC void R_xforms::set_c_v_prev(R_constant* C) 
{ 
	c_v_prev = C; 
	RCache.set_c(C, m_v_prev); 
};

IC void R_xforms::set_c_p_prev(R_constant* C) 
{ 
	c_p_prev = C; 
	RCache.set_c(C, m_p_prev); 
};

IC void R_xforms::set_c_wv_prev(R_constant* C) 
{ 
	c_wv_prev = C; 
	RCache.set_c(C, m_wv_prev); 
};

IC void R_xforms::set_c_vp_prev(R_constant* C) 
{ 
	c_vp_prev = C; 
	RCache.set_c(C, m_vp_prev); 
};

IC void R_xforms::set_c_wvp_prev(R_constant* C) 
{ 
	c_wvp_prev = C; 
	RCache.set_c(C, m_wvp_prev); 
};

IC void CBackend::set_xform_world(const Fmatrix& M)
{
	xforms.set_W(M);
}

IC void CBackend::set_xform_view(const Fmatrix& M)
{
	xforms.set_V(M);
}

IC void CBackend::set_xform_project(const Fmatrix& M)
{
	xforms.set_P(M);
}

IC void CBackend::set_xform_world_prev(const Fmatrix& M)
{
	xforms.set_W_prev(M);
}

IC void CBackend::set_xform_view_prev(const Fmatrix& M)
{
	xforms.set_V_prev(M);
}

IC void CBackend::set_xform_project_prev(const Fmatrix& M)
{
	xforms.set_P_prev(M);
}

IC const Fmatrix& CBackend::get_xform_world() { return xforms.get_W(); }
IC const Fmatrix& CBackend::get_xform_view() { return xforms.get_V(); }
IC const Fmatrix& CBackend::get_xform_project() { return xforms.get_P(); }

IC ID3DRenderTargetView* CBackend::get_RT(u32 ID)
{
	VERIFY((ID>=0)&&(ID<4));

	return pRT[ID];
}

IC ID3DDepthStencilView* CBackend::get_ZB()
{
	return pZB;
}

ICF void CBackend::set_States(ID3DState* _state)
 {
#if defined(USE_VK)
	//	The state object drives the pipeline hash and is selected at draw, so
	//	there is no direct-apply here -- but the override fields below are
	//	NOT part of that hash and must track dx10State::Apply exactly.
	//	dx10State::Apply (dx10State.cpp) runs on EVERY set_States on D3D11 --
	//	the `if (state != _state)` pointer guard in the branch below is
	//	compiled out for USE_DX11 -- and it unconditionally calls
	//	dx10StateManager::SetRasterizerState / SetDepthStencilState /
	//	SetStencilRef, which reset the cached rasterizer/depth-stencil desc to
	//	the just-bound state object's (and drop any pending Set*Mode
	//	modification) whenever the object differs or a modification is
	//	pending -- only a same-object bind with nothing pending is a no-op,
	//	and then the cached desc already equals the state's. So the next
	//	SetFillMode/SetCullMode/etc. starts from the bound state object
	//	regardless of whether it is the same object as the last
	//	bind. Reseeding only when the pointer changes would let a
	//	same-pointer rebind (a later pass reusing an earlier pass's state
	//	block) keep whatever override the earlier pass left in place --
	//	exactly the leak this block exists to prevent. So the reseed below
	//	runs on every call; only the stat counter is pointer-gated.
#ifdef DEBUG
	if (state != _state)
		stat.states++;
#endif
	state = _state;
	if (state)
	{
		fill_mode = state->fill_mode;
		cull_mode = state->cull_mode;
		z_enable = state->z_enable;
		z_func = state->z_func;
		stencil_enable = state->stencil_enable;
		stencil_func = state->stencil_func;
		stencil_mask = state->stencil_mask;
		stencil_writemask = state->stencil_writemask;
		stencil_fail = state->stencil_fail;
		stencil_pass = state->stencil_pass;
		stencil_zfail = state->stencil_zfail;
		colorwrite_mask = state->write_mask[0];
		//	Seeded, not an override: set_States is the reset point that
		//	keeps an override set for one pass from leaking into the next.
		colorwrite_override = 0;
		alpha_ref = state->alpha_ref;
		//	A blender that emits no D3DRS_STENCILREF leaves the reference
		//	the previous pass set, matching dx10State::Apply, which skips
		//	SetStencilRef on the same sentinel.
		if (u32(-1) != state->stencil_ref)
			stencil_ref = state->stencil_ref;
	}
#else
	//	DX10 Manages states using it's own algorithm. Don't mess with it.
#if !defined(USE_DX10) && !defined(USE_DX11)
	if (state != _state)
#endif	//	USE_DX10
	{
		PGO(Msg("PGO:state_block"));
#ifdef DEBUG
		stat.states		++;
#endif
		state = _state;
		state->Apply();
	}
#endif	//	USE_VK
}

#ifdef _EDITOR
IC void CBackend::set_Matrices			(SMatrixList*	_M)
{
	if (M != _M)
	{
		M = _M;
		if (M)	{
			for (u32 it=0; it<M->size(); it++)
			{
				CMatrix*	mat = &*((*M)[it]);
				if (mat && matrices[it]!=mat)
				{
					matrices	[it]	= mat;
					mat->Calculate		();
					set_xform			(D3DTS_TEXTURE0+it,mat->xform);
	//				stat.matrices		++;
				}
			}
		}
	}
}
#endif

IC void CBackend::set_Element(ShaderElement* S, u32 pass)
 {
    if (!S->passes[pass])
        return;
	SPass& P = *(S->passes[pass]);
	set_States(P.state);
	set_PS(P.ps);
	set_VS(P.vs);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	set_GS(P.gs);
#if defined(USE_DX11) || defined(USE_VK)
	set_HS(P.hs);
	set_DS(P.ds);
	set_CS(P.cs);
#endif
#endif	//	USE_DX10
	set_Constants(P.constants);
	set_Textures(P.T);
#ifdef _EDITOR
	set_Matrices	(P.M);
#endif
}

ICF void CBackend::set_Shader(Shader* S, u32 pass)
{
	set_Element(S->E[0], pass);
}

#endif
