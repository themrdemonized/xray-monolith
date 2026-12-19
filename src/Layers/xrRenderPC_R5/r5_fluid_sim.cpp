// r5_fluid_sim.cpp : the fluid simulation, driven by the MOUNTED r3 fluid
// shader corpus. Ported from xrRenderDX10/3DFluid's dx103DFluidManager (pass
// order, per-pass constants, ping-pong), dx103DFluidGrid (the interior slice
// vertex buffer), dx103DFluidObstacles (both obstacle tiers) and
// dx103DFluidEmitters (density/velocity splat). r5_fluid.h owns the authored
// storage this reads (R5FluidVolume/R5FluidSettings/R5FluidEmitter); this file
// never mutates it.
//
// SHADER OWNERSHIP. Every formula lives in a mounted $game_shaders$ file, the
// same logical VS/GS/PS names R4's fluid blenders request. This file owns only
// resource creation, grid submission, render-target/scope selection, pipeline
// state, constants and pass order - the identical split R4 has. No fluid
// arithmetic is written in C++ here. Direct corpus loading fails closed on a
// missing or unopenable source. The ResourceManager path falls back to
// stub_default as R4 does, but this loader never uses it: a generic
// replacement can mismatch these caller-owned layouts.

// DEGRADE. The whole simulation is latched off, with one log line, when the
// device cannot back a 3D colour attachment in a required format or when a
// required mounted unit is missing/unopenable. Each obstacle tier latches
// independently: an install without the dynamic-obstacle trio loses dynamic
// obstacles only, and direct fluid corpus loads never substitute a generic
// shader with an incompatible interface.
// GEOMETRY AND THE DOMAIN BOUNDARY. Submission is R4's DrawSlices and nothing
// else: one triangle-list quad per interior slice z in [1, DIM-2], each quad
// spanning cells x,y in [1, DIM-1], with the integer slice index carried in
// TEXCOORD0.z for the mounted GS to route through
// SV_RenderTargetArrayIndex. R4 therefore never writes the boundary shell of
// any volume; those voxels keep their creation-time zero and act as the
// domain's fixed boundary condition. Drawing the full grid would destroy that
// condition, so the vertex count is load-bearing, not an optimisation.
//
// RESOURCES. R4 splits storage two ways and this matches it: one
// manager-global scratch set shared by every volume (velocity1, color_out,
// obstacles, obstvelocity, tempscalar, tempvector), plus three persistent
// per-volume volumes (velocity0, pressure, color). Each is a Create3D volume -
// one image reachable both as a layered colour attachment and as a Texture3D -
// and each starts zero-cleared, which is what the untouched boundary shell
// reads. After ProjectVelocity the volume's colour and the global colour_out
// trade places, R4's DetachAndSwapFluidData.
//

#include "stdafx.h"
#include "r5.h" // RImplementation.o.volumetricfog, RenderDebug::Enabled()
#include "r5_fluid.h"
#include "r5_corpus_shader.h" // r5_attach_standard_binders - the merged fluid-pass table's binder attach

#include "../xrRenderDX10/dx10BufferUtils.h" // CreateVertexBuffer - the slices VB
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkRenderTarget.h" // RenderTargetsVK.Create3D/Supports3D, RenderScopeVK
#include "../xrRenderVK/vkShaderCompiler.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "r5_create_shader.h" // r5_release_placed_vs (after vkHW.h: the traits header uses HWVK)
#include "../xrRenderVK/vkLog.h"
#include "../xrRender/tss_def.h"
#include "../xrRender/SH_Atomic.h" // SVS - the three mounted vertex-shader families

// Dynamic-obstacle gather (the dx103DFluidObstacles::ProcessDynamicObstacles
// port in r5_fluid_update) needs the spatial-query and physics-collision
// headers: ISpatial.h for g_SpatialSpace/q_box/STYPE_RENDERABLE/
// ISpatialShared, xr_object.h for CObject::physics_collision(), plus the
// physics interfaces xr_object.h does not itself pull in
// (IObjectPhysicsCollision/IPhysicsShell/IPhysicsGeometry).
#include "../../xrCDB/ISpatial.h"
#include "../../xrEngine/xr_object.h"
#include "../../xrEngine/IObjectPhysicsCollision.h"
#include "../../xrEngine/IPhysicsShell.h"
#include "../../xrEngine/IPhysicsGeometry.h"

#include <cstdlib>

namespace
{
	// DEFAULT-tier grid resolution, matching FluidManager.Initialize(70,70,70).
	// The (100,100,100) alternative tier is not ported: nothing here derives
	// DIM from level data, so raising it is a source change.
	const u32 R5_FLUID_DIM = 70;
	const float R5_FLUID_DIMF = 70.f;

	// R4's DrawSlices: VERTICES_PER_SLICE(6) * (DIM - 2) vertices, one
	// triangle list, so two primitives per interior slice.
	const u32 R5_FLUID_SLICE_VERTS = 6 * (R5_FLUID_DIM - 2);
	const u32 R5_FLUID_SLICE_PRIMS = R5_FLUID_SLICE_VERTS / 3;

	// The only timestep dx10 ever passes Update(); the 1/30 alternative next
	// to it is commented out there.
	const float R5_FLUID_TIMESTEP = 2.f;

	// ---------------------------------------------------------------------
	// Mounted units. A vertex family is shared by every pass that names the
	// same corpus .vs, so it compiles once and its reflected table merges
	// into each pass's own; the SVS wrapper exists because set_VS needs the
	// reflected input signature to build a vertex layout. SVS objects are
	// placement-newed into static storage and marked unmanaged (no resource
	// manager entry); shutdown destructs them in place, and whichever pass
	// initialises first creates the shared one.
	// ---------------------------------------------------------------------
	struct FluidVSUnit
	{
		alignas(SVS) char storage[sizeof(SVS)];
		SVS* svs = nullptr;
		R_constant_table table;
	};

	struct FluidGSUnit
	{
		VkShaderModule gs = VK_NULL_HANDLE;
		R_constant_table table;
	};

	FluidVSUnit s_vs_grid, s_vs_grid_oobb, s_vs_grid_dyn;
	FluidGSUnit s_gs_array, s_gs_array_oobb, s_gs_array_dyn;

	BOOL fluid_load_vs(FluidVSUnit& u, LPCSTR name)
	{
		VK_StageReflection stage;
		VkShaderModule m = r5_fluid_corpus_compile(name, ".vs", "vs_5_0", RC_dest_vertex, stage, u.table, name);
		if (VK_NULL_HANDLE == m)
			return FALSE;
		u.svs = new(u.storage) SVS();
		u.svs->unmanaged = true;
		u.svs->vs = (ID3DVertexShader*)m;
		u.svs->signature = std::move(stage.inputs);
		u.svs->set_name(name);
		return TRUE;
	}

