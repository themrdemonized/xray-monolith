// Render-target transfer helpers shared by the SSFX modules and the shader bus on R5.
// They carry no dependency on Shader Bus state, so core modules can use them directly.
#pragma once

class CRT;

// Ends the open rendering scope and marks the staged render targets changed, so a transfer
// (copy, clear, mip generation) can be recorded on FrameLoopVK.current().cmd. FALSE when no
// frame is being recorded, then nothing was touched. The caller restores its bindings afterwards.
BOOL r5_rt_close_scope();

// Opens the scope for a full-screen pass that binds `dst` alone (stage it first: set_RT slot 0,
// slots 1..3 and depth null) and overwrites every pixel of it. When the draw provably covers the
// whole target (no scissor, viewport equal to the target extent, `scale_one`) the scope opens
// with LOAD_OP_DONT_CARE; otherwise with a zero clear. `who` names the pass and must be a
// literal or otherwise outlive the frame. The caller still guarantees the pass is opaque, has no
// discard/clip, uses no stencil and does not sample `dst` (`vp_w`/`vp_h`: viewport the caller
// is about to arm, 0 for the live one).
void r5_open_overwrite(const ref_rt& dst, LPCSTR who, BOOL scale_one = TRUE, float vp_w = 0.f, float vp_h = 0.f);

// Two-target form: a pass that binds `dst0` and `dst1` as slots 0 and 1 (slots 2..3 and depth
// null) and writes both in every pixel. Both targets must share one extent, and the discard
// needs the same coverage as above; otherwise both get the zero clear. Same caller guarantees
// as r5_open_overwrite, for both targets.
void r5_open_overwrite_mrt(const ref_rt& dst0, const ref_rt& dst1, LPCSTR who, BOOL scale_one = TRUE, float vp_w = 0.f, float vp_h = 0.f);

// A blit between two targets of one format whose extents differ, the case VK_RenderTargets::CopyColor
// declines. Defined in r5_rendertarget.cpp. Records on FrameLoopVK.current().cmd with no scope open
// (r5_rt_close_scope first); the render-target registry supplies both layouts and gets them back at
// rest. `filter` is VK_FILTER_NEAREST for a target that packs data (rt_Position) and VK_FILTER_LINEAR for
// colour. FALSE when either image is missing or VK_RenderTargets::BlitColor refuses (format mismatch,
// undefined source, depth); then nothing was recorded.
BOOL r5_rt_copy_scaled(const CRT& src, const CRT& dst, VkFilter filter);

// Regenerates the mip chain of a mip-chained target after a write to level 0.
// Closes the scope like r5_rt_close_scope; a no-op for a single-level target.
void r5_rt_mips(CRT* rt);

// Holds what the phases around a render-target user staged and puts it back when it goes out of
// scope: the staged render targets and depth, the scissor and the viewport size override. The
// constructor takes the scissor and the override off, so the user draws into whole targets.
//
// The user stages its own targets through RCache.set_RT / set_ZB and calls mark_touched() on any
// path that stages them or closes the open scope (r5_rt_close_scope, a transfer, a draw into its
// own targets). A user that never touches anything puts back only the scissor and the override:
// the render scope is left as it was and no target is re-applied.
//
// A touched user must put the scope back applied now, not at the next draw: a scope left open on a pass
// target would survive until the next draw, which stages nothing of its own (the UI). A null staging
// reopens nothing (VK_RenderScope::Set with no attachments only closes), so when nothing was staged on
// entry the frame target is restored through set_RT_present, as r5_ui3d_atlas_finish does. A frame that
// has not opened its target yet only needs the pass scope closed: its deferred open still comes with the
// first draw.

class R5StagedTargets
{
public:
	// `who_clear` and `who_restore` name the scissor writes (RCache.set_Scissor's `who`), literals.
	R5StagedTargets(LPCSTR who_clear, LPCSTR who_restore);
	~R5StagedTargets();
	R5StagedTargets(const R5StagedTargets&) = delete;
	R5StagedTargets& operator=(const R5StagedTargets&) = delete;

	void mark_touched() { m_touched = true; }

private:
	ID3DRenderTargetView* m_rt[4];
	ID3DDepthStencilView* m_zb;
	Irect m_scissor;
	CBackend::ViewportOverride m_viewport_override;
	LPCSTR m_who_restore;
	bool m_scissor_on;
	bool m_staged;
	bool m_touched = false;
};
