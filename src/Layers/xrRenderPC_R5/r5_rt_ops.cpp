// Contract in r5_rt_ops.h. Moved verbatim from r5_bus_targets.cpp.

#include "stdafx.h"
#include "r5_rt_ops.h"
#include "../xrRender/SH_RT.h"
#include "../xrRenderVK/vkRenderTarget.h" // RenderTargetsVK, RenderScopeVK, FrameLoopVK

BOOL r5_rt_close_scope()
{
	if (!FrameLoopVK.m_frame_valid)
		return FALSE;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return FALSE;
	RenderScopeVK.End(cmd);
	RCache.invalidate_RT();
	return TRUE;
}

void r5_rt_mips(CRT* rt)
{
	if (!rt || !rt->pRT || RenderTargetsVK.MipsOf((VkImageView)rt->pRT) <= 1)
		return;
	if (!r5_rt_close_scope())
		return;
	RenderTargetsVK.GenerateMips(FrameLoopVK.current().cmd, (VkImageView)rt->pRT);
}

// Moved verbatim from r5_bus_passes.cpp's r5_bus_phase.
R5StagedTargets::R5StagedTargets(LPCSTR who_clear, LPCSTR who_restore)
    : m_who_restore(who_restore)
{
	// a scissor a phase left on would cut every pass to a corner of its target; put it back after
	m_scissor_on = RCache.m_scissor_enabled;
	m_scissor = RCache.m_scissor;
	if (m_scissor_on)
		RCache.set_Scissor(nullptr, who_clear);

	// what the phases around this one staged, put back at the end
	for (u32 i = 0; i < 4; ++i)
		m_rt[i] = RCache.get_RT(i);
	m_zb = RCache.get_ZB();
	m_staged = m_zb != nullptr;
	for (u32 i = 0; i < 4; ++i)
		m_staged = m_staged || m_rt[i] != nullptr;
	m_viewport_override = RCache.get_ViewportSizeOverride();
	RCache.reset_ViewportSizeOverride();
}

R5StagedTargets::~R5StagedTargets()
{
	for (u32 i = 0; i < 4; ++i)
		RCache.set_RT(m_rt[i], i);
	RCache.set_ZB(m_zb);
	if (m_touched)
	{
		if (m_staged || FrameLoopVK.FrameOpenPending())
			RCache.set_RT_apply();
		else
			RCache.set_RT_present();
	}
	if (m_viewport_override.x > 0.f && m_viewport_override.y > 0.f)
		RCache.set_ViewportSizeOverride(m_viewport_override.x, m_viewport_override.y);
	if (m_scissor_on)
		RCache.set_Scissor(&m_scissor, m_who_restore);
}

//	The scope open for a full-screen pass that binds `dst` ALONE (stage it with
//	r5_set_single_RT first) and overwrites every pixel of it: DiscardNextOpen
//	(see vkHW.h's safe-use list) when that is provable right now, otherwise
//	the zero clear the pass always took. Either way `who` names the pass for
//	the per-pass table and the validation label - a scope that takes no
//	ClearNextOpen latch would otherwise open unnamed, so the discard arm names
//	it through SetPassName.
//
//	What makes the discard legal is checked here at runtime, not assumed:
//	  - the draw's viewport covers the whole target: the scope extent, or the
//	    reduced-viewport override this pass has in force (`vp_w`/`vp_h` when the
//	    caller is about to arm one, the live RCache override otherwise), which
//	    must equal the target's own extent;
//	  - no scissor is enabled, which would leave the rest of the target out of
//	    the draw;
//	  - `scale_one` is the caller's own ScaleFactor == 1.0f test for the AO/IL/
//	    SSR passes (their coordinate range is pre-divided by the factor).
//	The passes using this draw a vertex-id or full-device quad through a state
//	with blend, depth and stencil off, no depth attachment, the default RGBA
//	write mask, and a pixel body with no discard/clip, and none of them samples
//	the target it writes. Any check failing keeps the clear.
//
//	set_RT_apply opens the scope right here, which consumes the latch; the
//	TakeDiscardNextOpen after it drops a latch the open did not consume (the
//	staged set was already bound and open), so it can never leak onto the next
//	unrelated open.
void r5_open_overwrite(const ref_rt& dst, LPCSTR who, BOOL scale_one,
                      float vp_w, float vp_h)
{
	if (scale_one && FrameLoopVK.m_frame_valid && !!dst && dst->pRT && !RCache.m_scissor_enabled)
	{
		const VkExtent2D e = RenderTargetsVK.ExtentOf((VkImageView)dst->pRT);
		const Fvector2& ov = RCache.get_ViewportSizeOverride();
		if (!(vp_w > 0.f && vp_h > 0.f) && ov.x > 0.f && ov.y > 0.f)
		{
			vp_w = ov.x;
			vp_h = ov.y;
		}
		const BOOL full = (vp_w > 0.f && vp_h > 0.f)
			? (vp_w == float(e.width) && vp_h == float(e.height))
			: TRUE;
		if (full && e.width && e.height)
		{
			RenderScopeVK.SetPassName(who);
			FrameLoopVK.DiscardNextOpen();
			RCache.set_RT_apply();
			(void)FrameLoopVK.TakeDiscardNextOpen();
			return;
		}
	}
	RenderScopeVK.ClearNextOpen(who, 0.f);
}
