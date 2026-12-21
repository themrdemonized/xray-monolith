// vkTexture.h : the storage behind ID3DBaseTexture handles.
//
// Shared code stores and compares ID3DBaseTexture* and nothing else; on R5 that spelling is VkImage
// (vkCommonTypes.h). A D3D texture interface carries its own storage, view and reference count and a
// VkImage carries none of them, so this registry owns all three, keyed by the handle the shared code
// holds. CTexture::surface_set registers interest, Unload releases it, and the draw path asks View() for
// the thing it can bind.
//
// Uploads run on the graphics queue, recorded into a shared batch command buffer (HWVK's upload-batch
// API, vkHW.h) submitted once per batch with a timeline-semaphore value instead of a fence. Nothing
// host-waits on an upload: staging comes from HWVK's persistent ring and recycles once the batch's
// timeline value signals, and every consumer is a later submission on the same queue (the batch is
// flushed at BeginFrame/EndFrame before the frame's own submit). DemoteMips joins the same batch: the old
// image it reads is freed only once the upload timeline passes the batch (Release samples
// upload_timeline_next). Each upload ends with a barrier making the copy visible to the stages that
// sample the image. Uploads stay on the graphics queue: they are consumed there and ordered by
// barriers, so a dedicated transfer queue would buy no overlap and add a per-resource queue-family
// release/acquire pair.

#pragma once

#include "vkHW.h"

// ---------------------------------------------------------------------------
// Who asked for a view, for the one diagnostic that has to name them.
//
// A dimension mismatch is a content fault, and the operator needs the pass, the stage, the reflected
// constant and the local register to find the blender line and the shader declaration to fix. Only
// ViewFor sees the mismatch and only its caller knows that quadruple, so it travels down.
//
// Every field is a borrowed pointer valid for the duration of the call: the pass name is a string
// literal, the resource name is interned in the R_constant table and the texture name in the registry
// record.
// ---------------------------------------------------------------------------
struct VK_ViewSlot
{
	LPCSTR pass = nullptr;     // open render scope, or the phase that armed it
	LPCSTR shader = nullptr;   // logical shader the declaration came from
	LPCSTR resource = nullptr; // reflected constant/resource name
	LPCSTR texture = nullptr;  // logical name the list bound into the slot
	u32 slot = 0;              // stage-local register
	u8 stage = 0;              // R5_SamplerStage ordinal (vkState.h)
};

// Stage ordinal to the name the diagnostics print. Ordinal order is R5_SamplerStage's, which is
// CTexture::ResourceShaderType's.
IC LPCSTR r5_view_stage_name(u8 stage)
{
	static const char* const names[] = {"pixel", "vertex", "geometry", "hull", "domain", "compute"};
	return (stage < sizeof(names) / sizeof(names[0])) ? names[stage] : "?";
}

struct VK_TexturePayload;

class VK_TextureRegistry
{
public:
	// Uncompressed 2D upload, tightly packed mips, texel size derived from format. Returns the handle
	// shared code stores, VK_NULL_HANDLE on failure. mips_data[i] points at mip i's pixels; mip extents
	// halve and floor.
	VkImage Create2D(LPCSTR debug_name, u32 width, u32 height, VkFormat format,
	                 u32 mip_count, const void* const* mips_data);

	// Relative hint for VK_EXT_memory_priority (VmaAllocationCreateInfo::priority): what an image is
	// worth protecting from eviction relative to everything else this registry creates. The float per
	// tier and why are in r5_priority_for_tier (vkTexture.cpp). Most tiers reach the driver only when the
	// allocation is also dedicated: an image in a shared block inherits the block's fixed priority (0.5)
	// and ignores this value.
	enum class ETexturePriority : u8
	{
		Streamed = 0,      // ordinary demand-streamed scene content; matches VMA's own 0.5 default
		PressureRecovered, // DemoteMips output only - see r5_create_image
		Utility,           // this file's own process-lifetime UI/procedural surfaces
		Critical,          // CreateStorageFallback's 1x1 stand-ins only
	};

