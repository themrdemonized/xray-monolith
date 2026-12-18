// r5_fluid.h : level.fog_vol parser and R5-native fluid-volume storage.
// Ports the DATA R4's Load3DFluid gate/wrapper plus dx103DFluidVolume::Load /
// dx103DFluidData::Load and dx103DFluidData::ParseProfile read, re-derived
// onto R5-native types: dx103DFluidVolume/dx103DFluidData themselves are
// DX10-only (their ctor owns a live set of D3D10 3D render targets, and
// Render()/RenderDensity()/RenderVelocity() call straight into the D3D10
// device) and are not included from anywhere in this project.
//
// Free functions, not CRender members: the only thing this pair needs out of
// CRender's own header (r5.h) is the R5_ShaderOptions::volumetricfog field
// the gate reads. r5_fluid_load/r5_fluid_unload are called once each from
// r5_loader.cpp's level_Load/level_Unload, symmetric with LoadSectors/
// UnloadSectors and LoadStaticLights/UnloadStaticLights right beside them.
#pragma once

//	VkShaderModule, for the shared corpus-compile declaration at the bottom of
//	this header - the same dependency r5_corpus_shader.h carries for the same
//	reason.
#include "../xrRenderVK/vkHW.h"

class IReader;
class R_constant_table;
struct VK_StageReflection;

// One "emitterNN" section: dx103DFluidEmitters::CEmitter's shape re-derived
// onto plain R5-native fields - the union around the draught-only trio
// collapses to ordinary members (nothing here is the per-frame sim's tight
// buffer layout the union existed for), and m_fSaturation is deliberately not
// carried over: dx10 assigns it nowhere - not ParseProfile, not the ctor - so
// it is dead in dx10 too.
struct R5FluidEmitter
{
	enum EmitterType
	{
		Gaussian = 0, // "SimpleGaussian"
		Draught = 1, // "SimpleDraught"
	};

	EmitterType type = Gaussian;

	// dx10's m_vPosition is always "in fluid space" - grid-relative, via a
	// WorldToFluid transform built from the simulation grid's texture
	// dimensions (FluidManager::GetTexture{Width,Height,Depth}) and this
	// volume's inverse transform. That transform is NOT computed here: the
	// grid dimensions belong to the sim side, not to the parser. The
	// ini-authored value is stored faithfully instead, tagged with which key
	// produced it - world_space true means the sim side must apply its own
	// WorldToFluid before use; false means the value is already fluid-space,
	// exactly as dx10 leaves an ini-authored "Position" key untouched.
	bool world_space = false;
	Fvector position = {};
	float radius = 0.f;

	// InvSigma_2 = 1/Sigma^2, pre-computed at parse time as dx10 does - no
	// grid dependency, so it is safe here too. Same for flow_velocity below.
	float inv_sigma_2 = 0.f;

	// FlowVelocity = FlowDirection * FlowSpeed, pre-multiplied.
	Fvector flow_velocity = {};

	float density = 0.f;
	bool apply_density = false;
	bool apply_impulse = false;

	// Draught-only (type == Draught); left zero for Gaussian, matching dx10's
	// ZeroMemory of the whole emitter before the union is conditionally
	// filled.
	float draught_period = 0.f;
	float draught_phase = 0.f;
	float draught_amp = 0.f;
};

// The "volume" ini section: dx103DFluidData::Settings' fields under
// R5-native names.
struct R5FluidSettings
{
	enum SimulationType
	{
		Fog = 0,
		Fire = 1,
	};

	SimulationType sim_type = Fog;
	float hemi = 0.2f;
	float confinement_scale = 0.06f;
	float decay = 0.994f;
	float gravity_buoyancy = 0.f;
};

// One level.fog_vol record: the binary payload (profile name, transform,
// obstacle matrices) plus the profile ini it names, parsed. r5_fluid.cpp
// carries the field-by-field wire table.
struct R5FluidVolume
{
	xr_string profile;
	Fmatrix transform;
	xr_vector<Fmatrix> obstacles;

	R5FluidSettings settings;
	xr_vector<R5FluidEmitter> emitters;

	// Sector attach, ID only: R4 hangs the loaded dx103DFluidVolume off its
	// containing sector's root visual (FHierrarhyVisual::children); the ID is
	// all this port's sim and draw gates need. -1 when
	// RImplementation.detectSector found no containing sector - an
	// out-of-bounds volume, or a dedicated server (see r5_sectors.h's own
	// dedicated-server note) - which is CRender::translateSector's own
	// null-in contract, reused rather than re-invented here.
	int sector_id = -1;

