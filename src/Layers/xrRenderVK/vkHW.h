// vkHW.h: Vulkan hardware bring-up for R5 (instance, device, queues, swapchain),
// the analog of xrRenderDX10's HW surface. Self-contained; xrRender integrates
// through USE_VK.

#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include "vk_mem_alloc.h"
#include <atomic>
#include <memory>
#include <cstdint>

#include "../xrRender/stats_manager.h"
#include "vkLog.h"
#include "vkDebugGate.h"

// Diagnostics are gated by RenderDebug::Enabled() (-dxdebug or -vkdebug), the
// one gate for periodic/debug producers and for whether DedicatedOnly records
// are printed (VkLogSinkEnabled()). There is no runtime console toggle.
// Failures and correctness-degrading fallbacks sent with MainAndDedicated are
// unconditional in the main log.

// GPU crash breadcrumbs (-gpu_breadcrumbs only): the mechanism the device
// negotiated. NvCheckpoint = VK_NV_device_diagnostic_checkpoints (read back
// through the queue after VK_ERROR_DEVICE_LOST); AmdMarker = VK_AMD_buffer_marker
// into a small host-coherent ring read by plain loads. There is no core
// vkCmdFillBuffer fallback: a transfer write cannot be recorded inside a
// dynamic-rendering scope, and a correct one needs an ALL_COMMANDS->TRANSFER
// barrier that ends the scope and stalls the GPU, which would change the
// timing under study.
enum class EGpuBreadcrumbs : u8 { Off, NvCheckpoint, AmdMarker };

// Frames in flight. Declared above both VK_HW (query pool sizing) and
// VK_FrameLoop (frame_index).
constexpr u32 R5_FRAMES_IN_FLIGHT = 2;

// Command buffers per frame slot: up to R5_FRAME_PARTS_MAX - 1 early submits
// (VK_FrameLoop::SubmitPart) plus the closing one EndFrame submits.
constexpr u32 R5_FRAME_PARTS_MAX = 3;

// Occlusion queries: one non-precise VK_QUERY_TYPE_OCCLUSION pool of
// R5_FRAMES_IN_FLIGHT * R5_OCCQ_PER_SLOT queries; frame slot `s` owns
// [s*R5_OCCQ_PER_SLOT, (s+1)*R5_OCCQ_PER_SLOT). R5_OCCQ_NONE is what
// VK_HW::OccqBegin returns when it recorded no query (pool missing, frame not
// open, slot full); every consumer treats it as "no information, fail open".
constexpr u32 R5_OCCQ_PER_SLOT = 512;
constexpr u32 R5_OCCQ_NONE = ~0u;

// Outcome of one occlusion query of a completed frame use. Invalid means "no
// usable answer" (query unavailable, cancelled by the caller, results call
// failed, pool missing) and must be read as VISIBLE by every consumer: only
// Hidden may cull anything.
enum class EOccqResult : u8
{
	Hidden = 0, // available, zero samples passed
	Visible,    // available, at least one sample passed
	Invalid
};

// vkInterfaceFill.h: a module's user interface with its HLSL semantics, kept in
// the module record for the FXC register-linkage retarget.
struct R5StageIface;

// What the last harvest read, for the occlusion flip report
// (CRender::occq_apply_harvest). OccqCollectSlot captures it before
// OccqResetSlot overwrites the slot's per-use bookkeeping, so it describes the
// use whose results were read. Written unconditionally; only the report is
// gated on RenderDebug.
struct VK_OccqHarvestInfo
{
	u32 reset_frame = 0;   // Device.dwFrame the READ use's slot reset was recorded
	u32 collect_frame = 0; // Device.dwFrame of the harvest read
	u32 used = 0;          // queries the read use issued
	s32 vk_result = 0;     // vkGetQueryPoolResults' VkResult (0 = SUCCESS, 1 = NOT_READY); 0 when no read happened
	bool reset_cmd = false; // the READ use's reset was vkCmdResetQueryPool (else vkResetQueryPool on the host)
	bool read = false;     // a vkGetQueryPoolResults call happened for this harvest
};

// Reserve components folded out of the driver's live budget by
// DeviceLocalStreamingBudget. One computation serves every caller, so the
// raw-headroom reserve (the residency emergency-OOM guard) and the streaming
// target's reserve cannot drift apart. Filled whenever `out_reserve` is
// supplied; callers that need only the totals may pass nullptr.
//
// rt_bytes is diagnostic only and excluded from total_bytes: render targets are
// created through the same VMA allocator whose `usage` callers compare against
// `target`/`raw_free`, so they are already inside `usage`; counting them again
// would subtract the same bytes twice and over-skip texture mips. Only the
// texture loader (HeapPressureSkip) and the residency controller read this
// reserve; nothing gates render-target creation on it.
struct VK_StreamingReserve
{
	u64 rt_bytes = 0;             // diagnostic only, already inside `usage`
	u64 swapchain_bytes = 0;      // measured swapchain footprint, 0 when the format is unrecognized - NOT vma-tracked, so counted
	bool swapchain_known = false; // FALSE = swapchain_bytes folded into safety_margin_bytes instead of measured
	u64 staging_growth_bytes = 0; // diagnostic only - host staging lives in system RAM, not this heap; excluded from total_bytes
	u64 safety_margin_bytes = 0;  // fixed floor; doubled by an extra fixed term while swapchain_known is false
	u64 total_bytes = 0;          // swapchain + safety_margin ONLY - rt_bytes and staging_growth excluded, see above
};

class VK_HW
{
public:
	// The one process-wide instance is HWVK; it owns the device, queue, VMA
	// allocator and every handle below, so it is not copyable.
	VK_HW() = default;
	VK_HW(const VK_HW&) = delete;
	VK_HW& operator=(const VK_HW&) = delete;

	// Shared geometry code (FVisual, FSkinned, DetailManager, D3DUtils) reports
	// every buffer it creates and drops here; same member name as D3D's HW.
	stats_manager stats_manager;

	VkInstance instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
	// TRUE when VK_EXT_debug_utils was enabled on the instance: requested
	// whenever RenderDebug::MarkersEnabled() or the validation layer wants it,
	// independent of debug_messenger (which exists only when validation is enabled). It
	// implies MarkersEnabled(): the extension is never enabled otherwise, and
	// the marker causes are sticky for the process.
	bool ext_debug_utils = false;
	// Names a Vulkan object for validation messages and capture tools; the layer
	// copies the name. No-op unless ext_debug_utils && MarkersEnabled(). Name
	// each object once, at creation. Safe from any thread that owns `handle`.
	void SetObjectName(VkObjectType type, uint64_t handle, const char* name);
	// Opens a command-buffer label region; returns TRUE iff one was opened. The
	// caller MUST call LabelEnd exactly when this returned TRUE, gating the close
	// on the result and not on a flag that can change between the calls. No-op
	// (FALSE) under the SetObjectName gate.
	bool LabelBegin(VkCommandBuffer cmd, const char* name)
	{
		return LabelsActive() && LabelBeginImpl(cmd, name);
	}
	void LabelEnd(VkCommandBuffer cmd)
	{
		if (LabelsActive())
			LabelEndImpl(cmd);
	}
	// Single-point label (vkCmdInsertDebugUtilsLabelEXT): legal inside or outside
	// a render-pass instance, needs no pairing; for phase markers that do not
	// nest with render scopes. Same gate as SetObjectName.
	void LabelInsert(VkCommandBuffer cmd, const char* name)
	{
		if (LabelsActive())
			LabelInsertImpl(cmd, name);
	}
	// The one gate for every label and object name. The marker causes are
	// sticky, so LabelEnd never sees the gate closed after LabelBegin saw it open.
	bool LabelsActive() const
	{
		return ext_debug_utils && RenderDebug::MarkersEnabled();
	}
	// Resolves the VK_EXT_debug_utils entry points; called once by CreateInstance
	// after vkCreateInstance succeeds.
	void InitDebugUtils();
	// Out-of-line halves of the Label* wrappers (vkRenderDebug.cpp); call the
	// wrappers, not these.
	bool LabelBeginImpl(VkCommandBuffer cmd, const char* name);
	void LabelEndImpl(VkCommandBuffer cmd);
	void LabelInsertImpl(VkCommandBuffer cmd, const char* name);

	// -gpu_breadcrumbs only (otherwise breadcrumb_mode is Off and each call is an
	// inlined compare). Records "the GPU reached this point" into the command
	// buffer; after a hang or device loss ReportBreadcrumbs names the last point
	// it provably reached. `name` MUST have static storage duration: the NV path
	// stores its address in the command buffer, the AMD path in a host table read
	// at crash time. Render thread, between BeginFrame and EndFrame.
	EGpuBreadcrumbs breadcrumb_mode = EGpuBreadcrumbs::Off;
	void Breadcrumb(VkCommandBuffer cmd, const char* name)
	{
		if (EGpuBreadcrumbs::Off != breadcrumb_mode)
			BreadcrumbImpl(cmd, name);
	}
	// Rewinds the slot's ring; called once per frame-slot use by BeginFrame,
	// after the slot's previous submit is known complete.
	void BreadcrumbResetSlot(u32 slot)
	{
		if (EGpuBreadcrumbs::AmdMarker == breadcrumb_mode)
			BreadcrumbResetSlotImpl(slot);
	}
	// Logs the breadcrumb state. query_driver = FALSE reads host memory only
	// (crash-handler safe); TRUE may also call the driver (NV checkpoint
	// readback), for r5_wsi_fatal where the process is still healthy.
	void ReportBreadcrumbs(bool query_driver);
	// CreateDevice negotiates the mode; these own the entry points and the AMD
	// marker ring's lifetime.
	void InitBreadcrumbs();
	void ShutdownBreadcrumbs();

	// VK_EXT_device_fault, enabled in CreateDevice whenever the extension is
	// advertised and deviceFault reads TRUE (no switch; it costs nothing until a
	// device loss). ext_device_fault_vendor_binary mirrors
	// deviceFaultVendorBinary. InitDeviceFault resolves vkGetDeviceFaultInfoEXT
	// after vkCreateDevice and clears both flags when it is missing;
	// ShutdownDeviceFault drops it before vkDestroyDevice. ReportDeviceFault
	// calls the driver, so it is for r5_wsi_fatal on VK_ERROR_DEVICE_LOST only,
	// never the unhandled-exception crash handler.
	BOOL ext_device_fault = FALSE;
	BOOL ext_device_fault_vendor_binary = FALSE;
	void InitDeviceFault();
	void ShutdownDeviceFault();
	void ReportDeviceFault();
	void BreadcrumbImpl(VkCommandBuffer cmd, const char* name);
	void BreadcrumbResetSlotImpl(u32 slot);
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties physical_device_props{};
	// "<driverName> <driverInfo> (raw 0x<driverVersion>)": driverVersion packing
	// is vendor-specific (NVIDIA, Intel), so it is only shown raw. Sized for
	// VK_MAX_DRIVER_NAME_SIZE + VK_MAX_DRIVER_INFO_SIZE (256 each) plus the suffix.
	char driver_desc[544] = {};

	u32 queue_family_graphics = u32(-1);
	VkQueue queue_graphics = VK_NULL_HANDLE;

	VkSurfaceKHR surface = VK_NULL_HANDLE;
	// Set by any classified VK_ERROR_SURFACE_LOST_KHR result. RecreateSwapchain
	// checks it first: a rebuild against the old surface would only re-fail.
	// Stays set across a failed rebuild; clears only once the surface, swapchain
	// and frame loop have all been recreated.
	BOOL surface_recreate_pending = FALSE;
	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
	VkExtent2D swapchain_extent{};
	xr_vector<VkImage> swapchain_images;
	xr_vector<VkImageView> swapchain_views;
	VkColorSpaceKHR swapchain_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	// HDR10 negotiation. CreateSwapchain requests HDR10 when the shared console
	// var ps_r4_hdr10_on is set (R4's switch) and grants it only for
	// VK_FORMAT_A2B10G10R10_UNORM_PACK32 + VK_COLOR_SPACE_HDR10_ST2084_EXT, the
	// one pair the PQ/Rec.2020 output shaders target. There is no scRGB/FP16
	// fallback (it would present PQ-encoded values as linear scRGB); an
	// unsupported request falls back to the SDR pair.
	//
	// hdr10_requested is the request CreateSwapchain last honoured. A full
	// rebuild (vid_restart, resize, surface loss) re-reads the cvar because it
	// also recreates the render targets that read it; the in-place same-shape
	// rebuild (RebuildSwapchainSameShape) keeps the targets and this value, so a
	// cvar toggle takes effect on the next full rebuild, as in R4.
	BOOL hdr10_requested = FALSE;
	// Set by the post-process setup when it cannot run under HDR10: the next full
	// rebuild requests SDR without touching the saved r4_hdr10_on setting.
	// Cleared when the device is destroyed.
	BOOL hdr10_suppressed = FALSE;
	// TRUE only while the live swapchain negotiated A2B10G10R10_UNORM_PACK32 +
	// HDR10_ST2084_EXT; FALSE when HDR10 was not requested, was unsupported, or
	// no swapchain exists.
	BOOL hdr10_negotiated = FALSE;
	bool hdr10_active() const { return !!hdr10_negotiated; }

	VmaAllocator vma_allocator = VK_NULL_HANDLE;
	// Largest DEVICE_LOCAL heap (index, size), resolved after vma_allocator is
	// created and cleared in DestroyDevice. Valid only while vma_allocator is
	// non-null.
	u32 device_local_heap_index = 0;
	u64 device_local_heap_size = 0;