	BOOL fluid_load_gs(FluidGSUnit& u, LPCSTR name)
	{
		VK_StageReflection stage;
		u.gs = r5_fluid_corpus_compile(name, ".gs", "gs_5_0", RC_dest_geometry, stage, u.table, name);
		return u.gs != VK_NULL_HANDLE;
	}

	// R4's per-element blend, exactly three shapes across the whole table.
	enum FluidBlend
	{
		FB_Off = 0,
		//	Confinement adds its force to the velocity already in the target.
		FB_Additive,
		//	The gaussian splat lerps colour by src alpha while accumulating
		//	alpha itself - R4 patches both alpha factors to ONE.
		FB_Gaussian,
	};

	// ---------------------------------------------------------------------
	// One mounted pass: the VS/GS families it draws with, its own PS, the
	// three stages' reflections merged into one table (so a single
	// set_Constants/set_c sequence reaches every stage's cbuffer block), the
	// baked pipeline state, and two texture lists alternated per draw.
	// CBackend::set_Textures short-circuits on an unchanged list POINTER, so
	// mutating one list in place would be ignored from the second draw on;
	// two persistent lists alternated by parity keep every rebind visible.
	// ---------------------------------------------------------------------
	struct FluidPass
	{
		LPCSTR name = nullptr;
		FluidVSUnit* vs = nullptr;
		FluidGSUnit* gs = nullptr;
		VkShaderModule ps = VK_NULL_HANDLE;
		R_constant_table ps_table;
		R_constant_table combined;
		vkState* state = nullptr;
		STextureList* tex[2] = {nullptr, nullptr};
		u32 flip = 0;
	};

	FluidPass p_advect, p_advect_temp, p_advect_bfecc, p_advect_bfecc_temp;
	FluidPass p_advect_vel, p_advect_vel_g;
	FluidPass p_vorticity, p_confinement, p_divergence, p_jacobi, p_project;
	FluidPass p_gaussian;
	FluidPass p_obst_static, p_obst_dynamic;

