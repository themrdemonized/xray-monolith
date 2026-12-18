// r5_create_shader.h : SPIR-V -> shader object for R5.
//
// Two overloads, matching how the resource manager creates shaders:
//   - vs / ps / gs arrive through the void* form and are dispatched on the
//     target profile's first character, because those three are created by
//     hand;
//   - hs / ds / cs arrive through the template form, which reads the stage
//     off ShaderTypeTraits<T>.
//
// `result` is an IN parameter in both: the caller has already allocated the
// object, inserted it into sh_map, and still holds that pointer. Fill what it
// points at, never reassign it.
//
// Failure contract: a refused module or refused reflection destroys whatever
// module this call created, leaves the slot null, and returns E_FAIL. A shader
// object is never published half-reflected - without reflection there is no
// output count, no input signature and no descriptor set layout for pipeline
// creation to consume, and a missing one reads as a legitimately empty answer.

#pragma once

#include "../xrRender/ShaderResourceTraits.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkVertexLayout.h"
#include "../xrRenderVK/vkLog.h"

//	Teardown for an SVS that a file placement-constructed into static storage and
//	never registered with the resource manager (r5_output_grade, the fluid
//	passes). `unmanaged` makes ~SVS skip DEV->_DeleteVS (there is no registry
//	entry and the resource manager may be gone) while it still returns the
//	module through HWVK and frees the signature/constant-table members, so the
//	next placement-new over the same storage starts from a dead object.
//	Leaves `svs` null.
inline void r5_release_placed_vs(SVS*& svs)
{
	if (!svs)
		return;
	svs->unmanaged = true;
	svs->~SVS();
	svs = nullptr;
}

//	Declared ahead of the void* overload so its 'h'/'d'/'c' cases can route
//	here; definition below.
template <typename T>
inline HRESULT create_shader_vk(LPCSTR pTarget, const void* spv, u32 spv_size, LPCSTR file_name, T*& result);

inline HRESULT create_shader_vk(
	LPCSTR pTarget,
	const void* spv,
	u32 spv_size,
	LPCSTR file_name,
	void*& result)
{
	switch (pTarget[0])
	{
	case 'p':
		{
			SPS* sps = (SPS*)result;
			sps->ps = HWVK.CreateShaderModule(spv, spv_size, file_name);
			if (!sps->ps)
				return E_FAIL;
			//	The reflection module dies inside parse_vk, so the output count
			//	has to come back out alongside the constants: it is what decides
			//	which scope a multi-output G-buffer shader belongs in.
			VK_StageReflection stage;
			if (!sps->constants.parse_vk(spv, spv_size, RC_dest_pixel, &stage))
			{
				HWVK.DestroyShaderModule(sps->ps);
				sps->ps = nullptr;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: pixel-shader reflection refused %s", file_name);
				return E_FAIL;
			}
			sps->ps_outputs = stage.output_count;
			//	The base texture and sampler the shader bus object mask samples for an alpha
			//	tested or blended mesh (R4: r4.cpp, where the pixel shader is created). The
			//	table is scanned, not searched, as R4 does.
			const R_constant* base_t = nullptr;
			const R_constant* base_s = nullptr;
			for (const ref_constant& c : sps->constants.table)
				if (!xr_strcmp(c->name, "s_base"))
					base_t = c._get();
				else if (!xr_strcmp(c->name, "smp_base"))
					base_s = c._get();
			sps->bus_base = base_t && base_s && base_t->type == RC_dx10texture && base_s->type == RC_sampler;
			if (sps->bus_base)
			{
				sps->bus_base_t = u8(base_t->samp.index);
				sps->bus_base_s = u8(base_s->samp.index);
			}
		}
		break;

	case 'v':
		{
			SVS* svs = (SVS*)result;
			svs->vs = HWVK.CreateShaderModule(spv, spv_size, file_name);
			if (!svs->vs)
				return E_FAIL;

			// The reflection module dies inside parse_vk, so the input list has
			// to come back out with it: it is the only description of this VS's
			// inputs that survives to pipeline-creation time.
			VK_StageReflection stage;
			if (!svs->constants.parse_vk(spv, spv_size, RC_dest_vertex, &stage))
			{
				HWVK.DestroyShaderModule(svs->vs);
				svs->vs = nullptr;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: vertex-shader reflection refused %s", file_name);
				return E_FAIL;
			}
			svs->signature = std::move(stage.inputs);
			svs->bus_uv_first = stage.uv_first;
		}
		break;

	case 'g':
		{
			SGS* sgs = (SGS*)result;
			sgs->gs = HWVK.CreateShaderModule(spv, spv_size, file_name);
			if (!sgs->gs)
				return E_FAIL;
			if (!sgs->constants.parse_vk(spv, spv_size, RC_dest_geometry))
			{
				HWVK.DestroyShaderModule(sgs->gs);
				sgs->gs = nullptr;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: geometry-shader reflection refused %s", file_name);
				return E_FAIL;
			}
		}
		break;

	//	hs/ds/cs also arrive on this void* path: the typed object was already
	//	allocated and passed through the void*&, so cast it back to its real
	//	type and let the template overload fill ->sh and route constants to the
	//	matching RC_dest_hull/domain/compute slot. These three are live, not
	//	placeholders: a tessellated pipeline is refused outright unless both the
	//	hull and domain modules are present alongside patch topology, and the
	//	compute module is dispatched on its own path, so a case dropped or left
	//	as a no-op here fails the pipeline rather than degrading quietly.
	case 'h':
		return create_shader_vk(pTarget, spv, spv_size, file_name, (SHS*&)result);
	case 'd':
		return create_shader_vk(pTarget, spv, spv_size, file_name, (SDS*&)result);
	case 'c':
		return create_shader_vk(pTarget, spv, spv_size, file_name, (SCS*&)result);

	default:
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: unexpected shader target '%s' for %s", pTarget, file_name);
		return E_FAIL;
	}
	return S_OK;
}

template <typename T>
inline HRESULT create_shader_vk(
	LPCSTR /*pTarget*/,
	const void* spv,
	u32 spv_size,
	LPCSTR file_name,
	T*& result)
{
	result->sh = ShaderTypeTraits<T>::CreateHWShader((DWORD const*)spv, spv_size);
	if (!result->sh)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: shader module failed for %s", file_name);
		return E_FAIL;
	}
	if (!result->constants.parse_vk(spv, spv_size, ShaderTypeTraits<T>::GetShaderDest()))
	{
		HWVK.DestroyShaderModule(result->sh);
		result->sh = nullptr;
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: reflection refused %s", file_name);
		return E_FAIL;
	}
	return S_OK;
}