	// Per-draw texture, sampler and constant binding uses push descriptors, not
	// allocated sets: this reproduces D3D11 slot-bind semantics with no set
	// lifetime. maxPushDescriptors is small (32 on desktop vendors), so the set
	// layout must be built from what a shader reflects, never the full slot range.
	PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSet = nullptr;
	u32 max_push_descriptors = 0;

	// -vkcbdyn: the cbuffers of the vertex and pixel stage are dynamic uniform buffers in their own set
	// (R5_SET_GRAPHICS_CB), named by a ring offset at bind time instead of a push write. cb_dyn_cap is the
	// most one stage may declare as dynamic (r5_cb_stage_dynamic; 0 = the switch is off, or this device cannot
	// do it, and nothing below applies); cb_dyn_range is the fixed range every such descriptor carries, which
	// the constant ring pads its buffers by. Fixed once the device exists: module renumbering and layouts depend
	// on it.
	u32 cb_dyn_cap = 0;
	VkDeviceSize cb_dyn_range = 0;

	// VK_EXT_swapchain_colorspace, enabled at INSTANCE creation (every other
	// probed flag here is device-level). Without it the spec limits
	// vkGetPhysicalDeviceSurfaceFormatsKHR to VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
	// and any other VkColorSpaceKHR in vkCreateSwapchainKHR is undefined, so
	// CreateSwapchain's HDR10 negotiation needs it.
	BOOL ext_swapchain_colorspace = FALSE;

	// tessellationShader, enabled only when the physical device reports it. FALSE
	// degrades: the pipeline layer must not bake a patch-topology pipeline and
	// the tess.hs/tess.ds blenders render flat, as R4 does on a pre-FL11 card.
	// It is never a hard requirement, which would fail device creation on
	// hardware that otherwise works.
	BOOL has_tessellation = FALSE;
	// TRUE exactly when the matching core feature was enabled (set in CreateDevice, cleared in DestroyDevice).
	BOOL has_shader_clip_distance = FALSE;
	BOOL has_sample_rate_shading = FALSE;
	BOOL has_shader_image_gather_extended = FALSE;

	// VK_GOOGLE_hlsl_functionality1 / VK_GOOGLE_user_type: optional
	// decoration-only device extensions, enabled in CreateDevice when advertised.
	// DXC's -fspv-reflect output uses the matching SPV_GOOGLE_* extensions and
	// *DecorateString instructions; a device without them rejects those words
	// (VUID-VkShaderModuleCreateInfo-pCode-08742), so CreateShaderModule hands
	// the driver a stripped in-memory copy whenever either is FALSE. The
	// stored/hashed/reflected SPIR-V (VK_ShaderCache, .spv on disk) is unchanged.
	BOOL ext_google_hlsl_functionality1 = FALSE;
	BOOL ext_google_user_type = FALSE;

	// Negotiated Vulkan API version. instance_api_version is what vkCreateInstance
	// requested (1.4 when the loader reports it, else 1.3); device_api_version =
	// min(instance, physical device apiVersion) is the core level the device
	// provides. R5 calls 1.3 core only; 1.4-only entry points need a
	// device_api_version >= VK_API_VERSION_1_4 guard so 1.3 drivers work.
	u32 instance_api_version = VK_API_VERSION_1_3;
	u32 device_api_version = VK_API_VERSION_1_3;

	// The extension names vkCreateInstance was called with; CreateDevice passes
	// them to Streamline.
	xr_vector<xr_string> instance_extensions_enabled;

	// hostQueryReset (Vulkan 1.2 core), enabled whenever reported. TRUE means the
	// occlusion pool is reset on the HOST at BeginFrame (after the slot's
	// timeline wait) instead of recording vkCmdResetQueryPool into every frame's
	// command buffer. The -vkdebug timestamp pool always resets on the command
	// buffer.
	BOOL has_host_query_reset = FALSE;
	// maintenance5 (Vulkan 1.4 core, VK_KHR_maintenance5 on 1.3), enabled
	// whenever reported. TRUE means a pipeline stage may carry its SPIR-V inline
	// (VkShaderModuleCreateInfo in the stage's pNext, null module), which is how
	// VK_PipelineManager passes a patched fragment stage
	// (BuildPatchedFragmentWords) without a throwaway module.
	BOOL has_maintenance5 = FALSE;
	// VK_EXT_graphics_pipeline_library capability as the physical device reports it, queried and logged at device creation.
	// gpl_supported = advertised with the graphicsPipelineLibrary feature, gpl_fast_link =
	// graphicsPipelineLibraryFastLinking, gpl_indep_interp = graphicsPipelineLibraryIndependentInterpolationDecoration.
	// has_gpl = the extension (with VK_KHR_pipeline_library) is enabled: only under -vkgpl, and only when all three hold.
	// VK_PipelineManager links libraries only when has_gpl. Cleared by DestroyDevice.
	BOOL gpl_supported = FALSE;
	BOOL gpl_fast_link = FALSE;
	BOOL gpl_indep_interp = FALSE;
	BOOL has_gpl = FALSE;
	// occlusionQueryPrecise reported (and therefore enabled) by the device.
	BOOL has_occlusion_query_precise = FALSE;

	// Calibrated timestamps for the Tracy GPU timeline (vkGpuProfiler.cpp),
	// requested only when XR_PROFILER_ENABLED; otherwise every flag is FALSE and
	// both entry points are null. VK_EXT_calibrated_timestamps is preferred,
	// VK_KHR_calibrated_timestamps the fallback; they share entry-point
	// signatures, so the pointers hold whichever was enabled. The two flags are
	// exclusive; both pointers are non-null iff either flag is TRUE. CreateDevice
	// resolves the physical-device query and the device entry points;
	// DestroyDevice clears all four.
	bool ext_calibrated_timestamps = false;
	bool ext_calibrated_timestamps_khr = false;
	PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT pfnGetPhysicalDeviceCalibrateableTimeDomains = nullptr;
	PFN_vkGetCalibratedTimestampsEXT pfnGetCalibratedTimestamps = nullptr;

	// VK_EXT_custom_border_color, enabled only when the device advertises the
	// extension and reports the feature (consumers read the flag, never the
	// extension name): customBorderColors / customBorderColorWithoutFormat /
	// maxCustomBorderColorSamplers.
	BOOL has_custom_border_color = FALSE;
	BOOL has_custom_border_color_without_format = FALSE;
	u32 max_custom_border_color_samplers = 0;

	// geometryShader, probed at device creation. No degrade path: the fluid
	// simulation's base grid pass binds a real geometry-shader module with no
	// substitute, so r5_device_suitable rejects a device that lacks it before
	// CreateDevice runs. Stays TRUE; probed and logged so the gate cannot
	// silently start requesting an unreported feature.
	BOOL has_geometry_shader = FALSE;

	// samplerAnisotropy: VK_SamplerCache::GetOrCreate enables anisotropic
	// sampling whenever the console aniso setting is above 1x, with no feature
	// check (VUID-VkSamplerCreateInfo-anisotropyEnable-01070), so
	// r5_device_suitable rejects a device that lacks it.
	BOOL has_sampler_anisotropy = FALSE;

	// fillModeNonSolid. FALSE makes VK_POLYGON_MODE_LINE/POINT illegal
	// (VUID-VkPipelineRasterizationStateCreateInfo-polygonMode-01507), so every
	// pipeline must clamp polygonMode to FILL. Non-solid callers exist
	// (R5DebugRender::SetFillMode, uber_deffer wireframe states via
	// VK_PipelineKey::fill_mode -> r5_polygon_mode in vkPipeline.cpp).
	BOOL has_fill_mode_non_solid = FALSE;

	// independentBlend (core 1.0), enabled when reported. TRUE lets
	// VK_PipelineManager::Build give each colour attachment its own
	// blend/write-mask entry, which masks off an attachment the pixel shader
	// declares no output for (a PS writing only SV_Target0 into a scope with
	// rt_Heat / motion vectors attached: ModuleFragmentOutputMask). FALSE keeps
	// one canonical entry for every attachment
	// (VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605), and Build
	// falls back to it whenever the per-attachment masks would differ.
	BOOL has_independent_blend = FALSE;

	// samplerMirrorClampToEdge (Vulkan 1.2 core, VUID-VkSamplerCreateInfo-
	// addressModeU-01079), enabled only when reported. FALSE = a sampler must not
	// use VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; VK_SamplerCache falls back
	// to CLAMP_TO_EDGE (the closest D3D MIRRORONCE behaviour).
	BOOL has_mirror_clamp_to_edge = FALSE;

	// imageCubeArray. Gates the CUBE_ARRAY view a DDS cube array needs
	// (vkTexture.cpp); without it such a DDS is refused with a log line. Point
	// light shadows are six flat 2D targets and env cubes are plain CUBE views.
	BOOL has_image_cube_array = FALSE;

	// multiDrawIndirect. Gates VK_IndirectRing (vkIndirectRing.h): without it a
	// vkCmdDrawIndexedIndirect with drawCount > 1 is illegal, so the ring is not
	// created and shadow groups use the direct vkCmdDrawIndexed loop.
	BOOL has_multi_draw_indirect = FALSE;

	// shaderStorageImageExtendedFormats. R16_SFLOAT (rt_ssao, for the HDAO-ultra
	// compute kernel) is not in Vulkan's core-mandatory storage-image format set,
	// so creating that image with VK_IMAGE_USAGE_STORAGE_BIT is portable only
	// when this is TRUE. FALSE sends HDAO-ultra to the pixel-shader HDAO kernel.
	BOOL has_storage_ext_formats = FALSE;

	// Texel-buffer format features for the shader bus buffer lanes
	// (r5_bus_buffers.cpp), read from VkFormatProperties::bufferFeatures at
	// device creation; a missing feature refuses the bus buffer lanes cleanly.
	//   has_bus_texel_srv:    UNIFORM_TEXEL_BUFFER on R32G32B32A32_SFLOAT and
	//                         R32G32B32A32_UINT (Buffer<float4> / Buffer<uint4>).
	//   has_bus_texel_uav:    STORAGE_TEXEL_BUFFER on those two and on R32_UINT
	//                         (RWBuffer<float4> / RWBuffer<uint4> / RWBuffer<uint>).
	//   has_bus_texel_atomic: STORAGE_TEXEL_BUFFER_ATOMIC on R32_UINT
	//                         (InterlockedAdd on a RWBuffer<uint>).
	BOOL has_bus_texel_srv = FALSE;
	BOOL has_bus_texel_uav = FALSE;
	BOOL has_bus_texel_atomic = FALSE;

	//	VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT on A2B10G10R10 UINT, SINT and SNORM,
	//	the family D3DDECLTYPE_UDEC3 / DEC3N elements fetch (VUID-00623). Off
	//	means those elements are refused as unmapped (vkVertexLayout.cpp).
	BOOL has_vertex_fetch_a2b10g10r10 = FALSE;
	//	A2B10G10R10_SINT vertex fetch, probed apart from UINT/SNORM: only the
	//	signedness coercion (VUID-00623) reaches it, and AMD/Intel often lack it
	//	while UDEC3/DEC3N themselves work.
	BOOL has_vertex_fetch_a2b10g10r10_sint = FALSE;
	//	VK_EXT_vertex_attribute_robustness with vertexAttributeRobustness
	//	enabled: a VS input with no attribute description reads (0,0,0,1), so
	//	VK_VertexLayout adds no placeholder attribute (vkVertexLayout.h).
	BOOL has_vertex_attribute_robustness = FALSE;
	//	VK_EXT_robustness2 (or VK_KHR_robustness2) features, each true only when the
	//	extension is present and the feature was enabled. nullDescriptor lets a
	//	descriptor be VK_NULL_HANDLE (it reads zeros, as an unbound D3D11 view
	//	does). robustImageAccess2 makes an out-of-bounds image load return zero in
	//	every component, as D3D11 does, instead of the (0,0,0,1)-or-undefined
	//	result robustImageAccess allows. robustBufferAccess2 stays off: it requires
	//	robustBufferAccess, which only -vkrobust turns on.
	bool has_null_descriptor = false;
	bool has_robust_image_access2 = false;
	//	VK_KHR_fragment_shading_rate with the pipeline and primitive features
	//	enabled: a vertex or geometry shader may write SV_ShadingRate and the
	//	pipeline shades its triangles at that rate (vkPipeline.cpp). Shaders are
	//	told through the R5_SHADING_RATE define.
	BOOL has_primitive_shading_rate = FALSE;

	// shaderStorageImageReadWithoutFormat / shaderStorageImageWriteWithoutFormat.
	// A compute kernel declaring RWTexture2D<...> without a [[vk::image_format]]
	// attribute compiles to an OpTypeImage with Unknown format, which is legal to
	// read or write only with these features. The shader compiler probes DXC for
	// that support once per DLL load; when unsupported, shaders declaring
	// unformatted storage images are refused and the others still compile, so
	// the bytecode contract stays device-independent. A load lowers to
	// OpImageRead and a store to OpImageWrite, each with its own capability, so
	// the two halves are independent: a write-only kernel (HDAO) needs only the
	// write bit. FALSE is not a quiet degrade: VK_ConstantTable::ParseResources
	// refuses any module declaring the capability of a missing half. A kernel
	// that names its format explicitly is unaffected.
	BOOL has_storage_image_read_without_format = FALSE;
	BOOL has_storage_image_write_without_format = FALSE;