	// Every fluid sampler clamps on W as well: these are Texture3D samplers,
	// and the shared 2D helpers only ever set U/V.
	void fluid_set_sampler(SimulatorStates& code, u32 slot, u32 filter, u32 addr)
	{
		code.set_SAMP(slot, D3DSAMP_MINFILTER, filter);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, filter);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, addr);
	}

	BOOL fluid_load_pass(FluidPass& p, LPCSTR ps_name, FluidVSUnit& vs, FluidGSUnit& gs, FluidBlend blend)
	{
		p.name = ps_name;
		p.vs = &vs;
		p.gs = &gs;

		VK_StageReflection ps_stage;
		p.ps = r5_fluid_corpus_compile(ps_name, ".ps", "ps_5_0", RC_dest_pixel, ps_stage, p.ps_table, ps_name);
		if (VK_NULL_HANDLE == p.ps)
			return FALSE;

		p.combined = vs.table;
		p.combined.merge(&gs.table);
		p.combined.merge(&p.ps_table);
		//	R_constant_table::merge does NOT carry the `handler` field across
		//	(r_constants.cpp) - a per-stage attach on vs.table/gs.table/
		//	p.ps_table before this merge would be silently discarded for
		//	every name the gs/ps stages contribute. Attach once, here, on the
		//	fully merged table instead, so fluid's own standard constants
		//	(m_inv_V, screen_res, ...) never read a stale or null handler.
		r5_attach_standard_binders(p.combined);

		//	r_Pass(vs, gs, ps, fog=false, zTest=FALSE, zWrite=FALSE, ...) plus
		//	r_CullMode(D3DCULL_NONE) on every fluid element: the slice quads
		//	are submitted in one winding and must rasterize regardless.
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FB_Off != blend);
		if (FB_Additive == blend)
		{
			code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
			code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
			code.set_RS(D3DRS_BLENDOP, D3DBLENDOP_ADD);
			code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
			code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
			code.set_RS(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
		}
		else if (FB_Gaussian == blend)
		{
			code.set_RS(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
			code.set_RS(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
			code.set_RS(D3DRS_BLENDOP, D3DBLENDOP_ADD);
			code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
			code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
			code.set_RS(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
		}

		//	R4's fluid blenders declare these four; a name the compiled pass
		//	does not reflect is simply absent from the merged table.
		auto samp = [&](LPCSTR name, u32 filter, u32 addr)
		{
			const R_constant* c = p.combined.get(name);
			if (c)
				fluid_set_sampler(code, u32(c->samp.index), filter, addr);
		};
		samp("samPointClamp", D3DTEXF_POINT, D3DTADDRESS_CLAMP);
		samp("samLinear", D3DTEXF_LINEAR, D3DTADDRESS_CLAMP);
		samp("samLinearClamp", D3DTEXF_LINEAR, D3DTADDRESS_CLAMP);
		samp("samRepeat", D3DTEXF_LINEAR, D3DTADDRESS_WRAP);

		p.state = vkState::Create(code);
		if (!p.state)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: %s state creation failed", ps_name);
			return FALSE;
		}
		p.tex[0] = xr_new<STextureList>();
		p.tex[1] = xr_new<STextureList>();
		return TRUE;
	}

	// ---------------------------------------------------------------------
	// One 3D volume: the layered attachment view a pass renders into and the
	// CTexture a later pass samples through the same image's 3D view. The
	// "$user$" prefix is load-bearing - it is what stops the texture loader
	// from looking for the name on disk; binding itself is by the mounted
	// shader's own reflected name, so the registry name is otherwise free.
	// ---------------------------------------------------------------------
	struct FluidVolumeTex
	{
		VkImageView rt = VK_NULL_HANDLE;
		VkImage image = VK_NULL_HANDLE;
		ref_texture tex;
	};

	BOOL fluid_volume_create(FluidVolumeTex& v, LPCSTR name, VkFormat fmt)
	{
		VkImageView sample_view = VK_NULL_HANDLE;
		v.rt = RenderTargetsVK.Create3D(name, R5_FLUID_DIM, R5_FLUID_DIM, R5_FLUID_DIM, fmt, &sample_view, &v.image);
		if (VK_NULL_HANDLE == v.rt)
			return FALSE;
		v.tex.create(name);
		if (!v.tex)
		{
			RenderTargetsVK.Destroy(v.rt);
			v.rt = VK_NULL_HANDLE;
			v.image = VK_NULL_HANDLE;
			return FALSE;
		}
		v.tex->surface_set((ID3DBaseTexture*)v.image);
		return TRUE;
	}

	void fluid_volume_destroy(FluidVolumeTex& v)
	{
		if (v.tex)
		{
			v.tex->surface_set(nullptr);
			v.tex.destroy();
		}
		if (v.rt)
			RenderTargetsVK.Destroy(v.rt);
		v.rt = VK_NULL_HANDLE;
		v.image = VK_NULL_HANDLE;
	}

	// The manager-global scratch set: R4 allocates exactly one of each for
	// every volume in the level, and the pass order below is what keeps that
	// sharing safe - no volume's scratch content survives its own sim step.
	struct FluidGlobals
	{
		FluidVolumeTex velocity1, color_out, obstacles, obstvelocity, tempscalar, tempvector;
	};

	FluidGlobals s_g;

	struct FluidObstaclePlanes
	{
		Fvector4 p[6];
	};

	// Per-volume runtime GPU state, index-aligned with r5_fluid_volumes():
	// the same split as v_static/v_static_feed, where the R5FluidVolume
	// vector stays passive authored data and this vector is the parallel
	// "what got built for it on the GPU".
	struct FluidSim
	{
		bool tried = false;
		bool ready = false;

		FluidVolumeTex velocity0, pressure, color;

		// Emitter world->fluid, DIM-1 scaled. Applied only to an
		// ini-authored world-space emitter position.
		Fmatrix world_to_fluid;

		// Obstacle world->fluid, DIM scaled (R4 uses the grid dimension
		// unshrunk here), plus its inverse - the dynamic tier's
		// LocalToWorld. Using the emitter transform for obstacles shrinks
		// every obstacle shell to (DIM-1)/DIM.
		Fmatrix world_to_fluid_obstacle;
		Fmatrix fluid_obstacle_to_world;

		// Static obstacles only: vol.obstacles never moves, so its clip
		// planes are level-load-time constants. The rasterize itself - both
		// tiers - still runs every sim step.
		xr_vector<FluidObstaclePlanes> obstacle_planes;
	};

	xr_vector<FluidSim> s_sim;

	// Dynamic-obstacle gather scratch, file-scope so r5_fluid_update reuses
	// its capacity across sim steps instead of reallocating. The renderer
	// runs single-threaded, so no lock is needed.
	xr_vector<ISpatialShared> s_fluid_renderables;

	// The unit box's six clip planes (half-extent 0.5), obstacle-local space.
	const Fvector4 s_unit_clip_planes[6] = {
		{-1.f, 0.0f, 0.0f, 0.5f}, {1.f, 0.0f, 0.0f, 0.5f},
		{0.0f, -1.f, 0.0f, 0.5f}, {0.0f, 1.f, 0.0f, 0.5f},
		{0.0f, 0.0f, -1.f, 0.5f}, {0.0f, 0.0f, 1.f, 0.5f},
	};

	// ---------------------------------------------------------------------
	// Texture binding. R4's blenders bind the whole simulation set on every
	// element and then patch individual stages per pass (the Texture_color
	// and Texture_pressure alternations); reproducing that wholesale keeps
	// this file from having to guess which names a mounted PS declares -
	// anything unreflected is dropped. The one deviation Vulkan forces: an
	// image that is a colour attachment in this pass cannot also be a
	// sampled resource in it, so the pass's own targets are skipped.
	// ---------------------------------------------------------------------
	struct FluidBindSet
	{
		const FluidVolumeTex* velocity0 = nullptr;
		const FluidVolumeTex* velocity1 = nullptr;
		const FluidVolumeTex* color = nullptr;
		const FluidVolumeTex* color_out = nullptr;
		const FluidVolumeTex* pressure = nullptr;
		const FluidVolumeTex* obstacles = nullptr;
		const FluidVolumeTex* obstvelocity = nullptr;
		const FluidVolumeTex* tempscalar = nullptr;
		const FluidVolumeTex* tempvector = nullptr;
	};

	STextureList* fluid_bind(FluidPass& p, const FluidBindSet& b, const FluidVolumeTex* rt0,
	                          const FluidVolumeTex* rt1 = nullptr)
	{
		STextureList* list = p.tex[p.flip & 1];
		p.flip ^= 1;
		list->clear();

		const std::pair<LPCSTR, const FluidVolumeTex*> named[] = {
			{"Texture_velocity0", b.velocity0},
			{"Texture_velocity1", b.velocity1},
			{"Texture_color", b.color},
			{"Texture_color_out", b.color_out},
			{"Texture_pressure", b.pressure},
			{"Texture_obstacles", b.obstacles},
			{"Texture_obstvelocity", b.obstvelocity},
			{"Texture_tempscalar", b.tempscalar},
			{"Texture_tempvector", b.tempvector},
		};
		for (const auto& n : named)
		{
			if (!n.second || n.second == rt0 || n.second == rt1)
				continue;
			const R_constant* c = p.combined.get(n.first);
			if (c)
				list->push_back(std::make_pair(u32(c->samp.index), n.second->tex));
		}
		return list;
	}

	// The volume's whole current image set, before any per-pass patch.
	FluidBindSet fluid_bind_set(const FluidSim& sim)
	{
		FluidBindSet b;
		b.velocity0 = &sim.velocity0;
		b.velocity1 = &s_g.velocity1;
		b.color = &sim.color;
		b.color_out = &s_g.color_out;
		b.pressure = &sim.pressure;
		b.obstacles = &s_g.obstacles;
		b.obstvelocity = &s_g.obstvelocity;
		b.tempscalar = &s_g.tempscalar;
		b.tempvector = &s_g.tempvector;
		return b;
	}

	// ---------------------------------------------------------------------
	// Geometry - R4's m_pSlicesBuffer verbatim. Tex.z carries the integer
	// slice index the mounted GS turns into SV_RenderTargetArrayIndex; the
	// x/y half-texel asymmetry the sim's texcoord math depends on is the
	// rasterizer's own pixel-centre convention again.
	// ---------------------------------------------------------------------
	struct FluidSimVert
	{
		float px, py, pz;
		float tx, ty, tz;
	};

	ID3DVertexBuffer* s_slices_vb = nullptr;
	ref_geom s_slices_geom;

	BOOL fluid_ensure_geom()
	{
		if (s_slices_geom)
			return TRUE;

		static D3DVERTEXELEMENT9 layout[] = {
			{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
			{0, 12, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
			D3DDECL_END(),
		};

		const float w = R5_FLUID_DIMF;
		const float h = R5_FLUID_DIMF;
		xr_vector<FluidSimVert> verts;
		verts.reserve(R5_FLUID_SLICE_VERTS);
		for (u32 z = 1; z < R5_FLUID_DIM - 1; ++z)
		{
			const float fz = float(z);
			const FluidSimVert v1 = {1.f * 2.f / w - 1.f, -1.f * 2.f / h + 1.f, 0.f, 1.f, 1.f, fz};
			const FluidSimVert v2 = {(w - 1.f) * 2.f / w - 1.f, -1.f * 2.f / h + 1.f, 0.f, w - 1.f, 1.f, fz};
			const FluidSimVert v3 = {
				(w - 1.f) * 2.f / w - 1.f, -(h - 1.f) * 2.f / h + 1.f, 0.f, w - 1.f, h - 1.f, fz
			};
			const FluidSimVert v4 = {1.f * 2.f / w - 1.f, -(h - 1.f) * 2.f / h + 1.f, 0.f, 1.f, h - 1.f, fz};
			verts.push_back(v1);
			verts.push_back(v2);
			verts.push_back(v3);
			verts.push_back(v1);
			verts.push_back(v3);
			verts.push_back(v4);
		}

		if (FAILED(dx10BufferUtils::CreateVertexBuffer(&s_slices_vb, verts.data(),
		                                              u32(verts.size() * sizeof(FluidSimVert)))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: slices VB creation failed");
			return FALSE;
		}
		s_slices_geom.create(layout, s_slices_vb, nullptr);
		if (!s_slices_geom)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: slices geometry creation failed");
			return FALSE;
		}
		return TRUE;
	}

	// ---------------------------------------------------------------------
	// Unit compilation, in three independently latched tiers. The base tier
	// carries the whole simulation, so losing any of it disables the
	// feature; an obstacle tier disables only its own draws. Failures log
	// once and never retry.
	// ---------------------------------------------------------------------
	bool s_units_tried = false;
	bool s_base_ready = false;
	bool s_static_obstacles_ready = false;
	bool s_dynamic_obstacles_ready = false;

	void fluid_compile_units()
	{
		if (s_units_tried)
			return;
		s_units_tried = true;

		if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: shader compiler unavailable, simulation disabled");
			return;
		}

		if (!fluid_load_vs(s_vs_grid, "fluid_grid") || !fluid_load_gs(s_gs_array, "fluid_array"))
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: base grid vertex/geometry shaders unavailable, simulation disabled");
			return;
		}

		s_base_ready =
			fluid_load_pass(p_advect, "fluid_advect", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_advect_temp, "fluid_advect_temp", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_advect_bfecc, "fluid_advect_bfecc", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_advect_bfecc_temp, "fluid_advect_bfecc_temp", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_advect_vel, "fluid_advect_vel", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_advect_vel_g, "fluid_advect_vel_g", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_vorticity, "fluid_vorticity", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_confinement, "fluid_confinement", s_vs_grid, s_gs_array, FB_Additive) &&
			fluid_load_pass(p_divergence, "fluid_divergence", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_jacobi, "fluid_jacobi", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_project, "fluid_project", s_vs_grid, s_gs_array, FB_Off) &&
			fluid_load_pass(p_gaussian, "fluid_gaussian", s_vs_grid, s_gs_array, FB_Gaussian);
		if (!s_base_ready)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: one or more mounted simulation passes unavailable, simulation disabled");
			return;
		}

		if (fluid_load_vs(s_vs_grid_oobb, "fluid_grid_oobb") && fluid_load_gs(s_gs_array_oobb, "fluid_array_oobb"))
			s_static_obstacles_ready =
				fluid_load_pass(p_obst_static, "fluid_obst_static_oobb", s_vs_grid_oobb, s_gs_array_oobb, FB_Off);
		if (!s_static_obstacles_ready)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: static-obstacle shaders unavailable, that tier is off (simulation continues)");

		//	R4's names, requested as-is. An install that spells them
		//	differently loses this tier rather than getting a guessed
		//	substitute or an engine-side re-derivation of the velocity field.
		if (fluid_load_vs(s_vs_grid_dyn, "fluid_grid_dyn_oobb") && fluid_load_gs(s_gs_array_dyn, "fluid_array_dyn_oobb"))
			s_dynamic_obstacles_ready =
				fluid_load_pass(p_obst_dynamic, "fluid_obst_dynamic_oobb", s_vs_grid_dyn, s_gs_array_dyn, FB_Off);
		if (!s_dynamic_obstacles_ready)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: dynamic-obstacle shaders unavailable, that tier is off (simulation continues)");
	}

	// A 3D image that is also a colour attachment is legal but uncommon, and
	// blending into one is a separate capability. Both are asked once, for
	// every format the sim needs, BEFORE anything is allocated: giving up
	// part-way would leave a half-built resource set nothing can use.
	BOOL fluid_caps_ok()
	{
		struct Probe
		{
			VkFormat fmt;
			BOOL blend;
			LPCSTR name;
		};
		//	velocity/obstacle-velocity/temp-vector share RGBA16F, which the
		//	confinement pass blends into; colour and pressure share R16F,
		//	which the gaussian splat blends into; the obstacle mask is never
		//	blended.
		static const Probe probes[] = {
			{VK_FORMAT_R16G16B16A16_SFLOAT, TRUE, "R16G16B16A16_SFLOAT"},
			{VK_FORMAT_R16_SFLOAT, TRUE, "R16_SFLOAT"},
			{VK_FORMAT_R8_UNORM, FALSE, "R8_UNORM"},
		};
		for (const Probe& p : probes)
		{
			if (!RenderTargetsVK.Supports3D(p.fmt, R5_FLUID_DIM, R5_FLUID_DIM, R5_FLUID_DIM, p.blend))
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: no %ux%ux%u 3D colour attachment%s in %s, simulation disabled", R5_FLUID_DIM, R5_FLUID_DIM, R5_FLUID_DIM, p.blend ? " with blending" : "", p.name);
				return FALSE;
			}
		}
		return TRUE;
	}

	bool s_globals_tried = false;
	bool s_globals_ready = false;

	// Capability probe, mounted units, slice geometry and the manager-global
	// volume set - everything the simulation needs before any single volume
	// is looked at. Latched: a failure disables the feature for the process.
	BOOL fluid_globals_ready()
	{
		if (s_globals_tried)
			return s_globals_ready;
		s_globals_tried = true;

		if (!fluid_caps_ok())
			return FALSE;

		fluid_compile_units();
		if (!s_base_ready)
			return FALSE;

		if (!fluid_ensure_geom())
			return FALSE;

		BOOL ok = TRUE;
		ok &= fluid_volume_create(s_g.velocity1, "$user$Texture_velocity1", VK_FORMAT_R16G16B16A16_SFLOAT);
		ok &= fluid_volume_create(s_g.color_out, "$user$Texture_color_out", VK_FORMAT_R16_SFLOAT);
		ok &= fluid_volume_create(s_g.obstacles, "$user$Texture_obstacles", VK_FORMAT_R8_UNORM);
		ok &= fluid_volume_create(s_g.obstvelocity, "$user$Texture_obstvelocity", VK_FORMAT_R16G16B16A16_SFLOAT);
		ok &= fluid_volume_create(s_g.tempscalar, "$user$Texture_tempscalar", VK_FORMAT_R16_SFLOAT);
		ok &= fluid_volume_create(s_g.tempvector, "$user$Texture_tempvector", VK_FORMAT_R16G16B16A16_SFLOAT);
		if (!ok)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: shared simulation volumes could not be created, simulation disabled");
			return FALSE;
		}

		s_globals_ready = true;
		return TRUE;
	}

	// Builds this volume's three persistent volumes, both cached
	// world<->fluid transforms and the static obstacle clip planes, once, the
	// first time the volume is simulated.
	BOOL fluid_prepare(FluidSim& sim, const R5FluidVolume& vol, u32 index)
	{
		sim.tried = true;

		string64 nm;
		BOOL ok = TRUE;
		xr_sprintf(nm, "$user$fluid_%u_velocity0", index);
		ok &= fluid_volume_create(sim.velocity0, nm, VK_FORMAT_R16G16B16A16_SFLOAT);
		xr_sprintf(nm, "$user$fluid_%u_pressure", index);
		ok &= fluid_volume_create(sim.pressure, nm, VK_FORMAT_R16_SFLOAT);
		xr_sprintf(nm, "$user$fluid_%u_color", index);
		ok &= fluid_volume_create(sim.color, nm, VK_FORMAT_R16_SFLOAT);
		if (!ok)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK fluid: volume %u - one or more 3D volumes failed, skipping", index);
			fluid_volume_destroy(sim.velocity0);
			fluid_volume_destroy(sim.pressure);
			fluid_volume_destroy(sim.color);
			return FALSE;
		}

		// Emitter world->fluid: world point into fluid-grid cell space,
		// DIM-1 scaled, Y axis negated.
		{
			Fmatrix scale, translate, translate_scale, inv_transform;
			scale.scale(R5_FLUID_DIMF - 1.f, -(R5_FLUID_DIMF - 1.f), R5_FLUID_DIMF - 1.f);
			translate.translate(0.5f, -0.5f, 0.5f);
			translate_scale.mul(scale, translate);
			inv_transform.invert(vol.transform);
			sim.world_to_fluid.mul(translate_scale, inv_transform);
		}

		// Obstacle world->fluid: same construction, DIM scaled, plus the
		// inverse the dynamic tier uploads as LocalToWorld.
		{
			Fmatrix scale, translate, translate_scale, inv_transform;
			scale.scale(R5_FLUID_DIMF, -R5_FLUID_DIMF, R5_FLUID_DIMF);
			translate.translate(0.5f, -0.5f, 0.5f);
			translate_scale.mul(scale, translate);
			inv_transform.invert(vol.transform);
			sim.world_to_fluid_obstacle.mul(translate_scale, inv_transform);
			sim.fluid_obstacle_to_world.invert(sim.world_to_fluid_obstacle);
		}

		// Static clip planes: Transform = WorldToFluid * Obstacle;
		// ClipTransform = transpose(invert(Transform)); each unit plane
		// transformed then normalized. No box-size scaling on this tier.
		sim.obstacle_planes.reserve(vol.obstacles.size());
		for (const Fmatrix& obst : vol.obstacles)
		{
			Fmatrix transform, inv_transform, clip_transform;
			transform.mul(sim.world_to_fluid_obstacle, obst);
			inv_transform.invert(transform);
			clip_transform.transpose(inv_transform);

			FluidObstaclePlanes planes;
			for (u32 i = 0; i < 6; ++i)
			{
				clip_transform.transform(planes.p[i], s_unit_clip_planes[i]);
				planes.p[i].normalize_as_plane();
			}
			sim.obstacle_planes.push_back(planes);
		}

		sim.ready = true;
		return TRUE;
	}

	// SimpleDraught's periodic factor, read only by the ApplyVelocity path -
	// R4's ApplyDensity Draught arm is commented out, so density never varies
	// with the period/phase/amp trio.
	float fluid_draught_factor(const R5FluidEmitter& e, float t)
	{
		if (R5FluidEmitter::Draught != e.type)
			return 1.f;
		float period = e.draught_period;
		if (period < 0.0001f)
			period = 0.0001f;
		return 1.f + e.draught_amp * _sin((t + e.draught_phase) * (2.f * float(PI)) / period);
	}

	// ---------------------------------------------------------------------
	// Scope and submission helpers. No fluid pass ever wants depth, and no
	// pass uses more than two colour attachments.
	// ---------------------------------------------------------------------
	void fluid_set_rt(const FluidVolumeTex* rt0, const FluidVolumeTex* rt1 = nullptr)
	{
		VkImageView v0 = VK_NULL_HANDLE;
		VkImageView v1 = VK_NULL_HANDLE;
		if (rt0)
			v0 = rt0->rt;
		if (rt1)
			v1 = rt1->rt;
		RCache.set_RT((ID3DRenderTargetView*)v0, 0);
		RCache.set_RT((ID3DRenderTargetView*)v1, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
		RCache.set_ZB(nullptr);
	}

	// R4 clears with an immediate ClearRenderTargetView; the equivalent here
	// is the load-op latch plus a forced scope open, which also guarantees
	// the latch is consumed by this target rather than leaking into whatever
	// scope opens next when a tier draws nothing.
	void fluid_clear_rt(LPCSTR who, const FluidVolumeTex* rt0, const FluidVolumeTex* rt1 = nullptr)
	{
		fluid_set_rt(rt0, rt1);
		RenderScopeVK.ClearNextOpen(who, 0.f);
		RCache.set_RT_apply();
	}

	// Whole-run constants R4 binds through its blender's R_constant_setup
	// binders. DIM is a build constant here, so they are pushed per pass.
	void fluid_pass_begin(FluidPass& p)
	{
		RCache.set_VS(p.vs->svs);
		RCache.set_GS((ID3DGeometryShader*)p.gs->gs, p.name);
		RCache.set_PS((ID3DPixelShader*)p.ps, p.name);
		RCache.set_States(p.state);
		RCache.set_Constants(&p.combined);
		RCache.set_c("textureWidth", R5_FLUID_DIMF);
		RCache.set_c("textureHeight", R5_FLUID_DIMF);
		RCache.set_c("textureDepth", R5_FLUID_DIMF);
		RCache.set_c("gridDim", R5_FLUID_DIMF, R5_FLUID_DIMF, R5_FLUID_DIMF, 0.f);
		RCache.set_c("recGridDim", 1.f / R5_FLUID_DIMF, 1.f / R5_FLUID_DIMF, 1.f / R5_FLUID_DIMF, 0.f);
		RCache.set_c("maxGridDim", R5_FLUID_DIMF);
	}

	void fluid_draw_slices()
	{
		RCache.set_Geometry(s_slices_geom);
		RCache.Render(D3DPT_TRIANGLELIST, 0, R5_FLUID_SLICE_PRIMS);
	}
} // namespace

