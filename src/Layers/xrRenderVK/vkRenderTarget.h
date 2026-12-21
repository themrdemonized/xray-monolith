// vkRenderTarget.h : render-target images and the rendering-scope switcher.
//
// Two jobs that live together.
//
// 1. Storage behind CRT. Like textures, a VkImage carries no view and no format record, so the registry
//    keyed by VkImageView (what the ID3DRenderTargetView alias resolves to) owns all three. The PSO key
//    needs FormatOf() because a pipeline bakes its attachment formats.
//
// 2. The scope. On D3D11 u_setrt is four independent OMSetRenderTargets slots; with dynamic rendering an
//    attachment set is a vkCmdBeginRendering scope, so changing targets means ending one scope and
//    beginning another. Layout transitions are illegal inside a scope, which makes the switch the only
//    correct place to move a target between "attachment" and "sampled". X-Ray's phases are "write A, then
//    read A while writing B", so every transition they need falls out of the switch boundary.

#pragma once

#include "vkHW.h"
#include "vkDepthLayoutPlan.h"

using VK_DepthUse = vk_depth::Use;

// One regeneration of a target's mip levels 1.., captured under the
// registry lock so the blits can be recorded without it. image is
// VK_NULL_HANDLE when there is nothing to regenerate.
struct VK_MipChainJob
{
	VkImage image = VK_NULL_HANDLE;
	VkExtent2D extent{};
	u32 levels = 1;
	VkFilter filter = VK_FILTER_NEAREST;
	VkImageLayout prior_layout = VK_IMAGE_LAYOUT_UNDEFINED;
	// The target's Record::read_stages at the time the chain was claimed.
	VkPipelineStageFlags2 read_stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
};

class VK_RenderTargets
{
public:
	// Creates an attachment image + view. `depth` picks depth-stencil usage and layout handling. Every target
	// is also SAMPLED, because X-Ray reads its G-buffer back as textures, except a multisampled one, which is
	// never sampled directly (no sampler2DMS support in this shader layer): what gets read there is the
	// paired single-sample resolve image described on Record below.
	//
	// `samples` defaults to 1x. A larger count is probed, and an unsupported sample/format combination or a
	// failed resolve-image allocation falls back to 1x (logged) rather than returning a target nothing can
	// read.
	//
	// `shadow_map` marks a depth target that is only ever a shadow map: its stencil aspect (present only when
	// the device could not give it a depth-only format) is never read, so VK_RenderScope::Set opens it with
	// DONT_CARE load/store on the stencil plane instead of preserving it. FALSE for every other target;
	// meaningless for a colour one.
	//
	// `mip_levels` > 1 asks for a mip chain (CRT::create's `mips` / the `samples == -1` request,
	// vkSH_RT.cpp). Only a single-sample colour target can carry one; for a depth or multisampled target it
	// is ignored (answered with 1) and it is clamped to the full chain for the extent. The attachment view
	// covers mip 0 alone (a render scope needs levelCount 1); the SAMPLED view covers the whole chain.
	// Barriers and the tracked layout always cover the whole chain, so one Record::layout describes every
	// level. Mips 1.. hold no defined contents until GenerateMips() runs: the target is born "mips dirty" and
	// every later write to mip 0 marks it dirty again.
	VkImageView Create(LPCSTR debug_name, u32 width, u32 height, VkFormat format, BOOL depth, BOOL uav,
	                   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, BOOL shadow_map = FALSE,
	                   u32 mip_levels = 1);

	// Mip levels the target actually has (1 for an unknown view or any target
	// created without a chain).
	u32 MipsOf(VkImageView view) const;

	// TRUE while a mip-chained target's levels 1.. are stale: never generated,
	// or mip 0 written (attachment, compute or CopyColor destination) since.
	// FALSE for a single-mip or unknown view.
	BOOL MipsDirty(VkImageView view) const;

	// Regenerates levels 1.. of a mip-chained colour target from level 0 with
	// vkCmdBlitImage (LINEAR where the format filters linearly, NEAREST
	// otherwise), leaving the whole image in SHADER_READ_ONLY_OPTIMAL and the
	// target no longer dirty. Returns FALSE with nothing recorded and the
	// record untouched when the view is unknown, has no chain, is already
	// clean, has no defined mip 0 (UNDEFINED layout) or the format cannot be
	// blitted. Same legality as CopyColor: illegal inside a rendering scope,
	// and the caller MUST invalidate its staged RT bindings afterwards
	// (RCache.invalidate_RT()).
	BOOL GenerateMips(VkCommandBuffer cmd, VkImageView view);

	// Fills EVERY level of a plain single-sample colour target with `rgba`
	// (vkCmdClearColorImage, whole image) and leaves it in SHADER_READ_ONLY_OPTIMAL
	// with a clean mip chain. The old contents are dead (the barrier leaves UNDEFINED),
	// so it is also the way to give a new target defined contents. FALSE with nothing
	// recorded for an unknown view, a depth, multisampled or layered target. Same
	// legality as CopyColor: illegal inside a rendering scope, and the caller MUST
	// invalidate its staged RT bindings afterwards (RCache.invalidate_RT()).
	BOOL ClearColor(VkCommandBuffer cmd, VkImageView view, const float rgba[4]);

	// A 3D colour-attachment volume: one image reachable both as a layered attachment and as a volume
	// texture. Two views are required: a 2D_ARRAY view cannot back an HLSL Texture3D sample, and a 3D view
	// cannot be a layered attachment.
	//
	// Returns the ATTACHMENT view (2D_ARRAY, one layer per depth slice), which is this target's identity
	// everywhere else in this registry (Destroy, FormatOf, Transition, LayersOf and the render scope all take
	// it, as they take Create's return value). `*out_sample_view` receives the 3D view a Texture3D slot
	// samples through and `*out_image` the image both views alias; this registry owns both, and Destroy frees
	// them: a caller must never destroy either.
	//
	// VK_NULL_HANDLE on any failure, with nothing registered and no GPU object leaked, so a caller that gated
	// its whole resource set on Supports3D first may treat a null as a hard error.
	VkImageView Create3D(LPCSTR debug_name, u32 width, u32 height, u32 depth, VkFormat format,
	                     VkImageView* out_sample_view, VkImage* out_image);

	// Whether this device can back a Create3D volume of this exact shape. 3D plus COLOR_ATTACHMENT is legal
	// but uncommon and its extent limits are lower than the 2D ones, so a caller must ask once per format
	// before creating any of its volumes and abandon the feature as a whole on FALSE: giving up part-way
	// leaves a half-built resource set. `need_blend` additionally demands COLOR_ATTACHMENT_BLEND, for formats
	// the caller's passes blend into.
	BOOL Supports3D(VkFormat format, u32 width, u32 height, u32 depth, BOOL need_blend) const;

	// Whether a plain 2D target of this format can be drawn into, blended into and sampled
	// (COLOR_ATTACHMENT, COLOR_ATTACHMENT_BLEND and SAMPLED_IMAGE in optimal tiling). The 2D
	// Create path does not check blending, so a caller whose passes blend into the target asks
	// this once before creating it: the shader bus object masks write R32_SFLOAT through a blend
	// factor and refuse to turn on when this is FALSE.
	BOOL SupportsColorBlend(VkFormat format) const;

