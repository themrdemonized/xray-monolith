// vkInterfaceFill.h : VS->PS interface compatibility for pipelines whose
// fragment stage reads a user-defined input the vertex stage never writes.
//
// D3D11 links the stages by semantic and a pixel-shader input with no vertex
// output reads zero. Vulkan links by Location: an unwritten input is undefined
// (the driver hands back whatever is in the parameter cache) and the
// validation layer reports VUID-RuntimeSpirv-OpEntryPoint-08743. The corpus
// has such pairs on purpose - models_selflight.vs writes SV_Position only and
// is paired with accum_emissive.ps, which samples s_base at TEXCOORD0.xy - and
// modpack shaders are not edited, so the renderer makes the Vulkan stages
// behave like D3D11 instead: the pixel module's unmatched inputs become
// zero-initialised Private variables.
//
// Pure SPIR-V word functions: no Vulkan, no engine state. Also compiled by
// src/utils/r5_shader_validator (its stdafx.h supplies u32/xr_vector), which
// uses them for --selftest.

#pragma once

// "Unknown / not modelled": returned by r5_spirv_vertex_output_locations for a
// vertex interface the scan does not understand. Reads as "writes every
// location", so nothing is filled against it.
static const u32 R5_IFACE_UNKNOWN = ~0u;

// Bit L set = the vertex module writes a user-defined (Location-decorated)
// scalar/vector Output at Location L (L < 32). R5_IFACE_UNKNOWN for a
// non-vertex module, a malformed stream, a Location >= 32, or an Output that is
// neither Location- nor BuiltIn-decorated or is not a scalar/vector.
u32 r5_spirv_vertex_output_locations(const u32* words, size_t count);

// Bit L set = the fragment module declares a Location-L Input the zero-fill
// can rewrite: a scalar/vector variable (L < 32) that is only ever the pointer
// operand of an OpLoad (an access chain, copy or call argument would carry the
// Input storage class in its result type and cannot be retargeted). 0 for a
// non-fragment or malformed module.
u32 r5_spirv_fragment_fill_candidates(const u32* words, size_t count);

// Rewrites `words` (a fragment module) into `out`: every Input variable whose
// Location bit is set in `fill_mask` (and is a fill candidate) becomes a
// Private variable initialised to OpConstantNull, with its interface-only
// decorations (Location, Component, Flat, NoPerspective, Centroid, Sample,
// Patch, Index) removed and, below SPIR-V 1.4, its id removed from the
// OpEntryPoint interface list. Two ids per variable are appended to the bound.
// FALSE (out untouched) when nothing was rewritten or the stream is malformed.
bool r5_spirv_zero_fill_inputs(const u32* words, size_t count, u32 fill_mask, xr_vector<u32>& out);

// Position invariance. A pass that tests depth EQUAL against depth another
// pipeline wrote (the bus-mask draws against the main pass) needs both to
// produce the SAME gl_Position bits; Vulkan only promises that for an Output
// decorated Invariant, whatever the two pipelines' other state or fragment
// stages are, and DXC never emits the decoration itself.
//
// Rewrites `words` into `out`, adding `OpDecorate <id> Invariant` to every
// BuiltIn Position Output variable that lacks it, in a module whose entry
// points are all vertex, tessellation-evaluation or geometry stages (hull
// outputs feed the tessellator, not the rasteriser, and Input variables are
// never decorated). The decoration is inserted at the end of the
// annotation section; no id is allocated, so the bound is unchanged.
// FALSE (out untouched) when nothing needed adding, the stage is not eligible,
// or the stream is malformed.
bool r5_spirv_invariant_position(const u32* words, size_t count, xr_vector<u32>& out);

// This translation unit's compile date and time. The Position pass above runs
// before a module is cached, so a rebuilt pass must change the SPIR-V cache key
// (see CShaderCompilerVK::Initialize) rather than serve modules the old one made.
const char* r5_spirv_passes_build_stamp();
