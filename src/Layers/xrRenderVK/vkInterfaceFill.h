// vkInterfaceFill.h : producer->PS interface compatibility for pipelines whose fragment stage reads a
// user-defined input the previous stage never writes, and (second half of this file) the FXC register
// linkage that decides which previous-stage output an input is fed from.
//
// D3D11 links the stages by register and a pixel-shader input nothing feeds reads zero. Vulkan links by
// Location: an unwritten input is undefined and the validation layer reports
// VUID-RuntimeSpirv-OpEntryPoint-08743. The corpus has such pairs on purpose (models_selflight.vs writes
// SV_Position only and is paired with accum_emissive.ps, which samples s_base at TEXCOORD0.xy) and
// modpack shaders are not edited, so the renderer makes the Vulkan stages behave like D3D11: the pixel
// module's unmatched inputs become zero-initialised Private variables.
//
// Pure SPIR-V word functions: no Vulkan, no engine state. Also compiled by src/utils/r5_shader_validator
// (its stdafx.h supplies u32/xr_vector), which uses them for --selftest.
//
// Everything here runs on a module already read back from the shader cache (at module or pipeline
// creation), so an edit to this unit never changes a cached byte and does not feed the cache key. The
// pass that runs before a module is stored (Position invariance) and the build stamp live in
// vkSpirvCachePasses.h, included below so one include reaches both.

#pragma once

#include "vkHash.h"
#include "vkSpirvCachePasses.h"

// "Unknown / not modelled": returned by r5_spirv_vertex_output_locations for a
// vertex interface the scan does not understand. Reads as "writes every
// location", so nothing is filled against it.
static const u32 R5_IFACE_UNKNOWN = ~0u;

// Bit L set = the producing module writes a user-defined (Location-decorated)
// scalar/vector Output at Location L (L < 32). The producer is the last
// pre-rasterisation stage: a vertex, tessellation-evaluation or geometry
// module. R5_IFACE_UNKNOWN for any other module, a malformed stream, a
// Location >= 32, or an Output that is neither Location- nor BuiltIn-decorated
// or is not a scalar/vector.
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

// Narrow VS->PS vectors. D3D11 links a PS float4 input to a VS float3 output
// of the same semantic and reads the missing component as 0; Vulkan requires
// the consumer to read no more components than the producer writes
// (VUID-RuntimeSpirv-OpEntryPoint-08743), and ssfx_water.vs -> its pixel
// shader is such a pair (vec3 out, vec4 in).
//
// Per-Location component counts: 0 = nothing at the Location, 1 = scalar,
// 2..4 = vector, 0xFF = not modelled (a 64-bit or non-scalar/vector type, a
// non-zero Component decoration, two variables sharing the Location, or - on
// the fragment side - an Input that is not a fill candidate).
//
// Producing module's user Output components (vertex, tessellation-evaluation
// or geometry). FALSE (all 0xFF) for any other module, a malformed stream, or
// an Output without a modelled Location.
bool r5_spirv_vertex_output_components(const u32* words, size_t count, u8 comps[32]);

// Fragment module's Input components per Location, and the same candidate
// mask r5_spirv_fragment_fill_candidates returns. All 0 / mask 0 for a
// non-fragment or malformed module.
u32 r5_spirv_fragment_input_components(const u32* words, size_t count, u8 comps[32]);

// Rewrites `words` (a fragment module) into `out`: every fill-candidate Input
// vector variable at Location L with Component 0, whose width ps (2..4) exceeds
// vs_comps[L] (1..ps-1), is declared with the narrower VS width and each of its
// OpLoads becomes a narrow OpLoad plus an OpCompositeConstruct padding the
// missing components with zero. Decorations and the OpEntryPoint interface do
// not change. An OpTypeVector is never declared twice: an existing one above the
// variable is reused, and a variable whose narrow type the module declares only
// further down is left alone. Up to three ids per variable (plus one per
// load, and one vector type per distinct narrow type) are appended to the
// bound. FALSE (out untouched) when nothing was rewritten or the stream is
// malformed.
bool r5_spirv_pad_narrow_inputs(const u32* words, size_t count, const u8 vs_comps[32], xr_vector<u32>& out);