	// Not an immediate vkDestroyImage: moves the record onto a retired list keyed to the timeline value the
	// currently recording frame's own submit will signal, so a target released mid-frame cannot free an image
	// the still-open frame command buffer already referenced. See the .cpp body and CollectGarbage() for the
	// mechanism.
	void Destroy(VkImageView view);

	// VK_FORMAT_UNDEFINED for an unknown view. The swapchain views answer with
	// the swapchain format, so the backbuffer works as a target like any other.
	VkFormat FormatOf(VkImageView view) const;
	// The aspect mask a barrier/view/copy over this target's image must name:
	// DEPTH alone for a depth-only format (shadow maps), DEPTH|STENCIL for a
	// combined one, COLOUR otherwise and for an unknown view.
	VkImageAspectFlags AspectOf(VkImageView view) const;
	VkImage ImageOf(VkImageView view) const;
	//	Companion to FormatOf, for the same reason: a scope's renderArea has to
	//	match the target actually bound rather than whatever the swapchain
	//	happens to be. Answers the swapchain extent for views that are not ours.
	VkExtent2D ExtentOf(VkImageView view) const;

	// The view to sample a target through, given the image a CTexture stored.
	// The texture registry asks this before falling back, because a target's
	// image is registered here and not there - without it every G-buffer read
	// silently resolves to the unbound-slot fallback.
	VkImageView SampledViewOf(VkImage image) const;

	// The view to bind a target through as a STORAGE_IMAGE descriptor: the
	// target's own level-0, single-level view. A storage image descriptor names
	// one mip level, and SampledViewOf answers with the whole chain for a
	// target created with mips. VK_NULL_HANDLE for an image this registry did
	// not create and for a depth target, which can never be a storage image.
	VkImageView StorageViewOf(VkImage image) const;

	// How many layers a target's ATTACHMENT view covers: the depth of a
	// Create3D volume, and 1 for every 2D target and every unknown view.
	// VK_RenderScope::Set clamps its scope layer count against this, because
	// with no viewMask every bound attachment view must cover at least as many
	// layers as the scope asks for (VUID-VkRenderingInfo-viewMask-10859).
	u32 LayersOf(VkImageView view) const;

	// The view type SampledViewOf answers with: VK_IMAGE_VIEW_TYPE_3D for a
	// Create3D volume, VK_IMAGE_VIEW_TYPE_2D for every other target, and
	// VK_IMAGE_VIEW_TYPE_MAX_ENUM for an image this registry did not create.
	// The texture layer needs it to decide whether a bound target satisfies a
	// shader slot's declared dimension without duplicating this registry's
	// bookkeeping (vkTexture.cpp ViewFor).
	VkImageViewType SampledViewTypeOf(VkImage image) const;

	// Opts a depth target into resting between scopes in DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
	// (vkDepthLayoutPlan.h) instead of SHADER_READ_ONLY_OPTIMAL, and makes graphics descriptors that sample
	// it name that layout (GraphicsSampleLayout). One target at a time: the scene depth. Refused (FALSE,
	// logged once) for anything but a single-sample, single-layer, stencil-carrying depth target that is not a
	// shadow map. Moves the image to that layout (one-shot in the upload batch) before publishing it, so a
	// graphics descriptor never names a layout the image is not in. Call it at target creation, before any
	// frame records a use of the image. FALSE (logged) when refused or when the move could not be submitted;
	// the target then keeps its ordinary rest layout.
	BOOL EnableDepthReadRest(VkImageView view);

	// Whether `view` is the target EnableDepthReadRest opted in. Lock-free.
	BOOL DepthReadRest(VkImageView view) const
	{
		return view != VK_NULL_HANDLE && view == m_ro_rest_view.load(std::memory_order_relaxed);
	}

	// The opted-in target's view, VK_NULL_HANDLE when none. Lock-free.
	VkImageView DepthReadRestView() const { return m_ro_rest_view.load(std::memory_order_relaxed); }

