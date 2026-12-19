#ifndef sh_atomicH
#define sh_atomicH
#pragma once
#include "../../xrCore/xr_resource.h"
#include "tss_def.h"

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/StateManager/dx10State.h"
#elif defined(USE_VK)
#include "../xrRenderVK/vkVertexInput.h"
//	Monotonic object identity for the PSO cache (vkState.h, vkState.cpp).
u64 r5_next_object_uid();
#endif	//	USE_DX10

#pragma pack(push,4)


//////////////////////////////////////////////////////////////////////////
// Atomic resources
//////////////////////////////////////////////////////////////////////////
#if defined(USE_DX10) || defined(USE_DX11)
struct ECORE_API SInputSignature : public xr_resource_flagged
{
	ID3DBlob*							signature;
	SInputSignature(ID3DBlob* pBlob);
	~SInputSignature();
};
typedef	resptr_core<SInputSignature,resptr_base<SInputSignature> >	ref_input_sign;
#endif	//	USE_DX10
//////////////////////////////////////////////////////////////////////////
struct ECORE_API SVS : public xr_resource_named
{
	ID3DVertexShader* vs;
	R_constant_table constants;
#if defined(USE_DX10) || defined(USE_DX11)
	ref_input_sign						signature;
#elif defined(USE_VK)
	//	Vulkan has no signature blob: the input layout is matched against the
	//	semantics reflected out of the SPIR-V, so those are what we keep.
	xr_vector<VK_VertexInput>			signature;
	//	True for an SVS the renderer owns itself (placement-new'd into static
	//	storage, or an std::optional<SVS>) rather than CResourceManager:
	//	~SVS then skips DEV->_DeleteVS, which would reach through a resource
	//	manager that may already be gone and removes nothing from a registry
	//	this object was never in. The VkShaderModule is still released.
	bool								unmanaged = false;
#endif	//	USE_DX10
	// the output begins with the base uv, so the object mask can sample base alpha
	bool bus_uv_first = false;
	SVS();
	~SVS();
};

typedef resptr_core<SVS, resptr_base<SVS>> ref_vs;

//////////////////////////////////////////////////////////////////////////
struct ECORE_API SPS : public xr_resource_named
{
	ID3DPixelShader* ps;
	R_constant_table constants;
	// the shader samples s_base with smp_base, so the object mask can sample base alpha as the pass does
	bool bus_base = false;
	// the slots of s_base and smp_base
	u8 bus_base_t = 0;
	u8 bus_base_s = 0;
#if defined(USE_VK)
	//	Number of SV_Target outputs the pixel shader declares, captured from
	//	SPIR-V reflection at load. The walk routes a multi-output G-buffer
	//	shader into the scope that has those attachments.
	u32 ps_outputs = 0;
	//	Set when the pixel shader was rejected by the compiler. Not fatal: the
	//	module is left null, which PrepareDrawVK would otherwise read as a VS-only
	//	depth pipeline. Draws bound to this shader are skipped instead.
	bool vk_compile_failed = false;
#endif
	~SPS();
};

typedef resptr_core<SPS, resptr_base<SPS>> ref_ps;

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
//////////////////////////////////////////////////////////////////////////
struct ECORE_API SGS : public xr_resource_named
{
	ID3DGeometryShader*					gs;
	R_constant_table					constants;
	~SGS			();
};
typedef	resptr_core<SGS,resptr_base<SGS> > ref_gs;
#endif	//	USE_DX10

#if defined(USE_DX11) || defined(USE_VK)

struct ECORE_API SHS : public xr_resource_named
{
	ID3D11HullShader*					sh;
	R_constant_table					constants;
	~SHS			();
};
typedef	resptr_core< SHS, resptr_base<SHS> >	ref_hs;

struct ECORE_API SDS : public xr_resource_named
{
	ID3D11DomainShader*					sh;
	R_constant_table					constants;
	~SDS			();
};
typedef	resptr_core< SDS, resptr_base<SDS> >	ref_ds;

struct ECORE_API SCS : public xr_resource_named
{
	ID3D11ComputeShader*					sh;
	R_constant_table					constants;
	~SCS			();
};
typedef	resptr_core< SCS, resptr_base<SCS> >	ref_cs;

#endif

//////////////////////////////////////////////////////////////////////////
struct ECORE_API SState : public xr_resource_flagged
{
	ID3DState* state;
	SimulatorStates state_code;
	// blending that keeps all of what is behind, a glow the object mask skips
	bool bus_additive = false;
	// the source factor of additive blending a particle mask copies, one or source alpha, else none
	enum : u8 { bus_add_none, bus_add_one, bus_add_alpha };
	u8 bus_add_source = bus_add_none;
	// blending that hides what is behind by source alpha, the object mask drops fully transparent texels
	bool bus_alpha_blend = false;
	// the pass tests and writes depth, so a hidden object's own shader can set its coverage
	bool bus_zwrite = true;
	~SState();
};

typedef resptr_core<SState, resptr_base<SState>> ref_state;

//////////////////////////////////////////////////////////////////////////
struct ECORE_API SDeclaration : public xr_resource_flagged
{
#if defined(USE_DX10) || defined(USE_DX11)
	//	Maps input signature to input layout
	xr_map<ID3DBlob*, ID3DInputLayout*>		vs_to_layout;
	xr_vector<D3D_INPUT_ELEMENT_DESC>		dx10_dcl_code;
#elif defined(USE_VK)
	//	Nothing beyond dcl_code below: Vulkan folds the input layout into the
	//	pipeline, so the per-(declaration, VS) cache belongs to the PSO cache
	//	rather than here.
	//	Identity the PSO cache keys on (VK_PipelineKey::decl_uid). The object's
	//	address is not one: it is reused once the declaration is freed.
	u64									vk_uid = r5_next_object_uid();
#else	//	USE_DX10	//	Don't need it: use ID3DInputLayout instead
	//	which is per ( declaration, VS input layout) pair
	IDirect3DVertexDeclaration9* dcl;
#endif	//	USE_DX10

	//	Use this for DirectX10 to cache DX9 declaration for comparison purpose only
	xr_vector<D3DVERTEXELEMENT9> dcl_code;
	~SDeclaration();
};

typedef resptr_core<SDeclaration, resptr_base<SDeclaration>> ref_declaration;

#pragma pack(pop)
#endif //sh_atomicH