// Depth-only colour output removal. A scope with no colour attachment still
// runs the fragment stage of an alpha-tested caster (clip() decides what
// writes depth), and Vulkan reports every SV_Target it writes into no
// attachment. D3D11 simply drops those writes.
//
// Rewrites `words` (a fragment module) into `out`: every Output variable with
// a Location and no BuiltIn decoration (so never FragDepth or SampleMask)
// that is used only as the pointer of OpLoad/OpStore becomes a Private
// variable, with its interface-only decorations removed and, below SPIR-V
// 1.4, its id removed from the OpEntryPoint interface list. One id per
// variable is appended to the bound. Discards, depth writes and every other
// instruction are untouched. FALSE (out untouched) when nothing was rewritten,
// the module is not a fragment module, or the stream is malformed.
bool r5_spirv_strip_fragment_outputs(const u32* words, size_t count, xr_vector<u32>& out);

// ---------------------------------------------------------------------------
// FXC register linkage.
//
// D3D11 links a vertex/domain/geometry output to a pixel input by REGISTER and
// component, not by semantic name: whatever the previous stage wrote to the
// register and component FXC packed a pixel input into is what that input
// reads. DXC numbers Vulkan Locations by declaration order and never packs, so
// when the two stages declare their interface structs differently (the pixel
// struct omits or reorders a member the vertex struct has) the Location a pixel
// input lands on can feed it another element's data. The functions below ask
// FXC itself (d3dcompiler_47, the compiler the D3D11 renderer uses) for the
// register assignment of both stages and retarget the pixel input Locations
// where the two disagree. Nothing here touches Vulkan or engine state, so the
// offline validator (--fxc-link) runs the very same code.
// ---------------------------------------------------------------------------

// One user-defined (Location-decorated, non-BuiltIn) Input or Output variable.
struct R5IfaceVar
{
    u32 id = 0;           // the OpVariable's result id
    u32 location = 0;     // first Location
    u32 slots = 1;        // Locations it covers (arrays and matrices cover several)
    u32 component = 0;    // Component decoration
    u8 width = 0;         // components of a 32-bit scalar/vector (or of the element of an array), 0 = not modelled
    u8 base = 0;          // 0 float, 1 signed int, 2 unsigned int
    bool aggregate = false; // an array or matrix: occupies `slots` Locations, never retargeted
    xr_string semantic;   // upper-case name without the trailing index ("TEXCOORD"); empty = module carries none
    u32 sem_index = 0;    // the trailing index, 0 when absent
    u8 interp = 0;        // interpolation decorations: Flat 1, NoPerspective 2, Centroid 4, Sample 8
    // Register-taking BuiltIn variables (position, clip/cull distance, layer,
    // viewport index, primitive id, front facing, sample id) the module declares
    // before this variable. FXC gives each of them a signature register in
    // declaration order, so a count that differs between the two stages shifts
    // every user register behind it while DXC's Locations (user variables only)
    // stay put.
    u32 builtins_before = 0;
    bool fillable = false; // pixel input the zero-fill can rewrite (see r5_spirv_fragment_fill_candidates)
};

struct R5StageIface
{
    u32 model = ~0u;         // execution model of the first entry point
    bool modelled = false;   // every Location the module uses is accounted for in `vars`
    xr_vector<R5IfaceVar> vars; // in declaration (OpVariable) order
};

// The user Output variables (outputs = true; a vertex, tessellation-evaluation
// or geometry module) or Input variables (outputs = false; a fragment module)
// of `words`, with the HLSL semantic DXC recorded for each (-fspv-reflect's
// UserSemantic string decoration). FALSE for a malformed stream. A module with
// no UserSemantic strings (a stripped copy) yields vars with empty semantics.
bool r5_spirv_stage_interface(const u32* words, size_t count, bool outputs, R5StageIface& out);

// One FXC signature element: what D3DGetBlobPart's signature blobs hold.
struct R5FxcElement
{
    xr_string semantic;   // upper case, no index
    u32 index = 0;
    u32 reg = 0;
    u32 sysval = 0;       // non-zero: a system value (SV_Position...)
    u32 stream = 0;
    u8 mask = 0;          // declared components (bit 0 = x)
    u8 rw = 0;            // input: components always read; output: components never written
};