	// shaderFloat64 / shaderInt64 / shaderResourceMinLod / shaderCullDistance:
	// enabled exactly when reported, never required. No engine shader uses them;
	// a mounted shader declaring the matching SPIR-V capability is accepted on a
	// device that has it and refused (VK_ConstantTable::ParseResources) on one
	// that does not.
	BOOL has_shader_float64 = FALSE;
	BOOL has_shader_int64 = FALSE;
	BOOL has_shader_resource_min_lod = FALSE;
	BOOL has_shader_cull_distance = FALSE;

	// DXGI factory-level tearing capability
	// (IDXGIFactory5::CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING)),
	// queried in CreateDevice through a dynamically loaded dxgi.dll so this
	// translation unit needs no static dxgi.lib. An OS/driver capability, not
	// proof the monitor supports VRR; present-mode selection also requires
	// VK_PRESENT_MODE_IMMEDIATE_KHR to be enumerated.
	BOOL supports_present_allow_tearing = FALSE;

	// Residency accelerator flags (optional; the portable full-image streamer is
	// the correctness baseline), enabled at device creation: TRUE only when the
	// driver both advertises the extension and reports the matching feature.
	// With ext_memory_priority the allocator carries
	// VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT and
	// VmaAllocationCreateInfo::priority applies to DEDICATED allocations (shared
	// blocks keep VMA's 0.5); the tiers are r5_rt_memory_priority (render
	// targets) and r5_priority_for_tier (textures).
	//
	// ext_pageable_device_local_memory is meaningful only together with
	// ext_memory_priority (per spec), so it is TRUE only when ext_memory_priority
	// is too. ext_memory_priority may be TRUE alone: VMA uses it for its own
	// priority hinting whether or not pageable device-local memory exists.
	BOOL ext_memory_priority = FALSE;
	BOOL ext_pageable_device_local_memory = FALSE;

	// One depth-stencil format for the whole renderer. R4 uses D24_UNORM_S8_UINT,
	// which AMD and Intel do not expose as a depth-stencil attachment; probing per
	// vendor would make R5 and any shader reconstructing from depth differ per
	// machine. D32_SFLOAT_S8_UINT is universal; CreateDevice verifies it against
	// the device.
	VkFormat depth_stencil_format = VK_FORMAT_D32_SFLOAT_S8_UINT;

	// D32_SFLOAT depth-only attachment / sampled capability, probed at device
	// create (Vulkan guarantees only that one of X8_D24_UNORM_PACK32 or
	// D32_SFLOAT supports DEPTH_STENCIL_ATTACHMENT_BIT). Diagnostic only: nothing
	// branches on these; they feed the device-capability log line. The
	// shadow-map format choice (r5_shadow_depth_format in vkSH_RT.cpp, behind
	// r5_d3dfmt_to_vk's D32F_LOCKABLE token) queries VK_FORMAT_D32_SFLOAT itself
	// because it also needs SAMPLED_IMAGE_FILTER_LINEAR, which this probe does not
	// record.
	BOOL depth_only_d32_attachment_capable = FALSE;
	BOOL depth_only_d32_sampled_capable = FALSE;

	// Fallback target for graphics-stage buffer descriptors the renderer does not
	// populate (StructuredBuffer / Buffer<T> SRVs, RWBuffer / RWStructuredBuffer
	// UAVs): one 16-byte zeroed buffer plus texel views of it, created in
	// CreateDevice and destroyed in DestroyDevice. They are members of the HWVK
	// global, so each view's address is stable for pTexelBufferView while the
	// device lives. VK_NULL_HANDLE when creation failed: callers must skip the
	// draw, never write a null descriptor (VUID-08114 needs
	// robustness2/nullDescriptor).
	//  - dummy_buffer: UNIFORM_TEXEL | STORAGE_TEXEL | STORAGE | UNIFORM usage
	//    (VK_WHOLE_SIZE = 16 bytes).
	//  - dummy_texel_view_uniform / dummy_texel_view_storage: one
	//    R32G32B32A32_SFLOAT texel for float4 Buffer<T> / RWBuffer<T>.
	//  - dummy_texel_view_uint / dummy_texel_view_sint: R32_UINT / R32_SINT (4
	//    texels) for Buffer<uint> / Buffer<int> (and RWBuffer<>). The view's
	//    numeric type must match the shader's declared Sampled Type, so the
	//    reflected VK_BufferBind::elem picks the view.
	// Used only when has_null_descriptor is false; otherwise unbound slots get
	// null descriptors, which read 0 and drop writes as on DX11. The renderer
	// never reads this buffer back as scene data; a PS UAV write to it is scratch.
	VkBuffer dummy_buffer = VK_NULL_HANDLE;
	VmaAllocation dummy_buffer_alloc = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_uniform = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_storage = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_uint = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_sint = VK_NULL_HANDLE;

	// One-shot command pool for load-time transfers: render-target initial layout
	// transitions, texture mip uploads and static geometry buffers record here
	// and submit on the graphics queue. There is no dedicated transfer queue:
	// the graphics queue consumes the uploads, ordered by barriers, so a second
	// queue would buy no overlap and would need per-resource ownership transfers.
	// Load-time only; the frame loop has its own per-frame pools. Externally
	// synchronized by m_upload_batch_guard (NOT queue_guard): every allocate,
	// record, end and free of an upload command buffer happens under it.
	VkCommandPool upload_pool = VK_NULL_HANDLE;

	// A VkQueue is externally synchronized and three paths submit on the graphics
	// queue: the frame loop, the upload batches and the render-target one-shots.
	// During a level load they run concurrently (loader threads upload while the
	// render thread submits the loading screen), so every vkQueueSubmit2,
	// wait-idle and present takes this lock. It does not cover upload recording
	// (m_upload_batch_guard does); it is held only briefly to submit a closed
	// batch.
	xrCriticalSection queue_guard;

	// Upload timeline semaphore, separate from the per-frame FrameLoopVK.timeline.
	// Every submit signals its own never-repeated value with no reset step, so a
	// host wait runs with queue_guard released: a loader thread waiting for its
	// own submitted work never stalls the render thread's submit/present. Only
	// WaitIdle and the queue-idle recovery in WaitUploadCmd wait on the GPU with
	// queue_guard held. Created/destroyed with upload_pool in
	// CreateDevice/DestroyDevice.
	VkSemaphore upload_timeline = VK_NULL_HANDLE;
	// Highest upload_timeline value reserved: the value the open batch will
	// signal on submit, or the last submitted batch's value when none is open. A
	// batch reserves its value when it opens, so a caller that stamps "my upload
	// retires at most at this value" before submit names a value that will signal:
	// every wait or retire on it flushes the batch first (WaitUploadCmd,
	// FlushUploadBatch). A batch whose submit fails is still signalled
	// (signal-only submit), so no reserved value dangles.
	// std::atomic because VK_TextureRegistry::Release and DestroyStaticBuffer
	// read it without a lock (they must not take one under their own guards); the
	// only writer is the batch-open path, under m_upload_batch_guard.
	std::atomic<u64> upload_timeline_next{0};

	// Batched upload command-buffer API on upload_pool and upload_timeline.
	// Copies from every loader thread record into ONE shared batch command buffer,
	// submitted with a single vkQueueSubmit2 and a single upload_timeline value.
	// A caller's span:
	//
	//   1. AllocateUploadCmd - returns the open batch's command buffer (opening a
	//      batch and reserving its timeline value if none is open) with
	//      m_upload_batch_guard HELD by the calling thread. FALSE (nothing held)
	//      if no command buffer could be allocated.
	//   2. Caller records into it (vkCmdCopyBufferToImage, barriers, ...). The
	//      held batch guard, not queue_guard, serializes recording: a
	//      VkCommandPool is externally synchronized, and every pool operation
	//      (open, record, end, free) happens under that one guard.
	//   3a. SubmitUploadCmdAsync - joins the copy to the batch, releases the
	//       guard, flushes the batch if it is full. Never waits. Takes ownership
	//       of `staging` (committed against the batch's reserved value).
	//   3b. SubmitUploadCmd (synchronous callers: the screenshot read-back) -
	//       joins, closes the batch, releases the guard, submits and returns the
	//       batch's value for WaitUploadCmd. FALSE if that batch failed.
	//   4. WaitUploadCmd(value) - flushes the batch first if `value` is not yet
	//      submitted, then host-waits with NO lock held (finite timeout slices
	//      that re-check for device loss).
	//
	// A span MUST end in 3a or 3b once step 1 returned TRUE, and nothing between
	// 1 and 3 may call back into this API, wait, or take queue_guard first.
	//
	// A batch is flushed (closed and submitted) when ANY of: its staged bytes
	// reach 16 MiB; its copy count reaches 64; BeginFrame/EndFrame (VK_FrameLoop)
	// run; a WaitUploadCmd / StagingAcquire wait / DrainUploads needs a value not
	// yet submitted; DestroyStagingRing discards it at teardown. FlushUploadBatch()
	// is public so code about to destroy resources the batch may name, or to
	// vkDeviceWaitIdle, can force it (DrainUploads also waits for completion).
	//
	// Lock order (outermost first):
	//   queue_guard -> m_upload_batch_guard -> { m_upload_list_guard,
	//                                            m_staging_ring_guard }
	// m_upload_batch_guard is NEVER held while queue_guard is taken: a flush
	// closes the batch under the batch guard, releases it, and only then takes
	// queue_guard to submit the closed batches (strictly in timeline-value order,
	// from the m_upload_closed list). A caller already holding queue_guard (the
	// render-target one-shot, the frame loop) may therefore still enter the span.
	// m_upload_list_guard and m_staging_ring_guard are leaves.
	//
	// Failure: a batch that cannot be ended or submitted is logged once, counted
	// via r5_note_hard_failure and recorded as failed; its reserved value is
	// still signalled by a signal-only submit so no wait or retire hangs.
	// SubmitUploadCmd/WaitUploadCmd return FALSE for that value, and so does the
	// SubmitUploadCmdAsync that triggered the flush. Copies that joined the
	// batch earlier already returned TRUE and are lost; the one counted hard
	// failure reports that.
	//
	// The batch owns the command buffer and frees it once its value has signalled
	// (ReapUploadCmds); callers never free it.
	[[nodiscard]] BOOL AllocateUploadCmd(VkCommandBuffer& out_cmd);
	[[nodiscard]] BOOL SubmitUploadCmd(VkCommandBuffer cmd, u64& out_value);
	[[nodiscard]] BOOL WaitUploadCmd(u64 value);
	// Closes the open batch (if any) and submits every closed batch in value
	// order. Cheap (two atomic loads) when nothing is pending; never waits for
	// the GPU; safe with or without queue_guard held.
	void FlushUploadBatch();
	// FlushUploadBatch, then host-wait until every reserved upload value has
	// signalled. Call it BEFORE the idle wait or the frees on paths that free
	// resources unconditionally (force collects, teardown) or are about to
	// vkDeviceWaitIdle. FALSE only if the wait failed.
	[[nodiscard]] BOOL DrainUploads();
	// The one runtime device idle. Waits out the asynchronous present worker,
	// drains the uploads, then idles the device under queue_guard so no other
	// submit or present overlaps vkDeviceWaitIdle. `why` names the call site in
	// the failure log; a lost device also bumps device_lost. The caller MUST hold
	// no lock: the present worker takes queue_guard, so waiting it out under that
	// lock would deadlock. Not for teardown paths whose open upload batch names
	// resources that are already gone: that batch must be discarded, not flushed
	// (see DestroyDevice). Returns the VkResult of the idle; a failed drain is
	// logged by DrainUploads and does not stop the idle.
	VkResult WaitIdle(const char* why);