	// Reads one wire-format volume from `data`, positioned at the record's
	// first byte, then parses the profile ini it names.
	void Load(IReader* data);
};

// Parses $level$\level.fog_vol (gated on RImplementation.o.volumetricfog)
// into the level-scoped volume list below. Safe to call unconditionally -
// gate-off and file-absent are both silent no-ops, exactly as R4's
// Load3DFluid is silent for both.
void r5_fluid_load();

// Symmetric teardown - clears the volume list. Safe to call even when
// r5_fluid_load() never ran (gate off, or no level.fog_vol on disk).
void r5_fluid_unload();

// The loaded volume set (empty when the gate is off, the level ships no
// level.fog_vol, or nothing loaded yet). Defined in r5_fluid.cpp; the
// per-frame caller in r5_scene.cpp iterates it index-aligned with
// r5_fluid_update below.
const xr_vector<R5FluidVolume>& r5_fluid_volumes();

// Per-frame visibility gate, the R5-native equivalent of R4's
// reached-by-visible-walk semantics: dx103DFluidVolume::Render() does BOTH
// the sim advance (FluidManager.Update) and the draw (FluidManager.
// RenderFluid) from inside itself, and R4 calls it only when the static-
// hierarchy walk actually reaches the volume's own leaf node - the shared
// MT_HIERRARHY walk descends only into sectors/nodes the frustum/portal walk
// reached, and visits only leaf visuals whose own bounds pass the per-object
// frustum test. An off-screen volume's Render() is simply never called, and
// neither dx103DFluidVolume nor dx103DFluidManager carries any decay or
// time-catch-up path, so its sim state freezes exactly where it was, byte
// for byte, until the walk reaches it again.
//
// The R5-native match is a per-volume test: world-space bounding sphere vs
// RImplementation.ViewBase, AND volume.sector_id reachable from
// RImplementation.pLastSector via TraverseSectors. It is shared so the sim
// loop (r5_scene.cpp, CRender::Render - ahead of the draw call in frame order)
// gates identically to the draw call itself. Cached per Device.dwFrame: the
// first caller each frame (always the sim loop, since it runs first) pays
// the TraverseSectors walk once; every later call - the draw loop, plus any
// later sim-loop volume - is a flag lookup. Also tallies this frame's
// visible/culled counts for the RenderDebug::Enabled() fluid summary.
bool r5_fluid_visible(u32 index);

// The per-frame simulation entry point. The caller (CRender::Render, r5_scene.cpp)
// iterates r5_fluid_volumes() and passes each volume plus its position in
// that vector - r5_fluid_sim.cpp keeps its own index-aligned GPU-state
// vector the same way r5.h's v_static/v_static_feed split does for static
// lights. Lazily builds that volume's three persistent 3D volumes and its
// static obstacle clip planes on the first call; every call - including the
// first - clears and redraws obstacles/obstvelocity (static AND dynamic,
// physics-driven) before the sim passes, matching
// dx103DFluidManager::UpdateObstacles' own every-step rebuild. Under
// -dxdebug, logs one sim-step cost line plus a dynamic-obstacle census line.
//
// Every formula it advances the fluid comes from a MOUNTED r3 shader - the
// same logical VS/GS/PS names R4's fluid blenders request, compiled off
// $game_shaders$ through r5_fluid_corpus_compile below - rasterized into
// layered 3D colour attachments exactly as R4 rasterizes into its 3D render
// targets. Nothing here is engine-authored shader code. Direct corpus loading
// fails closed when a required source is missing or unopenable. The
// ResourceManager path falls back to stub_default as R4 does, but this loader
// does not use it: that generic body's varyings are not safe for these
// caller-owned fluid layouts.

// VK_NULL_HANDLE after exactly one log line when the shader is absent from
// this install, cannot be opened, fails to compile, or fails to reflect.
// Direct corpus loading intentionally does not substitute stub_default:
// its generic VS/GS/PS varyings may not match the caller's reflected vertex
// layout or pipeline interface. The caller latches the affected pass off
// rather than retrying or substituting another name.
void r5_fluid_update(const R5FluidVolume& volume, u32 index);
//
// Ports dx10's DEFAULT sim tier exactly (m_bUseBFECC = true,
// m_nIterations = 6) - and BOTH obstacle tiers: static OOBBs (the
// level-baked R5FluidVolume::obstacles) and dynamic, physics-driven OOBBs
// (dx103DFluidObstacles::ProcessDynamicObstacles, IPhysicsShell/
// IPhysicsElement-fed via g_SpatialSpace->q_box). One tier dx10 also
// carries is deliberately NOT ported, named here rather than faked: the
// non-BFECC/10-iteration alternative, a quality knob commented out even in
// dx10 and never toggled.