	// The layout a graphics descriptor must name for a sampled image: DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
	// for the opted-in depth target, SHADER_READ_ONLY_OPTIMAL for everything else. A pure function of the
	// image, because the descriptor assembly cache does not fingerprint layouts. Compute reads and the
	// upscaler keep SHADER_READ_ONLY_OPTIMAL and move the record there (AppendTransitionForCompute); the
	// opted-in target is only valid to sample from graphics again after Transition(view, FALSE) returns it.
	VkImageLayout GraphicsSampleLayout(VkImage image) const
	{
		return (image != VK_NULL_HANDLE && image == m_ro_rest_image.load(std::memory_order_relaxed))
			? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
			: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	// The layout this registry tracks for an image, UNDEFINED for an unknown one. For the -vkdebug descriptor
	// audit, which compares it with what a descriptor names.
	VkImageLayout TrackedLayoutOf(VkImage image) const;

	// Layout barriers recorded for scene depth targets (every depth target but a shadow map) since the last
	// call with reset == TRUE. The depth-rest census prints it.
	u32 DepthLayoutBarriers(BOOL reset);

	// Moves a target between attachment and shader-read layouts. Illegal inside a rendering scope; the scope
	// switcher below calls it. The barrier always leaves from the layout this registry tracks (UNDEFINED only
	// for an image never used yet), so the driver keeps the image's compression metadata; a pass that
	// overwrites the whole target says so with its attachment load op (CLEAR or DONT_CARE), not with the
	// layout.
	//
	// Records nothing when the target is already in the requested layout, except entering attachment layout:
	// an attachment that stays attached across two rendering instances still needs its store ordered before
	// the next instance's load or test (dynamic rendering has no implicit dependency between instances), so
	// that case records a memory barrier. A view this registry does not own is a swapchain view, whose layout
	// the frame loop drives; entering attachment layout records that barrier for it too, since the view may
	// already have been drawn this frame.
	void Transition(VkCommandBuffer cmd, VkImageView view, BOOL to_attachment);

	// Attachment slots a scope can bind: four colour plus depth. Index 4 is
	// always the depth view in the arrays TransitionScope takes and fills.
	static constexpr u32 k_scope_slots = 5;
	// Most depth targets one VK_RenderScope depth run (ArmDepthRun) can cover.
	static constexpr u32 k_run_max = 4;

	// What VK_RenderScope::Set needs to know about each incoming attachment,
	// read in the same locked lookup that transitions it. Defaults are what an
	// unbound slot (or a view this registry does not own and that is not a
	// swapchain view) answers - the same answers the one-attribute accessors
	// above give.
	struct ScopeAttachment
	{
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkImageView resolve_view = VK_NULL_HANDLE;
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		BOOL shadow_map = FALSE;
		//	The layout the record was left in, which is the one the attachment info must name. For a depth
		//	attachment `depth_read` says it is the read-only-depth one.
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
		BOOL depth_read = FALSE;
	};

	// The whole boundary of one scope switch in one call: one m_guard lock, one registry lookup per view, one
	// vkCmdPipelineBarrier2 carrying every transition (none recorded when every target is already where it
	// needs to be). `to_read[i]` (null = skip) are the outgoing views, moved to the shader-read layout;
	// `to_attach[i]` (null = skip) are the incoming ones, moved to attachment layout, and `out_attach[i]` is
	// filled for each of them. Each barrier keeps exactly the stage/access/layout/range Transition() computes
	// for that image; batching changes only how many vkCmdPipelineBarrier2 calls carry them. Load ops (CLEAR,
	// DONT_CARE) are the caller's: the barriers never leave from UNDEFINED for a tracked image. An incoming
	// attachment that already rests in its attachment layout (it stays attached from the scope before) adds
	// one memory barrier to the same call, see Transition(). Same legality as Transition(): no scope open.
	// `run_attach` (`run_count` <= k_run_max views, default none) are depth targets that several consecutive
	// scopes will each open on and fully CLEAR, with no reader in between: they move to attachment layout
	// inside this call's one barrier, ahead of the incoming slots above, so the scope that later opens on one
	// finds it attached and records no dependency of its own for that first open (nothing has written it
	// since this barrier). The caller owns that every one is opened with a clear over its whole image.
	// `depth_use` is what the incoming depth view (slot 4) is opened for; it only matters for the target
	// EnableDepthReadRest opted in, which takes its read-only layout for Read and the attachment layout for
	// Write. `out_attach[4].depth_read` reports which it got. The caller forces Write for a scope that clears
	// depth.
	void TransitionScope(VkCommandBuffer cmd, const VkImageView to_read[k_scope_slots],
	                     const VkImageView to_attach[k_scope_slots], ScopeAttachment out_attach[k_scope_slots],
	                     const VkImageView* run_attach = nullptr, u32 run_count = 0,
	                     VK_DepthUse depth_use = VK_DepthUse::Write);

	// Graphics-only close: each non-null `to_read[i]` moves to its sampled
	// layout exactly as Transition(view, FALSE) would (no COMPUTE read stage is
	// added), under one m_guard lock and in ONE vkCmdPipelineBarrier2. Same
	// legality as Transition(): no scope open.
	void TransitionToReadBatch(VkCommandBuffer cmd, const VkImageView to_read[k_scope_slots]);

	// Compute dispatch only: each non-null `to_read[i]` is sampled by the compute work that follows, so it is
	// widened with the COMPUTE read stage like AppendTransitionForCompute(view, FALSE), plus an optional
	// TransitionForCompute(compute_write, TRUE), under one m_guard lock and in one vkCmdPipelineBarrier2.
	// `compute_write` null = no write target; the reads stay compute reads either way. Same legality as
	// Transition(): no scope open.
	void TransitionBatch(VkCommandBuffer cmd, const VkImageView to_read[k_scope_slots], VkImage compute_write);

	// Declares extra pipeline stages that sample this target while it rests in SHADER_READ_ONLY_OPTIMAL
	// (FRAGMENT is always covered). Every barrier into the sampled layout then makes the write visible to
	// those stages, and every barrier out of it waits for them, instead of the wide all-consumer set. Sticky:
	// stages are only added. No-op for a null or unknown view. A compute dispatch that samples a target needs
	// no declaration (the compute transition widens the record on demand, see
	// AppendTransitionForComputeLocked); vertex, geometry or tessellation readers do, before their first read.
	void AddReadStages(VkImageView view, VkPipelineStageFlags2 stages);

	// Copies the position colour target and/or the depth target into their
	// snapshot twins with ONE pre barrier, back-to-back copies and ONE post
	// barrier. Each pair (src, dst) is taken only when both views are non-null
	// and registered, single-sample, single-layer, same format and extent, the
	// source has defined contents, and the kind matches (colour pair / depth
	// pair). A pair that fails is skipped. Afterwards a copied source is back in
	// its attachment layout (no round trip through the sampled layout) and a
	// copied destination rests in SHADER_READ_ONLY_OPTIMAL. A depth pair copies
	// every aspect of the format. Returns TRUE iff at least one copy was
	// recorded; `*out_pos_copied` (when given) is TRUE iff the colour pair was.
	// Same legality as CopyColor: no rendering scope open, and the caller MUST
	// invalidate its staged RT bindings afterwards (RCache.invalidate_RT()).
	BOOL SnapshotGbuffer(VkCommandBuffer cmd, VkImageView pos_src, VkImageView pos_dst, VkImageView depth_src,
	                     VkImageView depth_dst, BOOL* out_pos_copied = nullptr);

	// Direct 1:1 colour copy of one target into another (the DX11 CopyResource equivalent): one batched
	// vkCmdPipelineBarrier2 moving src to TRANSFER_SRC_OPTIMAL and dst to TRANSFER_DST_OPTIMAL from their
	// tracked layouts, one vkCmdCopyImage (mip 0, layer 0, full extent), then one batched barrier returning
	// both to SHADER_READ_ONLY_OPTIMAL (both records' tracked layout is updated to match). Returns FALSE with
	// nothing recorded and no record touched when a view is unknown, the two are the same target, either is
	// depth / multisampled / a Create3D volume, the format or extent differs, or src has no defined contents;
	// the caller then falls back to a draw. Illegal inside a rendering scope: the caller must have closed it
	// (RenderScopeVK.End(cmd)) and must invalidate its staged RT bindings afterwards (RCache.invalidate_RT()),
	// because the raw End bypasses RCache and a same-set set_RT_apply would early-out and never reopen a
	// scope.
	BOOL CopyColor(VkCommandBuffer cmd, VkImageView src_view, VkImageView dst_view);

	// CopyColor for two targets of one format whose extents may differ: one vkCmdBlitImage of mip 0
	// scaling the whole source onto the whole destination with `filter`, between the same tracked-layout
	// barriers and with the same rest layout, record updates, refusals (except the extent) and legality
	// as CopyColor. Use VK_FILTER_NEAREST for a target whose texels are packed data rather than colour:
	// interpolating them mixes unrelated values.
	BOOL BlitColor(VkCommandBuffer cmd, VkImageView src_view, VkImageView dst_view, VkFilter filter);

	// What CopyColorToBuffer did.
	enum class BufferCopy : u8
	{
		Recorded,    // the copy is in the command buffer
		Unavailable, // unknown view, or no defined contents yet: nothing recorded, try again later
		Refused      // depth, multisampled, layered or a block outside the image: nothing recorded, will never copy
	};

	// Copies the w x h block at (x, y) of mip 0 of a plain single-sample colour target into the
	// start of `dst` (tightly packed rows, no row padding), for a host readback: ONE barrier from the
	// TRACKED layout to TRANSFER_SRC_OPTIMAL, one vkCmdCopyImageToBuffer, ONE barrier back to the
	// SAME layout the record held (the record is untouched, unlike CopyColor which rests in
	// SHADER_READ_ONLY_OPTIMAL). `dst` needs TRANSFER_DST usage and w * h * texel bytes of room;
	// ordering the buffer write against the host is the caller's. Same legality as CopyColor:
	// illegal inside a rendering scope, and the caller MUST invalidate its staged RT bindings
	// afterwards (r5_rt_close_scope does both).
	BufferCopy CopyColorToBuffer(VkCommandBuffer cmd, VkImageView view, VkBuffer dst, u32 x, u32 y, u32 w, u32 h);

	// Third layout, for a target a compute shader writes as a storage image: GENERAL is the only layout
	// VK_DESCRIPTOR_TYPE_STORAGE_IMAGE accepts, but the graphics draw path (CBackend::PrepareDrawVK,
	// vkDraw.cpp) names SHADER_READ_ONLY_OPTIMAL for every SAMPLED_IMAGE it pushes (bar the scene depth, see
	// GraphicsSampleLayout), so a UAV target must
	// leave GENERAL as soon as the dispatch that wrote it returns, or the next draw that samples it is a
	// layout mismatch. Illegal inside a rendering scope; compute dispatch itself requires none open
	// (vk_submit_dispatch, vkDraw.cpp). No-op for an image this registry did not create (writing == FALSE
	// with no prior GENERAL transition, or an image outside m_by_image).
	void TransitionForCompute(VkCommandBuffer cmd, VkImage image, BOOL writing);
	// Non-recording twin of TransitionForCompute for batching: writes the
	// barriers into `out` (room for 2: the MSAA resolve case) instead of
	// recording them, advances the tracked layout exactly as the recording
	// form does, and returns how many were written - 0 for a null or foreign
	// image or one already at the target layout. TransitionForCompute is a
	// thin wrapper over this, so the two cannot disagree. The caller must
	// record `out` before any later command depends on the new layout.
	u32 AppendTransitionForCompute(VkImage image, BOOL writing, VkImageMemoryBarrier2* out);

	void DestroyAll();

	// Frees retired targets whose last-use frame the timeline has passed. Called once per frame from where
	// TexturesVK.CollectGarbage() runs (CRenderDeviceRenderR5::Begin, right after vk_frame_begin), for the
	// same reason: a queued or still-recording frame may reference a target Destroy() retired. force=TRUE
	// (level unload, right after an explicit vkDeviceWaitIdle) frees unconditionally.
	void CollectGarbage(BOOL force = FALSE);

	// Memory attribution: retired bytes are captured from VMA at creation and carried with the deferred
	// record, so no close-time VMA walk is needed. Census under m_guard; live and retired bytes overlap VMA
	// heap usage, so callers must not add them to VmaBudget pressure.
	void Stats(u32& live, u64& live_bytes, u32& retired, u64& retired_bytes) const;

	// Retirement snapshot for the reset-memory record. Same population and
	// single m_guard scope as Stats() above - live sums alloc_bytes+
	// resolve_alloc_bytes over m_records. retire_min/retire_max are the
	// smallest/largest Retired::timeline_value this call observed - the
	// timeline value each retiree becomes safe to free at, not a byte
	// size. Both are 0 when retired_count == 0; a caller MUST check
	// retired_count before treating 0 as a real timeline value.
	struct MemorySnapshot
	{
		u32 live_count = 0;
		u32 retired_count = 0;
		u64 live_bytes = 0;
		u64 retired_bytes = 0;
		u64 retire_min = 0;
		u64 retire_max = 0;
	};
	MemorySnapshot SnapshotMemory() const;

private:
	// The shared body of CopyColor (scaled FALSE, same extent required) and BlitColor.
	BOOL TransferColor(VkCommandBuffer cmd, VkImageView src_view, VkImageView dst_view, BOOL scaled, VkFilter filter);

	struct Record
	{
		VkImage image = VK_NULL_HANDLE;
		//	Equals view for a 2D colour target; a Create3D volume gets a 3D view of the same image (its attachment
		//	view is 2D_ARRAY). A depth target gets a second, DEPTH-only view, because the attachment view's
		//	DEPTH|STENCIL aspect is illegal in a sampler descriptor. A multisampled target gets whatever view on
		//	resolve_image below is legal to sample: resolve_view itself for colour, a depth-only view on
		//	resolve_image for depth (the same DEPTH|STENCIL restriction).
		VkImageView sampled_view = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		u64 alloc_bytes = 0;
		VkImageView view = VK_NULL_HANDLE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		u32 width = 0, height = 0;
		BOOL depth = FALSE;
		//	Create()'s shadow_map argument; see there.
		BOOL shadow_map = FALSE;
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
		//	Stages that sample this target while it rests in SHADER_READ_ONLY_OPTIMAL:
		//	the destination of every barrier into that layout and the source of every
		//	one out of it. Grown only through AddReadStages and the compute
		//	transition; fragment is what the draw path samples from by default.
		VkPipelineStageFlags2 read_stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		//	TRUE from the barrier that moved this record to attachment layout for
		//	a depth run (TransitionScope's run_attach) until the first scope that
		//	opens on it: nothing has been written to the image since that
		//	barrier, so that open needs no write-to-write dependency.
		BOOL attach_unwritten = FALSE;
		//	EnableDepthReadRest opted this depth target in: it rests in DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
		//	between scopes (vkDepthLayoutPlan.h).
		BOOL ro_rest = FALSE;

		//	Mip chain (Create()'s mip_levels). `mips` is the image's level count: 1 for every target without a
		//	chain, every Create3D volume and every resolve/multisample image. `layout` above is one value for the
		//	whole chain: barriers always span all `mips` levels. `mips_dirty` is only TRUE when mips > 1 (see
		//	MipsDirty). `can_blit` / `blit_linear` are the format's optimal-tiling BLIT_SRC+BLIT_DST support and
		//	whether it also filters linearly, probed once at creation for GenerateMips.
		u32 mips = 1;
		BOOL mips_dirty = FALSE;
		BOOL can_blit = FALSE;
		BOOL blit_linear = FALSE;

		//	Create3D only. `layers` is the volume's depth, which is the layerCount its 2D_ARRAY attachment view
		//	covers, and `sampled_view_type` is VK_IMAGE_VIEW_TYPE_3D because `sampled_view` is then a different
		//	view of the same image rather than an aspect variation of the attachment one. A 2D target keeps the
		//	defaults.
		u32 layers = 1;
		VkImageViewType sampled_view_type = VK_IMAGE_VIEW_TYPE_2D;

		//	MSAA. A target created at the default 1x has samples == 1 and resolve_image == VK_NULL_HANDLE;
		//	Create() populates the rest only for a larger count. Then `image` is the multisample attachment image
		//	and `resolve_image` the paired single-sample image vkCmdEndRendering resolves into
		//	(VkRenderingAttachmentInfo::resolveImageView); it is what every other query (SampledViewOf; format and
		//	extent are identical) answers with once it exists.
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		VkImage resolve_image = VK_NULL_HANDLE;
		//	Full-aspect attachment view on resolve_image - same role as
		//	`view` above, one level down. What resolveImageView binds.
		VkImageView resolve_view = VK_NULL_HANDLE;
		VmaAllocation resolve_alloc = VK_NULL_HANDLE;
		u64 resolve_alloc_bytes = 0;
		VkImageLayout resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
	};

	// What Destroy() needs to free later, captured from a Record before that Record is erased: the record
	// cannot survive in m_records/m_by_image (every query, SampledViewOf included, must stop seeing a
	// destroyed target immediately), but the GPU objects must outlive the currently recording frame.
	struct Retired
	{
		VkImage image = VK_NULL_HANDLE;
		VkImageView sampled_view = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		u64 alloc_bytes = 0;
		VkImage resolve_image = VK_NULL_HANDLE;
		VkImageView resolve_view = VK_NULL_HANDLE;
		VmaAllocation resolve_alloc = VK_NULL_HANDLE;
		u64 resolve_alloc_bytes = 0;
		u64 timeline_value = 0; // safe to free once the timeline reaches this
		// ...and the upload timeline reaches this: the target's asynchronous
		// initial transition (InitialTransition, no host wait) was submitted
		// at or before it.
		u64 upload_value = 0;
	};

	// Issues vkDestroyImageView/vmaDestroyImage for one retired entry; CollectGarbage() and DestroyAll() both
	// come here, so the free logic exists once.
	static void FreeRetired(Retired& r);

	// Claims a stale mip chain for regeneration: marks the target clean and
	// resting in SHADER_READ_ONLY_OPTIMAL, which is where the recorded blits
	// leave it. Returns an empty job when GenerateMips has nothing to do.
	VK_MipChainJob TakeDirtyMipChain(VkImageView view);

	// Which attachment kinds a scope open keeps attached from the scope before
	// it, so no layout barrier orders the earlier store against the next
	// load/test. Filled by AppendTransition, consumed by RecordDependency.
	struct Retained
	{
		bool colour = false;
		bool depth = false;
	};

	// Appends this record's attachment<->shader-read barriers to `out` (0, 1,
	// or 2 for an MSAA target entering attachment layout: the multisample
	// image and its resolve companion) and advances the record's tracked
	// layouts to match. Caller holds m_guard and records the barriers.
	// `kept`, when given with to_attachment, is set for the record's kind if it
	// already rests in attachment layout (either image of an MSAA pair).
	// `use` and `compute` only matter for a depth record with ro_rest: `use` picks the attachment layout
	// (read-only depth or writable), and a non-attachment move goes to the graphics sampling layout, or to
	// SHADER_READ_ONLY_OPTIMAL when `compute` is set.
	static u32 AppendTransition(Record& rec, BOOL to_attachment, VkImageMemoryBarrier2* out,
	                            Retained* kept = nullptr, VK_DepthUse use = VK_DepthUse::Write,
	                            BOOL compute = FALSE);

	// Moves a target a compute shader is about to sample into its sampled
	// layout. Widens the record's read stages with COMPUTE first; when the
	// target already rests in SHADER_READ_ONLY_OPTIMAL from a barrier that did
	// not cover compute, records one same-layout barrier from every earlier
	// writer to COMPUTE so a compute reader can never race a write the earlier
	// barrier did not reach. Writes at most one barrier to `out`; the caller
	// holds m_guard.
	static u32 AppendComputeRead(Record& rec, VkImageMemoryBarrier2* out);

	// The body of AppendTransitionForCompute for a caller already holding m_guard.
	u32 AppendTransitionForComputeLocked(VkImage image, BOOL writing, VkImageMemoryBarrier2* out);

	// Records `images` plus, for each kind in `kept`, the attachment-write to
	// attachment-read/write memory barrier that kind needs between two
	// rendering instances, all in one vkCmdPipelineBarrier2. Nothing when both
	// are empty.
	static void RecordDependency(VkCommandBuffer cmd, const VkImageMemoryBarrier2* images, u32 count,
	                             const Retained& kept);

	// Puts a freshly created target into the shader-read resting layout, so it is legal to sample before any
	// phase has rendered into it. Takes image/format/layout explicitly rather than a Record so Create() can
	// point it at either `image` (the plain 1x path) or `resolve_image` (the MSAA path); the multisample image
	// itself is never sampled and never comes here (see Transition() in the .cpp for the same split).
	//
	// `zero_first` additionally clears the image to (0,0,0,0) in the same one-shot submit. Create3D needs it:
	// a volume is sampled by passes that run before the pass filling it, and D3D's 3D render targets start
	// cleared, so undefined contents there are visible garbage rather than the fixed boundary condition a
	// solver reads. A 2D target does not ask: its contents are undefined at creation.
	//
	// `mips` is the image's level count; the barrier and the optional clear cover every level, so the whole
	// chain starts in the resting layout.
	static void InitialTransition(VkImage image, VkFormat format, VkImageLayout& out_layout,
	                             BOOL zero_first = FALSE, u32 mips = 1);

	xr_unordered_map<VkImageView, Record> m_records;
	xr_unordered_map<VkImage, VkImageView> m_by_image;
	xr_vector<Retired> m_retired;
	mutable xrCriticalSection m_guard;

	//	The one depth target EnableDepthReadRest opted in, as view and image. Written under m_guard on the
	//	render thread; read lock-free by the scope switch and the descriptor assembly.
	std::atomic<VkImageView> m_ro_rest_view{VK_NULL_HANDLE};
	std::atomic<VkImage> m_ro_rest_image{VK_NULL_HANDLE};

	//	Teardown-ordering wait latch. R4's CRender::destroy() (r4.cpp) xr_delete()s Target with no explicit
	//	wait, and R5's CRender::destroy() (r5.cpp) keeps that exact order: the ordering contract is "release in
	//	this textual sequence, nothing more". D3D9's Release() only decrements a COM refcount and the driver
	//	defers the GPU free until no submitted work touches the resource; vkDestroyImage has no such deferral
	//	(VUID-vkDestroyImage-image-01000 fires when a destroy races a still-in-flight command buffer).
	//	CRenderTarget::~CRenderTarget() runs Destroy() while CRender::destroy() unwinds, before
	//	CRenderDeviceRenderR5::OnDeviceDestroy's own vkDeviceWaitIdle, so that wait is too late for this call
	//	chain. Reordering the engine-level destroy would itself diverge from R4, so the wait is reproduced here.
	//
	//	Destroy() issues no immediate vkDestroyImage, so the latch does not gate a Destroy() racing a
	//	still-recording frame; retirement covers that. The latch covers the teardown-ordering race against
	//	submitted queue work, which the timeline semaphore alone does not cover for a target created and
	//	destroyed in the same run without a full frame (nothing bumped the timeline for it to wait on).
	//	CollectGarbage(force=TRUE) and DestroyAll() check it, latched: the first of either since the last
	//	Create() blocks for the device to go idle, every later one in the same teardown batch is a free no-op.
	bool m_idle_pending = true;
};

extern VK_RenderTargets RenderTargetsVK;

// ---------------------------------------------------------------------------
// The one open rendering scope. The frame loop's pending frame-target scope opens on the first draw that
// has no scope (FrameLoopVK.OpenPendingFrameScope); u_setrt replaces it and EndFrame closes whatever is
// current.
// ---------------------------------------------------------------------------
class VK_RenderScope
{
public:
	// Ends the open scope (if any), transitions the outgoing targets to shader-read and the incoming ones to
	// attachment, then opens the new scope. Passing all-null closes the scope and leaves none open.
	// `layers` is how many layers of the bound attachments this scope renders into: the depth of a Create3D
	// volume whose slices a geometry shader routes with SV_RenderTargetArrayIndex, 1 for every 2D target. It
	// is clamped to what the bound views cover (VUID-VkRenderingInfo-viewMask-10859) and is part of the
	// same-attachment-set early-out, so changing only the layer count still restarts the scope.
	// `zb_use` is what the scene depth is wanted for; Read takes effect only for the target
	// VK_RenderTargets::EnableDepthReadRest opted in (see vkDepthLayoutPlan.h), only when no depth clear is
	// armed, and not after UpgradeDepthToWrite denied this view for the frame. A change of the effective use
	// restarts the scope, like any other change of the attachment set.
	void Set(VkCommandBuffer cmd, VkImageView const rt[4], VkImageView zb, u32 width, u32 height,
	         u32 layers = 1, VK_DepthUse zb_use = VK_DepthUse::Write);

