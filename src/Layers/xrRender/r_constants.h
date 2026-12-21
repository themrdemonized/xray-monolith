#ifndef r_constantsH
#define r_constantsH
#pragma once

#include "../../xrcore/xr_resource.h"


#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/dx10ConstantBuffer.h"
#elif defined(USE_VK)
//	R5's counterpart of the DX10 include above: the per-block CPU shadow type
//	R_constant_table::vk_block_record owns below, so a table can be a
//	complete type here instead of forward-declaring a class it embeds by
//	value.
#include "../xrRenderVK/vkConstantBuffer.h"
//	Monotonic object identity (vkState.h, vkState.cpp).
u64 r5_next_object_uid();
#endif	//	USE_DX10


class ECORE_API R_constant_setup;

enum
{
	RC_float = 0,
	RC_int = 1,
	RC_bool = 2,
	// DX10 and DX11, shader bus lanes only
	RC_uint = 3,
	RC_sampler = 99,
	//	DX9 shares index for sampler and texture
	RC_dx10texture = 100,
	//	For DX10 sampler and texture are different resources
	RC_dx11UAV = 101
};

enum
{
	RC_1x1 = 0,
	// vector1, or scalar
	RC_1x4,
	// vector4
	RC_1x3,
	// vector3
	RC_1x2,
	// vector2
	RC_2x4,
	// 4x2 matrix, transpose
	RC_3x4,
	// 4x3 matrix, transpose
	RC_4x4,
	// 4x4 matrix, transpose
	RC_1x4a,
	// array: vector4
	RC_3x4a,
	// array: 4x3 matrix, transpose
	RC_4x4a // array: 4x4 matrix, transpose
};

enum
{
	//	Don't change this since some code relies on magic numbers
	RC_dest_pixel = (1 << 0),
	RC_dest_vertex = (1 << 1),
	RC_dest_sampler = (1 << 2),
	//	For DX10 it's either sampler or texture
	RC_dest_geometry = (1 << 3),
	//	DX10 only
	RC_dest_hull = (1 << 4),
	//	DX11 only
	RC_dest_domain = (1 << 5),
	//	DX11 only
	RC_dest_compute = (1 << 6),
	//	DX11 only
	RC_dest_compute_cb_index_mask = 0xF0000000,
	//	Buffer index == 0..14
	RC_dest_compute_cb_index_shift = 28,
	RC_dest_domain_cb_index_mask = 0x0F000000,
	//	Buffer index == 0..14
	RC_dest_domain_cb_index_shift = 24,
	RC_dest_hull_cb_index_mask = 0x00F00000,
	//	Buffer index == 0..14
	RC_dest_hull_cb_index_shift = 20,
	RC_dest_pixel_cb_index_mask = 0x000F0000,
	//	Buffer index == 0..14
	RC_dest_pixel_cb_index_shift = 16,
	RC_dest_vertex_cb_index_mask = 0x0000F000,
	//	Buffer index == 0..14
	RC_dest_vertex_cb_index_shift = 12,
	RC_dest_geometry_cb_index_mask = 0x00000F00,
	//	Buffer index == 0..14
	RC_dest_geometry_cb_index_shift = 8,
};

enum //	Constant buffer index masks
{
	CB_BufferIndexMask = 0xF,
	//	Buffer index == 0..14

	CB_BufferTypeMask = 0x70,
	CB_BufferPixelShader = 0x10,
	CB_BufferVertexShader = 0x20,
	CB_BufferGeometryShader = 0x30,
	CB_BufferHullShader = 0x40,
	CB_BufferDomainShader = 0x50,
	CB_BufferComputeShader = 0x60,
};

struct ECORE_API R_constant_load
{
	u16 index; // linear index (pixel)
	u16 cls; // element class
	u32 size; // declared size in bytes

	R_constant_load() : index(u16(-1)), cls(u16(-1)), size(0)
	{
	};

	IC BOOL equal(R_constant_load& C)
	{
		return (index == C.index) && (cls == C.cls) && (size == C.size);
	}
};

struct ECORE_API R_constant : public xr_resource
{
	shared_str name; // HLSL-name
	u16 type; // float=0/integer=1/boolean=2
	u32 destination; // pixel/vertex/(or both)/sampler
	// the resource dimension, return type and component count a texture entry reflected, 0 for constants
	u8 dimension = 0;
	u8 return_type = 0;
	u8 components = 0;
	// false while no stage reads the constant, which only DX10 and DX11 reflection reports
	bool used = true;

	R_constant_load ps;
	R_constant_load vs;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	R_constant_load gs;
#	if defined(USE_DX11) || defined(USE_VK)
	R_constant_load hs;
	R_constant_load ds;
	R_constant_load cs;
#	endif
#endif	//	USE_DX10
	R_constant_load samp;
#if defined(USE_VK)
	//	The image dimension the shader declared for this slot. Vulkan requires
	//	the bound view's type to match the OpTypeImage Dim, so an unbound cube
	//	slot needs a cube view - the flat 2D fallback is a draw-time error, and
	//	the sky shaders (s_env0/s_env1) hit it on every frame.
	enum { VK_DIM_2D = 0, VK_DIM_CUBE = 1, VK_DIM_3D = 2 };
	u16 vk_dim = VK_DIM_2D;
#endif
	R_constant_setup* handler;