void r5_fluid_sim_shutdown()
{
	// Device-scope teardown. The mounted modules, states and the slice
	// geometry are process-lifetime by design, but a surviving
	// VkShaderModule at vkDestroyDevice is a validation error - so this MUST
	// run once from the renderer's device-target teardown, never from
	// r5_fluid_sim_unload, which owns only the level-scope half of the split.
	FluidPass* const passes[] = {
		&p_advect, &p_advect_temp, &p_advect_bfecc, &p_advect_bfecc_temp,
		&p_advect_vel, &p_advect_vel_g,
		&p_vorticity, &p_confinement, &p_divergence, &p_jacobi, &p_project,
		&p_gaussian, &p_obst_static, &p_obst_dynamic,
	};
	for (FluidPass* p : passes)
	{
		if (p->ps)
			HWVK.DestroyShaderModule(p->ps);
		p->ps = VK_NULL_HANDLE;
		p->ps_table.clear();
		p->combined.clear();
		if (p->state)
		{
			p->state->Release();
			p->state = nullptr;
		}
		xr_delete(p->tex[0]);
		xr_delete(p->tex[1]);
		p->flip = 0;
	}

	// Placement-built, unregistered SVS objects (`unmanaged`): each is
	// destructed in place, returning its module through HWVK.
	FluidVSUnit* const vs_units[] = {&s_vs_grid, &s_vs_grid_oobb, &s_vs_grid_dyn};
	for (FluidVSUnit* u : vs_units)
	{
		r5_release_placed_vs(u->svs);
		u->table.clear();
	}

	FluidGSUnit* const gs_units[] = {&s_gs_array, &s_gs_array_oobb, &s_gs_array_dyn};
	for (FluidGSUnit* u : gs_units)
	{
		if (u->gs)
			HWVK.DestroyShaderModule(u->gs);
		u->gs = VK_NULL_HANDLE;
		u->table.clear();
	}

	s_units_tried = false;
	s_base_ready = false;
	s_static_obstacles_ready = false;
	s_dynamic_obstacles_ready = false;

	s_slices_geom.destroy();
	_RELEASE(s_slices_vb);

	// Per-volume sims first: reuses r5_fluid_sim_unload()'s own
	// fluid_volume_destroy calls so a device shutdown mid-level does not
	// leak s_sim's 3D volumes and a fresh device always starts with an
	// empty s_sim, with no double-destroy versus a prior level unload.
	//	r5_fluid_sim_shutdown() runs from CRenderTarget::Destroy() on
	//	both a bare device reset (vid_restart) and a full level/device
	//	teardown, and Destroy() itself cannot tell the two apart - "reset"
	//	is the only caller-local tag available here, distinct from the
	//	"level unload" r5_fluid_unload() passes below.
	r5_fluid_sim_unload("reset");

	fluid_volume_destroy(s_g.velocity1);
	fluid_volume_destroy(s_g.color_out);
	fluid_volume_destroy(s_g.obstacles);
	fluid_volume_destroy(s_g.obstvelocity);
	fluid_volume_destroy(s_g.tempscalar);
	fluid_volume_destroy(s_g.tempvector);
	s_globals_tried = false;
	s_globals_ready = false;

	// The draw pipeline's own process-lifetime device objects share this
	// single teardown entry point, so both halves of the fluid feature are
	// destroyed before vkDestroyDevice without adding a second call site.
	r5_fluid_draw_shutdown();
}