struct R5FxcSignature
{
    xr_vector<R5FxcElement> in;
    xr_vector<R5FxcElement> out;
};

// The signatures in a DXBC blob (ISGN/ISG1 and OSGN/OSG1/OSG5 chunks). FALSE
// for a blob that is not DXBC.
bool r5_fxc_parse_signature(const void* dxbc, size_t size, R5FxcSignature& out);

// Flat byte form of a signature, for the on-disk cache. Deserialise FALSE for
// anything that is not exactly what Serialise wrote.
void r5_fxc_serialise_signature(const R5FxcSignature& sig, xr_vector<u8>& out);
bool r5_fxc_deserialise_signature(const u8* data, size_t size, R5FxcSignature& out);

// Where FXC finds the files an #include names. Read returns the file's bytes
// for the text between the quotes, resolved exactly as the D3D11 renderer's
// includer does (r3\<name> first, then <name>).
class R5FxcIncludeSource
{
public:
    virtual ~R5FxcIncludeSource() {}
    virtual bool Read(const char* name, xr_vector<char>& bytes) = 0;
};

typedef xr_vector<std::pair<xr_string, xr_string>> R5FxcDefines;

// TRUE for the defines only R5 passes to DXC. The D3D11 renderer never defines
// them, and a shader that tests R5_SHADING_RATE gains an SV_ShadingRate output
// FXC rejects, so they are left out of every FXC compile.
bool r5_fxc_skips_define(const char* name);

// d3dcompiler_47.dll, loaded on first use from the normal DLL search path like
// the D3D11 renderer's own import. FALSE when it is not there; the answer
// never changes within a process.
bool r5_fxc_available();

// The D3D11 renderer's compile (D3DCompile, row-major packing, empty source
// name, the shader's own defines and includer) of one stage, reduced to its
// signatures. `closure` receives each distinct include the compile opened once,
// in first-open order, as (name as first spelled, FNV-1a-64 of its bytes); two
// opens whose names differ only in case or in '/' against '\' are one entry.
// FALSE with the compiler's text in `err` when the compile fails. Safe from
// several threads.
bool r5_fxc_compile_signature(const char* source, size_t source_len, const char* entry, const char* profile,
                              const R5FxcDefines& defines, R5FxcIncludeSource& includes, R5FxcSignature& sig,
                              xr_vector<std::pair<xr_string, uint64_t>>& closure, xr_string& err);

// Build identity of the loaded compiler (PE timestamp and image size), folded
// into every on-disk cache key so a different d3dcompiler never serves a
// signature it did not make. 0 when the compiler is not available.
uint64_t r5_fxc_compiler_identity();

// FNV-1a-64, shared by the cache keys on both sides.
uint64_t r5_fxc_hash(uint64_t seed, const void* data, size_t size);
static const uint64_t R5_FXC_HASH_SEED = vk_hash::kFnv64Offset;

// One pixel Input variable's Location moved to the producer Location FXC's
// register linkage delivers its data from.
struct R5LocationRewrite
{
    u32 id = 0;           // pixel Input variable
    u32 from = 0;
    u32 to = 0;
    xr_string semantic;   // "TEXCOORD1", for logs
    xr_string source;     // the producer element it now reads, "FOG0"
};

struct R5LinkPlan
{
    xr_vector<R5LocationRewrite> rewrites; // moves, and inputs parked at a free Location (source starts with "(parked")
    xr_vector<xr_string> unresolved; // one line per input left as DXC numbered it
    uint64_t digest = 0;             // 0 = no rewrite; else a hash of the rewrite set
    u32 gate = 0;                    // R5_GATE_* reasons the cheap gate fired for this pair
};

// Why the cheap gate fires. SLOT: a pixel input has no same-semantic producer output at its Location.
// BUILTIN and INTERP are the two ways FXC's registers can shift while every DXC Location still matches.
static const u32 R5_GATE_SLOT = 1;    // a pixel input finds no same-semantic producer output at its Location
static const u32 R5_GATE_BUILTIN = 2; // register-taking BuiltIns precede the same user inputs a different number of times
static const u32 R5_GATE_INTERP = 4;  // interpolation modes differ on an input FXC could pack beside another