	// ---- Persistent staging ring + asynchronous upload submit ----
	//
	// Staging memory comes from a few large persistently mapped chunks,
	// sub-allocated linearly and recycled once the upload timeline has passed the
	// last submit that read them; the submit is never host-waited. That is sound
	// because every consumer (frame loop, residency, buffer reads) runs on the
	// same graphics queue after the upload in submission order, and each upload's
	// final barrier makes the data visible to them; only the staging bytes and the
	// command buffer need a completion proof, which the ring provides.
	//
	// Usage (NO lock held at the acquire - it may block on the GPU):
	//   HWVK.StagingAcquire(bytes, slice); memcpy(slice.mapped, src, bytes);
	//   HWVK.StagingFlush(slice);
	//   VkCommandBuffer cmd;
	//   if (HWVK.AllocateUploadCmd(cmd)) { /* vkCmdCopy*(cmd, slice.buffer, slice.offset ...) + barriers */
	//     ok = HWVK.SubmitUploadCmdAsync(cmd, &slice); } else HWVK.StagingAbandon(slice);
	//   // after SubmitUploadCmdAsync neither `cmd` nor `slice` may be touched again.
	struct StagingChunk;
	struct StagingSlice
	{
		VkBuffer buffer = VK_NULL_HANDLE; // copy source
		VkDeviceSize offset = 0;          // bufferOffset of the slice's first byte; multiple of the copy alignment
		VkDeviceSize size = 0;            // bytes requested
		void* mapped = nullptr;           // CPU pointer to the first byte (write-combined: write only)
		StagingChunk* chunk = nullptr;    // ring-internal
	};
	// Reserves `bytes` of staging. May block on the GPU finishing an earlier
	// upload (flushing the pending batch first if the awaited value is not yet
	// submitted), so the caller must hold NO lock (queue_guard and the batch guard
	// in particular). FALSE only if a chunk could not be created or the wait
	// failed (device lost). The slice is the caller's until
	// SubmitUploadCmdAsync/StagingAbandon.
	[[nodiscard]] BOOL StagingAcquire(VkDeviceSize bytes, StagingSlice& out);
	// Makes CPU writes to the slice visible to the device (no-op on coherent memory).
	void StagingFlush(const StagingSlice& slice);
	// Gives back a slice whose copy was never submitted.
	void StagingAbandon(StagingSlice& slice);
	// Ends the caller's span (see the batched API above) WITHOUT waiting. The
	// caller holds no lock of its own (it may hold queue_guard); the batch guard
	// taken by AllocateUploadCmd is released here. Takes ownership of `cmd` and
	// `staging` (null for upload commands with no staging) on BOTH outcomes: the
	// slice is committed against the batch's reserved value and recycles once the
	// timeline reaches it. Returns TRUE when the copy joined the batch; FALSE
	// only when this very call flushed the full batch and that batch failed to
	// submit.
	BOOL SubmitUploadCmdAsync(VkCommandBuffer cmd, StagingSlice* staging);
	// Declares that the open upload span copied into a vertex/index buffer (call
	// between AllocateUploadCmd and SubmitUploadCmdAsync/SubmitUploadCmd, batch
	// guard held). The batch then records ONE TRANSFER_WRITE ->
	// VERTEX_ATTRIBUTE_READ|INDEX_READ memory barrier before vkEndCommandBuffer
	// instead of one per copy: the buffers are read only by later submissions, so
	// a single end-of-batch barrier orders them identically.
	void NoteUploadedGeometryBuffer() { m_upload_geometry_barrier_pending = true; }
	// Pipeline stages that may consume a freshly uploaded image: the destination
	// scope of an upload's final barrier (narrower than ALL_COMMANDS). Every
	// shader stage that can sample it, plus TRANSFER (the umbrella over
	// copy/blit/resolve/clear) for transfer readers. Pair with
	// SHADER_SAMPLED_READ (| TRANSFER_READ). Uploads are not host-waited, so this
	// scope orders every consumer after the copy: a missing stage is a race.
	// Compute and geometry shaders always exist on this device; tessellation
	// stages only when the feature was enabled.
	VkPipelineStageFlags2 UploadConsumerStages() const
	{
		VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
			VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
			VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		if (has_tessellation)
			stages |= VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
				VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
		return stages;
	}

	// Static geometry buffers. The shared layer holds only the VkBuffer handle
	// (no allocation record), so the allocation lives here, as VK_TextureRegistry
	// does for images.
	void RegisterStaticBuffer(VkBuffer buffer, VmaAllocation alloc);
	// Retires against the frame timeline; CollectStaticBuffers frees it.
	void DestroyStaticBuffer(VkBuffer buffer);
	// force = TRUE ignores the timeline and frees everything retired; legal only
	// with the device idle (a level transition), never mid-frame.
	void CollectStaticBuffers(BOOL force = FALSE);
	void DestroyAllStaticBuffers();
	// Live/retired counts and bytes, for the leak dump on allocation failure.
	void StaticBufferStats(u32& live, u32& retired, u64& bytes) const;

	// Largest DEVICE_LOCAL heap's raw VmaBudget. Shared by HeapPressureSkip and
	// the residency controller so both read the same heap/budget/usage. FALSE
	// (outputs left 0) before vma_allocator exists.
	BOOL LargestDeviceLocalHeapBudget(u64& out_budget, u64& out_usage, u64* out_internal_slack = nullptr);
	// EFFECTIVE STREAMING TARGET: the soft ceiling the demand-aware residency
	// controller (vkResidency.cpp) steers usage toward.
	//
	//   default    = raw VmaBudget::budget - reserve (VK_StreamingReserve), >= 0
	//   ceiling    = VkMemoryHeap::size * r__vk_streaming_budget (fixed physical size)
	//   out_target = min(default, ceiling)
	//
	// `default` is the driver's live budget minus the reserve (swapchain footprint
	// and a fixed safety margin; render-target bytes are already inside `usage`
	// and staging is host memory, see VK_StreamingReserve), so it reacts to
	// external VRAM pressure. `ceiling` stops a driver that briefly over-reports
	// its budget from pushing the target past a fixed fraction of physical VRAM.
	// out_physical_target tells the terms apart: out_target < out_physical_target
	// means the live-budget default is binding. out_reserve gives the reserve by
	// component.
	//
	// SOFT target, not a cap. Fixed allocations (render targets, static buffers,
	// swapchain, constant rings) are not demotable; if they alone exceed it the
	// controller must stay bounded rather than demote every texture chasing an
	// unreachable number (see the soft-target invariant in vkResidency.cpp).
	// Nothing here enforces the target.
	//
	// HeapPressureSkip does NOT decide from it (a load-time mip decision cannot be
	// undone, so that gate reads the raw budget); it reads out_target,
	// out_physical_target and out_reserve only for its band-change log line. The
	// trailing out_heap_size / out_budget_fraction / out_staging_* outputs expose
	// values already computed here so that line does not re-derive them.
	BOOL DeviceLocalStreamingBudget(u64& out_target, u64& out_usage,
	                                u64* out_raw_budget = nullptr, u64* out_internal_slack = nullptr,
	                                u64* out_physical_target = nullptr,
	                                VK_StreamingReserve* out_reserve = nullptr,
	                                u64* out_heap_size = nullptr, float* out_budget_fraction = nullptr,
	                                u64* out_staging_current = nullptr, u64* out_staging_peak = nullptr);

	// VMA block occupancy of the same heap: shows whether demotion slack is
	// trapped inside mixed live blocks (non-empty, so the driver cannot reclaim
	// them) or sits in blocks VMA could return. vmaCalculateStatistics walks every
	// allocation, so callers MUST throttle (residency's ~1 Hz gauge, never
	// per-draw).
	BOOL DeviceLocalBlockStats(u32& out_block_count, u32& out_alloc_count, u64& out_block_bytes, u64& out_alloc_bytes);

	// Read-only snapshot of the memory quantities VK_HW owns, taken once per
	// reset phase. Static-buffer and staging fields are coherent within their
	// guards; the VMA counters and the separate owner domains
	// (VK_RenderTargets::SnapshotMemory, VK_TextureRegistry::SnapshotMemory,
	// r5_vk_residency_telemetry) are each one sample, not globally atomic.
	// vma_valid is TRUE only when vma_allocator and physical_device exist and a
	// DEVICE_LOCAL heap was selected; otherwise every vma_* field keeps its zero
	// default, distinct from a selected heap that reports zero usage.
	struct ResetMemorySnapshot
	{
		BOOL vma_valid = FALSE;
		u32 vma_heap = 0;
		u32 vma_block_count = 0;
		u32 vma_allocation_count = 0;
		u32 static_live_count = 0;
		u32 static_retired_count = 0;
		u64 vma_usage = 0;
		u64 vma_budget = 0;
		u64 vma_block_bytes = 0;
		u64 vma_allocation_bytes = 0;
		u64 vma_slack_bytes = 0;
		u64 static_live_bytes = 0;
		u64 static_retired_bytes = 0;
		u64 staging_current_bytes = 0;
		u64 staging_peak_bytes = 0;
	};
	// Selects the current physical_device's largest DEVICE_LOCAL heap directly
	// (not device_local_heap_index or its non-device-local fallback, which
	// LargestDeviceLocalHeapBudget/DeviceLocalBlockStats use; normally the same
	// heap) and reads vmaGetHeapBudgets once for it.
	ResetMemorySnapshot SnapshotResetMemory() const;

	// Extra top-mip skip the texture loader applies now, from device-heap
	// pressure. R4 needs none: WDDM pages device memory, so an oversubscribed
	// D3D11 texture set degrades into bus traffic. Vulkan reports the real budget,
	// vmaCreateImage fails outright, and an optimal-tiling image often cannot be
	// placed in host memory (memoryTypeBits is the driver's call). R5 therefore
	// stays inside the budget by loading smaller mips once the heap fills.
	//
	// Reads the RAW driver budget, not the physical target above: the loader
	// cannot undo a mip decision, so driving it from the lower target would let
	// load ORDER decide which textures stay blurred forever. Latched into bands
	// with downward hysteresis so driver budget jitter cannot flap it mid-load.
	// Safe to call from several loader threads at once.
	u32 HeapPressureSkip();
	// One-shot dump of the memory types, so a logged memoryTypeBits mask can be
	// decoded.
	void LogMemoryTypes();

	[[nodiscard]] BOOL CreateInstance(BOOL enable_validation);
	// Full bring-up: surface, physical device, logical device, queues, swapchain.
	[[nodiscard]] BOOL CreateDevice(HWND hwnd, u32 width, u32 height);
	// WSI surface-loss recovery: destroys the swapchain (it cannot outlive its
	// surface) and the dead VkSurfaceKHR, creates a fresh Win32 surface on the
	// same hwnd and re-validates present support on the selected queue family.
	// The instance and devices are untouched; only the surface and swapchain are
	// presumed lost. The caller (CRenderDeviceRenderR5::RecreateSwapchain) still
	// calls CreateSwapchain; this only replaces `surface`.
	[[nodiscard]] BOOL RecreateSurface(HWND hwnd);
	// Also handles resize: passes the old swapchain to vkCreateSwapchainKHR.
	// relatch_hdr10_request: TRUE re-reads ps_r4_hdr10_on (full rebuild, which
	// also recreates the render targets that read it); FALSE keeps the request
	// the live swapchain was created with (in-place rebuild, targets kept).
	[[nodiscard]] BOOL CreateSwapchain(u32 width, u32 height, BOOL relatch_hdr10_request = TRUE);
	// Cheap preflight for CreateSwapchain's surface-capability refusals (image
	// usage, composite alpha): FALSE when the existing surface cannot back the
	// swapchain, so a caller can decline before destroying anything. TRUE when
	// supported or when the surface is lost/unqueryable (the rebuild decides).
	// log_reason logs the refusal at Error severity.
	[[nodiscard]] BOOL SwapchainRequestSupported(BOOL log_reason = FALSE) const;
	// Swapchain-only rebuild: TRUE iff the replacement swapchain has the same
	// extent/format/colour space/image count as the one it replaced (see the
	// definition for the preconditions and the FALSE contract).
	[[nodiscard]] BOOL RebuildSwapchainSameShape(u32 width, u32 height);
	void DestroySwapchain();
	void DestroyDevice();

	// Standalone probe for renderer-list support checks: can a Vulkan 1.3 device
	// with the features R5 requires be created? Leaves no state behind.
	static BOOL test_hw();

	// VK_NULL_HANDLE on failure, after logging what failed and for which shader.
	// Every stage goes through here (shader traits, and create_shader_vk for
	// vs/ps/gs). It also classifies the fragment stage's kill/demote usage and
	// mints the module's identity number (m_module_records), because this is the
	// one place the raw SPIR-V words are in hand.
	[[nodiscard]] VkShaderModule CreateShaderModule(const void* spv, size_t spv_size, LPCSTR debug_name);

	// TRUE if the module contains OpKill/OpTerminateInvocation/
	// OpDemoteToHelperInvocation(EXT) (an alpha-tested PS such as
	// shadow_direct_base_aref.ps) or a BuiltIn FragDepth decoration (an SV_Depth
	// writer such as models_scope_zwrite.ps). Either affects the depth
	// attachment, so the pipeline builder must never strip that fragment stage
	// even with zero colour attachments bound. FALSE for a module
	// CreateShaderModule has not classified (non-fragment stages,
	// VK_NULL_HANDLE); that is the safe answer because the builder only OMITS a
	// fragment stage on the strength of it.
	bool ModuleHasDiscard(VkShaderModule m) const;

	// The module writes SV_ShadingRate (the PrimitiveShadingRateKHR built-in).
	bool ModuleWritesShadingRate(VkShaderModule m) const;

	// Bit i set = the fragment module writes colour output Location i (an Output
	// OpVariable decorated Location, arrays expanded to every location they
	// cover): the SV_Target slots the PS declares. ~0u means "unknown, do not
	// mask": no record, a non-fragment module, or an output interface the scan
	// does not model (struct-typed or undecorated). Recorded from the SPIR-V in
	// CreateShaderModule, so it is a pure function of the module the PSO cache
	// key's ps_id already names. VK_NULL_HANDLE answers 0.
	u32 ModuleFragmentOutputMask(VkShaderModule m) const;

	// The identity number CreateShaderModule minted for this module, as printed
	// by its "VK module:" record. 0 for VK_NULL_HANDLE and for a handle this
	// device never created, so the pipeline record can say "module unknown"
	// rather than name module 0 as if real. Pipeline records carry these numbers
	// because a corpus name is not unique across option sets.
	u32 ModuleId(VkShaderModule m) const;

	// The rewritten SPIR-V CreatePatchedFragment would turn into a module, for a
	// caller that passes it inline (has_maintenance5). Same inputs, rewrites and
	// out_filled / out_stripped meaning as CreatePatchedFragment. Returns TRUE
	// with the words in out_words when at least one rewrite ran; FALSE (out_words
	// cleared) when the unpatched module should be used. *out_padded = the
	// narrow-input padding pass ran. *out_retarget_digest = non-zero when the
	// Location retarget ran (a hash of its rewrite set, folded into the pipeline
	// identity), 0 when the pair agreed.
	[[nodiscard]] bool BuildPatchedFragmentWords(VkShaderModule producer, VkShaderModule ps, bool match_iface,
	                                             bool strip_color_outputs, xr_vector<u32>& out_words,
	                                             u32* out_filled, bool* out_stripped,
	                                             bool* out_padded = nullptr,
	                                             u64* out_retarget_digest = nullptr) const;