	// Read-only depth rest, latched once at render-target creation: 0 off, 1 on, 2 audit (declarations
	// resolve to Write; draws that would have forced an upgrade are counted per pass).
	void SetDepthRoMode(int mode) { m_ro_mode = mode; }

	// TRUE while the open scope binds its depth read-only: a draw there that writes depth must first call
	// UpgradeDepthToWrite, and EmitDynamicState masks the write when that refuses.
	BOOL DepthReadOnly() const { return m_open && m_zb_read; }

	// TRUE while a draw's depth write needs handling: the open scope is read-only, or (audit mode) it
	// would have been.
	BOOL DepthWriteWatch() const { return m_open && (m_zb_read || m_zb_audit_read); }

	// A draw in a scope DepthWriteWatch() reported is about to write depth. Read-only scope: reopens it
	// writable (UpgradeDepthToWrite). Audit mode: counts the pass once per scope open and logs every distinct
	// shader that writes depth, and records nothing.
	// `shader` names the draw for the log. FALSE when the scope could not be upgraded and the write must be
	// masked.
	BOOL OnDepthWriteDraw(VkCommandBuffer cmd, LPCSTR shader);

	// Reopens the open read-only scope on the same attachments with depth writable, every attachment loaded,
	// and denies read-only depth on that view for the rest of the frame (later Read requests resolve to Write,
	// so a wrong declaration costs one reopen per frame, not one per scope). Pass names and the scope label
	// carry over. FALSE (nothing recorded) when no read-only scope is open or a clear is armed.
	BOOL UpgradeDepthToWrite(VkCommandBuffer cmd, LPCSTR shader);