// Cheap pre-filter: the R5_GATE_* reasons the pair needs FXC's registers for,
// 0 when it needs none.
//   SLOT     some pixel input does not find, at its own Location, a producer
//            output of the same semantic, index, width and base type.
//   BUILTIN  a pixel input and the producer output at its Location have a
//            different number of register-taking BuiltIns declared before them
//            (SV_Position first on one side only), which moves every user
//            register behind it on one side.
//   INTERP   a narrow pixel input (width 1..3, with another narrow input in the
//            same module) carries different interpolation decorations than the
//            producer output at its Location: FXC never packs inputs of
//            different interpolation modes into one register, so the packing
//            of the two stages can differ.
// 0 as well when either interface is not fully modelled or no pixel input
// exists. A pair no reason fires for is never asked of FXC.
u32 r5_iface_fxc_gate(const R5StageIface& producer, const R5StageIface& ps);

// "slot", "builtin-order", "interpolation" joined by '+', for logs.
xr_string r5_iface_gate_describe(u32 gate);

// r5_iface_fxc_gate() != 0
bool r5_iface_needs_fxc(const R5StageIface& producer, const R5StageIface& ps);

// Register-keyed retarget. `producer_sig` / `ps_sig` are FXC's signatures of
// the producing stage and the pixel stage compiled from the same sources. A
// pixel Input variable is moved only when every consumed component FXC links to
// a producer element (written or merely declared) comes from one producer
// element at the same component offsets, the element is a 32-bit scalar/vector of the same base
// type and wide enough, and no Location ends up used twice; anything else is
// left alone and listed in `plan.unresolved`. The new Locations are assigned
// simultaneously, so swapped Locations are fine. The plan is empty (digest 0)
// when the pair already agrees.
//
// An input FXC feeds from a producer system value (SV_Position...) has no
// Location to move to. It stays where DXC put it and is listed in
// `plan.unresolved`, unless it sits on a Location another input has to move
// to: then it is parked at a free Location in [0, 31] no producer output uses,
// where the zero-fill makes it read 0 (what D3D11 hardware delivers for it).
// An input FXC never reads is parked the same way when it blocks a move. An
// input that is not a zero-fill candidate is never parked: the move it blocks
// is dropped and reported instead.
void r5_fxc_plan_link(const R5StageIface& producer, const R5StageIface& ps, const R5FxcSignature& producer_sig,
                      const R5FxcSignature& ps_sig, R5LinkPlan& plan);

// Applies `rewrites` to a fragment module: the Location decoration of each
// listed variable is replaced (a one-word edit). FALSE (out untouched) when
// the list is empty, a variable is missing or not at its `from` Location, or
// the stream is malformed.
bool r5_spirv_retarget_inputs(const u32* words, size_t count, const xr_vector<R5LocationRewrite>& rewrites,
                              xr_vector<u32>& out);

// Per consumed pixel component, DX11's source (the producer register's written
// component) against what R5 delivers (the producer Location, the existing
// zero-fill and pad rules included). Counted the way FxcLinkage's classes are:
//   ok    same element and component
//   a1    DX11 delivers a written value, R5 another written one
//   a1u   ... R5 delivers a producer output the producer never writes
//   a2    ... R5 delivers zero (fill or pad)
//   b     DX11 itself reads an unwritten register or the position slot
//   c     R5 reads a Location nothing writes and no rule patches (spec-invalid)
// `rewrites` may be null (Locations as DXC numbered them) or a plan's list (after the retarget).

struct R5LinkStats
{
    u32 ok = 0, a1 = 0, a1u = 0, a2 = 0, b = 0, c = 0;
    u32 Disagree() const { return a1 + a1u + a2; }
};
void r5_fxc_compare(const R5StageIface& producer, const R5StageIface& ps, const R5FxcSignature& producer_sig,
                    const R5FxcSignature& ps_sig, const xr_vector<R5LocationRewrite>* rewrites, R5LinkStats& stats,
                    xr_vector<xr_string>* detail);