	R_constant() : type(u16(-1)), destination(0), handler(nullptr) {};
	//R_constant& operator=(const R_constant& Other) = delete;

	IC R_constant_load& get_load(u32 destination)
	{
		static R_constant_load fake;
		switch (destination & 0xFF)
		{
		case RC_dest_vertex:
			return vs;
		case RC_dest_pixel:
			return ps;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
		case RC_dest_geometry:
			return gs;
#	if defined(USE_DX11) || defined(USE_VK)
		case RC_dest_hull:
			return hs;
		case RC_dest_domain:
			return ds;
		case RC_dest_compute:
			return cs;
#	endif
#endif
		default:
			FATAL("invalid enumeration for shader");
		}
		return fake;
	}

	IC BOOL equal(R_constant& C)
	{
#if defined(USE_VK)
		//	Tables are deduped by content, so everything a stage binds by must
		//	take part: two shaders whose s_env0 differs only in dimension, or
		//	two constants that differ only in their gs/hs/ds/cs slot, would
		//	otherwise collapse onto whichever loaded first.
		if (vk_dim != C.vk_dim)
			return FALSE;
		if (!gs.equal(C.gs) || !hs.equal(C.hs) || !ds.equal(C.ds) || !cs.equal(C.cs))
			return FALSE;
#endif
		return (0 == xr_strcmp(name, C.name)) && (type == C.type) && (destination == C.destination) && ps.equal(C.ps) &&
			vs.equal(C.vs) && samp.equal(C.samp) && handler == C.handler;
	}

	IC BOOL equal(R_constant* C)
	{
		return equal(*C);
	}
};

typedef resptr_core<R_constant, resptr_base<R_constant>> ref_constant;

// Automatic constant setup
class ECORE_API R_constant_setup
{
public:
	virtual void setup(R_constant* C) = 0;

	virtual ~R_constant_setup()
	{
	}
};

class ECORE_API R_constant_table : public xr_resource_flagged
{
public:
	typedef xr_vector<ref_constant> c_table;
	c_table table;

#if defined(USE_DX10) || defined(USE_DX11)
	typedef std::pair<u32, ref_cbuffer> cb_table_record;
	typedef xr_vector<cb_table_record> cb_table;
	cb_table m_CBTable;
#endif	//	USE_DX10

#if defined(USE_VK)
	// R5's counterpart of m_CBTable. D3D11 stores a live constant buffer per
	// slot, owned by the table that reflected it; this is R5's equivalent -
	// a CPU shadow owned by the table, not shared storage keyed only by
	// (stage, index). Two tables that both declare a block at the same
	// index (two shaders both using pixel block 2, say) each get their OWN
	// `shadow`, so their bytes can never alias no matter how CBackend
	// reseats its active-shadow pointers between them. `key` uses the same
	// CB_Buffer* encoding as m_CBTable's first member.
	struct vk_block_record
	{
		u32 key;    // CB_Buffer<stage> | index
		u32 size;   // DX-layout padded size, bytes - read by
		            // VK_PipelineManager::GetLayout to decide which bindings
		            // exist; kept alongside `shadow` rather than folded into
		            // it so that reader stays untouched by this ownership
		            // change.
		VK_ConstantBufferShadow shadow; // persistent CPU shadow, owned by
		                                 // THIS table; Reserve()'d once when
		                                 // parse_vk/merge builds the record.
	};
	xr_vector<vk_block_record> m_VKBlocks;

	// Identity the descriptor assembly cache keys on (vkDraw.cpp). The table's
	// address is not one: a freed table's address is reused, and a table that
	// is cleared and filled again in place keeps its address while the block
	// shadows its cached entries point at are gone. A copy is a new table, so
	// it takes a new value, and so does every change to m_VKBlocks's storage
	// (clear, _copy, merge).
	struct vk_identity
	{
		u64 value = r5_next_object_uid();
		vk_identity() = default;
		vk_identity(const vk_identity&) : value(r5_next_object_uid()) {}
		vk_identity& operator=(const vk_identity&)
		{
			value = r5_next_object_uid();
			return *this;
		}
		void renew() { value = r5_next_object_uid(); }
	} vk_uid;

	// Everything CBackend::set_Constants derives from this table on a switch,
	// computed once and kept with the table (built lazily by the backend on
	// the first bind, because merge/_copy/binder attachment all finish before
	// a table is ever bound). It holds raw pointers into THIS table's
	// m_VKBlocks and table, so a copy starts with none (copying the pointers
	// would aim the copy at the original's shadows), and any change to the
	// blocks or the constant list makes it stale (vk_switch_plan_current).
	struct vk_switch_plan
	{
		static constexpr u32 k_stages = 6; // == R_constants::BT_COUNT, asserted where it is built

