// vkState.h : the ID3DState the shared layer hands around, Vulkan flavour.
//
// Counterpart of xrRenderDX10/StateManager/dx10State.h. dx10State resolves the blender's
// tokens into three ID3D11*State objects and pushes them at set_States; a VkPipeline has no
// such objects to push, so this one only carries the values, which the pipeline builder reads
// at draw once the shader set and attachment formats are known too.
//
// The values stay in D3D9 token form (D3DCMP_*, D3DBLEND_*, D3DCULL_*): CBackend's override
// setters (set_ZFunc, set_CullMode, set_Stencil) speak the same tokens, so a state and an
// override merge by plain assignment, and the single conversion to Vulkan enums lives in
// vkPipeline.cpp. dx10State converts eagerly only because D3D11 needs a state object to exist
// before it can be bound.

#pragma once

// vkHW.h ahead of vkSamplerCache.h: it is the one header that defines
// VK_USE_PLATFORM_WIN32_KHR before pulling in vulkan.h, and whichever include
// reaches vulkan.h first fixes the platform surface for the whole translation
// unit.
#include "vkHW.h"
#include "vkSamplerCache.h"

class SimulatorStates;

// Monotonic, never-reused 64-bit identity (1, 2, 3, ...; 0 means "none") for the
// objects caches key on by identity - vkState (descriptor ways) and
// SDeclaration (VK_PipelineKey::decl_uid). A pointer is not an identity: a
// freed object's address is handed to the next allocation, which would then
// hit the previous object's cached entry. Thread-safe. Defined in vkState.cpp.
u64 r5_next_object_uid();

// Sampler slots per stage. Matches D3D_COMMONSHADER_SAMPLER_SLOT_COUNT, which
// is the range the blender recorders address; Vulkan itself imposes no such
// limit.
enum { R5_MAX_SAMPLER_SLOTS = 16 };

// Stage order matches CTexture::ResourceShaderType (SH_Texture.h) and the
// R5_RST_* bases in vkConstantTable.h.
enum R5_SamplerStage
{
	R5_SS_PIXEL = 0,
	R5_SS_VERTEX,
	R5_SS_GEOMETRY,
	R5_SS_HULL,
	R5_SS_DOMAIN,
	R5_SS_COMPUTE,
	R5_SS_COUNT,
};

class vkState
{
public:
	// Mirrors dx10State::Create/Release, including the shared-layer spelling
	// `ID3DState::Create(state_code)` in ResourceManager_Reset.cpp.
	static vkState* Create(SimulatorStates& state_code);
	void Release();

	vkState();
	// Identity, not value: a copy would share `uid` and alias the original's
	// pipelines.
	vkState(const vkState&) = delete;
	vkState& operator=(const vkState&) = delete;

	// Identity for the descriptor assembly cache's way key (vkDraw.cpp); the
	// pipeline key carries only the blend signature built from this state
	// (VK_PipelineKey::SetBlend). See r5_next_object_uid. Assigned once at
	// construction, so it names this object for the process lifetime and no
	// later object can carry it.
	const u64 uid = r5_next_object_uid();

	// --- rasterizer ---------------------------------------------------------
	u32 fill_mode;   // D3DFILLMODE
	u32 cull_mode;   // D3DCULL
	u32 scissor;     // D3DRS_SCISSORTESTENABLE

	// --- depth / stencil ----------------------------------------------------
	u32 z_enable;
	u32 z_write;
	u32 z_func;              // D3DCMPFUNC
	u32 stencil_enable;
	u32 stencil_mask;        // read mask
	u32 stencil_writemask;
	u32 stencil_fail;        // D3DSTENCILOP, front face
	u32 stencil_zfail;
	u32 stencil_pass;
	u32 stencil_func;        // D3DCMPFUNC, front face
	u32 stencil_ccw_fail;    // back face
	u32 stencil_ccw_zfail;
	u32 stencil_ccw_pass;
	u32 stencil_ccw_func;
	// u32(-1) when the blender set no D3DRS_STENCILREF, same sentinel
	// dx10State::m_uiStencilRef uses.
	u32 stencil_ref;
	u32 alpha_ref;

	// --- blend --------------------------------------------------------------
		// One token set for every attachment, per-attachment write masks: the shape
		// SimulatorStates::UpdateDesc produces (it writes SrcBlend and friends to all eight D3D11
		// render targets in a loop and only the write masks per index, tss_def.cpp). Only
		// write_mask[0] reaches a pipeline (VK_PipelineKey::SetBlend): R4's blend descs keep
		// IndependentBlendEnable FALSE (dx10StateUtils.cpp ResetDescription), so D3D11 applies
		// RenderTarget[0] to every attachment and ignores [1..3]; using them here would move R5
		// away from R4's image. The only writer of [1..3] is r_ColorWriteEnable, which stamps all
		// four with one value.
	u32 a2c;                 // alpha to coverage; consumed by vkPipeline.cpp's
	                          // ms.alphaToCoverageEnable (gated there on
	                          // rasterizationSamples>1, see that site's comment)
	u32 blend_enable;
	u32 blend_src, blend_dst, blend_op;             // D3DBLEND / D3DBLENDOP
	u32 blend_src_a, blend_dst_a, blend_op_a;
	u32 write_mask[4];       // D3DCOLORWRITEENABLE bits, one per COLORWRITEENABLE[0..3] token

	// --- samplers -----------------------------------------------------------
	// Resolved to handles here rather than kept as descriptions: samplers are
	// immutable objects deduped by SamplerCacheVK, and the descriptor push
	// wants a handle. VK_NULL_HANDLE means the blender left the slot alone.
	VkSampler samplers[R5_SS_COUNT][R5_MAX_SAMPLER_SLOTS];

private:
	static void InitSamplers(vkState& state, SimulatorStates& state_code,
	                         R5_SamplerStage stage, int base_slot);
};

// Sole owner of a vkState made by vkState::Create that no SState holds (the
// renderer's own pass states). Move-only; destroys through vkState::Release, so
// the sampler registry entry goes with it. Pipelines already cached for the
// state are keyed on its uid and simply stop being reachable.
class UniqueVkState
{
public:
	UniqueVkState() = default;
	explicit UniqueVkState(vkState* s) noexcept : m_state(s) {}
	~UniqueVkState() { reset(); }
	UniqueVkState(const UniqueVkState&) = delete;
	UniqueVkState& operator=(const UniqueVkState&) = delete;
	UniqueVkState(UniqueVkState&& o) noexcept : m_state(o.m_state) { o.m_state = nullptr; }
	UniqueVkState& operator=(UniqueVkState&& o) noexcept
	{
		if (this != &o)
		{
			reset(o.m_state);
			o.m_state = nullptr;
		}
		return *this;
	}

	vkState* get() const noexcept { return m_state; }
	vkState* operator->() const noexcept { return m_state; }
	vkState& operator*() const noexcept { return *m_state; }
	explicit operator bool() const noexcept { return nullptr != m_state; }

	// Gives up ownership without releasing.
	vkState* release() noexcept
	{
		vkState* s = m_state;
		m_state = nullptr;
		return s;
	}

	// Releases the held state (if any) and adopts `s`.
	void reset(vkState* s = nullptr) noexcept
	{
		vkState* old = m_state;
		m_state = s;
		if (old && old != s)
			old->Release();
	}

private:
	vkState* m_state = nullptr;
};