	// How a normal DDS/PNG load meets the soft device-local streaming target (CreateFromDDS /
	// CreatePrepared). Normal: charged against the target and shed up to two top mips when the candidate
	// does not fit. NoShed: charged the same, never shed, for textures whose shaders read a fixed mip-0
	// window (HUD reticles, CTexture::m_vk_eager). Bypass: neither charged nor shed, for explicit
	// residency promotion.
	enum class EAdmission : u8
	{
		Normal = 0,
		NoShed,
		Bypass,
	};

	// General creation: 2D, arrays and cubes, compressed or not. payload is laid out as DDS lays it out:
	// layer-major, each layer's mips descending, tightly packed with 4x4 block math for the BC families.
	struct Desc
	{
		u32 width = 0, height = 0;
		u32 mips = 1;
		u32 layers = 1;      // 6 for a cube
		u32 depth = 1;       // >1 = volume: depth-halving mip chain, TYPE_3D image
		BOOL cube = FALSE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		// Component remap for formats Vulkan has no direct equivalent of. A8 font atlases are the case
		// that matters: D3D exposes them as alpha-only, Vulkan core has no A8, so the data goes in as R8
		// and the view presents it as (1,1,1,R), which is what a shader sampling .a expects.
		VkComponentMapping swizzle{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
		                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
	};

	VkImage Create(LPCSTR debug_name, const Desc& desc, const void* payload, size_t payload_size,
	               ETexturePriority priority_tier = ETexturePriority::Streamed);

	// Content-sniffs the memory blob, then parses DDS (header/optional DX10) or decodes a PNG payload
	// behind a logical .dds name. VK_NULL_HANDLE on a malformed/unsupported payload after logging why.
	// PNG is one R4/D3DX mip; DDS skip_mips drops top levels at load (texture_lod / explicit residency),
	// plain 2D only and always retaining one level.
	//
	// Bounded pre-create admission (normal callers only; see EAdmission::Bypass) steers concurrent normal
	// DDS loads toward R5's soft device-local streaming target (VK_HW::DeviceLocalStreamingBudget),
	// independently of VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT's hard raw-driver-budget backstop
	// (r5_create_image, vkTexture.cpp), which it neither replaces nor duplicates. Admission runs after
	// DDS/PNG shape parsing and before any device-local allocation: a plain 2D candidate (mips>1, one
	// layer, not a cube, not a volume) that does not fit the remaining headroom sheds up to two further
	// top mips past skip_mips; whatever candidate results is then admitted, never refused, and the
	// residency controller's over-target demotion brings usage back under the target. Cube/array/volume/
	// single-mip images are admitted at their one full size. In-flight admitted candidates are charged
	// against the target until their Create() attempt finishes, so two workers admitted back-to-back
	// never spend the same headroom twice. A candidate's size is the checked per-mip source-format byte
	// sum that out_mem_usage and r5_create_image's dedicated-allocation threshold also use, not a
	// VkMemoryRequirements query, so it is conservative source-content accounting only.
	//
	// EAdmission::Bypass is for explicit residency promotion (r5_load_dds_explicit_skip,
	// vkSH_Texture.cpp): that caller names the desired skip and remains governed by VMA's raw-budget
	// guard. EAdmission::NoShed keeps the in-flight charge but never drops the two admission mips.
	// out_effective_skip receives the total skip selected from the DDS-declared top level, including any
	// additional admission skip.
	VkImage CreateFromDDS(LPCSTR debug_name, const void* dds, size_t dds_size, u32& out_mem_usage,
	                      u32 skip_mips = 0, EAdmission admission = EAdmission::Normal,
	                      u32* out_effective_skip = nullptr);
	// CPU-only decoder and tightly packed selected-mip ownership for RAM-first loads.
	BOOL PrepareFromDDS(LPCSTR debug_name, const void* dds, size_t dds_size, u32 skip_mips, VK_TexturePayload& out);
	VkImage CreatePrepared(LPCSTR debug_name, const VK_TexturePayload& payload, u32& out_mem_usage,
		u32 extra_skip = 0, EAdmission admission = EAdmission::Normal, u32* out_effective_skip = nullptr);