	// A fragment module for (producer, ps) rewritten for one pipeline build, or
	// VK_NULL_HANDLE when nothing needs rewriting (the common case, and any
	// interface the scans do not model). `producer` is the last pre-rasterisation
	// stage: the geometry module if present, else tessellation-evaluation, else
	// vertex. Up to four rewrites, in this order, share one new module (see
	// vkInterfaceFill.h):
	//  - match_iface: pixel inputs are retargeted to the Location D3D11's
	//    register linkage feeds them from, when FXC's register assignment of the
	//    two stages disagrees with DXC's declaration-order Locations (needs the
	//    stages' HLSL origin from NoteShaderOrigin, and d3dcompiler_47);
	//  - match_iface: every user-defined input the producer does not write
	//    becomes a zero-initialised Private variable (D3D11 reads an unmatched
	//    input as zero; Vulkan leaves it undefined, VUID-RuntimeSpirv-OpEntryPoint-08743);
	//  - match_iface: a vector input wider than the producer output at the same
	//    Location is read narrow and padded with zeros;
	//  - strip_color_outputs: the colour Output variables become Private (a scope
	//    with no colour attachment, whose alpha-tested caster stage must stay for
	//    its discard).
	// match_iface is FALSE only for a pipeline with no producer module. The
	// returned module is NEW: the caller owns it and destroys it with
	// vkDestroyShaderModule after the pipeline create call; it has no record, uid
	// or pipeline-cache entry. *out_filled = bitmask of zero-filled Locations,
	// *out_stripped = the colour outputs were removed.
	[[nodiscard]] VkShaderModule CreatePatchedFragment(VkShaderModule producer, VkShaderModule ps, bool match_iface,
	                                                   bool strip_color_outputs, u32* out_filled,
	                                                   bool* out_stripped, u64* out_retarget_digest = nullptr) const;

	// Where a shader module's SPIR-V came from, recorded by CRender::shader_compile
	// just before it creates the module: the raw HLSL the D3D11 renderer would
	// have compiled (source, entry, target profile, defines). The pipeline build
	// needs it to ask FXC how D3D11 would have linked a pair of stages (see
	// CreatePatchedFragment); a module with no noted origin is never retargeted.
	// Keyed by the SPIR-V bytes, so it survives module destroy/recreate. Cheap
	// when the origin is known; thread-safe. Only vertex, pixel, geometry and
	// domain stages are kept, and only when d3dcompiler_47 loads.
	void NoteShaderOrigin(const void* spv, size_t spv_size, LPCSTR name, const void* source, size_t source_len,
	                      LPCSTR entry, LPCSTR target,
	                      const xr_vector<std::pair<shared_str, shared_str>>& defines) const;

	// Cumulative counters of the FXC register-linkage work (see
	// CreatePatchedFragment), for PlotFrameTelemetry and the per-level summary.
	struct FxcLinkStats
	{
		u32 pairs_retargeted = 0;   // distinct (producer, pixel) SPIR-V pairs whose inputs were moved
		u32 pairs_unresolved = 0;   // distinct pairs where some input could not be mapped (or FXC failed)
		u32 pairs_no_origin = 0;    // pairs that needed FXC but a stage had no recorded origin
		u32 pipelines_retargeted = 0;           // pipelines built with a retargeted pixel stage
		u32 pipelines_filled_after_ds_gs = 0;   // pipelines whose pixel stage was zero-filled behind a DS/GS
		u32 fxc_compiles = 0;       // FXC compiles run (D3DCompile calls)
		u32 fxc_cache_hits = 0;     // signatures served from memory or disk instead of a compile
		u32 fxc_failures = 0;       // FXC compiles that failed
		u32 gate_builtin = 0;       // pairs the gate sent to FXC for a BuiltIn ordering difference
		u32 gate_interp = 0;        // pairs the gate sent to FXC for an interpolation-mode difference
		u32 inputs_parked = 0;      // unconsumed pixel inputs moved aside so a real move could land
	};
	FxcLinkStats GetFxcLinkStats() const;

	// A pipeline was built from a patched pixel stage: `retargeted` = the
	// Location retarget ran, `filled_after_ds_gs` = a zero-fill ran with a
	// geometry or tessellation stage in front of the pixel stage.
	void NoteInterfaceLink(bool retargeted, bool filled_after_ds_gs) const;

	// Logs one "VK FXC link:" summary line to the dedicated log when the
	// counters moved and have been still for a few seconds (a level's shader and
	// pipeline burst is over), or at once with `force`. Call once a frame.
	void PollFxcLinkSummary(bool force = false) const;

	// Monotonic 64-bit identity of a live module; 0 for VK_NULL_HANDLE and for a
	// handle with no record. Unlike the handle it is never reused: a driver
	// recycles VkShaderModule values, so a pipeline or layout cache keyed on the
	// handle could hand a destroyed module's pipeline to its successor.
	// VK_PipelineManager keys on these. ModuleUids resolves n handles under one
	// lock acquisition (out[i] = uid of in[i]).
	u64 ModuleUid(VkShaderModule m) const;
	void ModuleUids(const VkShaderModule* in, u64* out, u32 n) const;

	// vkDestroyShaderModule for a module CreateShaderModule made: drops its record,
	// purges every pipeline-manager entry built from it, then destroys it.
	// Null-safe. Destroy sites should come through here; a direct
	// vkDestroyShaderModule is safe (the next CreateShaderModule handed the same
	// handle value notices the stale record and purges then, and a stale uid
	// never matches the new module) but leaves the record and PSOs until then.
	//
	// The actual vkDestroyShaderModule is DEFERRED to a retire list: a pipeline
	// create reading this module runs without the manager's lock, so the module
	// must stay alive until that call returns
	// (VUID-vkDestroyShaderModule-module-00697). The destroy never waits: it
	// queues the module and tries to flush. A flush that finds a create in flight
	// leaves the list for the next one, at VK_FrameLoop::BeginFrame or the next
	// DestroyShaderModule; it is forced only in DestroyDevice, where the device
	// is idle.
	void DestroyShaderModule(VkShaderModule m);
	// Destroys the deferred modules while no pipeline create is in flight. Not
	// forced: a create running now leaves them queued (try-lock, never waits).
	// force = TRUE waits for in-flight creates and is for device teardown only.
	// Cheap (one atomic load) when nothing is retired. Must not be called from
	// inside a pipeline create (PipelineManagerVK build gate held).
	void FlushRetiredShaderModules(BOOL force = FALSE);

	// The bookkeeping half of DestroyShaderModule, for a caller that destroys the
	// module itself (or whose module is already gone). Idempotent.
	void ForgetShaderModule(VkShaderModule m);

	// Validation-layer message counts live in RenderDebug::Census(). device_lost
	// and surface_lost are driven by VkResult checks at submit/present, not the
	// validation callback.
	// Atomic (relaxed): bumped lock-free from loader threads (WaitUploadCmd,
	// SubmitUploadCmdAsync) and the render thread; a statistic that orders nothing.
	std::atomic<u32> device_lost{0};
	// Occurrence count for VK_ERROR_SURFACE_LOST_KHR across the WSI call sites;
	// surface_recreate_pending drives the recovery.
	// Atomic: bumped on the render thread, read by the exit-summary/crash report
	// from whichever thread runs it.
	std::atomic<u32> surface_lost{0};

	// Unrecoverable resource-creation failures (render targets, pipelines,
	// descriptor/pipeline layouts): the whole-run total, never reset. It stays
	// live regardless of any log setting: every hard-failure site pairs its
	// one-shot RendererLog(Resource, Error, MainAndDedicated) line, which names
	// only the first failure of its kind, with an unconditional
	// r5_note_hard_failure() call that counts them all.
	// Atomic (relaxed): failures are reported from loader/worker threads as well
	// as the render thread.
	std::atomic<u32> hard_failures{0};
	// Identity of the FIRST hard failure this run, nullptr until one hits. Later
	// failures are usually consequences of it (a missing render target cascades
	// into pipelines that reference it), so they never overwrite it. Always a
	// string literal: r5_note_hard_failure stores the pointer, which is read at
	// shutdown/on-command long after the failing frame is gone. Atomic so the
	// first-wins latch (compare_exchange in r5_note_hard_failure) and unlocked
	// readers agree across threads.
	std::atomic<LPCSTR> hard_failure_first{nullptr};

	// ---- Occlusion queries ------------------------------------
	// THREADING: every method below runs on the render thread only, the thread
	// that drives VK_FrameLoop::BeginFrame/EndFrame (CRenderDeviceRenderR5
	// Begin()/End()). No lock: per-slot bookkeeping is single-writer.
	//
	// A query is issued into the CURRENT frame slot (FrameLoopVK.frame_index)
	// between BeginFrame and EndFrame, and its result is readable only after that
	// slot's submit has completed on the GPU, i.e. two frames later. Everything
	// below is a safe no-op that reports "unavailable" when the pool does not
	// exist (creation failed).
	//
	// Begin/End of one query must be recorded in the SAME render-pass instance (a
	// query begun inside a rendering scope ends in it) and must not nest with
	// another occlusion query: callers bracket exactly one draw.
	VkQueryPool occq_pool = VK_NULL_HANDLE;
	// Per frame slot, current use. used = queries issued since the slot's reset
	// was recorded; submitted = EndFrame submitted this use's command buffer (set
	// ONLY after vkQueueSubmit2 succeeded: a use whose vkEndCommandBuffer failed
	// never executes its reset or queries, so its pool range still holds the
	// previous use); epoch = FrameLoopVK.timeline_epoch when the use started (a
	// swapchain/frame-loop Create() bumps the epoch and restarts the timeline
	// values, so an older-epoch entry must never be harvested); harvested = the
	// slot's previous use was already read (BeginFrame can return FALSE after its
	// wait and be retried).
	u32 occq_used[R5_FRAMES_IN_FLIGHT] = {};
	bool occq_submitted[R5_FRAMES_IN_FLIGHT] = {};
	u64 occq_epoch[R5_FRAMES_IN_FLIGHT] = {};
	bool occq_harvested[R5_FRAMES_IN_FLIGHT] = {};
	// OccqCancel marks, one bit per query of the slot's current use.
	u64 occq_invalid[R5_FRAMES_IN_FLIGHT][R5_OCCQ_PER_SLOT / 64] = {};
	// Result cache of the last harvest, indexed by the query index OccqBegin
	// returned for that use. Filled by OccqCollectSlot (BeginFrame), read through
	// OccqHarvest. Survives the slot's reset (the reset for the NEW use is
	// recorded in the same BeginFrame, after the collect).
	EOccqResult occq_result[R5_OCCQ_PER_SLOT] = {};
	// Raw sample counts of the last harvest, parallel to occq_result; meaningful
	// only where the result is not Invalid.
	u64 occq_raw_samples[R5_OCCQ_PER_SLOT] = {};
	u32 occq_result_count = 0;
	u32 occq_harvest_slot = R5_OCCQ_NONE; // slot occq_result belongs to
	u64 occq_result_epoch = 0;
	// Per slot, the CURRENT use: the frame its reset was recorded in and whether
	// that reset was the GPU command (no host reset support) rather than the
	// host call. Moved into occq_harvest_info when the use is harvested.
	u32 occq_reset_frame[R5_FRAMES_IN_FLIGHT] = {};
	bool occq_reset_cmd[R5_FRAMES_IN_FLIGHT] = {};
	VK_OccqHarvestInfo occq_harvest_info;
	const VK_OccqHarvestInfo& OccqHarvestInfo() const { return occq_harvest_info; }

	// TRUE when the pool exists. FALSE = every primitive is a no-op.
	bool OccqAvailable() const { return VK_NULL_HANDLE != occq_pool; }

	// Resets the slot's whole range (on the host with vkResetQueryPool when
	// has_host_query_reset, else by recording vkCmdResetQueryPool), zeroes the
	// slot's current-use bookkeeping (used, submitted, harvested, cancel marks)
	// and stamps its epoch. Called by BeginFrame, outside any render scope and
	// not gated on RenderDebug::Enabled().
	void OccqResetSlot(VkCommandBuffer cmd, u32 slot);

	// vkCmdBeginQuery on the next free query of the current slot; returns its
	// index (0..R5_OCCQ_PER_SLOT-1) or R5_OCCQ_NONE (no pool, no open frame, or
	// the slot's queries are used up).
	u32 OccqBegin(VkCommandBuffer cmd);
	// vkCmdEndQuery for an index OccqBegin returned. R5_OCCQ_NONE is a no-op.
	void OccqEnd(VkCommandBuffer cmd, u32 idx);
	// The bracketed draw recorded nothing (PrepareDrawVK refused it, etc.), so
	// its query reads 0 samples, which would wrongly mean "hidden". Marks the
	// query of the CURRENT use invalid so the harvest reports Invalid; the
	// begin/end stay recorded. R5_OCCQ_NONE / out-of-range is a no-op.
	void OccqCancel(u32 idx);

	// Called by EndFrame right after vkQueueSubmit2 succeeded and
	// frames[slot].timeline_value was stored.
	void OccqNoteSubmitted(u32 slot);

	// Non-blocking: TRUE iff the slot's current-or-last use was submitted in the
	// current timeline epoch and the frame timeline semaphore has reached
	// frames[slot].timeline_value. The only safe "results are final" test: query
	// availability alone proves nothing, because until the GPU executes a use's
	// reset the slot's pool range still holds the previous use's results.
	bool OccqSlotComplete(u32 slot);