	// The frame's default single-attachment scope: either the acquired swapchain image (presentation mode) or
	// the registered offscreen final-frame target (VK_FrameLoop's suppressed mode). Both go through the same
	// path rather than a WSI branch per consumer, since VK_RenderTargets::FormatOf()/ExtentOf() fall back
	// correctly for an unregistered (swapchain) view and Transition() then records only the attachment-reuse
	// barrier. It goes through here rather than a bare vkCmdBeginRendering in the frame loop so a later
	// u_setrt can End() it: two owners of the scope would nest, which is invalid.
	void SetFrameTarget(VkCommandBuffer cmd, VkImageView view, VkExtent2D extent,
	                    float r, float g, float b, BOOL clear = TRUE);

	void End(VkCommandBuffer cmd);

	// A depth run: several depth-only scopes opened back to back, each on its own target and each opened with
	// a CLEAR over the whole image, with no reader of any of those targets until the run is over (the sun
	// cascades). ArmDepthRun names the targets (`count` <= VK_RenderTargets::k_run_max). The next real scope
	// open moves all of them to attachment layout in the same barrier as its own transitions; from then on a
	// scope switch away from one of them records no outgoing transition, so the targets rest in attachment
	// layout between their scopes. FinishDepthRun ends the open scope and moves every run target still
	// attached to shader-read in one barrier (whether or not a scope opened it); the caller must
	// RCache.invalidate_RT() afterwards, since the raw End bypasses RCache (see CopyColor). No run is active
	// before ArmDepthRun or after FinishDepthRun, so everything outside the pair sees the usual per-switch
	// transitions. The caller guarantees no draw between the two samples a run target, and that every target
	// is cleared in full by the first scope that opens it.
	void ArmDepthRun(const VkImageView* views, u32 count);
	void FinishDepthRun(VkCommandBuffer cmd);

