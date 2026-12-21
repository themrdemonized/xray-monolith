// vkSpirvCachePasses.h : SPIR-V rewrites that run BEFORE a module is stored in the on-disk shader cache.
//
// Everything in this unit shapes cached bytes, so its content hash is part of the cache key
// (R5XformPassesFile in xrRender_R5.vcxproj, folded in by r5_dxc_option_fingerprint). The rewrites that
// run on a module already read back from the cache (interface fill/pad/strip and the FXC register
// retarget, vkInterfaceFill.cpp) are deliberately NOT here: editing them changes no cached byte, so
// keeping them out lets such an edit leave every cache valid. A new pass belongs here only if
// vkShaderCompiler.cpp applies it to the module it hands to the cache.
//
// Pure SPIR-V word functions: no Vulkan, no engine state. Also compiled by src/utils/r5_shader_validator
// (its stdafx.h supplies u32/xr_vector), which applies the same pass to the modules it compiles.
//
// vkInterfaceFill.h includes this header, so a caller of either unit includes one file.

#pragma once

// Position invariance. A pass that tests depth EQUAL against depth another pipeline wrote (the bus-mask
// draws against the main pass) needs both to produce the SAME gl_Position bits; Vulkan promises that only
// for an Output decorated Invariant, and DXC never emits the decoration.
//
// Rewrites `words` into `out`, adding `OpDecorate <id> Invariant` to every BuiltIn Position Output
// variable that lacks it, in a module whose entry points are all vertex, tessellation-evaluation or
// geometry stages (hull outputs feed the tessellator, not the rasteriser, and Input variables are never
// decorated). The decoration goes at the end of the annotation section; no id is allocated, so the bound
// is unchanged. FALSE (out untouched) when nothing needed adding, the stage is not eligible, or the
// stream is malformed.
bool r5_spirv_invariant_position(const u32* words, size_t count, xr_vector<u32>& out);

// SHA-256 of this unit's source (vkSpirvCachePasses.cpp/.h), generated at build time. The pass above runs
// before a module is cached, so an edited pass must change the SPIR-V cache key
// (r5_dxc_option_fingerprint) rather than serve modules the old one made.

const char* r5_spirv_passes_build_stamp();