	// Header-only peek: the original top-level mip count a DDS blob declares, before any
	// texture_lod/vk_residency skip. Content-sniffed PNG payloads report their R4/D3DX one level; DDS
	// reuses the DDS_HEADER layout CreateFromDDS parses (vkTexture.cpp), never a second parser. 0 on a
	// blob too short or not a supported payload, as CreateFromDDS's validity check. Used by the residency
	// controller (vkResidency.cpp) to compute skipped mips without re-deriving file layout rules.
	//
	// out_width/out_height, when supplied, receive the header's declared top-level extent (the on-disk
	// source size before any skip), for diagnostics that report it next to the resident image's extent.
	// They are left untouched for a PNG payload and on every failure return, so a caller that pre-zeroes
	// them can tell "not available" from a real extent. Source format is deliberately not offered:
	// decoding it is CreateFromDDS's pixel-format/DX10 branch, which would become a second parser.
	static u32 PeekDDSMips(const void* dds, size_t dds_size,
	                       u32* out_width = nullptr, u32* out_height = nullptr);

	// The bindable view for a handle; the fallback view when the handle is null or unknown. Never
	// returns VK_NULL_HANDLE once Init has run. Trusts the view_type the record was created with: a
	// caller that knows the shader's declared Dim (a draw-time descriptor bind) must use ViewFor, or a
	// texture whose dimensionality does not match the shader reads as a validation error
	// (VUID-vkCmdDrawIndexed-viewType-07752) instead of the dim-correct stand-in.
	VkImageView View(VkImage image);

	// Same handle-to-view resolution as View(), for a slot whose expected dimension (R_constant::VK_DIM_*)
	// the caller knows (every descriptor-assembly call site in vkDraw.cpp reads s.dim off the R_constant
	// that names the slot). Cube and 3D are checked against the record's view_type (or, for an image
	// this registry did not create, VK_RenderTargets::SampledViewTypeOf: Create's targets are 2D and
	// satisfy neither, Create3D's volumes carry a real 3D sampled view and satisfy a 3D slot); a
	// mismatch substitutes FallbackViewFor(vk_dim) instead of a view Vulkan rejects at submit time.
	// VK_DIM_2D rejects only a CUBE, CUBE_ARRAY or 3D image (VUID-vkCmdDrawIndexed-viewType-07752) and
	// otherwise defers to View(); this registry does not track the 2D/2D_ARRAY distinction.
	// `who` is read only on the mismatch path, where it becomes the record's pass/stage/constant
	// attribution; null degrades that record to the asset name alone.
	// `out_type`, when given, receives the VkImageViewType of the view resolved from the registry record
	// or the target pool, or VK_IMAGE_VIEW_TYPE_MAX_ENUM when the answer is a stand-in (null/unknown
	// image, dim mismatch), the signal CTexture's view cache uses to never store a fallback. Answers are
	// otherwise identical with or without it.
	VkImageView ViewFor(VkImage image, u16 vk_dim, const VK_ViewSlot* who = nullptr,
	                    VkImageViewType* out_type = nullptr);

	// D3D11 samples (0,0,0,0) from an unbound SRV and the r3 corpus relies on it: passes routinely leave
	// declared textures unbound. Vulkan has no null descriptor without robustness2, so a 1x1
	// transparent-black image reproduces the D3D behaviour.
	VkImageView FallbackView() const { return m_fallback_view; }
	// The unbound-slot view whose type matches what the shader declared. Vulkan checks the view type
	// against the OpTypeImage Dim, so a cube slot left unbound needs a cube view, not the flat one.
	VkImageView FallbackViewFor(u16 vk_dim) const;
	// Dedicated stand-in for an unbound VK_DESCRIPTOR_TYPE_STORAGE_IMAGE slot. GENERAL is the only
	// layout that descriptor type accepts, and one dispatch's descriptor set can legally name an unbound
	// SAMPLED_IMAGE and an unbound STORAGE_IMAGE of the same dim side by side. One physical image cannot
	// satisfy both layouts, so this is a separate 1x1-per-dim image from FallbackViewFor's sampled
	// stand-ins, STORAGE_BIT usage only, resting in GENERAL permanently (nothing samples it).
	VkImageView FallbackViewForStorage(u16 vk_dim) const;
	// Same role for a sampler slot the blender never configured.
	VkSampler FallbackSampler() const { return m_fallback_sampler; }