		struct seat
		{
			VK_ConstantBufferShadow* shadow;
			u32 stage;
			u32 index;
		};
		xr_vector<seat> seats;          // m_VKBlocks order; a repeated (stage, index) lets the later record win
		xr_vector<R_constant*> handlers; // table order, only constants with a handler
		u16 declared_mask[k_stages] = {};

		// stamp of what the lists were built from
		bool built = false;
		u64 uid = 0;
		const void* blocks_data = nullptr;
		size_t blocks_size = 0;
		size_t table_size = 0;

		vk_switch_plan() = default;
		vk_switch_plan(const vk_switch_plan&) {}
		vk_switch_plan& operator=(const vk_switch_plan&)
		{
			seats.clear();
			handlers.clear();
			for (u16& m : declared_mask)
				m = 0;
			built = false;
			return *this;
		}
	} vk_plan;

	IC bool vk_switch_plan_current() const
	{
		return vk_plan.built && vk_plan.uid == vk_uid.value && vk_plan.blocks_data == m_VKBlocks.data() &&
			vk_plan.blocks_size == m_VKBlocks.size() && vk_plan.table_size == table.size();
	}

	// For a change the stamp above cannot see: R_constant::handler assigned in place on an existing
	// entry (CBlender_Compile::ApplyStandardMapping). The plan alone is dropped, not vk_uid, because
	// the descriptor and draw memos in vkDraw.cpp key on vk_uid and nothing they cache depends on a
	// handler. A table that is bound right now keeps its old handler list until the next switch to it.
	IC void vk_invalidate_plan() { vk_plan.built = false; }
#endif	//	USE_VK

private:
	void fatal(LPCSTR s, LPCSTR name);

#if defined(USE_DX10) || defined(USE_DX11)
	BOOL parseConstants(ID3DShaderReflectionConstantBuffer* pTable, u32 destination);
	BOOL parseResources(ID3DShaderReflection* pReflection, int ResNum, u32 destination);
#endif	//	USE_DX10

public:
	//R_constant_table() = default;
	~R_constant_table();

	//R_constant_table& operator=(const R_constant& Other) = delete;

	void _copy(const R_constant_table& Other);
	void clear();
	BOOL parse(void* desc, u32 destination);
#if defined(USE_VK)
	// SPIR-V counterpart of parse(): forwards to VK_ConstantTable::Parse, which
	// walks the module with spirv-reflect. outStage is how the vertex-shader
	// input list gets back out to the caller (see vkVertexInput.h); every other
	// stage passes null. Defined in xrRenderVK/vkConstantTable.cpp so the
	// spirv-reflect include stays inside the VK layer (r_constants.cpp is
	// shared with the D3D renderers).
	//
	// FALSE refuses the module: this table is left exactly as it was found and
	// outStage is not written, so the caller MUST destroy the shader module it
	// built from this SPIR-V and fail. Ignoring FALSE publishes a module with no
	// reflection - no descriptor set layout, no vertex signature, no output
	// count - and nothing downstream can tell that apart from a shader that
	// legitimately declares none of those.
	BOOL parse_vk(const void* spv_data, u32 spv_size, u32 destination,
	              struct VK_StageReflection* outStage = nullptr);
#endif	//	USE_VK
	void merge(R_constant_table* C);
	R_constant* get(LPCSTR name); // slow search
	R_constant* get(shared_str& name); // fast search

	BOOL equal(R_constant_table& C);
	BOOL equal(R_constant_table* C) { return equal(*C); }
	BOOL empty() { return 0 == table.size(); }

};

typedef resptr_core<R_constant_table, resptr_base<R_constant_table>> ref_ctable;

#if defined(USE_VK)
#include "../../xrCore/profiler.h" // XR_PROFILER_ENABLED, same value in every including TU
#if XR_PROFILER_ENABLED
// Per-frame accounting of CBackend::set_Constants table switches, for the
// profiler. Render thread only; take() reads and zeroes it once per frame.
struct R5_ConstantSwitchCounters
{
	u32 switches = 0;        // table switches (an unchanged table returns before counting)
	u32 handlers_run = 0;    // R_constant_setup::setup calls made on those switches
	u32 entries_skipped = 0; // table entries a full walk would have visited that carry no handler
	u32 plan_builds = 0;     // switches that had to (re)build the table's plan
};
inline R5_ConstantSwitchCounters g_r5_constant_switch_counters;
inline R5_ConstantSwitchCounters r5_take_constant_switch_counters()
{
	const R5_ConstantSwitchCounters out = g_r5_constant_switch_counters;
	g_r5_constant_switch_counters = R5_ConstantSwitchCounters{};
	return out;
}
#endif	//	XR_PROFILER_ENABLED
#endif	//	USE_VK

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/dx10ConstantBuffer_impl.h"
#endif	//	USE_DX10

#endif