	// Makes the next Set open its COLOUR attachments with a clear load op instead of LOAD. One-shot: the
	// scene phase asks for it once a frame, and a scope switch inside that phase must not wipe what the phase
	// already drew. The colour is normally black; a non-zero one is a diagnostic, so "the pass wrote nothing"
	// can be told from "the pass wrote black". Depth is not cleared by this; ask for that explicitly below,
	// since a shared flag would make a phase wanting a colour clear silently discard the depth buffer.
	// `who` names the call site arming the latch: m_clear_armed_by and the dropped-latch report need it, and
	// a caller that omits it fails to compile instead of mis-attributing a leaked clear. Every caller passes
	// a short literal describing its phase, e.g. "scene begin".
	//
	// A latch belongs to the next scope open that binds something, in the frame it was armed: the arm cannot
	// name its views, because callers stage the targets either before or after arming. One that never opens
	// (the pass drew nothing, or the next Set binds nothing) is dropped rather than left to clear an
	// unrelated target later (see Set()).
	void ClearNextOpen(LPCSTR who, float v = 0.f)
	{
		//	A second arm over a still-unconsumed one replaces the first arm's
		//	colour and its intended consumer. A per-slot mask armed earlier is replaced too: the open prefers
		//	the mask, so leaving it would silently override this uniform clear.
		if (m_clear_next || m_use_color_mask)
			NoteDroppedClear(who, "re-armed before it opened");
		m_use_color_mask = FALSE;
		m_color_clear_mask = 0;
		m_clear_next = TRUE;
		NoteArmed(who);
		m_clear_value[0] = m_clear_value[1] = m_clear_value[2] = m_clear_value[3] = v;
	}

	//	Per-channel form: R4's distortion-mask clear is {127/255, 127/255, 0, 127/255}; blue must be 0 or the
	//	haze term in combine_2 (mask.z) lerps the whole frame toward bloom, which the broadcast overload cannot
	//	express.
	void ClearNextOpen(LPCSTR who, float r, float g, float b, float a)
	{
		if (m_clear_next || m_use_color_mask)
			NoteDroppedClear(who, "re-armed before it opened");
		m_use_color_mask = FALSE;
		m_color_clear_mask = 0;
		m_clear_next = TRUE;
		NoteArmed(who);
		m_clear_value[0] = r;
		m_clear_value[1] = g;
		m_clear_value[2] = b;
		m_clear_value[3] = a;
	}

	// Per-slot colour clear override for the next Set(), for a caller whose single scope open must CLEAR some
	// colour slots and LOAD others (the uniform latch above cannot express that split). Depth is untouched;
	// ClearDepthNextOpen governs it separately. One-shot like ClearNextOpen, consumed (or dropped) by the
	// next Set(). Like every armed clear (see HasArmedClear) it forces that Set() past the same-attachment
	// early-out. `mask` bit i set = slot i clears to (0,0,0,0) if bound; clear bit = LOAD.
	void ClearColorSlotsNextOpen(LPCSTR who, u32 mask)
	{
		if (m_clear_next || m_use_color_mask)
			NoteDroppedClear(who, "re-armed before it opened");
		m_use_color_mask = TRUE;
		m_color_clear_mask = mask;
		NoteArmed(who);
		m_clear_value[0] = m_clear_value[1] = m_clear_value[2] = m_clear_value[3] = 0.f;
	}

	// Depth-only counterpart, for a phase that genuinely wants the depth buffer
	// reset at scope open. Separate because the overwhelming majority of phases
	// want their colour target cleared and the scene depth left alone.
	// `value` is the depth the next open clears to; 1.0 (the default) is what every phase wants but
	// the shader bus hidden-object depth, which starts at 0 ("the near plane elsewhere"). One-shot,
	// consumed and reset to 1.0 with the clear itself.
	void ClearDepthNextOpen(LPCSTR who, float value = 1.f)
	{
		m_clear_depth_next = TRUE;
		m_clear_depth_value = value;
		NoteArmed(who);
	}