	// COM-shaped lifetime, as the shared code assumes: surface_set AddRefs the incoming surface and
	// Releases the outgoing one.
	void AddRef(VkImage image);
	void Release(VkImage image);

	// Frees retired images whose last-use frame the timeline has passed. Called once per frame from
	// Begin(); Release cannot destroy immediately because a queued frame may still sample the image.
	void CollectGarbage(BOOL force = FALSE);

	// Probe budgets are per level, not per process: DeferredLoad leaves textures without surfaces for the
	// duration of a load, so a process-lifetime budget would be spent before gameplay starts.
	void ResetProbes() { m_probe_unregistered = FALSE; }

	BOOL Init();     // fallback image + sampler; after device create
	void Destroy();  // teardown only: drains the retire list unconditionally

	BOOL DescOf(VkImage image, u32& width, u32& height, u32& mips);
	// Same shape as DescOf, plus layers/depth: the residency controller (vkResidency.cpp) uses these to
	// refuse a cube/array/volume image before admitting a demote/promote task; CreateFromDDS/Create's
	// callers do not need them, hence a separate query. out_format, when supplied, receives the record's
	// VkFormat as a plain u32, for diagnostics: CTexture::desc.Format is never filled on this backend
	// (desc_update, vkSH_Texture.cpp).
	BOOL Shape(VkImage image, u32& width, u32& height, u32& mips, u32& layers, u32& depth,
	           u32* out_format = nullptr);

	// Load-time provenance of the bytes in this image: whether the loader read the asset the caller asked
	// for, or substituted a file of its own choosing because the request resolved to nothing (or a
	// no_bump switch overrode it). Recorded by the one place that knows, the resolver in vkSH_Texture.cpp
	// (r5_resolve_dds_path), and read by the per-light spot-cookie record
	// (CRenderTarget::phase_accumulate). Unknown is a real answer: an image no file resolution produced
	// (video, engine-generated surfaces) keeps it, and so does a handle with no live record.
	enum class ESourceProvenance : u8
	{
		Unknown = 0,     // no file resolution recorded for this image
		RequestedAsset,  // the requested logical name's own file was read
		LoaderStandIn,   // the loader substituted a file of its own choosing
	};
	// Written after the create call hands back the image and before the loader publishes it
	// (CTexture::pSurface), so that publish is the barrier for the render thread's read and m_guard alone
	// covers the container; no second lock belongs on this path.
	void SetSourceProvenance(VkImage image, ESourceProvenance p);
	// Unknown for an unknown or already-retired handle, so a lookup miss never reads as a positive
	// provenance claim.
	ESourceProvenance SourceProvenance(VkImage image);

	// Residency controller support (vkResidency.cpp): the authoritative current byte size of one resident
	// image, by the same per-mip formula Stats() sums. Not CTexture::flags.MemoryUsage, whose 27-bit
	// bitfield truncates any image at or above 128 MiB (the masking Load() applies, vkSH_Texture.cpp).
	// 0 if `image` is unknown or already retired.
	u64 ImageBytes(VkImage image);

	// Residency controller support (vkResidency.cpp): the exact byte sum of the mip range that would
	// survive `additional_skip` further levels dropped from `image`'s current resident state, i.e. what
	// DemoteMips(image, additional_skip, debug_name) would produce. Not ImageBytes' full current total,
	// which stays the correct larger figure for a promotion's transient-overlap check (the surviving old
	// image must coexist with the new one). Used for a demotion candidate's overlap check so a texture
	// near the tail of its mip chain is not blocked by a bound sized off mips it is about to shed.
	// Registry-guarded read only, no allocation, no GPU work. 0 if `image` is unknown or retired, or if
	// `additional_skip` would drop the whole chain (mips <= additional_skip); the caller must never
	// demote that far.
	u64 EstimateDemotedBytes(VkImage image, u32 additional_skip = 1);