void r5_fluid_sim_unload(LPCSTR caller)
{
	// Level-scope only: the per-volume 3D volumes go, the manager-global set
	// and every mounted unit stay, exactly as R4's manager outlives one
	// level's fluid data. r5_fluid_load() rebuilds the vector next level.
	//
	// This also runs on a bare device reset (r5_fluid_sim_shutdown() calls
	// it unconditionally from CRenderTarget::Destroy), where R4 keeps each
	// volume's simulation state alive - only FluidManager's screen-space ray
	// targets get resized. The count is captured before any destroy/clear
	// touches s_sim so the record's "before" value is real, not inferred
	// from a container that has already been emptied.
	const size_t sim_count_before = s_sim.size();
	for (FluidSim& sim : s_sim)
	{
		fluid_volume_destroy(sim.velocity0);
		fluid_volume_destroy(sim.pressure);
		fluid_volume_destroy(sim.color);
	}
	s_sim.clear();

	// Not throttled: this is a reset/unload boundary, not a per-frame one.
	// Routing must re-check the sink on every call - RenderDebug::Enabled() and the
	// dedicated sink's open state can each change independently between
	// calls - so neither is safe to cache.
	if (RenderDebug::Enabled() && VkLogSinkEnabled())
	{
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			"VK fluid: sim unload (%s) - %u volume(s) before, %u after", caller, u32(sim_count_before), u32(s_sim.size()));
	}
}