	// BeginFrame only, right after the slot's timeline wait and BEFORE
	// OccqResetSlot: reads the slot's previous use with ONE vkGetQueryPoolResults
	// (64-bit, WITH_AVAILABILITY, no WAIT) into occq_result. Idempotent per slot
	// use (occq_harvested): a retried BeginFrame keeps the cached results.
	void OccqCollectSlot(u32 slot);

	// The slot whose previous use the last BeginFrame harvested (the slot it just
	// acquired). R5_OCCQ_NONE before the first harvest and after a frame-loop
	// Create()/device teardown.
	u32 OccqHarvestSlot() const { return occq_harvest_slot; }

	// Copies the cached harvest of `slot` into out[0..n): out[i] = outcome of
	// query i of that use; returns the entry count (0 = nothing to apply: slot is
	// not the harvested one, nothing issued, the use never submitted, the epoch
	// changed, or no pool). Repeatable: a second call returns the same cached
	// entries, so a retried Begin is harmless; the caller must apply a given
	// harvest once per frame.
	u32 OccqHarvest(u32 slot, EOccqResult* out, u32 n_max) const;

	// Same contract as OccqHarvest, for the raw vkGetQueryPoolResults sample
	// counts (diagnostics only; meaningful where OccqHarvest's out[i] is not
	// Invalid). A non-precise query's count is any non-zero value, so consumers
	// must not threshold it.
	u32 OccqRawSamples(u32 slot, u64* out, u32 n_max) const;

	// Drops all slot bookkeeping and the result cache (frame-loop Create, device
	// teardown).
	void OccqClearBookkeeping();

	// Transient load-time staging buffers (VK_TextureRegistry::Upload/
	// UploadPayload in vkTexture.cpp, r5_create_static_buffer in
	// vkBufferUtils.cpp) each vmaCreateBuffer + vmaDestroyBuffer within one call
	// on the calling loader thread, so there is no registry to walk. Each site
	// brackets the lifetime with NoteStagingAlloc/NoteStagingFree;
	// StagingPeakBytes() is the highest concurrent total this run (never reset).
	// Loader threads race the pair, so m_staging_guard (load-time only) protects
	// it, keeping the per-frame instrumentation paths lock-free.
	void NoteStagingAlloc(u64 bytes);
	void NoteStagingFree(u64 bytes);
	u64 StagingPeakBytes() const;
	u64 StagingCurrentBytes() const;
	// Bytes StagingAcquire handed out since the last call (requested sizes, not
	// alignment padding), then reset: per-frame upload volume for telemetry.
	// StagingCurrentBytes is allocated capacity and does not track it.
	u64 StagingTakeAcquiredBytes();

	// TRUE when an optimal-tiling image of this colour format can carry
	// VK_IMAGE_USAGE_STORAGE_BIT: the format reports
	// VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT and, outside the core storage set
	// (everything but RGBA8, RGBA16 UINT/SINT/SFLOAT and the 32-bit-channel
	// formats), has_storage_ext_formats is set.
	BOOL FormatSupportsStorageImage(VkFormat format) const;

private:
	// Destroys dummy_buffer and its views; idempotent. Device idle / creation failure only.
	void DestroyDummyBuffer();
	BOOL SelectPhysicalDevice();
	BOOL SelectQueueFamilies();

	// CreateDevice's steps, in call order (vkDeviceInit.cpp). DeviceCreateState
	// carries what they share: the feature chain, the extension list and the probe
	// results. A BOOL step has logged why and returned FALSE when device creation
	// cannot continue.
	struct DeviceCreateState;
	BOOL CreateDeviceSelectAdapter(HWND hwnd);
	void CreateDeviceCoreFeatures(DeviceCreateState& s);
	void CreateDeviceOptionalFeatureBits(DeviceCreateState& s);
	void CreateDeviceBaseExtensions(DeviceCreateState& s);
	void CreateDeviceOptionalExtensions(DeviceCreateState& s);
	void CreateDeviceFinalExtensions(DeviceCreateState& s);
	BOOL CreateDeviceLogical(DeviceCreateState& s);
	void CreateDeviceReportFeatures(DeviceCreateState& s);
	BOOL CreateDevicePushDescriptors();
	BOOL CreateDeviceDepthStencilFormat();
	BOOL CreateDeviceAllocator(DeviceCreateState& s);
	BOOL CreateDevicePoolsAndDefaults();

	struct RetiredBuffer
	{
		VkBuffer buffer;
		u64 timeline_value;
		// upload_timeline value at retire time: the buffer's own (possibly in
		// flight) staging copy was submitted at or before it, so the free also
		// waits for the upload timeline to reach it.
		u64 upload_value;
	};

	xr_unordered_map<VkBuffer, VmaAllocation> m_static_buffers;
	xr_vector<RetiredBuffer> m_retired_buffers;
	// Membership mirror of m_retired_buffers (same guard) that makes the
	// double-destroy check in DestroyStaticBuffer O(1); inserted with the
	// push_back, erased when CollectStaticBuffers reaps the entry.
	xr_unordered_set<VkBuffer> m_retired_buffer_set;

	// Staging ring storage (see StagingAcquire). m_staging_ring_guard is a leaf
	// lock held only around ring bookkeeping, never across a GPU wait. Lock order
	// where both are taken: queue_guard -> m_upload_batch_guard ->
	// m_staging_ring_guard (StagingCommit runs inside an upload span).
	xr_vector<StagingChunk*> m_staging_chunks;
	StagingChunk* m_staging_current = nullptr;
	xrCriticalSection m_staging_ring_guard;

	// ---- Upload batch state; lock order documented at the API ----
	static constexpr u32 k_upload_batch_max_copies = 64;
	static constexpr u64 k_upload_batch_max_bytes = u64(16) << 20;
	// The open batch: a command buffer in the recording state plus the timeline
	// value it will signal; cmd == VK_NULL_HANDLE means none is open. Guarded by
	// m_upload_batch_guard, which also externally synchronizes upload_pool.
	struct UploadBatch
	{
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		u64 value = 0;
		u32 copies = 0;
		u64 bytes = 0; // staged bytes joined so far
	};
	xrCriticalSection m_upload_batch_guard;
	UploadBatch m_upload_batch;
	// A copy into a vertex/index buffer joined the open batch (batch guard).
	bool m_upload_geometry_barrier_pending = false;
	// A batch whose recording is ended and that waits for its submit. Values
	// strictly increase along the deque (batches close in the order they open,
	// one open at a time), so submitting from the front keeps submit order ==
	// timeline-value order.
	struct ClosedUploadBatch
	{
		u64 value;
		VkCommandBuffer cmd;
		bool end_failed; // vkEndCommandBuffer failed: never submittable
	};
	// Submitted upload command buffers awaiting a completion proof before they
	// can be freed, in strictly increasing value order (a failed batch is here
	// too once its signal-only submit lands).
	struct PendingUploadCmd
	{
		u64 value;
		VkCommandBuffer cmd;
	};
	// Leaf lock for the three containers below. Never held across a Vulkan call
	// that can block, nor while taking queue_guard or the batch guard.
	xrCriticalSection m_upload_list_guard;
	xr_deque<ClosedUploadBatch> m_upload_closed;
	xr_deque<PendingUploadCmd> m_pending_upload_cmds;
	// Values whose batch failed to end/submit (bounded; overflow latches
	// m_upload_dead). Consulted by SubmitUploadCmd/WaitUploadCmd.
	xr_vector<u64> m_upload_failed_values;
	// Closed-but-not-yet-submitted batch count, decremented AFTER the submit so 0
	// means every closed batch has reached the queue; lets
	// SubmitClosedUploadBatches skip queue_guard when idle.
	std::atomic<u32> m_upload_closed_count{0};
	// Highest value whose batch has been submitted (or failed and signalled).
	// upload_timeline_next > this <=> a batch is open or closed but not yet on
	// the queue.
	std::atomic<u64> m_upload_submitted{0};
	std::atomic<u32> m_upload_failed_count{0};
	// A failed batch and its signal-only recovery both failed (or the failed list
	// overflowed): waits fail fast instead of waiting for a value that may never
	// signal. Cleared by CreateDevice.
	std::atomic<bool> m_upload_dead{false};

	// Batch guard held, batch open: end recording, move it to m_upload_closed.
	void CloseUploadBatchLocked();
	// Submits every closed batch in value order under queue_guard (taken here,
	// recursive if the caller holds it). The batch guard must NOT be held.
	void SubmitClosedUploadBatches();
	// queue_guard held: submit one closed batch (or fail it) and publish it.
	void SubmitUploadBatchLocked(const ClosedUploadBatch& b);
	// queue_guard held: signal-only submit of `value` after its batch failed.
	BOOL SignalUploadValueLocked(u64 value);
	BOOL UploadValueFailed(u64 value);
	// Batch guard held (AllocateUploadCmd reaps when it opens a batch).
	void ReapUploadCmds();
	// Records that `slice`'s copy joined the batch reserving `value`; the slice
	// recycles once the upload timeline reaches value. Clears the slice. Batch
	// guard held.
	void StagingCommit(StagingSlice& slice, u64 value);
	// Teardown only, device idle: discards every unsubmitted/pending upload
	// command buffer without submitting (the resources they name may be gone) and
	// frees every chunk.
	void DiscardUploadBatches();
	void DestroyStagingRing();
	// vkDeviceWaitIdle under queue_guard, with the lost-device count and the
	// failure log. The tail of WaitIdle, and the whole idle of DestroyDevice,
	// which must not drain.
	VkResult IdleDeviceLocked(const char* why);
	StagingChunk* CreateStagingChunk(VkDeviceSize capacity, bool transient); // ring guard held
	mutable xrCriticalSection m_static_buffer_guard;

	// What CreateShaderModule learned about each module it returned, keyed by the
	// handle. DestroyShaderModule/ForgetShaderModule erase the entry (the
	// SH_Atomic.cpp shader-resource destructors route through it). A destroy that
	// bypasses them leaves a stale entry, which is harmless by identity: every
	// record carries a never-reused `uid` that the pipeline manager keys on, and
	// a recycled handle value overwrites the stale record in CreateShaderModule
	// with a fresh uid (purging the old uid's pipelines there).
	struct ModuleRecord
	{
		// OpKill/OpTerminateInvocation/OpDemoteToHelperInvocation(EXT) present in
		// the SPIR-V; see ModuleHasDiscard.
		bool discards = false;
		// See ModuleWritesShadingRate.
		bool writes_shading_rate = false;
		// Colour output locations a fragment module writes; see
		// ModuleFragmentOutputMask. ~0u = unknown.
		u32 frag_outputs = ~0u;
		// Vertex module: Location bitmask of its user-defined outputs
		// (R5_IFACE_UNKNOWN = not modelled, reads as "writes everything").
		u32 vs_outputs = ~0u;
		// Vertex module: component count it writes per Location (0 = none, 1..4,
		// 0xFF = not modelled, the default).
		u8 vs_output_comps[32];
		// Fragment module: Location bitmask of the inputs the interface zero-fill
		// can rewrite, their component counts per Location (0 = none), and the
		// words (as handed to the driver) the pipeline-time rewrites start from.
		// Empty/0 when there is nothing to rewrite.
		u32 fill_candidates = 0;
		u8 ps_input_comps[32];
		std::shared_ptr<const xr_vector<u32>> fragment_words;
		// Producer (vertex, tessellation-evaluation, geometry): user Output
		// variables; fragment: user Input variables, with their HLSL semantics for
		// the FXC register-linkage retarget. Null for other stages and for a module
		// with no recorded origin.
		std::shared_ptr<const R5StageIface> iface;
		// FNV-1a-64 of the compiler's SPIR-V bytes: the key NoteShaderOrigin
		// recorded this module's HLSL origin under. 0 when iface is null.
		uint64_t spv_hash = 0;
		ModuleRecord()
		{
			memset(vs_output_comps, 0xFF, sizeof(vs_output_comps));
			memset(ps_input_comps, 0, sizeof(ps_input_comps));
		}
		// The creation-context number of the vkCreateShaderModule call that made
		// this module, which is also its identity (one create mints one context).
		// Printed by the module identity record and carried into the pipeline
		// identity record. Never 0 for a created module, so 0 read back means "not
		// ours".
		u32 id = 0;
		// Monotonic 64-bit module identity (m_module_uid_next), never reused within
		// a process; the pipeline/layout caches key on it instead of the recyclable
		// handle. Never 0 for an existing record.
		u64 uid = 0;
	};
	// Modules awaiting vkDestroyShaderModule: DestroyShaderModule queues here and
	// FlushRetiredShaderModules destroys them once no pipeline create holds the
	// build gate (see VK_PipelineManager::LockBuildGate). m_retired_module_count
	// mirrors the list size so the flush can early-out lock-free.
	xr_vector<VkShaderModule> m_retired_shader_modules;
	xrCriticalSection m_retired_modules_guard;
	std::atomic<u32> m_retired_module_count{0};
	xr_unordered_map<VkShaderModule, ModuleRecord> m_module_records;
	u64 m_module_uid_next = 0; // guarded by m_module_records_guard
	mutable xrCriticalSection m_module_records_guard;

	u64 m_staging_bytes_current = 0;
	u64 m_staging_bytes_peak = 0;
	mutable xrCriticalSection m_staging_guard;
	// Atomic, not under m_staging_guard: every upload thread adds to it while
	// holding the ring guard, and the frame loop drains it once per frame.
	std::atomic<u64> m_staging_bytes_acquired{0};
};