	// Residency census support (r5_vk_residency_auto_scan, vkResidency.cpp): the byte cost of holding
	// `image`'s original mip pyramid resident from `from_skip` (inclusive) to `original_mips`
	// (exclusive), for any `from_skip`, not just the record's current top level. Level-0 dimensions are
	// reconstructed by shifting the record's current width/height (its top mip, at `current_skip`) back
	// up by `current_skip`, the power-of-two mip-halving assumption every per-mip walk in this file
	// makes (EstimateDemotedBytes, RecordBytes); the walk then sums with the same per-mip formula.
	// `from_skip == current_skip` reproduces ImageBytes(image) exactly. Registry-guarded read only, no
	// allocation, no GPU work. 0 if `image` is unknown or retired, `original_mips` is 0, or
	// `from_skip >= original_mips`.
	u64 EstimateBytesAtSkip(VkImage image, u32 current_skip, u32 from_skip, u32 original_mips);

	// Residency scan support (r5_vk_residency_auto_scan, vkResidency.cpp): the per-image registry
	// metadata one scan tick reads for a whole batch, copied out in one m_guard acquisition
	// (SnapshotForScan) instead of one lock per Shape()/ImageBytes()/EstimateBytesAtSkip()/
	// EstimateDemotedBytes() call (3-7 per texture). Plain data: nothing in it pins the image, so it is a
	// point-in-time copy like each of those single-call lookups; the caller keys it by `image` and falls
	// back to a one-element SnapshotForScan if the handle it needs changed.
	struct SScanSnapshot
	{
		VkImage image = VK_NULL_HANDLE; // IN: handle to look up
		BOOL found = FALSE;             // OUT: record exists (Shape()'s return value)
		VkFormat format = VK_FORMAT_UNDEFINED;
		u32 width = 0, height = 0, mips = 0, layers = 0, depth = 0;
		u64 bytes = 0;                  // ImageBytes(image): 0 when !found
	};
	// Fills every entry past its `image` key under one m_guard acquisition. VK_NULL_HANDLE / unknown
	// handles come back found == FALSE, bytes == 0, as the single-image queries answer.
	void SnapshotForScan(SScanSnapshot* entries, u32 count);
	// EstimateDemotedBytes / EstimateBytesAtSkip evaluated on a snapshot with no lock: the one
	// implementation both the single-image queries above and the scan use, so the two cannot disagree.
	// 0 when !snap.found.
	static u64 EstimateDemotedBytesOf(const SScanSnapshot& snap, u32 additional_skip = 1);
	static u64 EstimateBytesAtSkipOf(const SScanSnapshot& snap, u32 current_skip, u32 from_skip, u32 original_mips);

	// Manual demotion: builds a smaller candidate holding old_image's surviving mip levels
	// [drop_mips, old.mips) renumbered to [0, new.mips). Plain 2D only (layers==1, depth==1); the
	// residency controller already rejects cube/array/volume via Shape(), and this re-checks and refuses
	// rather than trusting the caller. AddRefs old_image for the duration of the GPU-to-GPU copy so a
	// concurrent Release() (Unload) cannot free it under the read; Released again after the copy is
	// joined to the upload batch (never waited on: the returned image is consumed by later submissions
	// on the same queue, and old_image's free waits on the batch via the upload timeline), success or
	// not. VK_NULL_HANDLE on any failure; if commands naming the candidate were already recorded it is
	// retired against the timelines rather than destroyed inline. old_image's contents and layout are
	// unchanged on failure: the transition-back barrier for the surviving range runs in the same
	// submission as the transition-to-transfer-src one, so by Vulkan's cross-submission barrier
	// guarantee no submitted GPU state has old_image in a non-shader-read layout for a frame to observe.
	VkImage DemoteMips(VkImage old_image, u32 drop_mips, LPCSTR debug_name);

