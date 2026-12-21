// Contract in r5_rt_ops.h.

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
	m_viewport_override = RCache.get_ViewportOverride();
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
	if (m_viewport_override.active())
		RCache.set_ViewportOverride(m_viewport_override);
	if (m_scissor_on)
		RCache.set_Scissor(&m_scissor, m_who_restore);
}

namespace
{
// TRUE when the draw's viewport covers a whole target of extent `e`: `vp_w`/`vp_h` when the caller
// is about to arm one, else the live override, else the scope's own extent (the target's).
bool viewport_covers(const VkExtent2D& e, float vp_w, float vp_h)
{
	if (!e.width || !e.height)
		return false;
	const Fvector2& ov = RCache.get_ViewportSizeOverride();
	if (!(vp_w > 0.f && vp_h > 0.f) && ov.x > 0.f && ov.y > 0.f)
	{
		vp_w = ov.x;
		vp_h = ov.y;
	}
	return (vp_w > 0.f && vp_h > 0.f) ? (vp_w == float(e.width) && vp_h == float(e.height)) : true;
}

// Opens the staged set now with the discard latch armed. The open consumes the latch; the take
// after it drops one the open did not consume (set already bound and open), so it cannot leak
// onto the next unrelated open.
void open_scope_discarding(LPCSTR who)
{
	RenderScopeVK.SetPassName(who);
	FrameLoopVK.DiscardNextOpen();
	RCache.set_RT_apply();
	(void)FrameLoopVK.TakeDiscardNextOpen();
}
} // namespace

//	Contract in r5_rt_ops.h. The discard is taken only when the checks hold at runtime: no scissor,
//	`scale_one`, and a viewport (`vp_w`/`vp_h` if the caller is about to arm one, else the live RCache
//	override, else the scope extent) equal to the target's extent. Otherwise the scope opens with a zero
//	clear. `who` names the pass for the per-pass table and validation label; the discard arm names it through
//	SetPassName because it takes no ClearNextOpen latch.
//
//	set_RT_apply opens the scope here and consumes the discard latch; the Take after it drops a latch the
//	open did not consume (staged set already bound and open), so it cannot leak onto the next open.
void r5_open_overwrite(const ref_rt& dst, LPCSTR who, BOOL scale_one,
                      float vp_w, float vp_h)
{
	if (scale_one && FrameLoopVK.m_frame_valid && !!dst && dst->pRT && !RCache.m_scissor_enabled &&
	    viewport_covers(RenderTargetsVK.ExtentOf((VkImageView)dst->pRT), vp_w, vp_h))
	{
		open_scope_discarding(who);
		return;
	}
	RenderScopeVK.ClearNextOpen(who, 0.f);
}

//	Two-target form: both extents must be equal (they share one renderArea) and covered by the viewport;
//	every other condition is the single target's.

void r5_open_overwrite_mrt(const ref_rt& dst0, const ref_rt& dst1, LPCSTR who, BOOL scale_one,
                          float vp_w, float vp_h)
{
	if (scale_one && FrameLoopVK.m_frame_valid && !!dst0 && dst0->pRT && !!dst1 && dst1->pRT &&
	    !RCache.m_scissor_enabled)
	{
		const VkExtent2D e0 = RenderTargetsVK.ExtentOf((VkImageView)dst0->pRT);
		const VkExtent2D e1 = RenderTargetsVK.ExtentOf((VkImageView)dst1->pRT);
		if (e0.width == e1.width && e0.height == e1.height && viewport_covers(e0, vp_w, vp_h))
		{
			open_scope_discarding(who);
			return;
		}
	}
	RenderScopeVK.ClearNextOpen(who, 0.f);
}