extern VK_HW HWVK;

// RAII over one upload-batch span (VK_HW::AllocateUploadCmd ... SubmitUploadCmdAsync).
// Construction opens the span (HOLDING the batch guard when valid()); every exit
// path closes it exactly once: SubmitAsync or SubmitSync explicitly, or, for a
// scope destroyed without either (early return), by joining an empty copy to the
// batch so the guard is never leaked. A staging slice never handed to
// SubmitAsync stays the caller's to StagingAbandon. While valid(), nothing may
// call back into the upload API, wait, or take queue_guard (lock order at the
// API above).
class VK_UploadBatchScope
{
public:
	VK_UploadBatchScope() { m_valid = HWVK.AllocateUploadCmd(m_cmd) != FALSE; }
	~VK_UploadBatchScope()
	{
		if (m_valid && !m_closed)
			HWVK.SubmitUploadCmdAsync(m_cmd, nullptr);
	}
	VK_UploadBatchScope(const VK_UploadBatchScope&) = delete;
	VK_UploadBatchScope& operator=(const VK_UploadBatchScope&) = delete;

	bool valid() const { return m_valid; }
	VkCommandBuffer cmd() const { return m_cmd; }
	// Joins the recorded work to the batch (taking ownership of `staging`, may
	// be null) and releases the guard. FALSE only if this call flushed a full
	// batch that failed to submit.
	BOOL SubmitAsync(VK_HW::StagingSlice* staging)
	{
		m_closed = true;
		return HWVK.SubmitUploadCmdAsync(m_cmd, staging);
	}
	// Same ownership as SubmitAsync, for a caller that must wait for the copy:
	// `out_value` is the upload timeline value to hand to WaitUploadCmd. FALSE
	// when the batch holding the copy failed to submit.
	BOOL SubmitSync(u64& out_value)
	{
		m_closed = true;
		return HWVK.SubmitUploadCmd(m_cmd, out_value);
	}

private:
	VkCommandBuffer m_cmd = VK_NULL_HANDLE;
	bool m_valid = false;
	bool m_closed = false;
};

// Move-only owner of a VkShaderModule made by VK_HW::CreateShaderModule.
// Destruction goes through HWVK.DestroyShaderModule (record drop, pipeline
// purge, and the in-flight-build deferral), never a raw vkDestroyShaderModule.
// Null-safe: a default/moved-from/null-holding instance destroys nothing.
class UniqueVkShaderModule
{
public:
	UniqueVkShaderModule() = default;
	explicit UniqueVkShaderModule(VkShaderModule m) noexcept : m_module(m) {}
	~UniqueVkShaderModule() { reset(); }
	UniqueVkShaderModule(const UniqueVkShaderModule&) = delete;
	UniqueVkShaderModule& operator=(const UniqueVkShaderModule&) = delete;
	UniqueVkShaderModule(UniqueVkShaderModule&& o) noexcept : m_module(o.m_module) { o.m_module = VK_NULL_HANDLE; }
	UniqueVkShaderModule& operator=(UniqueVkShaderModule&& o) noexcept
	{
		if (this != &o)
		{
			reset(o.m_module);
			o.m_module = VK_NULL_HANDLE;
		}
		return *this;
	}

	VkShaderModule get() const noexcept { return m_module; }
	explicit operator bool() const noexcept { return VK_NULL_HANDLE != m_module; }
	// Gives up ownership without destroying (the caller now owns the handle).
	VkShaderModule release() noexcept
	{
		const VkShaderModule m = m_module;
		m_module = VK_NULL_HANDLE;
		return m;
	}
	// Destroys the held module (if any) and adopts `m`.
	void reset(VkShaderModule m = VK_NULL_HANDLE)
	{
		const VkShaderModule old = m_module;
		m_module = m;
		if (VK_NULL_HANDLE != old)
			HWVK.DestroyShaderModule(old);
	}

private:
	VkShaderModule m_module = VK_NULL_HANDLE;
};

// Records one unrecoverable resource-creation failure: bumps HWVK.hard_failures
// unconditionally (no RenderDebug::Enabled() gate) and latches
// HWVK.hard_failure_first the first time only. `what` MUST be a string literal
// (see hard_failure_first). Called once per hard-failure site, beside that
// site's own one-shot RendererLog(Resource, Error, MainAndDedicated) line; it
// never logs or formats itself. The line names the first failure of its kind;
// the counter says how many happened.
void r5_note_hard_failure(LPCSTR what);

// Creation-context window. r5_creation_context_open mints the next monotonic
// context number and publishes it with `what` (a string literal naming the
// object being created) for the validation callback; r5_creation_context_close
// retires it. The window MUST bracket exactly one vkCreate* call and nothing
// else.
//
// Creation-time VUIDs (VUID-VkShaderModuleCreateInfo-pCode-*, the
// VUID-RuntimeSpirv-* family) name no object the message text can be joined to,
// and no command-buffer label exists because nothing is being recorded. This
// context is the ONLY renderer state r5_debug_callback may consult. It is
// per-thread state (loader threads create modules while the render thread
// builds pipelines, and a shared slot would cross-attribute them) and only
// valid for the one create call on the calling thread. Wider state (a
// render-scope handle, a bound target set) would be stale for a creation-time
// message and is forbidden here.
u32 r5_creation_context_open(LPCSTR what);
void r5_creation_context_close();

// Reports RenderDebug::Census() through RendererLog(Validation, Info, ...): the
// classified totals plus device_lost/surface_lost and, if full_census, every
// (VUID, scope) pair with its true occurrence count and first message. Routine
// analysis evidence, not a failure: DedicatedOnly while the diagnostic sink is
// on, MainAndDedicated otherwise. Called unconditionally at shutdown and on the
// fatal WSI path (full_census = TRUE); all-zero counters still print so a clean
// run shows 0.
void r5_report_validation(BOOL full_census = FALSE);

// One log record naming what the GPU/frame loop was doing: the active render
// scope's pass, frame slot, and the submitted vs completed timeline values.
// `why` says who asked. query_driver = FALSE reads host state only (safe from
// the crash handler, which may be running inside a driver call); TRUE also asks
// the driver for the completed value (vkGetSemaphoreCounterValue), for paths
// where the process is still healthy (r5_wsi_fatal).
void r5_log_gpu_state(LPCSTR why, bool query_driver);

// Installs/removes R5's handler in xrDebug's single crash-handler slot. It calls
// the handler that held the slot first, then runs RenderDebug::OnCrash(),
// r5_log_gpu_state and the breadcrumb report, all from host state only.
// Installed by CreateInstance, removed by DestroyDevice.
void r5_crash_handler_install();
void r5_crash_handler_remove();

// Frame pacing and per-frame command recording. A timeline semaphore paces
// frames in flight (no fences, no queue waits); binary semaphores handle the
// WSI handoff (acquire -> submit -> present). The render backend records into
// cmd between BeginFrame and EndFrame.

// Allocated-set fallback for the per-draw set. The "Set0" names mean the
// per-draw set, which is set 1 of a graphics pipeline layout (set 0 holds the
// canonical samplers) and set 0 of a compute one (vkConstantTable.h, R5_SET_*).
// A shader whose per-draw binding count exceeds maxPushDescriptors cannot use a
// push descriptor layout, so its set is a normal layout and each draw/dispatch
// takes a set from the current frame slot's resettable pools
// (VK_FrameLoop::AllocSet0). This is the per-layout description those pools are
// sized from: the layout and how many descriptors of each type ONE set needs
// (non-zero types only). Owned by the pipeline manager's layout cache; the
// pointer in VK_PipelineManager::Entry is weak with the layout's lifetime. Never
// built for a push layout.
constexpr u32 R5_SET0_MAX_DESC_TYPES = 11; // VK_DESCRIPTOR_TYPE_SAMPLER..INPUT_ATTACHMENT
struct VK_Set0Layout
{
	VkDescriptorSetLayout layout = VK_NULL_HANDLE;
	VkDescriptorPoolSize per_set[R5_SET0_MAX_DESC_TYPES] = {};
	u32 per_set_count = 0;
};

class VK_FrameLoop
{
public:
	// Owns the per-slot command pools, semaphores and Set-0 pools of the one
	// process-wide FrameLoopVK, so it is not copyable.
	VK_FrameLoop() = default;
	VK_FrameLoop(const VK_FrameLoop&) = delete;
	VK_FrameLoop& operator=(const VK_FrameLoop&) = delete;

	//	One pool of the slot's set-0 arena, sized for exactly one fallback
	//	layout: descriptorCount = per-set count x max_sets for every type, so a
	//	pool can run out of SETS but never of descriptors of a type. `full` is set
	//	when an allocation failed with out-of-pool-memory and cleared when the
	//	slot is reset, so a full chunk is not probed again within the frame.
	struct Set0Chunk
	{
		VkDescriptorPool pool = VK_NULL_HANDLE;
		VkDescriptorSetLayout layout = VK_NULL_HANDLE; // identity only; never dereferenced
		u32 max_sets = 0;
		bool full = false;
	};

	struct Frame
	{
		VkCommandPool pool = VK_NULL_HANDLE;
		// The part being recorded: every caller records into current().cmd. It is parts[0] after BeginFrame and
		// moves to the next entry at each SubmitPart.
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		// Allocated once from `pool`; reset together with it at the slot's BeginFrame.
		VkCommandBuffer parts[R5_FRAME_PARTS_MAX] = {};
		VkSemaphore acquire = VK_NULL_HANDLE; // binary, WSI image acquire
		u64 timeline_value = 0;               // completion value of this frame's submit
		//	Set-0 fallback pools of this slot. BeginFrame resets them
		//	(vkResetDescriptorPool) right after the slot's timeline wait, where
		//	vkResetCommandPool also runs, and keeps them, so steady state creates
		//	nothing. Empty until a fallback layout first draws.
		xr_vector<Set0Chunk> set0_chunks;
	};