	//	True while any clear (uniform colour, depth, or per-slot mask) is armed
	//	and not yet consumed by an open. CBackend::ApplyRTandZB reads it: a clear
	//	is a load op, so rebinding the set that is already open must still reach
	//	Set() for the clear to land on the target the caller named.
	BOOL HasArmedClear() const { return m_clear_next || m_clear_depth_next || m_use_color_mask; }

	BOOL IsOpen() const { return m_open; }

	//	Debug accounting: how many times a COLOUR clear has been consumed by a scope open, and which view took
	//	the last one. A clear is armed by name but consumed by whichever scope opens next, so "who armed it"
	//	and "who received it" can differ; that mismatch is the shape of every latch bug seen here, and counting
	//	the consumption is the only way to observe it from outside.
	u32 ColorClearOpens() const { return m_color_clear_opens; }
	VkImageView LastColorClearView() const { return m_last_color_clear_view; }

	//	Which view slot i is currently rendering into. A draw goes wherever the scope is bound when it opens,
	//	not necessarily what the caller last staged, so only this answers "did the draw land in the target the
	//	caller meant".
	VkImageView ColorView(u32 i) const { return (i < 4) ? m_rt[i] : VK_NULL_HANDLE; }

	// What the PSO key needs: the formats the current scope was begun with.
	u32 ColorCount() const { return m_color_count; }
	VkFormat ColorFormat(u32 i) const { return (i < 4) ? m_color_formats[i] : VK_FORMAT_UNDEFINED; }
	VkFormat DepthFormat() const { return m_depth_format; }
	// The open (or last open) scope's depth attachment view, VK_NULL_HANDLE for none.
	VkImageView DepthView() const { return m_zb; }
	// Depth/stencil clear provenance for the debug occlusion flip report (CRender::occq_apply_harvest):
	// whether the current scope opened with a CLEAR depth load op (stencil shares the depth attachment's load
	// op, except for a shadow map), and the last scope open that cleared depth: the engine frame, the opens
	// counter (Opens() - LastDepthClearOpens() = scope opens since, all of which LOADed), the view cleared,
	// and ClearArmedBy() as it stood then (a later ClearNextOpen can have renamed the armer, so read it as
	// "who armed last", not proof of who armed depth). Plain stores at scope open; nothing reads them in a
	// normal run.
	BOOL OpenedWithDepthClear() const { return m_open_depth_clear; }
	u32 LastDepthClearFrame() const { return m_last_depth_clear_frame; }
	u32 LastDepthClearOpens() const { return m_last_depth_clear_opens; }
	VkImageView LastDepthClearView() const { return m_last_depth_clear_view; }
	LPCSTR LastDepthClearWho() const { return m_last_depth_clear_who; }
	// TRUE when the scope's depth attachment carries a stencil plane that holds
	// defined contents: false for none, for depth-only formats such as a
	// D32_SFLOAT shadow map, and for a shadow map on the D32_SFLOAT_S8_UINT
	// fallback, whose stencil opens DONT_CARE and must never be tested.
	BOOL DepthHasStencil() const;
	VkExtent2D Extent() const { return m_extent; }

	// The sample count every attachment in the current scope carries (Vulkan requires it uniform within a
	// scope, so the first bound attachment's count speaks for all), read from the registry (TransitionScope's
	// ScopeAttachment::samples) at Set() time. vkDraw.cpp bakes it into VK_PipelineKey::samples so a
	// pipeline's rasterizationSamples matches what it renders into. VK_SAMPLE_COUNT_1_BIT for every scope
	// today.
	VkSampleCountFlagBits Samples() const { return m_samples; }

	// Forgets the open scope without recording anything, for the frame loop around a device wait-idle and
	// command buffer teardown (RecreateSwapchainBracket). m_label_open is dropped here, not closed, which is
	// why this takes no VkCommandBuffer: the caller then tears down every frame slot's command buffer, and
	// the only route back to a submit is VK_FrameLoop::BeginFrame, whose first act is vkResetCommandPool, so
	// the vkCmdBeginDebugUtilsLabelEXT this flag stands for is discarded and never submitted. Recording the
	// matching end into the fresh buffer would be an end with no begin
	// (VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01912). The external label stack is dropped for the same
	// reason: those labels were recorded into buffers that no longer exist.
	void Invalidate()
	{
		m_open = FALSE;
		m_zb_read = FALSE;
		m_zb_audit_read = FALSE;
		m_ro_denied_view = VK_NULL_HANDLE;
		++m_generation;
		m_label_open = FALSE;
		m_run_count = 0;
		m_run_pending = FALSE;
		m_ext_count = 0;
		m_ext_overflow = 0;
	}

	// A caller-owned debug label region (RENDER_SCOPE) that must stay open across scope opens and closes.
	// Vulkan forbids a label begun outside a rendering scope from ending inside it and vice versa
	// (VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01914), so while the label is live this class ends it
	// right before every vkCmdBeginRendering and vkCmdEndRendering and begins it again on the far side. The
	// result is one region per scope, shown by RenderDoc as a collapsible group on both sides of every pass
	// boundary.
	//
	// Push and Pop must pair LIFO. Push is a no-op for the GPU when markers or VK_EXT_debug_utils are
	// unavailable or `cmd` is null, but still takes a stack slot so Pop stays symmetric. A label must end on
	// the buffer it began on: Pop on another buffer (the frame ended inside the region) only discards the
	// slot.
	void PushExternalLabel(VkCommandBuffer cmd, LPCSTR name);
	void PopExternalLabel(VkCommandBuffer cmd);
	// External labels open right now, overflowed pushes included. A frame may be split into another command
	// buffer (VK_FrameLoop::SubmitPart) only while this is 0: a label must end on the buffer it began on.
	u32 ExternalLabelDepth() const { return m_ext_count + m_ext_overflow; }

	// Frame end, after the last End: closes every external label still open on `cmd` and empties the stack, so
	// a RENDER_SCOPE that was never popped cannot leak into the next frame's command buffer.
	void EndFrame(VkCommandBuffer cmd);

	// Bumped every time a scope opens or closes. The draw path's dynamic-state inputs (R5_DynInputs,
	// vkDraw.cpp) carry it, so a scope switch made anywhere (including the End+SetFrameTarget pair the render
	// target drives for the PDA) re-records the dynamic state on the next draw. The draw memo itself survives
	// a scope change; only a new command buffer drops it.
	u32 Generation() const { return m_generation; }

	// Total scope opens this run - bumped at both
	// vkCmdBeginRendering sites (Set and SetFrameTarget). Never reset.
	u32 Opens() const { return m_opens; }

	// Which phase last armed ClearNextOpen/ClearDepthNextOpen - the "who" a
	// dropped-latch report attributes to, and the fallback pass
	// name for the per-pass ring/CPU accounting below when a phase never
	// calls SetPassName directly.
	LPCSTR ClearArmedBy() const { return m_clear_armed_by; }

	// Names the pass about to open a scope, for the per-pass ring-bytes/
	// CPU-time table below. Optional: most call sites already pass a name to
	// ClearNextOpen/ClearDepthNextOpen, so End() falls back to
	// m_clear_armed_by when a pass never calls this.
	void SetPassName(LPCSTR name) { m_pass_name = name; }