void r5_fluid_update(const R5FluidVolume& volume, u32 index)
{
	if (!fluid_globals_ready())
		return;

	if (index >= s_sim.size())
		s_sim.resize(index + 1);
	FluidSim& sim = s_sim[index];

	if (!sim.tried)
		fluid_prepare(sim, volume, index);
	if (!sim.ready)
		return;

	const u64 t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;

	const float timestep = R5_FLUID_TIMESTEP;
	const float t = Device.fTimeGlobal;
	const bool fire = (R5FluidSettings::Fire == volume.settings.sim_type);

	// The caller runs inside the scene's own G-buffer scope, and the phases
	// after it (render_scene_dynamic and friends) bind no targets of their own
	// - they inherit whatever is staged. So this function is responsible for
	// leaving the whole render scope exactly as it found it: targets, depth,
	// scope layer count and viewport override. A leaked layer count or
	// viewport would put every later phase this frame into a 70x70 layered
	// scope; leaked targets would redirect the rest of the scene into a
	// simulation volume.
	ID3DRenderTargetView* saved_rt[4] = {
		RCache.get_RT(0), RCache.get_RT(1), RCache.get_RT(2), RCache.get_RT(3)
	};
	ID3DDepthStencilView* saved_zb = RCache.get_ZB();

	// Every pass rasterizes one DIM x DIM slice per layer, and the scope
	// covers every slice of the volume at once.
	RCache.set_ViewportSizeOverride(R5_FLUID_DIMF, R5_FLUID_DIMF);
	RCache.set_RT_Layers(R5_FLUID_DIM);

	const FluidBindSet base = fluid_bind_set(sim);

	// --- UpdateObstacles: clear the MRT pair, then dynamic obstacles, then
	// static ones LAST so static velocity overrides dynamic where shells
	// overlap. The whole sequence runs every sim step. -------------------
	fluid_clear_rt("fluid obstacles", &s_g.obstacles, &s_g.obstvelocity);

	u32 n_dynamic_obstacles = 0;
	if (s_dynamic_obstacles_ready && g_SpatialSpace)
	{
		Fbox local_box;
		local_box.min.set(-0.5f, -0.5f, -0.5f);
		local_box.max.set(0.5f, 0.5f, 0.5f);
		Fbox world_box;
		world_box.invalidate();
		world_box.modify(local_box, volume.transform);
		Fvector center, half_extent;
		world_box.getcenter(center);
		world_box.getradius(half_extent);

		s_fluid_renderables.clear();
		g_SpatialSpace->q_box(s_fluid_renderables, 0, STYPE_RENDERABLE, center, half_extent);

		bool pass_open = false;
		auto open_pass = [&]()
		{
			if (pass_open)
				return;
			pass_open = true;
			fluid_pass_begin(p_obst_dynamic);
			// Set once for the whole dynamic sweep, as R4 does.
			RCache.set_c("WorldToLocal", sim.world_to_fluid_obstacle);
			RCache.set_c("LocalToWorld", sim.fluid_obstacle_to_world);
			RCache.set_Textures(fluid_bind(p_obst_dynamic, base, &s_g.obstacles, &s_g.obstvelocity));
		};

		auto process_element = [&](const IPhysicsElement& element)
		{
			// Mass centre and both velocities are read ONCE per element, not
			// per geometry. They are world-space and pre-scaled by R4's own
			// fVelocityScale = (1/timestep) / (30*2) * 6.
			const Fvector& mass_center3 = element.mass_Center();
			Fvector angular3, translation3;
			element.get_AngularVel(angular3);
			element.get_LinearVel(translation3);
			const float velocity_scale = (1.f / timestep) / (30.f * 2.f) * 6.f;
			angular3.mul(velocity_scale);
			translation3.mul(velocity_scale);

			const u16 n_geoms = element.numberOfGeoms();
			for (u16 gi = 0; gi < n_geoms; ++gi)
			{
				const IPhysicsGeometry* geom = element.geometry(gi);
				if (!geom || !geom->collide_fluids())
					continue;

				// Transform = WorldToFluid * OOBBTransform. OOBBTransform
				// carries no box scale: the unit clip planes' w is scaled by
				// BoxSize[axis] instead, which has the same net effect
				// without baking scale into the matrix.
				Fmatrix oobb_transform;
				Fvector box_size;
				geom->get_Box(oobb_transform, box_size);

				Fmatrix obst_transform, inv_transform, clip_transform;
				obst_transform.mul(sim.world_to_fluid_obstacle, oobb_transform);
				inv_transform.invert(obst_transform);
				clip_transform.transpose(inv_transform);

				open_pass();
				RCache.set_c("MassCenter", mass_center3.x, mass_center3.y, mass_center3.z, 0.f);
				RCache.set_c("OOBBWorldAngularVelocity", angular3.x, angular3.y, angular3.z, 0.f);
				RCache.set_c("OOBBWorldTranslationVelocity", translation3.x, translation3.y, translation3.z, 0.f);
				for (u32 i = 0; i < 6; ++i)
				{
					Fvector4 plane = s_unit_clip_planes[i];
					plane.w *= box_size[i / 2];
					Fvector4 transformed;
					clip_transform.transform(transformed, plane);
					transformed.normalize_as_plane();
					RCache.set_ca("OOBBClipPlane", i, transformed);
				}
				fluid_draw_slices();
				++n_dynamic_obstacles;
			}
		};

		for (ISpatialShared& s : s_fluid_renderables)
		{
			if (!s)
				continue;
			CObject* obj = s->dcast_CObject();
			if (!obj)
				continue;
			const IObjectPhysicsCollision* collision = obj->physics_collision();
			if (!collision)
				continue;

			if (const IPhysicsShell* shell = collision->physics_shell())
			{
				const u16 n_elements = shell->get_ElementsNumber();
				for (u16 ei = 0; ei < n_elements; ++ei)
					process_element(shell->Element(ei));
			}
			else if (const IPhysicsElement* character = collision->physics_character())
			{
				process_element(*character);
			}
		}
	}

	if (s_static_obstacles_ready && !sim.obstacle_planes.empty())
	{
		fluid_pass_begin(p_obst_static);
		RCache.set_Textures(fluid_bind(p_obst_static, base, &s_g.obstacles, &s_g.obstvelocity));
		for (const FluidObstaclePlanes& planes : sim.obstacle_planes)
		{
			for (u32 i = 0; i < 6; ++i)
				RCache.set_ca("OOBBClipPlane", i, planes.p[i]);
			fluid_draw_slices();
		}
	}

	// --- AdvectColorBFECC (the DEFAULT tier: m_bUseBFECC, 6 iterations) --
	// Both scratch volumes are cleared up front, as R4 does, before either
	// is written.
	fluid_clear_rt("fluid advect scratch", &s_g.tempvector);
	fluid_clear_rt("fluid advect scratch", &s_g.tempscalar);

	// Step 1: advect forward to get phi^(n+1), into tempvector.
	{
		FluidPass& p = fire ? p_advect_temp : p_advect;
		fluid_set_rt(&s_g.tempvector);
		fluid_pass_begin(p);
		RCache.set_Textures(fluid_bind(p, base, &s_g.tempvector));
		RCache.set_c("timestep", timestep);
		RCache.set_c("modulate", 1.f);
		RCache.set_c("forward", 1.f);
		fluid_draw_slices();
	}

	// Step 2: advect back to get phi-bar, into tempscalar. R4 patches the
	// Texture_color stage to tempvector for this draw alone; here that is
	// just binding the reflected name to a different image.
	{
		FluidPass& p = fire ? p_advect_temp : p_advect;
		FluidBindSet b = base;
		b.color = &s_g.tempvector;
		fluid_set_rt(&s_g.tempscalar);
		fluid_pass_begin(p);
		RCache.set_Textures(fluid_bind(p, b, &s_g.tempscalar));
		RCache.set_c("timestep", timestep);
		RCache.set_c("modulate", 1.f);
		RCache.set_c("forward", -1.f);
		fluid_draw_slices();
	}

	// Step 3: the BFECC combine, using both phi and phi-bar, into the global
	// colour_out - which becomes this volume's colour at the swap below.
	{
		FluidPass& p = fire ? p_advect_bfecc_temp : p_advect_bfecc;
		fluid_set_rt(&s_g.color_out);
		fluid_pass_begin(p);
		RCache.set_Textures(fluid_bind(p, base, &s_g.color_out));
		RCache.set_c("halfVolumeDim", R5_FLUID_DIMF / 2.f, R5_FLUID_DIMF / 2.f, R5_FLUID_DIMF / 2.f, 0.f);
		RCache.set_c("modulate", volume.settings.decay);
		RCache.set_c("forward", 1.f);
		fluid_draw_slices();
	}

	// --- AdvectVelocity: gravity/buoyancy selects a DIFFERENT mounted PS,
	// never a runtime branch. ------------------------------------------
	{
		const float gravity = volume.settings.gravity_buoyancy;
		const bool with_gravity = _abs(gravity) >= 0.000001f;
		FluidPass& p = with_gravity ? p_advect_vel_g : p_advect_vel;
		fluid_set_rt(&s_g.velocity1);
		fluid_pass_begin(p);
		RCache.set_Textures(fluid_bind(p, base, &s_g.velocity1));
		if (with_gravity)
			RCache.set_c("GravityBuoyancy", gravity);
		RCache.set_c("timestep", timestep);
		RCache.set_c("modulate", 1.f);
		RCache.set_c("forward", 1.f);
		fluid_draw_slices();
	}

	// --- ApplyVorticityConfinement: vorticity into tempvector, then the
	// confinement force added onto velocity1 by additive blend. ---------
	fluid_clear_rt("fluid vorticity", &s_g.tempvector);
	{
		fluid_pass_begin(p_vorticity);
		RCache.set_Textures(fluid_bind(p_vorticity, base, &s_g.tempvector));
		fluid_draw_slices();
	}
	{
		fluid_set_rt(&s_g.velocity1);
		fluid_pass_begin(p_confinement);
		RCache.set_Textures(fluid_bind(p_confinement, base, &s_g.velocity1));
		RCache.set_c("epsilon", volume.settings.confinement_scale);
		RCache.set_c("timestep", timestep);
		fluid_draw_slices();
	}

	// --- ApplyExternalForces: density into colour_out, then velocity into
	// velocity1, both with the gaussian splat element. ------------------
	{
		fluid_set_rt(&s_g.color_out);
		bool begun = false;
		for (const R5FluidEmitter& e : volume.emitters)
		{
			if (!e.apply_density)
				continue;
			if (!begun)
			{
				begun = true;
				fluid_pass_begin(p_gaussian);
				RCache.set_Textures(fluid_bind(p_gaussian, base, &s_g.color_out));
			}
			Fvector pos = e.position;
			if (e.world_space)
				sim.world_to_fluid.transform(pos);
			// R4's m_fSaturation is a dead field, never assigned, so its
			// sinusoid vanishes and the density term collapses to this
			// time-independent constant.
			const float density = 1.5f * e.density;
			RCache.set_c("size", e.radius);
			RCache.set_c("splatColor", density, density, density, 1.f);
			RCache.set_c("center", pos.x, pos.y, pos.z, 0.f);
			fluid_draw_slices();
		}
	}
	{
		fluid_set_rt(&s_g.velocity1);
		bool begun = false;
		for (const R5FluidEmitter& e : volume.emitters)
		{
			if (!e.apply_impulse)
				continue;
			if (!begun)
			{
				begun = true;
				fluid_pass_begin(p_gaussian);
				RCache.set_Textures(fluid_bind(p_gaussian, base, &s_g.velocity1));
			}
			Fvector pos = e.position;
			if (e.world_space)
				sim.world_to_fluid.transform(pos);
			Fvector flow = e.flow_velocity;
			flow.mul(fluid_draught_factor(e, t));
			// R4 jitters the impulse centre per axis, marked a hack in its
			// own source and shipped as-is.
			const auto lilrand = []() { return (float(rand()) / float(RAND_MAX) - 0.5f) * 5.f; };
			RCache.set_c("size", e.radius);
			RCache.set_c("splatColor", flow.x, flow.y, flow.z, 0.f);
			RCache.set_c("center", pos.x + lilrand(), pos.y + lilrand(), pos.z + lilrand(), 0.f);
			fluid_draw_slices();
		}
	}

	// --- ComputeVelocityDivergence --------------------------------------
	fluid_clear_rt("fluid divergence", &s_g.tempvector);
	{
		fluid_pass_begin(p_divergence);
		RCache.set_Textures(fluid_bind(p_divergence, base, &s_g.tempvector));
		fluid_draw_slices();
	}

	// --- ComputePressure: m_nIterations / 2.0 == 3 iterations, 6 draws,
	// each iteration doing pressure->tempscalar then tempscalar->pressure.
	// The count MUST stay even: the converged field has to end in pressure,
	// which ProjectVelocity samples. R4 patches the Texture_pressure stage
	// to whichever image is the source. ---------------------------------
	fluid_clear_rt("fluid pressure", &s_g.tempscalar);
	{
		fluid_pass_begin(p_jacobi);
		for (u32 iteration = 0; iteration < 3; ++iteration)
		{
			{
				FluidBindSet b = base;
				b.pressure = &sim.pressure;
				fluid_set_rt(&s_g.tempscalar);
				RCache.set_Textures(fluid_bind(p_jacobi, b, &s_g.tempscalar));
				fluid_draw_slices();
			}
			{
				FluidBindSet b = base;
				b.pressure = &s_g.tempscalar;
				fluid_set_rt(&sim.pressure);
				RCache.set_Textures(fluid_bind(p_jacobi, b, &sim.pressure));
				fluid_draw_slices();
			}
		}
	}

	// --- ProjectVelocity ------------------------------------------------
	{
		fluid_set_rt(&sim.velocity0);
		fluid_pass_begin(p_project);
		RCache.set_Textures(fluid_bind(p_project, base, &sim.velocity0));
		RCache.set_c("modulate", 1.f);
		fluid_draw_slices();
	}

	// --- DetachAndSwapFluidData: the volume's colour and the global
	// colour_out trade places, so the freshly advected colour becomes this
	// volume's persistent one and its previous colour becomes next step's
	// scratch. R4 swaps only the surface behind two fixed CTextures, never
	// the CTexture identity itself, so only rt/image trade places here;
	// each record's own name-pinned tex stays put and is rebound to
	// whatever image it now owns. -----------------------------------------
	std::swap(s_g.color_out.rt, sim.color.rt);
	std::swap(s_g.color_out.image, sim.color.image);
	s_g.color_out.tex->surface_set((ID3DBaseTexture*)s_g.color_out.image);
	sim.color.tex->surface_set((ID3DBaseTexture*)sim.color.image);

	RCache.set_GS(nullptr);
	RCache.set_RT_Layers(1);
	RCache.reset_ViewportSizeOverride();
	for (u32 i = 0; i < 4; ++i)
		RCache.set_RT(saved_rt[i], i);
	RCache.set_ZB(saved_zb);

	if (RenderDebug::Enabled())
	{
		const u64 t1 = CPU::QPC();
		const double ms = double(t1 - t0) * 1000.0 / double(CPU::qpc_freq);
		// This function is only reached for a volume that passed
		// r5_fluid_visible() this frame, so this line's per-frame presence is
		// the per-volume view of that gate; the aggregate visible/culled
		// count is r5_fluid.cpp's once-per-frame summary.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK fluid: volume %u sim-step %.3f ms (%u emitters, visible)", index, ms, u32(volume.emitters.size()));
		// N>0 exactly when a physics-collidable actor's fluid-colliding
		// geometry intersects this visible volume's world AABB this frame.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK fluid: volume %u - %u dynamic obstacles", index, n_dynamic_obstacles);
	}
}

BOOL r5_fluid_sim_view(u32 index, ref_texture& out_color, Fmatrix& out_world_to_fluid)
{
	if (index >= s_sim.size())
		return FALSE;
	const FluidSim& sim = s_sim[index];
	if (!sim.ready)
		return FALSE;
	out_color = sim.color.tex;
	out_world_to_fluid = sim.world_to_fluid;
	return TRUE;
}