	VkSemaphore timeline = VK_NULL_HANDLE;
	std::atomic<u64> timeline_next{0}; // render thread stores; workers stamp retirements via load
	std::atomic<u64> timeline_epoch{0}; // identity of the current timeline semaphore epoch
	Frame frames[R5_FRAMES_IN_FLIGHT];
	u32 frame_index = 0; // cycles 0..R5_FRAMES_IN_FLIGHT-1
	// Bumped by every vkBeginCommandBuffer of the frame loop: BeginFrame and SubmitPart.
	// A command buffer HANDLE does not identify a recording: the slot's buffer is
	// reset and re-begun each time it comes round, and Create() can hand back a
	// freed buffer's handle. Memos of "what this command buffer already holds"
	// (VK_DrawStateCache in vkDraw.cpp) key on this.
	u64 record_serial = 0;
	u32 image_index = 0; // acquired swapchain image, valid between Begin/EndFrame
	// Binary, per swapchain image: submit signals, present waits.
	xr_vector<VkSemaphore> render_done;
	// TRUE only between a successful BeginFrame and its EndFrame. EndFrame is a
	// no-op otherwise: image_index and the command buffer are stale.
	BOOL m_frame_valid = FALSE;
	// Set by EndFrame when vkEndCommandBuffer fails: the just-acquired image never
	// got its COLOR_ATTACHMENT->PRESENT_SRC barrier submitted, so nothing can
	// legally present it, and this slot's f.acquire is left signaled with no
	// waiter. Neither is fixable in place (an image is freed only by destroying
	// its swapchain; a binary semaphore is unsignaled only by recreating it), so
	// the next BeginFrame checks this FIRST and returns FALSE without touching the
	// slot, taking the same recreate-and-retry path CRenderDeviceRenderR5::Begin
	// runs on VK_ERROR_OUT_OF_DATE_KHR. Stays set across failed recreate attempts
	// (e.g. a minimized window); only a successful Create() clears it.
	BOOL m_recreate_pending = FALSE;
	// Meaningful only while m_recreate_pending is set: TRUE when EVERY cause that
	// armed it is benign for the swapchain-only fast path (a live rs_v_sync
	// toggle, or VK_SUBOPTIMAL_KHR after a completed present): no stranded
	// acquire/present, no lost surface, no failed command buffer. Any other arm
	// (ArmRecreate(FALSE)) clears it, Destroy()/Create() reset it, and
	// RecreateSwapchainBracket consults it to decide whether to try
	// VK_HW::RebuildSwapchainSameShape before the full teardown/rebuild.
	BOOL m_recreate_swapchain_only = FALSE;
	// TRUE only from a fully successful Create() until the matching Destroy();
	// guards every slot's pool/cmd/acquire semaphore and the timeline semaphore,
	// as opposed to m_recreate_pending's narrower WSI-only damage. Destroy()
	// clears it unconditionally before tearing anything down, because a torn-down
	// slot is unsafe for an offscreen BeginFrame too. Checked first in
	// BeginFrame, before the m_recreate_pending gate.
	BOOL m_ready = FALSE;
	// The four blocking/queue calls at the frame edges, in QPC ticks, for the
	// LAST frame only (overwritten, never accumulated, so a reader that misses a
	// frame cannot read a stale sum). The R5 phase census (eR5Phase in r5.h)
	// reads them once per frame. A submit or present that costs milliseconds
	// regardless of what was recorded is otherwise indistinguishable from an
	// expensive post-process chain inside CRender::Render.
	// edge_submit is the sum over every submit of the frame, SubmitPart's included.
	u64 edge_wait = 0, edge_acquire = 0, edge_submit = 0, edge_present = 0;
	// Async present (default; -vksyncpresent opts out): vkQueuePresentKHR runs on a dedicated thread instead of at the
	// end of EndFrame (see PostAsyncPresent). The worker's state lives in vkFrameLoop.cpp.
	// Design after DXVK (https://github.com/doitsujin/dxvk, zlib/libpng license): dxvk_queue.cpp presents from its own
	// dxvk-submit thread so the application thread never blocks in vkQueuePresentKHR.
	struct PresentWorker;
	// Per-frame Tracy plot values of the present path, drained by TakePresentPlot. wait_ticks is the time the main
	// thread spent waiting for the previous frame's present job (0 on the synchronous path), cpu_ticks the CPU time of
	// that present call, in QPC ticks.
	struct PresentPlot
	{
		bool valid = false;
		u32 async = 0;
		u64 wait_ticks = 0;
		u64 cpu_ticks = 0;
	};
	bool TakePresentPlot(PresentPlot& out)
	{
		if (!m_present_plot.valid)
			return false;
		out = m_present_plot;
		m_present_plot.valid = false;
		return true;
	}
	// Blocks until the worker is not running a present job (a finished job's
	// result stays for the render thread). For any thread about to wait the device
	// idle or touch the swapchain: vkQueuePresentKHR must not overlap
	// vkDeviceWaitIdle, vkDestroySwapchainKHR or a swapchain re-creation. No-op
	// without a worker. The caller must hold no lock the worker takes
	// (queue_guard).
	void WaitAsyncPresentIdle();
	// ---- Lazy frame-target open + DiscardNextOpen -------------------
	//
	// The frame target (the acquired swapchain view, or the offscreen final-frame
	// view) is not opened in BeginFrame. BeginFrame records the UNDEFINED ->
	// COLOR_ATTACHMENT_OPTIMAL barrier (swapchain; unconditional) and DEFERS the
	// frame's one clear: m_frame_open_pending stays TRUE until the first scope
	// open on that view, which takes the clear instead of LOAD. A normal frame's
	// first swapchain open is set_RT_present's SetFrameTarget after the
	// scene/combine passes, which avoids a full-screen clear + store pass up
	// front; menu/loading/UI-only frames still clear because their first draw (or,
	// failing that, EndFrame) opens the scope with the clear.
	//
	// Contract for consumers:
	//  - VK_RenderScope::SetFrameTarget MUST call TakePendingFrameClear(view,..)
	//    and, when it returns TRUE, open with CLEAR to that colour (the explicit
	//    `clear` argument is honoured too).
	//  - A draw that finds no scope open (VK_RenderScope::IsOpen() FALSE) must try
	//    OpenPendingFrameScope() before giving up: the pending frame scope is the
	//    scope open at frame start for every draw that never switched targets.
	//  - A reader of the frame image (output grade, screenshot mirror) runs after
	//    the composite pass drew into it, which consumed the pending clear; if it
	//    can run with nothing drawn, it must call OpenPendingFrameScope() (then
	//    RenderScopeVK.End) first.
	//  - EndFrame opens, clears and closes a still-pending frame target so the
	//    image is defined before PRESENT_SRC.
	BOOL FrameOpenPending() const { return m_frame_open_pending; }
	// Consumes the deferred clear when `view` is the frame's active view and
	// writes the clear colour. FALSE (outputs untouched) when nothing is pending
	// or `view` is another target.
	BOOL TakePendingFrameClear(VkImageView view, float& r, float& g, float& b)
	{
		if (!m_frame_open_pending || view != m_active_view)
			return FALSE;
		m_frame_open_pending = FALSE;
		r = m_pending_clear[0];
		g = m_pending_clear[1];
		b = m_pending_clear[2];
		return TRUE;
	}
	// Opens the pending frame scope (clear load op) when one is pending and the
	// frame is valid. TRUE iff it opened one. Render thread only.
	BOOL OpenPendingFrameScope();

	// One-shot: the NEXT scope open of a colour attachment records
	// LOAD_OP_DONT_CARE instead of LOAD_OP_LOAD, saving the read/clear on a pass
	// that overwrites every pixel; the barrier still leaves from the tracked
	// layout so the driver keeps compression metadata. The consumer is
	// VK_RenderScope::Set/SetFrameTarget via TakeDiscardNextOpen(); a latch nobody
	// consumed is dropped at EndFrame.
	// SAFE-USE LIST (misuse silently corrupts the frame): ONLY a pass that is
	// full-viewport (renderArea == the target, no scissor/sub-rect,
	// ScaleFactor == 1), has NO stencil test or dependence on the old contents,
	// is opaque (blend off / the shader replaces the destination) and writes 100%
	// of the pixels (no discard/clip, no coverage holes). Known-safe passes:
	// output grade, ssfx_ssr gloss, ssfx_ao blur 1-4, full-RT ssfx_bloom,
	// ssfx_copy, ssfx_prevpos, and ssfx_ao/il/ssr ONLY at ScaleFactor == 1.
	// NEVER: combine_1 (runs over sky/clouds with a stencil LESSEQUAL 0x01 test),
	// any ScaleFactor > 1 sub-viewport pass (w / ScaleFactor leaves the rest of
	// the target undefined), anything blended or stencilled.
	void DiscardNextOpen() { m_discard_next_open = TRUE; }
	BOOL TakeDiscardNextOpen()
	{
		const BOOL d = m_discard_next_open;
		m_discard_next_open = FALSE;
		return d;
	}

	// The view THIS frame's (lazily opened) frame scope targets: the acquired
	// swapchain view in presentation mode, or the offscreen_target argument in
	// suppressed mode. Consumers (set_RT_present, RenderToTarget, the screenshot
	// mirror, output grade, the menu/degrade reopen paths) read ActiveColorView()
	// rather than HWVK.swapchain_views[image_index], so a suppressed frame's
	// captures and reopens target the image the frame drew into.
	// VK_NULL_HANDLE outside BeginFrame/EndFrame, same validity window as
	// image_index.
	VkImageView m_active_view = VK_NULL_HANDLE;
	// Lazy-open state (see FrameOpenPending/TakePendingFrameClear). Render thread
	// only.
	BOOL m_frame_open_pending = FALSE;
	float m_pending_clear[3] = {0.f, 0.f, 0.f};
	BOOL m_discard_next_open = FALSE;
	// TRUE while m_active_view is the offscreen final-frame target rather than an
	// acquired swapchain image, i.e. this frame's presentation is suppressed
	// (CRenderDeviceRenderR5::Begin's IsSVPFrame()/isCamReady latch). Gates every
	// WSI-only step in BeginFrame/EndFrame (acquire, the acquire-semaphore wait,
	// the render_done signal, the PRESENT_SRC barrier, vkQueuePresentKHR). An
	// offscreen frame still waits/resets its slot's timeline value, records
	// commands, uploads video, times GPU phases, flushes the constant ring and
	// signals the timeline semaphore like a presenting one.
	BOOL m_offscreen_active = FALSE;

	[[nodiscard]] BOOL Create();
	void Destroy(); // waits device idle; teardown only
	// Arms m_recreate_pending. swapchain_only = TRUE only for causes the
	// swapchain-only fast path may handle; FALSE for everything else. Combines
	// with an already-pending arm: the fast path stays allowed only if every arm
	// since the last Create() allowed it.
	void ArmRecreate(BOOL swapchain_only)
	{
		m_recreate_swapchain_only = swapchain_only && (!m_recreate_pending || m_recreate_swapchain_only);
		m_recreate_pending = TRUE;
	}
	// Swapchain-only counterpart of Destroy()+Create(): keeps the timeline,
	// command pools and timeline_epoch, replaces render_done (sized to the new
	// swapchain's image count) and each slot's acquire semaphore, and clears
	// m_recreate_pending. Preconditions: device idle, no frame open, swapchain
	// just replaced by a same-shape rebuild. FALSE leaves everything unchanged.
	[[nodiscard]] BOOL RebuildSwapchainSync();
	// Waits this slot's previous submit, begins cmd and arms the frame target's
	// DEFERRED open with (r,g,b) as its clear (see the lazy-open block above).
	// offscreen_target == VK_NULL_HANDLE acquires a swapchain image and targets
	// it; a registered view skips acquire and targets that view (see
	// m_offscreen_active for what else that suppresses). Checked against m_ready
	// first: unsafe in either mode while the slot is torn down. FALSE on
	// swapchain out-of-date, or on a pending recreate left by the previous
	// EndFrame's vkEndCommandBuffer failure: recreate the swapchain and retry.
	// m_recreate_pending is a WSI-only concern (a stranded acquire semaphore or
	// unrebuilt swapchain), so it gates presentation mode only and does not block
	// an offscreen frame from recording and submitting.
	BOOL BeginFrame(float r, float g, float b, VkImageView offscreen_target = VK_NULL_HANDLE);
	// Splits the frame: ends the open render scope, submits the command buffer recorded so far as a non-final
	// part and begins the next one, so the GPU starts the early work while the CPU records the rest. The part
	// holding the frame's start waits the acquire semaphore; only EndFrame's closing submit signals render_done
	// and the frame timeline, so the timeline value still proves every part finished. Render thread, between
	// R5 phases. TRUE iff it split. FALSE with nothing changed when the frame is not valid, the part limit is
	// reached, Streamline is active, a debug label or a profiler zone or phase is open, or the frame target was
	// already opened; each reason is logged once. The caller must run
	// RCache.invalidate_RT() after a TRUE, like after any raw RenderScopeVK.End.
	BOOL SubmitPart(LPCSTR why);
	// Closes the rendering scope; submits with sync2 and signals the frame
	// timeline in both modes. Presentation mode additionally waits the acquire
	// semaphore, signals render_done and presents, all skipped in offscreen mode
	// (see m_offscreen_active). With the async present worker (the default) the
	// present is handed to the worker and its result is applied by the next
	// BeginFrame.
	BOOL EndFrame();

	// The view/image this frame's scope is open on (see m_active_view). Guarded
	// on m_frame_valid, not just m_active_view != VK_NULL_HANDLE: the
	// top-of-EndFrame early return (frame never began) and vkQueueSubmit2's
	// r5_wsi_fatal path (terminates the process) never reach the tail that clears
	// m_active_view, so m_frame_valid is the one flag every invalid state clears.
	// ActiveColorImage() is out-of-line (vkFrameLoop.cpp): the offscreen case
	// resolves through RenderTargetsVK, which this header cannot see without a
	// circular include against vkRenderTarget.h.
	VkImageView ActiveColorView() const { return m_frame_valid ? m_active_view : VK_NULL_HANDLE; }
	VkImage ActiveColorImage();

	// Allocates one Set-0 descriptor set for the CURRENT frame slot from its
	// per-layout pool chain: tries the slot's non-full chunks for this layout and,
	// when they are out of sets, creates one more (twice the previous size,
	// capped) and keeps it in the slot's list, so a draw is never dropped for
	// exhaustion. VK_NULL_HANDLE only when the driver fails (pool creation or an
	// allocation error other than pool exhaustion): logged once and noted as a
	// hard failure; the caller drops that draw/dispatch. The set is valid until
	// the slot's next BeginFrame: write it fully before binding and never update
	// it afterwards. Render thread only.
	VkDescriptorSet AllocSet0(const VK_Set0Layout& layout);

	// Destroys every slot's Set-0 pools. The caller guarantees the device is idle
	// (VK_PipelineManager::Invalidate: level unload / device reset, which also
	// retires the layouts the pools were sized for); DestroyResources does the
	// same. Idempotent.
	void DestroySet0Pools();

	// Monotonic since process start.
	u32 set0_pool_creates = 0; // pools created (first per layout and slot, and every grow)

private:
	void DestroyResources();
	// Render thread. Waits for the outstanding present job (if any) and applies its VkResult.
	void CompleteAsyncPresent();
	// Render thread. Hands the frame's present to the worker; queue_guard must be released.
	void PostAsyncPresent(bool timed);
	// Render thread. Classifies one present's VkResult and arms the recovery flags; shared by the synchronous
	// present and the sync point of the asynchronous one. acquire_suboptimal: the frame's acquire reported
	// SUBOPTIMAL.
	void HandlePresentResult(VkResult res, bool acquire_suboptimal);
	// Starts or stops the worker thread. StartPresentWorker starts it unless -vksyncpresent or an automatic
	// synchronous case applies, and logs why it stays off.
	void StartPresentWorker();
	void StopPresentWorker();
	// Created in Create(), joined in Destroy(). Replaced only while loader threads are stopped (a recreate or
	// teardown), so WaitAsyncPresentIdle reads it without a lock.
	PresentWorker* m_present = nullptr;
	// A job was posted and its result has not been applied yet. Render thread only.
	bool m_present_outstanding = false;
	PresentPlot m_present_plot;
	// Index into Frame::parts of the part being recorded; 0 after BeginFrame.
	u32 m_part = 0;
	// An earlier part already waited this frame's acquire semaphore, so EndFrame waits nothing.
	bool m_acquire_waited = false;

public:
	Frame& current() { return frames[frame_index]; }
};

extern VK_FrameLoop FrameLoopVK;

// Compute chain (defined in vkDraw.cpp): between begin and end, consecutive dispatches of a
// multi-run pass keep their storage images in GENERAL and are ordered by a compute-to-compute
// barrier; end restores each image to shader-read once. Nothing but those dispatches may be
// recorded between the two calls.
void vk_compute_chain_begin();
void vk_compute_chain_end();