	// The identity of the pass currently running, for draw/dispatch-time diagnostics that attribute a fault
	// to one. m_pass_name is live whenever non-null: End() nulls it at every scope close, so a non-null value
	// outside a scope can only have been set by the phase now running. m_clear_armed_by is not (nothing
	// clears it), so it may only speak for a scope that is open, where it is the same fallback the per-pass
	// cost table interns. Outside an open scope it is last frame's leftover, and a compute dispatch reaches
	// this having just closed the graphics scope it interrupted (vk_submit_dispatch), so honouring it there
	// would label every compute fault with the wrong pass. Null means "no live identity".
	LPCSTR PassName() const { return m_pass_name ? m_pass_name : (m_open ? m_clear_armed_by : nullptr); }

private:
	// Opens the debug-utils label region (and the -gpu_breadcrumbs marker) for
	// the scope just begun, named by SetPassName's override or else the
	// clear-armer's name. No name, no region.
	void BeginPassLabel(VkCommandBuffer cmd);

	// Ends every external label open on `cmd`, innermost first / begins them
	// again outermost first. Called around vkCmdBeginRendering and
	// vkCmdEndRendering, the only two places the inside/outside state flips.
	void SuspendExternalLabels(VkCommandBuffer cmd);
	void ResumeExternalLabels(VkCommandBuffer cmd);

	static constexpr u32 k_external_labels = 16;
	struct ExternalLabel
	{
		char name[64];
		// Buffer the label is recorded on; null for a slot that never
		// reached the GPU, which makes every Suspend/Resume/Pop skip it.
		VkCommandBuffer cmd;
		// TRUE exactly while the label is begun on `cmd` and not yet ended.
		BOOL open;
	};
	ExternalLabel m_ext[k_external_labels] = {};
	u32 m_ext_count = 0;
	// Pushes past the capacity: counted so their Pops unwind without
	// touching the slots below.
	u32 m_ext_overflow = 0;

	VkImageView m_rt[4] = {};
	VkImageView m_zb = VK_NULL_HANDLE;
	//	The open scope's depth is bound in the read-only layout (the effective use), and, in audit mode, whether
	//	it would have been. Reset by every Set and by SetFrameTarget.
	BOOL m_zb_read = FALSE;
	BOOL m_zb_audit_read = FALSE;
	int m_ro_mode = 0;
	//	The view UpgradeDepthToWrite denied read-only depth, and the frame it holds for.
	VkImageView m_ro_denied_view = VK_NULL_HANDLE;
	u32 m_ro_denied_frame = 0;
	//	Pass name the reopen inside UpgradeDepthToWrite hands to BeginPassLabel, which End() just cleared.
	LPCSTR m_reopen_name = nullptr;
	//	TRUE while that reopen runs inside Set(): it is not a scope open a DiscardNextOpen latch was armed for.
	BOOL m_reopening = FALSE;
	//	Audit mode: the open scope's would-be upgrade is already in the census (counted once per open).
	BOOL m_audit_counted = FALSE;
	//	-vkdebug census of the read-only depth rest.
	//	Counts keyed by "pass/shader" labels: a copy, because a shader name does not outlive its shader.
	static constexpr u32 k_ro_pass_slots = 32;
	struct RoPassCount
	{
		char name[64];
		u32 count;
	};
	RoPassCount m_ro_audit[k_ro_pass_slots] = {};
	RoPassCount m_ro_logged[k_ro_pass_slots] = {};
	static u32* RoSlot(RoPassCount* table, const char* label);
	u32 m_ro_read_opens = 0;
	u32 m_ro_write_opens = 0;
	u32 m_ro_upgrades = 0;
	u32 m_ro_census_frame = 0;
	// Prints the census line, at most every few seconds, and starts the next window.
	void NoteDepthRoCensus();
	// -vkdebug: names the first draw of each pass that writes depth in a scope declared read-only.
	void LogDepthRoWrite(LPCSTR shader, BOOL audit);
	//	ArmDepthRun's targets; m_run_pending until the open that transitions them.
	VkImageView m_run[VK_RenderTargets::k_run_max] = {};
	u32 m_run_count = 0;
	BOOL m_run_pending = FALSE;
	VkFormat m_color_formats[4] = {};
	VkFormat m_depth_format = VK_FORMAT_UNDEFINED;
	//	TRUE while the open scope's depth target is a shadow map: its stencil
	//	plane (present only on the D32_SFLOAT_S8_UINT fallback) opens
	//	DONT_CARE, so nothing may stencil-test against it - see DepthHasStencil.
	BOOL m_depth_shadow_map = FALSE;
	VkSampleCountFlagBits m_samples = VK_SAMPLE_COUNT_1_BIT;
	u32 m_color_count = 0;
	VkExtent2D m_extent{};
	//	The layer count the currently open scope was begun with, after Set's
	//	clamp - part of the same-attachment-set identity, so a caller that
	//	rebinds the same targets with a different layer count still gets a
	//	scope restart. 1 for every scope a 2D-only pass opens.
	u32 m_layers = 1;
	BOOL m_open = FALSE;
	// TRUE exactly while a vkCmdBeginDebugUtilsLabelEXT region recorded at
	// this scope's open is still unclosed. Separate from m_open because the
	// region only exists when VK_EXT_debug_utils resolved, and because its
	// close must never be re-gated on availability - an unbalanced region is
	// a validation error of its own.
	BOOL m_label_open = FALSE;
	BOOL m_clear_next = FALSE;
	u32 m_color_clear_opens = 0;
	VkImageView m_last_color_clear_view = VK_NULL_HANDLE;
	BOOL m_clear_depth_next = FALSE;
	float m_clear_depth_value = 1.f;
	BOOL m_open_depth_clear = FALSE;
	u32 m_last_depth_clear_frame = 0;
	u32 m_last_depth_clear_opens = 0;
	VkImageView m_last_depth_clear_view = VK_NULL_HANDLE;
	LPCSTR m_last_depth_clear_who = nullptr;
	BOOL m_use_color_mask = FALSE;
	u32 m_color_clear_mask = 0;
	u32 m_generation = 0;
	float m_clear_value[4] = {};

	u32 m_opens = 0;
	LPCSTR m_clear_armed_by = nullptr;
	u32 m_armed_frame = 0; // Device.dwFrame of the last arm; an armed clear never outlives its frame

	// Arm-side bookkeeping shared by the four Clear*NextOpen entry points.
	void NoteArmed(LPCSTR who);
	// -vkdebug report for a latch discarded without opening; `by` is the call
	// that replaced it (or the next scope), m_clear_armed_by still names the arm.
	void NoteDroppedClear(LPCSTR by, LPCSTR why);
	// Clears every armed load op and its value; the latch is spent or dropped.
	void ResetArmedClears();

	LPCSTR m_pass_name = nullptr;
};

extern VK_RenderScope RenderScopeVK;

// The spot shadow atlas pass opens one depth scope per pack of spot lights. This gives each pack its own
// literal scope name so a validation message or breadcrumb inside the scope names the pack:
// CRenderTarget::phase_spot_atlas_begin calls RenderScopeVK.SetPassName(VK_SpotSmapSlotName(pack))
// before opening it. The table is fixed at 8 so it does not need r5.h; a pack past 8 falls back to the
// shared name.
LPCSTR VK_SpotSmapSlotName(u32 slot0based);