	// live/retired counts and estimated bytes, for the leak dump
	void Stats(u32& live, u32& retired, u64& bytes);
	// Attribution only: bytes still held by timeline-retired image records.
	// It overlaps VMA heap usage and must never be summed into pressure.
	u64 RetiredBytes();
	// Candidate images are created by the residency controller before their render-thread publish. They
	// remain part of live bytes but are reported separately so replacement overlap is visible.
	// MarkCandidate returns the registry's resident-content attribution bytes (not a second VMA pressure
	// total).
	u64 MarkCandidate(VkImage image);
	void ClearCandidate(VkImage image);
	void CandidateStats(u32& images, u64& bytes);

	// Attribution snapshot for the reset-memory record. Same population and single m_guard scope as
	// Stats()/RetiredBytes()/CandidateStats() above, folded into one lock and one m_records walk.
	// candidate_count/candidate_bytes are the is_residency_candidate subset of live_count/live_bytes
	// (MarkCandidate's contract), never additive on top. Uses the RecordBytes() estimate every other
	// census here uses.
	struct MemorySnapshot
	{
		u32 live_count = 0;
		u32 retired_count = 0;
		u32 candidate_count = 0;
		u64 live_bytes = 0;
		u64 retired_bytes = 0;
		u64 candidate_bytes = 0;
	};
	MemorySnapshot SnapshotMemory();

	// images placed in system memory after the device heap filled (the host fallback in
	// r5_create_image); for the budget dump
	void DemotedStats(u32& images, u64& bytes) const;

	// --- video textures ----------------------------------------------------
	// A video frame is decoded by the CPU every frame, which D3D does by mapping a DYNAMIC texture in
	// place. Vulkan cannot: a buffer-to-image copy is illegal inside a rendering scope, and every draw
	// happens inside one. So a video texture owns persistent host-visible staging, the decoder writes
	// into it, and the copies are flushed together at frame begin before the scope opens.
	//
	// Staging is a ring of one more slice than frames in flight, advanced once per recorded copy: the
	// frame that records a copy is not waited on until R5_FRAMES_IN_FLIGHT frames later, so the CPU must
	// not rewrite that slice before then, and there is no validation message for that race.
	VkImage CreateVideo(LPCSTR debug_name, u32 width, u32 height);

	// Where the decoder should write this frame. Null if the handle is not a video texture.
	// out_row_pixels is the row stride in pixels, which is what CTheoraSurface::DecompressFrame wants.
	void* VideoSlice(VkImage image, u32& out_row_pixels);

	// Queues this frame's slice for upload; the flush below issues the copy.
	void MarkVideoDirty(VkImage image);

	// Copies every dirty video slice into its image. Must be called with no rendering scope open; the
	// frame loop does it right after beginning the command buffer.
	void FlushVideoUploads(VkCommandBuffer cmd);

private:
	struct Record
	{
		VkImage image = VK_NULL_HANDLE;
		// The debug_name the creation call was made with: the logical asset name shared code knows the
		// surface by, docked once at creation so every later copy (m_retired, DemoteMips) is a refcount
		// bump and the draw path only reads c_str(). ViewFor() names the offending asset with it when a
		// slot's declared Dim does not match view_type; a VkImage handle alone cannot be traced to a file.
		shared_str name;
		VmaAllocation alloc = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		// The viewType `view` was created with, set at every creation site alongside the
		// VkImageViewCreateInfo that builds `view`. ViewFor() compares it against the shader's declared
		// Dim before trusting the view; View() ignores it.
		VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D;
		// The component mapping `view` was created with (Desc::swizzle; identity for Create2D). Every path
		// that re-creates the view for the same content (DemoteMips) must reuse it, or an
		// A8/L8/A8L8/X8R8G8B8 texture reads with the wrong channels after the re-create.
		VkComponentMapping swizzle{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
		                           VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
		VkFormat format = VK_FORMAT_UNDEFINED;
		u32 width = 0, height = 0, mips = 1;
		u32 layers = 1;
		u32 depth = 1;
		u32 refs = 1;
		BOOL is_residency_candidate = FALSE;
		// Load-time provenance of this image's bytes (contract on ESourceProvenance). Only the loader's
		// resolver promotes it past Unknown.
		ESourceProvenance provenance = ESourceProvenance::Unknown;

		// video only
		VkBuffer staging = VK_NULL_HANDLE;
		VmaAllocation staging_alloc = VK_NULL_HANDLE;
		u8* staging_mapped = nullptr;
		u32 slice_bytes = 0;    // one staging slice
		BOOL is_video = FALSE;
		BOOL dirty = FALSE;
		u32 write_slice = 0;    // slice the decoder writes next; advances after each recorded copy
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
	};