// Level-scope GPU-state teardown, called from r5_fluid_unload() - releases
// every volume's own three 3D volumes. The manager-global scratch set and
// every compiled shader module survive, exactly as R4's fluid manager
// outlives one level's fluid data. Split from r5_fluid_sim_shutdown() below
// the same way r5_fluid_unload() itself is split from a process-lifetime
// teardown: this runs every level unload, that one runs once at renderer
// device-target teardown.
//	`caller` names why THIS call happened ("level unload" vs
//	"reset") for the sim-unload telemetry record below - CRenderTarget::
//	Destroy() cannot distinguish its own two reasons, so each of this
//	function's two call sites passes its own caller-local literal instead.
void r5_fluid_sim_unload(LPCSTR caller);

// Process-lifetime teardown for r5_fluid_sim.cpp's mounted VS/GS/PS
// modules, pipeline states, slice vertex buffer and manager-global volumes -
// called from CRenderTarget::Destroy(), the same device-target lifecycle
// every other renderer-owned module retires from. A surviving
// VkShaderModule at vkDestroyDevice is a validation error even though these
// are deliberately process-lifetime on the CPU side.
void r5_fluid_sim_shutdown();

// Exposes the simulation's CURRENT color volume plus its world-to-fluid
// transform to the draw side below. FALSE (out params untouched) when the
// volume has never been simulated, its 3D volume build failed, or `index`
// is out of range - the same three silent-miss cases r5_fluid_update itself
// tolerates. The returned ref_texture is a live reference into
// r5_fluid_sim.cpp's own per-volume state, safe to copy and sample this
// frame; it is NOT safe to cache across frames, since the colour volume
// trades places with the global scratch one on every r5_fluid_update() call.
BOOL r5_fluid_sim_view(u32 index, ref_texture& out_color, Fmatrix& out_world_to_fluid);

// The raycast draw entry point, ported from xrRenderDX10/3DFluid's
// dx103DFluidRenderer (Draw/ComputeRayData/ComputeEdgeTexture/
// CalculateLighting/PrepareCBuffer) with the pass/state table from the same
// layer's fluid raydata and raycast blenders. Iterates r5_fluid_volumes()
// (index-aligned with r5_fluid_sim_view above, the same way r5_scene.cpp's own
// r5_fluid_update loop is); gated on RImplementation.o.volumetricfog, a
// non-empty volume list, and - per volume - r5_fluid_sim_view returning
// ready, ViewBase frustum containment, and the volume's sector_id being
// reachable from the camera's current sector this frame. Call site:
// r5_rendertarget_accum.cpp's CRenderTarget::phase_volumetric_spot(), the
// forward/blended stage after opaque that matches R4's own
// dx103DFluidVolume::Render() timing - called unconditionally, ahead of
// that function's own m_vol_spot_ready gate, so a volumetric-spot-disabled
// frame does not also silence fog volumes.
void r5_fluid_draw();

// Process-lifetime teardown for r5_fluid.cpp's own static draw-pipeline
// objects (shader modules/states/geometry/render targets/jitter texture).
// Called from r5_fluid_sim_shutdown() above rather than from its own
// CRenderTarget::Destroy() site: this file pair reaches
// r5_rendertarget_accum.cpp only through the phase_volumetric_spot draw call.
void r5_fluid_draw_shutdown();

// One compile path every mounted shader this file pair draws with, defined in
// r5_fluid.cpp and shared with r5_fluid_sim.cpp: reads r3\<name><ext> off
// $game_shaders$ for `target` (vs_5_0, gs_5_0, ps_5_0), merges reflection
// into `table` at `dest` (RC_dest_*) and reports the per-stage view separately.
// Direct corpus loading fails closed when the named source is missing or
// unopenable. The ResourceManager path falls back to stub_default as R4 does,
// but this caller-owned reflected layout cannot safely consume a generic
// replacement varying interface, so this loader never uses it.
VkShaderModule r5_fluid_corpus_compile(LPCSTR name, LPCSTR ext, LPCSTR target, u32 dest,
                                       VK_StageReflection& out_stage, R_constant_table& table, LPCSTR debug_name);