	// One-shot per level; see ResetProbes.
	BOOL m_probe_unregistered = FALSE;

	struct Retired
	{
		Record rec;
		u64 timeline_value = 0; // safe to free once the timeline reaches this
		u64 upload_value = 0;   // ...and the upload timeline reaches this (async upload may still be in flight)
	};

	BOOL Upload(Record& rec, const void* const* mips_data);
	BOOL UploadPayload(Record& rec, const void* payload, size_t payload_size);
	// Makes a contentless image legal to sample. FALSE when the transition could not be recorded or
	// submitted.
	BOOL TransitionToShaderRead(Record& rec);
	static u64 RecordBytes(const Record& rec);
	void FreeRecord(Record& rec);
	// Backs FallbackViewForStorage: a 1x1(x1) storage-capable dummy of the given VkImageType, cleared to
	// zero and left resting in GENERAL. FALSE on any failure (format/alloc/view/clear-submit), as Init's
	// other fallback creation.
	BOOL CreateStorageFallback(LPCSTR debug_name, VkImageType type, u32 layers, BOOL cube,
	                           VkImage& out_image, VmaAllocation& out_alloc, VkImageView& out_view);

	xr_unordered_map<VkImage, Record> m_records;
	xr_vector<Retired> m_retired;
	// Handles marked dirty this frame, in MarkVideoDirty's false->true order; FlushVideoUploads walks this
	// instead of all of m_records so its cost tracks the handful of animated surfaces.
	xr_vector<VkImage> m_video_dirty;
	xrCriticalSection m_guard;

	VkImage m_fallback_image = VK_NULL_HANDLE;
	VmaAllocation m_fallback_alloc = VK_NULL_HANDLE;
	VkImageView m_fallback_view = VK_NULL_HANDLE;
	VkImage m_fallback_cube = VK_NULL_HANDLE;
	VmaAllocation m_fallback_cube_alloc = VK_NULL_HANDLE;
	VkImage m_fallback_3d = VK_NULL_HANDLE;
	VkImageView m_fallback_3d_view = VK_NULL_HANDLE;
	VmaAllocation m_fallback_3d_alloc = VK_NULL_HANDLE;
	VkImageView m_fallback_cube_view = VK_NULL_HANDLE;
	VkSampler m_fallback_sampler = VK_NULL_HANDLE;

	// STORAGE_IMAGE-only stand-ins; see FallbackViewForStorage.
	VkImage m_fallback_storage_image = VK_NULL_HANDLE;
	VmaAllocation m_fallback_storage_alloc = VK_NULL_HANDLE;
	VkImageView m_fallback_storage_view = VK_NULL_HANDLE;
	VkImage m_fallback_storage_cube = VK_NULL_HANDLE;
	VmaAllocation m_fallback_storage_cube_alloc = VK_NULL_HANDLE;
	VkImageView m_fallback_storage_cube_view = VK_NULL_HANDLE;
	VkImage m_fallback_storage_3d = VK_NULL_HANDLE;
	VmaAllocation m_fallback_storage_3d_alloc = VK_NULL_HANDLE;
	VkImageView m_fallback_storage_3d_view = VK_NULL_HANDLE;

};

struct VK_TexturePayload
{
	VK_TextureRegistry::Desc desc;
	xr_vector<u8> bytes;
	u32 original_mips = 0;
	u32 skipped_mips = 0;
	VK_TextureRegistry::ESourceProvenance source = VK_TextureRegistry::ESourceProvenance::Unknown;
	// Publish sequence while parked in CTexture::m_ram_payload (the eviction order in vkSH_Texture.cpp,
	// oldest first); 0 until first published, then kept so a payload put back after a failed
	// materialisation keeps its position.
	u64 ram_order = 0;
};

extern VK_TextureRegistry TexturesVK;
