// r5_selftest.cpp : --selftest for the offline validator.
//
// Four groups:
//   1. CShaderShimVK::Apply, text in / text out - the five rules, with the
//      traps each one has to survive (commented-out code, string literals,
//      Texture2DMS.Load, [unroll(4)], an unused duplicate TEXCOORD0, the
//      depth-only SV_Target strip). Pure text, needs nothing installed.
//   2. The VFS (layer precedence, vfs.txt winners, include resolution), the
//      .s pass parser and the binding-window math.
//   3. Live, when dxcompiler.dll loads: the sources the shim exists for compile
//      through the real DXC argument set (every one fails without the shim -
//      checked offline with dxc.exe), and spirv-reflect sees the stage
//      interface and binding windows the validator reports on.
//   4. Cross-stage: a pixel input with no vertex output is the
//      VUID-...-Input-08743 failure.
//   5. Shader bus object masks (S2.5): the r3 bus_mask*.ps / bus_hidden_resolve.ps sources the
//      mask renderer binds - shim rules 4/5 leave them alone, the SV_Depth-only resolve and the
//      #define-main particle shaders compile and reflect, the register(t0)/(s0) cutout and
//      blend shaders bind where the mask code assumes. RunBusMaskCompat (the --bus-mask-compat
//      report) lives here too: it shares the reflection helpers.
//   6. HDR10 screenshots (S2.6): the 16-bit cICP PNG encoder and the PQ -> SDR thumbnail converter of
//      r5_hdr10_screenshot.cpp, compiled into this project, decoded again with independent CRC / inflate code.
//   7. SPIR-V post-passes (r5_spirv_invariant_position) on hand-built modules - pure CPU, plus the live
//      compile of a vertex / domain / geometry shader in group 3.
//
// The expected texts were derived by hand from each rule's contract and the
// DXC accept/reject results were confirmed offline with dxc.exe and
// spirv-reflect.exe against the same argument set.

#include "r5_validator.h"
#include "vkShaderShim.h"
#include "r5_standalone_shim.h" // u32 / xr_vector for the SPIR-V interface fill
#include "vkInterfaceFill.h"
#include "../../Layers/xrRenderPC_R5/r5_hdr10_screenshot.h" // pure-CPU HDR10 PNG + PQ->SDR, compiled into this project

#include <spirv_reflect.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <mutex>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace r5v
{
namespace
{

struct Checker
{
    int checks = 0;
    int failed = 0;

    void expect(bool ok, const std::string& what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            printf("  FAIL %s\n", what.c_str());
        }
    }
};

// ---------------------------------------------------------------------------
// 1. shim rules
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// The shader bus mask sources (dev-mt gamedata\shaders\r3), comments trimmed, otherwise verbatim:
// the shim cases below feed them to CShaderShimVK::Apply as-is and the live cases compile them.
// ---------------------------------------------------------------------------
const char kBusMaskPs[] =
    "float main() : SV_Target\n"
    "{\n"
    "\treturn 1.0;\n"
    "}\n";
const char kBusMaskBlendPs[] =
    "Texture2D s_base : register(t0);\n"
    "SamplerState smp_base : register(s0);\n"
    "\n"
    "float4 main(float2 tc : TEXCOORD0) : SV_Target\n"
    "{\n"
    "\tif (s_base.Sample(smp_base, tc).a <= 0)\n"
    "\t\tdiscard;\n"
    "\treturn 1.0;\n"
    "}\n";
const char kBusMaskCutoutPs[] =
    "#include \"common_defines.h\"\n"
    "\n"
    "Texture2D s_base : register(t0);\n"
    "SamplerState smp_base : register(s0);\n"
    "\n"
    "float4 main(float2 tc : TEXCOORD0) : SV_Target\n"
    "{\n"
    "\tclip(s_base.Sample(smp_base, tc).a - def_aref);\n"
    "\treturn 1.0;\n"
    "}\n";
const char kBusMaskParticlePs[] =
    "// the particle shader's soft fade, clip and fog run unchanged\n"
    "#define main bus_particle_main\n"
    "#include \"particle.ps\"\n"
    "#undef main\n"
    "\n"
    "float main(v2p I) : SV_Target\n"
    "{\n"
    "\tclip(bus_particle_main(I).a - 0.5);\n"
    "\treturn 1.0;\n"
    "}\n";
const char kBusMaskParticleAddPs[] =
    "#define main bus_particle_main\n"
    "#include \"particle.ps\"\n"
    "#undef main\n"
    "\n"
    "float main(v2p I) : SV_Target\n"
    "{\n"
    "\tfloat4 c = bus_particle_main(I);\n"
    "#ifdef BUS_ADD_ALPHA\n"
    "\tc.rgb *= c.a;\n"
    "#endif\n"
    "\tif (max(c.r, max(c.g, c.b)) < 0.4 / 255)\n"
    "\t\tdiscard;\n"
    "\treturn 1.0;\n"
    "}\n";
const char kBusMaskParticleAlphaAddPs[] =
    "#define BUS_ADD_ALPHA\n"
    "#include \"bus_mask_particle_add.ps\"\n";
const char kBusHiddenResolvePs[] =
    "#include \"common.h\"\n"
    "\n"
    "float main(p_screen I) : SV_Depth\n"
    "{\n"
    "\tconst float4 p = mul(m_P, float4(0, 0, s_position.Load(int3(I.hpos.xy, 0)).z, 1));\n"
    "\treturn p.w == 0 ? 1 : p.z / p.w;\n"
    "}\n";

// Stand-ins for what those sources include. The real headers need the unpacked shaders.db0 tree, which the
// selftest does not have; these declare the same names with the shapes the mask shaders use. The corpus
// declares s_base/smp_base without a register; the explicit t0/s0 here is the stand-in's choice, and
// --bus-mask-compat is what measures the real corpus.
const char kStandInCommonH[] =
    "struct p_screen { float4 hpos : SV_Position; float2 tc0 : TEXCOORD0; };\n"
    "struct v2p { float4 hpos : SV_Position; float2 tc0 : TEXCOORD0; };\n"
    "cbuffer dynamic_transforms { float4x4 m_P; };\n"
    "Texture2D s_base : register(t0);\n"
    "SamplerState smp_base : register(s0);\n"
    "Texture2D s_position : register(t1);\n";
const char kStandInCommonDefinesH[] = "#define def_aref (200.h/255.h)\n";
const char kStandInParticlePs[] =
    "#include \"common.h\"\n"
    "float4 main(v2p I) : SV_Target { return s_base.Sample(smp_base, I.tc0); }\n";

struct ShimCase
{
    const char* name;
    const char* shader;
    bool topLevel;
    const char* in;
    const char* out;
    bool applied;
};

const ShimCase kShimCases[] =
{
    // ---- Rule 1: Load(coord, int2(..)) -> Load(coord + int3(.., 0))
    {"R1 s_smap.Load offset", "x.ps", true,
     "float4 f(){ return s_smap.Load(uv, int2(col, row)); }",
     "float4 f(){ return s_smap.Load(uv + int3(col, row, 0)); }", true},
    {"R1 any texture object, not only s_smap", "x.ps", true,
     "float4 f(){ return g_tx.Load(c, int2(i, 0)); }",
     "float4 f(){ return g_tx.Load(c + int3(i, 0, 0)); }", true},
    {"R1 whitespace inside the call", "x.ps", true,
     "x = s_smap.Load( uv , int2 ( a , b ) );",
     "x = s_smap.Load( uv  + int3( a , b , 0));", true},
    {"R1 weak operator in the coordinate is parenthesised", "x.ps", true,
     "float4 f(){ return t.Load(a ? b : c, int2(i, 0)); }",
     "float4 f(){ return t.Load((a ? b : c) + int3(i, 0, 0)); }", true},
    {"R1 nested load in the coordinate", "x.ps", true,
     "float4 f(){ return a.Load(b.Load(p, int2(i, 0)), int2(j, 0)); }",
     "float4 f(){ return a.Load(b.Load(p + int3(i, 0, 0)) + int3(j, 0, 0)); }", true},
    {"R1 nested load in the offset (second pass)", "x.ps", true,
     "float4 f(){ return a.Load(p, int2(b.Load(q, int2(i,0)).x, 0)); }",
     "float4 f(){ return a.Load(p + int3(b.Load(q + int3(i,0, 0)).x, 0, 0)); }", true},
    {"R1 4-component constructor coordinate (Texture2DArray) takes a 4-component offset", "x.ps", true,
     "float4 f(){ return t.Load( int4( a, b, s, 0 ), int2(i, 0)); }",
     "float4 f(){ return t.Load( int4( a, b, s, 0 ) + int4(i, 0, 0, 0)); }", true},
    {"R1 4-wide declared variable coordinate (Texture2DArray) takes a 4-component offset", "x.ps", true,
     "float4 f(){ int4 uv = int4(a,b,s,0); return t.Load(uv, int2(i, 0)); }",
     "float4 f(){ int4 uv = int4(a,b,s,0); return t.Load(uv + int4(i, 0, 0, 0)); }", true},
    {"R1 4-wide parameter coordinate takes a 4-component offset", "x.ps", true,
     "float4 f(uint4 c){ return t.Load(c, int2(i, 0)); }",
     "float4 f(uint4 c){ return t.Load(c + int4(i, 0, 0, 0)); }", true},
    {"R1 3-wide declared variable coordinate keeps the int3 offset", "x.ps", true,
     "float4 f(){ int3 uv = int3(a,b,0); return t.Load(uv, int2(i, 0)); }",
     "float4 f(){ int3 uv = int3(a,b,0); return t.Load(uv + int3(i, 0, 0)); }", true},
    {"R1 the nearest preceding declaration decides, not an earlier one", "x.ps", true,
     "float4 g(){ int4 uv = 0; return 0; }\n"
     "float4 f(){ int3 uv = int3(a,b,0); return t.Load(uv, int2(i, 0)); }",
     "float4 g(){ int4 uv = 0; return 0; }\n"
     "float4 f(){ int3 uv = int3(a,b,0); return t.Load(uv + int3(i, 0, 0)); }", true},
    {"R1 3-component constructor coordinate keeps the int3 offset", "x.ps", true,
     "float4 f(){ return t.Load(int3(p, 0), int2(i, j)); }",
     "float4 f(){ return t.Load(int3(p, 0) + int3(i, j, 0)); }", true},
    {"R1 Texture2DMS.Load, 3-argument, literal-offset and 1-argument forms untouched", "x.ps", true,
     "float4 f(){ return tms.Load(pos, sampleIdx) + t.Load(int3(p, 0), int2(1, 0)) + t.Load(a, int2(i, 0), st) + t.Load(a); }",
     "float4 f(){ return tms.Load(pos, sampleIdx) + t.Load(int3(p, 0), int2(1, 0)) + t.Load(a, int2(i, 0), st) + t.Load(a); }",
     false},
    {"R1 comment and string traps untouched", "x.ps", true,
     "// s_smap.Load(uv, int2(col, row))\n"
     "/* t.Load(a, int2(i, j)) */\n"
     "float4 f(){ return 0; } // g.Load(b, int2(x, y))\n"
     "const string s = \"u.Load(a, int2(i, j))\";\n",
     "// s_smap.Load(uv, int2(col, row))\n"
     "/* t.Load(a, int2(i, j)) */\n"
     "float4 f(){ return 0; } // g.Load(b, int2(x, y))\n"
     "const string s = \"u.Load(a, int2(i, j))\";\n",
     false},

    // ---- Rule 2: [unroll (expr)] -> [unroll]
    {"R2 unroll forms, comments untouched", "x.ps", true,
     "[unroll(4)] a;\n"
     "[unroll (EXPR)] b;\n"
     "[unroll (q[IDX])] c;\n"
     "[ unroll ( 2 ) ] d;\n"
     "// [unroll (9)] e;\n"
     "/* [unroll (8)] */ f;\n"
     "[unroll] g;\n",
     "[unroll] a;\n"
     "[unroll] b;\n"
     "[unroll] c;\n"
     "[unroll] d;\n"
     "// [unroll (9)] e;\n"
     "/* [unroll (8)] */ f;\n"
     "[unroll] g;\n",
     true},
    {"R2 a // inside a string does not start a comment", "x.ps", true,
     "const string s = \"a//b\"; [unroll (4)] for(;;){}\n",
     "const string s = \"a//b\"; [unroll] for(;;){}\n", true},
    {"R2 a commented-out attribute alone is not a match", "x.ps", true,
     "// [unroll (4)]\nfor(;;){}\n",
     "// [unroll (4)]\nfor(;;){}\n", false},

    // ---- Rule 3: [partitioning("pow2")] -> [partitioning("integer")]
    {"R3 every occurrence, any spacing, comments and other schemes untouched", "x.hs", true,
     "[partitioning(\"pow2\")]\n"
     "[ partitioning ( \"pow2\" ) ]\n"
     "// [partitioning(\"pow2\")]\n"
     "[partitioning(\"fractional_odd\")]\n",
     "[partitioning(\"integer\")]\n"
     "[ partitioning ( \"integer\" ) ]\n"
     "// [partitioning(\"pow2\")]\n"
     "[partitioning(\"fractional_odd\")]\n",
     true},

    // ---- Rule 4: duplicate entry-point semantic
    {"R4 models_lfo_light_dot_weapons: unused tc0 duplicates p_flat::tcdh", "models_lfo_light_dot_weapons.ps", true,
     "float4 main\t(p_flat I, float4 pos2d: SV_Position, float2 tc0: TEXCOORD0): SV_Target\n{\n\treturn s_base.Load(pos2d.xyz);\n}\n",
     "float4 main\t(p_flat I, float4 pos2d: SV_Position): SV_Target\n{\n\treturn s_base.Load(pos2d.xyz);\n}\n", true},
    {"R4 generic: two loose parameters share TEXCOORD0, the unused one goes", "other.ps", true,
     "float4 main(float2 a: TEXCOORD0, float2 b: TEXCOORD0) : SV_Target { return float4(b, 0, 0); }",
     "float4 main( float2 b: TEXCOORD0) : SV_Target { return float4(b, 0, 0); }", true},
    {"R4 a used parameter is never dropped", "other.ps", true,
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { return float4(tc0, 0, 0); }",
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { return float4(tc0, 0, 0); }", false},
    {"R4 no collision, no drop", "other.ps", true,
     "float4 main(p_flat I, float2 tc: TEXCOORD5) : SV_Target { return 0; }",
     "float4 main(p_flat I, float2 tc: TEXCOORD5) : SV_Target { return 0; }", false},
    {"R4 a mention only inside a comment does not count as a use", "other.ps", true,
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { /* tc0 */ return 0; }",
     "float4 main(p_flat I) : SV_Target { /* tc0 */ return 0; }", true},
    {"R4 a commented-out main() is not the entry point", "other.ps", true,
     "// float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target - old\n"
     "float4 main(p_flat I) : SV_Target { return 0; }\n",
     "// float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target - old\n"
     "float4 main(p_flat I) : SV_Target { return 0; }\n", false},
    {"R4 alternate mains: the duplicate is dropped from every definition that has it", "other.ps", true,
     "#ifdef USE_MSAA\n"
     "float4 main(p_flat I, uint s: SV_SAMPLEINDEX, float2 tc0: TEXCOORD0) : SV_Target { return 0; }\n"
     "#else\n"
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { return 1; }\n"
     "#endif\n",
     "#ifdef USE_MSAA\n"
     "float4 main(p_flat I, uint s: SV_SAMPLEINDEX) : SV_Target { return 0; }\n"
     "#else\n"
     "float4 main(p_flat I) : SV_Target { return 1; }\n"
     "#endif\n",
     true},
    {"R4 alternate mains: a parameter used in one definition is kept there only", "other.ps", true,
     "#if A\n"
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { return 0; }\n"
     "#else\n"
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { return float4(tc0, 0, 0); }\n"
     "#endif\n",
     "#if A\n"
     "float4 main(p_flat I) : SV_Target { return 0; }\n"
     "#else\n"
     "float4 main(p_flat I, float2 tc0: TEXCOORD0) : SV_Target { return float4(tc0, 0, 0); }\n"
     "#endif\n",
     true},
    {"R4 includes are never edited", "models_lfo_light_dot_weapons.ps", false,
     "float4 main(p_flat I, float4 pos2d: SV_Position, float2 tc0: TEXCOORD0): SV_Target { return 0; }",
     "float4 main(p_flat I, float4 pos2d: SV_Position, float2 tc0: TEXCOORD0): SV_Target { return 0; }", false},
    {"R4 system-value semantics are never deduped", "other.ps", true,
     "float4 main(p_flat I, float4 p: SV_Position, float4 q: SV_Position) : SV_Target { return 0; }",
     "float4 main(p_flat I, float4 p: SV_Position, float4 q: SV_Position) : SV_Target { return 0; }", false},
    {"R4 a vertex parameter goes only as a confirmed duplicate", "other.vs", true,
     "float4 main(v_static I, float2 junk : TEXCOORD0) : SV_Position { return 0; }",
     "float4 main(v_static I) : SV_Position { return 0; }", true},
    {"R4 an out parameter is never dropped", "other.ps", true,
     "float4 main(p_flat I, out float2 tc0: TEXCOORD0) : SV_Target { return 0; }",
     "float4 main(p_flat I, out float2 tc0: TEXCOORD0) : SV_Target { return 0; }", false},

    // ---- Rule 5: depth-only alpha-tested shadow caster PS
    {"R5 shadow_direct_base_aref: SV_Target export stripped, clip kept, comment untouched",
     "r3/shadow_direct_base_aref.ps", true,
     "float4 main(p_shadow_direct_aref I): SV_Target\n"
     "{\n"
     "    float4 C = s_base.Sample(smp_base, I.tc0);\n"
     "    clip(C.w - def_aref); // return junk();\n"
     "    return C;\n"
     "}\n",
     "void main(p_shadow_direct_aref I)\n"
     "{\n"
     "    float4 C = s_base.Sample(smp_base, I.tc0);\n"
     "    clip(C.w - def_aref); // return junk();\n"
     "    return;\n"
     "}\n",
     true},
    {"R5 alternate mains: every definition loses its SV_Target export", "r3/shadow_direct_base_aref.ps", true,
     "#ifdef A\n"
     "float4 main(p_shadow_direct_aref I): SV_Target\n{\n    clip(1);\n    return I.tc0.xyxy;\n}\n"
     "#else\n"
     "float4 main(p_shadow_direct_aref I, uint s : SV_SAMPLEINDEX): SV_Target\n{\n    clip(2);\n    return I.tc0.xyxy;\n}\n"
     "#endif\n",
     "#ifdef A\n"
     "void main(p_shadow_direct_aref I)\n{\n    clip(1);\n    return;\n}\n"
     "#else\n"
     "void main(p_shadow_direct_aref I, uint s : SV_SAMPLEINDEX)\n{\n    clip(2);\n    return;\n}\n"
     "#endif\n",
     true},
    {"R5 a return expression with a call is left in place", "r3/shadow_direct_base_aref.ps", true,
     "float4 main(p_shadow_direct_aref I): SV_Target\n{\n    clip(1);\n    return s_base.Sample(smp_base, I.tc0);\n}\n",
     "float4 main(p_shadow_direct_aref I): SV_Target\n{\n    clip(1);\n    return s_base.Sample(smp_base, I.tc0);\n}\n",
     false},
    {"R5 any other shader name is not touched", "r3/models_x.ps", true,
     "float4 main(p_shadow_direct_aref I): SV_Target\n{\n    return I.tc0.xyxy;\n}\n",
     "float4 main(p_shadow_direct_aref I): SV_Target\n{\n    return I.tc0.xyxy;\n}\n", false},
    {"R5 the vertex stage of the same name has no SV_Target and is untouched", "r3/shadow_direct_base_aref.vs", true,
     "float4 main(v_shadow_direct_aref I) : POSITION { return I.P; }",
     "float4 main(v_shadow_direct_aref I) : POSITION { return I.P; }", false},

    // ---- Rule 7: unannotated RWBuffer<T> gets the storage format its type has
    {"R7 RWBuffer<uint> with a register suffix", "bus_x.cs", true,
     "RWBuffer<uint> bus_c : register(u0);\n",
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> bus_c : register(u0);\n", true},
    {"R7 every type with a legal format, one line each", "bus_x.cs", true,
     "RWBuffer<int> a;\nRWBuffer<float> b;\nRWBuffer<uint2> c;\nRWBuffer<int2> d;\nRWBuffer<float2> e;\n"
     "RWBuffer<uint4> f;\nRWBuffer<int4> g;\nRWBuffer<float4> h;\n",
     "[[vk::image_format(\"r32i\")]] RWBuffer<int> a;\n[[vk::image_format(\"r32f\")]] RWBuffer<float> b;\n"
     "[[vk::image_format(\"rg32ui\")]] RWBuffer<uint2> c;\n[[vk::image_format(\"rg32i\")]] RWBuffer<int2> d;\n"
     "[[vk::image_format(\"rg32f\")]] RWBuffer<float2> e;\n"
     "[[vk::image_format(\"rgba32ui\")]] RWBuffer<uint4> f;\n[[vk::image_format(\"rgba32i\")]] RWBuffer<int4> g;\n"
     "[[vk::image_format(\"rgba32f\")]] RWBuffer<float4> h;\n", true},
    {"R7 whitespace and newlines inside the type", "bus_x.cs", true,
     "RWBuffer <\n  uint > b[2] : register(u3);\n",
     "[[vk::image_format(\"r32ui\")]] RWBuffer <\n  uint > b[2] : register(u3);\n", true},
    {"R7 the attribute goes before globallycoherent", "bus_x.cs", true,
     "globallycoherent RWBuffer<uint> b : register(u0);\n",
     "[[vk::image_format(\"r32ui\")]] globallycoherent RWBuffer<uint> b : register(u0);\n", true},
    {"R7 an existing binding attribute is kept, the format is added beside it", "bus_x.cs", true,
     "[[vk::binding(2, 0)]] RWBuffer<uint> b;\n",
     "[[vk::image_format(\"r32ui\")]] [[vk::binding(2, 0)]] RWBuffer<uint> b;\n", true},
    {"R7 an annotated declaration is not annotated twice", "bus_x.cs", true,
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> a : register(u0);\n"
     "[[vk::binding(1, 0), vk::image_format(\"rgba32ui\")]] RWBuffer<uint4> b;\n"
     "[[vk::image_format(\"r32ui\")]] globallycoherent RWBuffer<uint> c;\n"
     "[[vk::image_format(\"r32ui\")]]\n[[vk::binding(4, 0)]]\nRWBuffer<uint> d;\n",
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> a : register(u0);\n"
     "[[vk::binding(1, 0), vk::image_format(\"rgba32ui\")]] RWBuffer<uint4> b;\n"
     "[[vk::image_format(\"r32ui\")]] globallycoherent RWBuffer<uint> c;\n"
     "[[vk::image_format(\"r32ui\")]]\n[[vk::binding(4, 0)]]\nRWBuffer<uint> d;\n", false},
    {"R7 an annotation on one declaration does not cover the next", "bus_x.cs", true,
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> a;\nRWBuffer<uint> b;\n",
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> a;\n[[vk::image_format(\"r32ui\")]] RWBuffer<uint> b;\n", true},
    {"R7 comments and strings are not declarations, a commented attribute is not an annotation", "bus_x.cs", true,
     "// RWBuffer<uint> x;\n/* RWBuffer<uint> y; */\nconst string s = \"RWBuffer<uint> z\";\n"
     "// [[vk::image_format(\"r32ui\")]]\nRWBuffer<uint> b;\n",
     "// RWBuffer<uint> x;\n/* RWBuffer<uint> y; */\nconst string s = \"RWBuffer<uint> z\";\n"
     "// [[vk::image_format(\"r32ui\")]]\n[[vk::image_format(\"r32ui\")]] RWBuffer<uint> b;\n", true},
    {"R7 parameters, locals, typedefs, macro bodies and formats without a Vulkan type untouched", "bus_x.cs", true,
     "void f(RWBuffer<uint> p, RWBuffer<float4> q) { RWBuffer<uint> l = p; }\n"
     "typedef RWBuffer<uint> BusU;\n"
     "#define BUS_DECL RWBuffer<uint> bus_m\n"
     "#define BUS_LONG(x) \\\n    RWBuffer<uint> x\n"
     "RWBuffer<uint3> v3;\nRWBuffer<half> h;\nRWBuffer<MyType> m;\nRasterizerOrderedBuffer<uint> r;\n"
     "RWBuffer_not_a_type<uint> n;\nRWBuffer;\n",
     "void f(RWBuffer<uint> p, RWBuffer<float4> q) { RWBuffer<uint> l = p; }\n"
     "typedef RWBuffer<uint> BusU;\n"
     "#define BUS_DECL RWBuffer<uint> bus_m\n"
     "#define BUS_LONG(x) \\\n    RWBuffer<uint> x\n"
     "RWBuffer<uint3> v3;\nRWBuffer<half> h;\nRWBuffer<MyType> m;\nRasterizerOrderedBuffer<uint> r;\n"
     "RWBuffer_not_a_type<uint> n;\nRWBuffer;\n", false},
    {"R7 declarations after a directive line and inside #if branches", "bus_x.cs", true,
     "#ifdef A\nRWBuffer<uint> a;\n#else\n  RWBuffer<float4> a;\n#endif\n",
     "#ifdef A\n[[vk::image_format(\"r32ui\")]] RWBuffer<uint> a;\n#else\n  [[vk::image_format(\"rgba32f\")]] RWBuffer<float4> a;\n#endif\n",
     true},
    {"R7 an include (not top level) is annotated too", "r3/bus_lanes.h", false,
     "RWBuffer<uint> bus_c;\n",
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> bus_c;\n", true},

    // ---- S2.5 bus object masks: no rule fires on any of the sources the mask renderer binds
    {"S2.5 bus_mask.ps (float main() : SV_Target) is untouched", "r3/bus_mask.ps", true,
     kBusMaskPs, kBusMaskPs, false},
    {"S2.5 bus_mask_blend.ps: a lone TEXCOORD0 parameter is not a duplicate (rule 4)", "r3/bus_mask_blend.ps", true,
     kBusMaskBlendPs, kBusMaskBlendPs, false},
    {"S2.5 bus_mask_cutout.ps: explicit register(t0)/(s0) survive, no rule fires", "r3/bus_mask_cutout.ps", true,
     kBusMaskCutoutPs, kBusMaskCutoutPs, false},
    {"S2.5 bus_mask_particle.ps: `#define main` + include, rule 4 reads only the real main(v2p) - a struct parameter",
     "r3/bus_mask_particle.ps", true, kBusMaskParticlePs, kBusMaskParticlePs, false},
    {"S2.5 bus_mask_particle_add.ps: same shape, a local named c is not an entry parameter",
     "r3/bus_mask_particle_add.ps", true, kBusMaskParticleAddPs, kBusMaskParticleAddPs, false},
    {"S2.5 bus_mask_particle_alpha_add.ps: a define and an include, no main of its own",
     "r3/bus_mask_particle_alpha_add.ps", true, kBusMaskParticleAlphaAddPs, kBusMaskParticleAlphaAddPs, false},
    {"S2.5 bus_hidden_resolve.ps: a one-argument Load is not rule 1's offset form", "r3/bus_hidden_resolve.ps", true,
     kBusHiddenResolvePs, kBusHiddenResolvePs, false},
    {"S2.5 the particle shader the mask includes is an include: rules 4/5 never edit it", "r3/particle.ps", false,
     kStandInParticlePs, kStandInParticlePs, false},
};

// ---------------------------------------------------------------------------
// S2.6 H-D1: HDR10 screenshots (r5_hdr10_screenshot.cpp). The PNG is decoded again here with an
// independent CRC-32, a stored-block-only inflate (the encoder writes nothing else) and Adler-32.
// ---------------------------------------------------------------------------
// HDR10 selftest block begin
uint32_t PngCrc(const uint8_t* p, size_t n) // bitwise, nothing shared with the encoder's table
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i)
    {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
    }
    return ~crc;
}

uint32_t PngBe32(const uint8_t* p)
{
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

struct PngChunk
{
    std::string type;
    size_t data = 0; // offset of the data in the file
    uint32_t len = 0;
    bool crcOk = false;
};

// Splits a PNG into chunks and checks every CRC; false when the structure runs off the end.
bool PngChunks(const std::vector<uint8_t>& f, std::vector<PngChunk>& out)
{
    size_t pos = 8;
    while (pos + 12 <= f.size())
    {
        PngChunk ck;
        ck.len = PngBe32(&f[pos]);
        if (pos + 12 + size_t(ck.len) > f.size())
            return false;
        ck.type.assign(reinterpret_cast<const char*>(&f[pos + 4]), 4);
        ck.data = pos + 8;
        ck.crcOk = PngBe32(&f[pos + 8 + ck.len]) == PngCrc(&f[pos + 4], size_t(ck.len) + 4);
        out.push_back(ck);
        pos += 12 + size_t(ck.len);
    }
    return pos == f.size();
}

// zlib stream of stored blocks -> raw bytes. Checks the header, every block's LEN/NLEN and the Adler-32.
bool InflateStored(const uint8_t* z, size_t n, std::vector<uint8_t>& raw, size_t& blocks)
{
    raw.clear();
    blocks = 0;
    if (n < 6 || z[0] != 0x78 || ((uint32_t(z[0]) << 8 | z[1]) % 31) != 0)
        return false;
    size_t pos = 2;
    for (;;)
    {
        if (pos + 5 > n - 4)
            return false;
        const uint8_t head = z[pos];
        const uint32_t len = z[pos + 1] | (uint32_t(z[pos + 2]) << 8);
        const uint32_t nlen = z[pos + 3] | (uint32_t(z[pos + 4]) << 8);
        if ((head & 6) != 0 || (len ^ nlen) != 0xFFFFu || pos + 5 + len > n - 4)
            return false;
        raw.insert(raw.end(), z + pos + 5, z + pos + 5 + len);
        pos += 5 + len;
        ++blocks;
        if (head & 1)
            break;
    }
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw)
    {
        a = (a + v) % 65521u;
        b = (b + a) % 65521u;
    }
    return pos + 4 == n && PngBe32(z + pos) == ((b << 16) | a);
}

uint32_t A2B10(uint32_t r, uint32_t g, uint32_t b, uint32_t a = 3) { return r | (g << 10) | (b << 20) | (a << 30); }

void RunHdr10Cases(Checker& c)
{
    // 3x2: black, PQ white (alpha 3), pure red / pure green, pure blue, an uneven mix.
    const uint32_t px[6] = {A2B10(0, 0, 0, 0), A2B10(1023, 1023, 1023), A2B10(1023, 0, 0, 0),
                            A2B10(0, 1023, 0), A2B10(0, 0, 1023, 1), A2B10(1, 512, 1022, 2)};
    xr_vector<u8> png;
    const bool ok = r5_hdr10_encode_png16(px, 3, 2, png);
    c.expect(ok && png.size() > 8, "hdr10 png: a 3x2 image encodes");
    const std::vector<uint8_t> f(png.begin(), png.end());
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    c.expect(f.size() >= 8 && memcmp(f.data(), sig, 8) == 0, "hdr10 png: the 8-byte PNG signature");

    std::vector<PngChunk> ck;
    const bool parsed = PngChunks(f, ck);
    c.expect(parsed && ck.size() == 4 && ck[0].type == "IHDR" && ck[1].type == "cICP" && ck[2].type == "IDAT" &&
                 ck[3].type == "IEND",
             "hdr10 png: chunk order IHDR, cICP, IDAT, IEND, laid out end to end");
    bool allCrc = parsed && !ck.empty();
    for (const PngChunk& k : ck)
        allCrc = allCrc && k.crcOk;
    c.expect(allCrc, "hdr10 png: every chunk CRC is valid (independent bitwise CRC-32)");
    if (!parsed || ck.size() != 4)
        return;

    c.expect(ck[0].len == 13 && PngBe32(&f[ck[0].data]) == 3 && PngBe32(&f[ck[0].data + 4]) == 2,
             "hdr10 png: IHDR is 13 bytes with width 3, height 2");
    c.expect(f[ck[0].data + 8] == 16 && f[ck[0].data + 9] == 2 && f[ck[0].data + 10] == 0 &&
                 f[ck[0].data + 11] == 0 && f[ck[0].data + 12] == 0,
             "hdr10 png: IHDR is 16-bit, colour type 2 (RGB), deflate, filter 0, not interlaced");

    const uint8_t* cicp = &f[ck[1].data];
    c.expect(ck[1].len == 4 && cicp[0] == 9 && cicp[1] == 16 && cicp[2] == 0 && cicp[3] == 1,
             "hdr10 png: cICP data is primaries 9 (BT.2020), transfer 16 (PQ), matrix 0, full range");
    c.expect(PngBe32(&f[ck[1].data + 4]) == 0x4d2323feu,
             "hdr10 png: the cICP CRC is the constant R4 hard-codes, 0x4d2323fe");
    c.expect(ck[3].len == 0 && PngBe32(&f[ck[3].data]) == 0xAE426082u, "hdr10 png: IEND, CRC 0xAE426082");

    std::vector<uint8_t> raw;
    size_t blocks = 0;
    c.expect(InflateStored(&f[ck[2].data], ck[2].len, raw, blocks) && blocks == 1 && raw.size() == 2 * (1 + 3 * 6),
             "hdr10 png: IDAT is one zlib stored block, Adler-32 right, 2 scanlines of 1 + 3*6 bytes");
    if (raw.size() != 2 * 19)
        return;
    // Row 0: filter 0, then black, white, red - big-endian samples, 10 -> 16 bits by bit replication.
    static const uint8_t row0[19] = {0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
    c.expect(memcmp(raw.data(), row0, 19) == 0, "hdr10 png: row 0 = black, white (all 0xFFFF), red 0xFFFF,0,0 in R,G,B order");
    // Row 1: green, blue, then R=1 -> 0x0040, G=512 -> 0x8020, B=1022 -> 0xFFBF (hi byte first). Alpha is dropped.
    static const uint8_t row1[19] = {0, 0, 0, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0x00, 0x40, 0x80, 0x20, 0xFF, 0xBF};
    c.expect(memcmp(raw.data() + 19, row1, 19) == 0,
             "hdr10 png: row 1 = green, blue, and the mixed pixel 0x0040 / 0x8020 / 0xFFBF (big-endian)");

    // Wide enough that the scanline stream needs two stored blocks (100 rows of 1201 bytes = 120100 > 65535).
    {
        const u32 w = 200, h = 100;
        std::vector<uint32_t> img(size_t(w) * h);
        for (u32 i = 0; i < img.size(); ++i)
            img[i] = A2B10(i & 1023u, (i * 7u) & 1023u, (i * 13u + 5u) & 1023u);
        xr_vector<u8> big;
        const bool bigOk = r5_hdr10_encode_png16(img.data(), w, h, big);
        std::vector<uint8_t> bf(big.begin(), big.end());
        std::vector<PngChunk> bk;
        std::vector<uint8_t> braw;
        size_t bblocks = 0;
        bool good = bigOk && PngChunks(bf, bk) && bk.size() == 4 && bk[2].type == "IDAT" &&
            InflateStored(&bf[bk[2].data], bk[2].len, braw, bblocks) && bblocks == 2 && braw.size() == size_t(h) * 1201;
        bool pixelsOk = good;
        for (u32 y = 0; pixelsOk && y < h; ++y)
        {
            const uint8_t* row = &braw[size_t(y) * 1201];
            pixelsOk = row[0] == 0;
            for (u32 x = 0; pixelsOk && x < w; ++x)
                for (u32 ch = 0; ch < 3; ++ch)
                {
                    const uint32_t v = (img[size_t(y) * w + x] >> (10 * ch)) & 1023u;
                    const uint32_t s = (v << 6) | (v >> 4);
                    const uint8_t* q = row + 1 + (size_t(x) * 3 + ch) * 2;
                    if (q[0] != (s >> 8) || q[1] != (s & 0xFF))
                        pixelsOk = false;
                }
        }
        c.expect(good && pixelsOk, "hdr10 png: a 200x100 image spans two stored blocks and every sample round-trips");
    }

    // Refusals leave nothing behind.
    xr_vector<u8> junk(4, 1);
    c.expect(!r5_hdr10_encode_png16(nullptr, 3, 2, junk) && junk.empty(), "hdr10 png: null pixels refused, output cleared");
    junk.assign(4, 1);
    c.expect(!r5_hdr10_encode_png16(px, 0, 2, junk) && junk.empty() && !r5_hdr10_encode_png16(px, 3, 0, junk),
             "hdr10 png: a zero width or height is refused");

    // PQ -> SDR: BGRA dwords (blue in byte 0, red in byte 2, alpha 0xFF), R4's math at its default nits.
    const uint32_t in[6] = {A2B10(0, 0, 0, 0), A2B10(1023, 1023, 1023, 3), A2B10(1023, 0, 0, 0),
                            A2B10(0, 1023, 0, 1), A2B10(0, 0, 1023, 2), A2B10(1023, 0, 0, 3)};
    uint32_t sdr[7];
    for (uint32_t& v : sdr)
        v = 0xDEADBEEFu;
    r5_hdr10_to_sdr_bgra(in, 3, 2, sdr);
    c.expect(sdr[0] == 0xFF000000u, "hdr10 sdr: PQ black -> 0xFF000000 (opaque black)");
    c.expect(sdr[1] == 0xFFFFFFFFu, "hdr10 sdr: PQ white (all 1023) -> 0xFFFFFFFF");
    c.expect(sdr[2] == 0xFFFF0000u && (sdr[2] >> 16 & 0xFF) == 0xFF && (sdr[2] & 0xFF) == 0,
             "hdr10 sdr: pure red -> 0xFFFF0000, red in byte 2 of the BGRA dword");
    c.expect(sdr[3] == 0xFF00FF00u, "hdr10 sdr: pure green -> 0xFF00FF00");
    c.expect(sdr[4] == 0xFF0000FFu, "hdr10 sdr: pure blue -> 0xFF0000FF, blue in byte 0");
    c.expect(sdr[5] == sdr[2], "hdr10 sdr: the input alpha bits do not reach the output");
    c.expect(sdr[6] == 0xDEADBEEFu, "hdr10 sdr: writes exactly width * height pixels");

    // 203 nits is PQ code ~593: with SDR white at 203 nits a neutral grey stays neutral and lands at white.
    const uint32_t grey = A2B10(593, 593, 593);
    uint32_t g = 0;
    r5_hdr10_to_sdr_bgra(&grey, 1, 1, &g, 203.f, 203.f);
    const uint32_t gb = g & 0xFF, gg = g >> 8 & 0xFF, gr = g >> 16 & 0xFF;
    c.expect(g >> 24 == 0xFF && gr >= 252 && gg >= 252 && gb >= 252 && std::max({gr, gg, gb}) - std::min({gr, gg, gb}) <= 2,
             "hdr10 sdr: 203-nit PQ grey at ui_nits 203 stays neutral and reaches SDR white");
    // Darker code, darker output, monotonically.
    const uint32_t dim = A2B10(300, 300, 300), mid = A2B10(450, 450, 450);
    uint32_t dm[2] = {0, 0};
    r5_hdr10_to_sdr_bgra(&dim, 1, 1, &dm[0], 203.f, 203.f);
    r5_hdr10_to_sdr_bgra(&mid, 1, 1, &dm[1], 203.f, 203.f);
    c.expect((dm[0] & 0xFF) < (dm[1] & 0xFF) && (dm[1] & 0xFF) < gb && (dm[0] & 0xFF) > 0,
             "hdr10 sdr: output rises with the PQ code (300 < 450 < 593), no clipping in the darks");

    // Roll-off: with ui_nits below the whitepoint the extended-Reinhard knee is live (t_peak > 1),
    // so a pixel well above SDR white must still sit below the peak instead of clipping with it.
    // 200 nits UI white, 1000 nit whitepoint: code 650 (~350 nits) lands under 255, code 769 (1000 nits) is the peak.
    {
        const uint32_t hi = A2B10(769, 769, 769), lo = A2B10(650, 650, 650);
        uint32_t o[2] = {0, 0};
        r5_hdr10_to_sdr_bgra(&lo, 1, 1, &o[0], 200.f, 1000.f);
        r5_hdr10_to_sdr_bgra(&hi, 1, 1, &o[1], 200.f, 1000.f);
        c.expect((o[0] & 0xFF) < (o[1] & 0xFF) && (o[1] & 0xFF) >= 254,
                 "hdr10 sdr: 200/1000-nit roll-off keeps a 350-nit pixel below the 1000-nit peak instead of clipping both");
    }

    // A NaN whitepoint fails the roll-off comparison and must fall back to SDR white (no roll-off),
    // not poison the LUT index: the output equals the whitepoint-equals-white result exactly.
    {
        const uint32_t hi = A2B10(769, 769, 769);
        uint32_t nan_out = 0, white_out = 0;
        r5_hdr10_to_sdr_bgra(&hi, 1, 1, &nan_out, 200.f, std::numeric_limits<float>::quiet_NaN());
        r5_hdr10_to_sdr_bgra(&hi, 1, 1, &white_out, 200.f, 200.f);
        c.expect(nan_out == white_out && (nan_out >> 24) == 0xFF,
                 "hdr10 sdr: a NaN whitepoint behaves as SDR white (no roll-off, opaque output)");
    }

    // The screenshot path converts in place (input and output are the same buffer): it must match the separate-buffer result.
    {
        uint32_t inplace[6];
        memcpy(inplace, in, sizeof(inplace));
        r5_hdr10_to_sdr_bgra(inplace, 3, 2, inplace);
        c.expect(memcmp(inplace, sdr, 6 * sizeof(uint32_t)) == 0,
                 "hdr10 sdr: converting in place (in == out) equals the separate-buffer result");
    }
}
// HDR10 selftest block end

void RunShimCases(Checker& c)
{
    for (const ShimCase& s : kShimCases)
    {
        xr_string out;
        const bool applied = CShaderShimVK::Apply(s.shader, s.in, UINT(strlen(s.in)), s.topLevel, out);
        const bool ok = (out == s.out) && applied == s.applied;
        c.expect(ok, s.name);
        if (!ok)
            printf("      applied=%d (want %d)\n      got:  %s\n      want: %s\n", int(applied), int(s.applied),
                   out.c_str(), s.out);

        // Idempotent: the output of a rewrite is a fixed point of the shim.
        if (s.applied)
        {
            xr_string again;
            const bool reapplied = CShaderShimVK::Apply(s.shader, s.out, UINT(strlen(s.out)), s.topLevel, again);
            const bool fixed = !reapplied && again == s.out;
            c.expect(fixed, std::string(s.name) + " (idempotent)");
            if (!fixed)
                printf("      second pass changed it:\n      got: %s\n", again.c_str());
        }
    }
    c.expect(CShaderShimVK::IsDepthOnlyCasterPs("r3/shadow_direct_base_aref.ps"), "IsDepthOnlyCasterPs by name");
    c.expect(!CShaderShimVK::IsDepthOnlyCasterPs("r3/dumb.ps"), "IsDepthOnlyCasterPs rejects other names");
    // rule 5 is name-gated: none of the mask shaders may ever land in the gate (it strips SV_Target)
    static const char* const kMaskNames[] = {"r3/bus_mask.ps", "r3/bus_mask_blend.ps", "r3/bus_mask_cutout.ps",
                                             "r3/bus_mask_particle.ps", "r3/bus_mask_particle_add.ps",
                                             "r3/bus_mask_particle_alpha_add.ps", "r3/bus_hidden_resolve.ps"};
    bool gated = false;
    for (const char* n : kMaskNames)
        gated = gated || CShaderShimVK::IsDepthOnlyCasterPs(n);
    c.expect(!gated, "S2.5 no bus mask shader is in rule 5's depth-only caster gate");
}

// ---------------------------------------------------------------------------
// 2. VFS, scripts, binding math
// ---------------------------------------------------------------------------
bool WriteTextFile(const fs::path& path, const char* text)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    FILE* f = fopen(path.string().c_str(), "wb");
    if (!f)
        return false;
    fwrite(text, 1, strlen(text), f);
    fclose(f);
    return true;
}

void RunVfsCases(Checker& c)
{
    c.expect(ToLowerSlash(".\\.\\R3\\A.PS") == "r3/a.ps", "ToLowerSlash strips ./ and folds case");

    std::error_code ec;
    const fs::path root = fs::temp_directory_path(ec) / ("r5v_selftest_" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(root, ec);
    const bool staged =
        WriteTextFile(root / "base" / "r3" / "a.ps", "base_a") &&
        WriteTextFile(root / "base" / "r3" / "common.h", "base_common") &&
        WriteTextFile(root / "base" / "shared" / "c.h", "base_c") &&
        WriteTextFile(root / "mods" / "ModA" / "gamedata" / "shaders" / "r3" / "a.ps", "mod_a") &&
        WriteTextFile(root / "ov" / "gamedata" / "shaders" / "r3" / "common.h", "ov_common") &&
        WriteTextFile(root / "vfs.txt",
                      "Data\\gamedata\\shaders\\r3\\a.ps\t(ModA)\r\n"
                      "Data\\gamedata\\shaders\\r3\\missing.ps\t(ModA)\r\n"
                      "Data\\tools\\_unpacked\\shaders\\r3\\common.h\t(data)\r\n"
                      "Data\\gamedata\\scripts\\x.script\t(ModA)\r\n");
    c.expect(staged, "VFS: staged the temp tree");
    if (staged)
    {
        Vfs vfs;
        VfsStats st;
        std::string err, text;
        c.expect(vfs.AddBase((root / "base").string(), st, err), "VFS: AddBase");
        c.expect(vfs.Read("r3/a.ps", text) && text == "base_a", "VFS: base file readable");
        c.expect(vfs.AddVfsTxt((root / "vfs.txt").string(), (root / "mods").string(), st, err), "VFS: AddVfsTxt");
        c.expect(vfs.Read("r3/a.ps", text) && text == "mod_a", "VFS: vfs.txt winner replaces the base file");
        c.expect(st.fromMods == 1 && st.missing == 1 && st.vfsEntries == 2,
                 "VFS: one winner resolved, one missing; lines outside gamedata\\shaders are not shader winners");
        c.expect(vfs.AddOverlay((root / "ov").string(), st, err), "VFS: AddOverlay");
        c.expect(vfs.Read("r3/common.h", text) && text == "ov_common", "VFS: overlay (accepts gamedata\\shaders) wins");

        std::string key;
        c.expect(vfs.ResolveInclude(".\\Common.h", key) && key == "r3/common.h", "VFS: include resolves r3/ first");
        c.expect(vfs.ResolveInclude(".\\.\\shared\\c.h", key) && key == "shared/c.h",
                 "VFS: include falls back to the literal path");
        c.expect(!vfs.ResolveInclude("nothere.h", key), "VFS: unknown include is not found");
    }
    fs::remove_all(root, ec);

    std::vector<PassPair> pairs;
    ParseScriptPairs("r3/t.s",
                     "function normal(shader, t_base)\n"
                     "\tshader:begin\t(\"accum_volumetric\", \"accum_volumetric\")\n"
                     "\t-- shader:begin(\"gone\", \"gone\")\n"
                     "\tshader:begin ( \"dx11\\\\tess\" , 'ps_name' ,\n \"gs_name\" )\n"
                     "end\n",
                     pairs);
    c.expect(pairs.size() == 2, "script: two begin() calls, the commented one skipped");
    if (pairs.size() == 2)
    {
        c.expect(pairs[0].vs == "accum_volumetric" && pairs[0].ps == "accum_volumetric" && pairs[0].line == 2,
                 "script: first pair and its line");
        c.expect(ToLowerSlash(pairs[1].vs) == "dx11/tess" && pairs[1].ps == "ps_name" && pairs[1].gs == "gs_name",
                 "script: escaped backslash, single quotes, three arguments across lines");
    }

    // binding windows: 3 classes x 6 stages x 128 slots from 512, b windows of 16 from 256
    c.expect(r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, R5_VK_STAGE_VERTEX) == 640, "binding: t vertex");
    c.expect(r5_vk_resource_binding_base(R5_VK_RESOURCE_SAMPLER, R5_VK_STAGE_PIXEL) == 1280, "binding: s pixel");
    c.expect(r5_vk_resource_binding_base(R5_VK_RESOURCE_UAV, R5_VK_STAGE_GEOMETRY) == 2304, "binding: u geometry");
    c.expect(r5_vk_b_binding_base(R5_VK_STAGE_VERTEX) == 256 && r5_vk_b_binding_base(R5_VK_STAGE_HULL) == 304,
             "binding: b vertex/hull");
    R5_VK_StageOrdinal stage = R5_VK_STAGE_PIXEL;
    c.expect(r5_vk_stage_from_profile("hs_5_0", stage) && stage == R5_VK_STAGE_HULL, "binding: profile -> stage");
    c.expect(!r5_vk_stage_from_profile("xx_5_0", stage) && !r5_vk_stage_from_profile(nullptr, stage),
             "binding: bad profile refused");
    // too short to carry the "_s_" separator: refused without reading past the terminator
    c.expect(!r5_vk_stage_from_profile("", stage) && !r5_vk_stage_from_profile("v", stage) &&
                 !r5_vk_stage_from_profile("vs", stage),
             "binding: empty / one- / two-character profile refused");
}

// ---------------------------------------------------------------------------
// 3 + 4. live DXC
// ---------------------------------------------------------------------------
struct LiveCase
{
    const char* name;
    const char* shader;
    const char* target;
    const char* source;
};

const LiveCase kLiveCases[] =
{
    {"live R4: unused loose TEXCOORD0 next to p_flat compiles", "models_lfo_light_dot_weapons.ps", "ps_5_0",
     "struct p_flat { float2 tcdh : TEXCOORD0; float4 position : TEXCOORD1; float3 N : TEXCOORD2; };\n"
     "float4 main(p_flat I, float4 pos2d: SV_Position, float2 tc0: TEXCOORD0): SV_Target"
     " { return float4(I.tcdh, pos2d.xy); }\n"},
    {"live R1: Load(coord, int2(i,0)) in a loop compiles", "x.ps", "ps_5_0",
     "Texture2D t;\n"
     "float4 main(float4 pos : SV_Position) : SV_Target { float4 r = 0;"
     " for (int i = -1; i <= 1; ++i) r += t.Load(int3(pos.xy,0), int2(i, 0)); return r; }\n"},
    {"live R1: Texture2DArray int4 coordinate with int2 offset in a loop compiles", "x.ps", "ps_5_0",
     "Texture2DArray t;\n"
     "float4 main(float4 pos : SV_Position) : SV_Target { float4 r = 0;"
     " for (int i = -1; i <= 1; ++i) r += t.Load(int4(pos.xy,0,0), int2(i, 0)); return r; }\n"},
    {"live R1: Texture2DArray int4 variable coordinate with int2 offset in a loop compiles", "x.ps", "ps_5_0",
     "Texture2DArray t;\n"
     "float4 main(float4 pos : SV_Position) : SV_Target { float4 r = 0; int4 c = int4(pos.xy,0,0);"
     " for (int i = -1; i <= 1; ++i) r += t.Load(c, int2(i, 0)); return r; }\n"},
    {"live R2: [unroll (N[1])] compiles", "x.ps", "ps_5_0",
     "Texture2D t;\n"
     "static const int N[2] = {2,3};\n"
     "float4 main(float4 pos : SV_Position) : SV_Target { float4 r = 0;"
     " [unroll (N[1])] for (int i = 0; i < 3; ++i) r += t.Load(int3(pos.xy,0)); return r; }\n"},
    {"live bus: uint4 / float4[] / float4x4 cbuffer lanes and Buffer<uint4> compile", "bus_lanes.ps", "ps_5_0",
     "uniform uint4 bus_u;\n"
     "uniform float4 bus_arr[8];\n"
     "uniform float4x4 bus_m;\n"
     "Buffer<uint4> bus_buf : register(t2);\n"
     "float4 main(float4 pos : SV_Position) : SV_Target\n"
     "{ return float4(bus_u) + bus_arr[(uint)pos.x & 7u] + mul(bus_m, pos) + float4(bus_buf[0]); }\n"},
    {"live bus: uint[] / float2[] / float3x4 / float2x4 / float4x4[] cbuffer lanes compile", "bus_lane_shapes.ps", "ps_5_0",
     "uniform uint bus_ids[4];\n"
     "uniform float2 bus_pairs[3];\n"
     "uniform float3x4 bus_m34;\n"
     "uniform float2x4 bus_m24;\n"
     "uniform float4x4 bus_ms[2];\n"
     "float4 main(float4 pos : SV_Position) : SV_Target\n"
     "{ uint i = (uint)pos.x & 3u; return float4(bus_pairs[i % 3u], 0, 0) + float4(mul(bus_m34, pos), 0) + float4(mul(bus_m24, pos), 0, 0)"
     " + mul(bus_ms[i & 1u], pos) + float(bus_ids[i]); }\n"},
    {"live bus: SV_Depth-only pixel shader (no colour output) compiles", "bus_hidden_resolve.ps", "ps_5_0",
     "float main(float4 pos : SV_Position) : SV_Depth { return pos.z; }\n"},
    {"live R3: [partitioning(\"pow2\")] hull shader compiles", "x.hs", "hs_5_0",
     "struct VS_OUT { float4 p : POSITION; };\n"
     "struct HS_CONST { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };\n"
     "HS_CONST pc(InputPatch<VS_OUT,3> patch) { HS_CONST o; o.edges[0]=1; o.edges[1]=1; o.edges[2]=1; o.inside=1; return o; }\n"
     "[domain(\"tri\")] [partitioning(\"pow2\")] [outputtopology(\"triangle_cw\")] [outputcontrolpoints(3)]"
     " [patchconstantfunc(\"pc\")]\n"
     "VS_OUT main(InputPatch<VS_OUT,3> patch, uint i : SV_OutputControlPointID) { return patch[i]; }\n"},
};

bool BuildStage(DxcWorker& worker, const Vfs& vfs, const char* name, const char* source, const char* target,
                StageInfo& info, std::string& err)
{
    std::vector<uint8_t> spirv;
    std::string errors;
    const DefineList none;
    if (worker.Compile(vfs, name, source, target, none, 1, spirv, errors) != DxcWorker::COMPILED)
    {
        err = errors;
        return false;
    }
    R5_VK_StageOrdinal stage = R5_VK_STAGE_PIXEL;
    r5_vk_stage_from_profile(target, stage);
    info.compiled = true;
    return ReflectSpirv(spirv, stage, info, err);
}

// Names of the standalone sampler bindings a compiled pixel shader reflects.
bool ReflectedSamplers(DxcWorker& worker, const Vfs& vfs, const char* name, const char* source,
                       std::vector<std::string>& out, std::string& err)
{
    std::vector<uint8_t> spirv;
    const DefineList none;
    if (worker.Compile(vfs, name, source, "ps_5_0", none, 1, spirv, err) != DxcWorker::COMPILED)
        return false;
    SpvReflectShaderModule module;
    if (spvReflectCreateShaderModule(spirv.size(), spirv.data(), &module) != SPV_REFLECT_RESULT_SUCCESS)
    {
        err = "spvReflectCreateShaderModule failed";
        return false;
    }
    uint32_t count = 0;
    spvReflectEnumerateDescriptorBindings(&module, &count, nullptr);
    std::vector<SpvReflectDescriptorBinding*> bindings(count);
    if (count)
        spvReflectEnumerateDescriptorBindings(&module, &count, bindings.data());
    for (const SpvReflectDescriptorBinding* b : bindings)
        if (b && b->name && b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER)
            out.push_back(b->name);
    spvReflectDestroyShaderModule(&module);
    return true;
}

// One named binding of a compiled module as spirv-reflect sees it: the descriptor type and, for a
// storage image or storage texel buffer, the OpTypeImage format the engine decodes into a channel count.
struct ReflectedBinding
{
    std::string name;
    SpvReflectDescriptorType type;
    SpvImageFormat format;
    uint32_t binding;
};

bool ReflectBindingsOfSpirv(const std::vector<uint8_t>& spirv, std::vector<ReflectedBinding>& out, std::string& err)
{
    SpvReflectShaderModule module;
    if (spvReflectCreateShaderModule(spirv.size(), spirv.data(), &module) != SPV_REFLECT_RESULT_SUCCESS)
    {
        err = "spvReflectCreateShaderModule failed";
        return false;
    }
    uint32_t count = 0;
    spvReflectEnumerateDescriptorBindings(&module, &count, nullptr);
    std::vector<SpvReflectDescriptorBinding*> bindings(count);
    if (count)
        spvReflectEnumerateDescriptorBindings(&module, &count, bindings.data());
    for (const SpvReflectDescriptorBinding* b : bindings)
        if (b && b->name)
            out.push_back({b->name, b->descriptor_type, b->image.image_format, b->binding});
    spvReflectDestroyShaderModule(&module);
    return true;
}

bool ReflectedBindings(DxcWorker& worker, const Vfs& vfs, const char* name, const char* source, const char* target,
                       std::vector<ReflectedBinding>& out, std::string& err)
{
    std::vector<uint8_t> spirv;
    const DefineList none;
    if (worker.Compile(vfs, name, source, target, none, 1, spirv, err) != DxcWorker::COMPILED)
        return false;
    return ReflectBindingsOfSpirv(spirv, out, err);
}

// Mirror of r5_spirv_has_discard (vkHW.cpp, behind HWVK.ModuleHasDiscard): whether a module can discard a
// fragment (OpKill / OpTerminateInvocation / OpDemoteToHelperInvocation) or writes depth (BuiltIn FragDepth).
// The pipeline layer drops the pixel stage of a zero-colour-attachment draw unless this is true, so a mask or
// resolve shader that has to run in a depth-only scope must answer true. vkHW.cpp cannot be compiled here (it
// needs the engine); if its criterion changes, change this too.
struct SpirvDepthEffect
{
    bool discards = false;
    bool fragDepth = false;
    bool kept() const { return discards || fragDepth; }
};

SpirvDepthEffect ScanSpirvDepthEffect(const std::vector<uint8_t>& spirv)
{
    SpirvDepthEffect r;
    if (spirv.size() < 20)
        return r;
    const uint32_t* words = reinterpret_cast<const uint32_t*>(spirv.data());
    const size_t total = spirv.size() / 4;
    size_t i = 5;
    while (i < total)
    {
        const uint32_t opcode = words[i] & 0xFFFFu;
        const uint32_t count = words[i] >> 16;
        if (count == 0)
            break;
        if (opcode == 252 || opcode == 4416 || opcode == 5380)
            r.discards = true;
        if (opcode == 71 && count >= 4 && i + 3 < total && words[i + 2] == 11 && words[i + 3] == 22)
            r.fragDepth = true;
        i += count;
    }
    return r;
}

// A compiled pixel shader as the mask code sees it.
struct PsBuild
{
    StageInfo info;
    std::vector<ReflectedBinding> bindings;
    SpirvDepthEffect depth;
    std::string err;
};

bool CompilePsFromVfs(DxcWorker& worker, const Vfs& vfs, const std::string& key, PsBuild& out)
{
    std::string source;
    if (!vfs.Read(key, source))
    {
        out.err = "not in the VFS: " + key;
        return false;
    }
    std::vector<uint8_t> spirv;
    const DefineList none;
    if (worker.Compile(vfs, key, source, "ps_5_0", none, 1, spirv, out.err) != DxcWorker::COMPILED)
        return false;
    out.info.compiled = true;
    if (!ReflectSpirv(spirv, R5_VK_STAGE_PIXEL, out.info, out.err))
        return false;
    out.depth = ScanSpirvDepthEffect(spirv);
    return ReflectBindingsOfSpirv(spirv, out.bindings, out.err);
}

const ReflectedBinding* FindBinding(const std::vector<ReflectedBinding>& v, const char* name)
{
    for (const ReflectedBinding& b : v)
        if (b.name == name)
            return &b;
    return nullptr;
}

// The shader bus buffer lanes and UAV outputs (B2b / B4a): sources shaped like the lane shaders a script
// registers, compiled through the live DXC path, and the descriptor type and storage format each reflects.
// Most formats are annotated with [[vk::image_format]]: with -fspv-use-unknown-image-format an unannotated
// RWBuffer<uint> would be an Unknown format (four components, no atomics), so the shim (rule 7) names the
// format of an unannotated RWBuffer<T> itself; the "unannotated" cases below pin that.
struct BusBindingCase
{
    const char* name;
    const char* shader;
    const char* target;
    const char* source;
    const char* binding;
    SpvReflectDescriptorType type;
    bool checkFormat;
    SpvImageFormat format;
};

const BusBindingCase kBusBindingCases[] =
{
    {"live bus: Buffer<float4> reads as a uniform texel buffer", "bus_buf_f.ps", "ps_5_0",
     "Buffer<float4> bus_f : register(t1);\n"
     "float4 main(float4 pos : SV_Position) : SV_Target { return bus_f[(uint)pos.x & 7u]; }\n",
     "bus_f", SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, false, SpvImageFormatUnknown},
    {"live bus: Buffer<uint4> reads as a uniform texel buffer", "bus_buf_u.ps", "ps_5_0",
     "Buffer<uint4> bus_u : register(t2);\n"
     "float4 main(float4 pos : SV_Position) : SV_Target { return float4(bus_u[(uint)pos.x & 7u]); }\n",
     "bus_u", SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, false, SpvImageFormatUnknown},
    {"live bus: RWBuffer<uint> InterlockedAdd is a storage texel buffer of r32ui", "bus_cs_buf.cs", "cs_5_0",
     "[[vk::image_format(\"r32ui\")]] RWBuffer<uint> bus_c : register(u0);\n"
     "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
     "{ uint old; InterlockedAdd(bus_c[id.x & 7u], 1u, old); }\n",
     "bus_c", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatR32ui},
    {"live bus: RWBuffer<float4> write is a storage texel buffer of rgba32f", "bus_cs_buf_f.cs", "cs_5_0",
     "[[vk::image_format(\"rgba32f\")]] RWBuffer<float4> bus_o : register(u0);\n"
     "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_o[id.x] = float4(id.x, 0, 0, 1); }\n",
     "bus_o", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatRgba32f},
    {"live bus: RWBuffer<uint4> write is a storage texel buffer of rgba32ui", "bus_cs_buf_u.cs", "cs_5_0",
     "[[vk::image_format(\"rgba32ui\")]] RWBuffer<uint4> bus_a : register(u0);\n"
     "[numthreads(1, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_a[0] = uint4(1, 1, 1, 0); }\n",
     "bus_a", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatRgba32ui},
    {"live bus: UNANNOTATED RWBuffer<uint> InterlockedAdd is a storage texel buffer of r32ui (one component)",
     "bus_cs_buf_un.cs", "cs_5_0",
     "RWBuffer<uint> bus_c : register(u0);\n"
     "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
     "{ uint old; InterlockedAdd(bus_c[id.x & 7u], 1u, old); }\n",
     "bus_c", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatR32ui},
    {"live bus: UNANNOTATED globallycoherent RWBuffer<uint> InterlockedAdd is r32ui", "bus_cs_buf_gc.cs", "cs_5_0",
     "globallycoherent RWBuffer<uint> bus_c : register(u0);\n"
     "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
     "{ uint old; InterlockedAdd(bus_c[id.x & 7u], 1u, old); }\n",
     "bus_c", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatR32ui},
    {"live bus: UNANNOTATED RWBuffer<uint4> write is a storage texel buffer of rgba32ui", "bus_cs_buf_u4.cs", "cs_5_0",
     "RWBuffer<uint4> bus_a : register(u0);\n"
     "[numthreads(1, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_a[0] = uint4(1, 1, 1, 0); }\n",
     "bus_a", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatRgba32ui},
    {"live bus: UNANNOTATED RWBuffer<float4> write is a storage texel buffer of rgba32f", "bus_cs_buf_f4.cs", "cs_5_0",
     "RWBuffer<float4> bus_o : register(u0);\n"
     "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_o[id.x] = float4(id.x, 0, 0, 1); }\n",
     "bus_o", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, true, SpvImageFormatRgba32f},
    {"live bus: RWTexture2D<float4> write is a storage image of rgba8", "bus_cs_tex.cs", "cs_5_0",
     "[[vk::image_format(\"rgba8\")]] RWTexture2D<float4> bus_t : register(u0);\n"
     "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_t[id.xy] = float4(1, 0, 0, 1); }\n",
     "bus_t", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE, true, SpvImageFormatRgba8},
    {"live bus: RWTexture2D<float4> write beside a Buffer<float4> read is a storage image of rgba16f", "bus_cs_tex_buf.cs", "cs_5_0",
     "Buffer<float4> bus_in : register(t0);\n"
     "[[vk::image_format(\"rgba16f\")]] RWTexture2D<float4> bus_t : register(u1);\n"
     "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_t[id.xy] = bus_in[id.x & 3u]; }\n",
     "bus_t", SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE, true, SpvImageFormatRgba16f},
};

bool HasSeverity(const std::vector<Issue>& issues, Severity sev)
{
    for (const Issue& i : issues)
        if (i.sev == sev)
            return true;
    return false;
}

// S2.5: the bus mask shaders through the live DXC path, with the includes they need staged in a temp VFS.
void RunBusMaskLiveCases(Checker& c, DxcWorker& worker)
{
    std::error_code ec;
    const fs::path root = fs::temp_directory_path(ec) / ("r5v_selftest_busmask_" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(root, ec);
    struct File { const char* name; const char* text; };
    const File files[] = {
        {"bus_mask.ps", kBusMaskPs},
        {"bus_mask_blend.ps", kBusMaskBlendPs},
        {"bus_mask_cutout.ps", kBusMaskCutoutPs},
        {"bus_mask_particle.ps", kBusMaskParticlePs},
        {"bus_mask_particle_add.ps", kBusMaskParticleAddPs},
        {"bus_mask_particle_alpha_add.ps", kBusMaskParticleAlphaAddPs},
        {"bus_hidden_resolve.ps", kBusHiddenResolvePs},
        {"common.h", kStandInCommonH},
        {"common_defines.h", kStandInCommonDefinesH},
        {"particle.ps", kStandInParticlePs},
    };
    bool staged = true;
    for (const File& f : files)
        staged = WriteTextFile(root / "base" / "r3" / f.name, f.text) && staged;
    Vfs vfs;
    VfsStats st;
    std::string err;
    staged = staged && vfs.AddBase((root / "base").string(), st, err);
    c.expect(staged, "S2.5 live: staged the bus mask sources in a temp VFS" + (staged ? std::string() : ": " + err));
    if (!staged)
    {
        fs::remove_all(root, ec);
        return;
    }

    auto build = [&](const char* key, PsBuild& b, const char* what) {
        const bool ok = CompilePsFromVfs(worker, vfs, key, b);
        c.expect(ok, std::string("S2.5 live: ") + what + " compiles and reflects" + (ok ? "" : ": " + b.err));
        c.expect(ok && b.info.drops == 0 && !HasSeverity(b.info.issues, SEV_FAIL),
                 std::string("S2.5 live: ") + what + " reflects with no window drop or failure");
        return ok;
    };
    auto expectBinding = [&](const PsBuild& b, const char* name, SpvReflectDescriptorType type, uint32_t binding,
                             const char* what) {
        const ReflectedBinding* hit = FindBinding(b.bindings, name);
        c.expect(hit && hit->type == type && hit->binding == binding,
                 std::string("S2.5 live: ") + what + ": '" + name + "' reflects at binding " + std::to_string(binding) +
                     (hit ? " (got " + std::to_string(hit->binding) + ")" : " (missing)"));
    };
    // R5_VK_STAGE_PIXEL window bases, as r5_vk_binding.h states them: t0 = 512, s0 = 1280
    const uint32_t t0 = r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, R5_VK_STAGE_PIXEL);
    const uint32_t s0 = r5_vk_resource_binding_base(R5_VK_RESOURCE_SAMPLER, R5_VK_STAGE_PIXEL);

    // (a) the hidden depth resolve: no colour output, SV_Depth only. The pipeline layer keeps a zero-colour
    // pixel stage only when the module discards or carries BuiltIn FragDepth; this one is the latter.
    {
        PsBuild b;
        if (build("r3/bus_hidden_resolve.ps", b, "bus_hidden_resolve.ps (SV_Depth only)"))
        {
            c.expect(b.info.svTargets == 0 && b.info.outputs.empty(),
                     "S2.5 live: bus_hidden_resolve.ps writes no colour location");
            c.expect(b.depth.fragDepth, "S2.5 live: bus_hidden_resolve.ps carries BuiltIn FragDepth");
            c.expect(b.depth.kept(),
                     "S2.5 live: bus_hidden_resolve.ps' pixel stage is kept in a zero-colour scope (ModuleHasDiscard)");
            const ReflectedBinding* pos = FindBinding(b.bindings, "s_position");
            c.expect(pos && pos->type == SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                     "S2.5 live: bus_hidden_resolve.ps reflects s_position as a sampled image");
        }
    }

    // the plain colour mask: one SV_Target, nothing bound, and no depth-visible effect - which is why a mask
    // draw must never be routed into a zero-colour scope (the stage would be dropped)
    {
        PsBuild b;
        if (build("r3/bus_mask.ps", b, "bus_mask.ps"))
        {
            c.expect(b.info.svTargets == 1 && b.bindings.empty(),
                     "S2.5 live: bus_mask.ps writes SV_Target0 and binds nothing");
            c.expect(!b.depth.kept(),
                     "S2.5 live: bus_mask.ps has no discard / FragDepth, so a zero-colour scope omits its stage");
        }
    }

    // (c) explicit register(t0) / register(s0): the cutout and blend masks bind slot 0 whatever the source
    // pass's own slots are
    {
        static const struct { const char* key; const char* what; } kSlot0[] = {
            {"r3/bus_mask_cutout.ps", "bus_mask_cutout.ps"},
            {"r3/bus_mask_blend.ps", "bus_mask_blend.ps"},
        };
        for (const auto& k : kSlot0)
        {
            PsBuild b;
            if (!build(k.key, b, k.what))
                continue;
            expectBinding(b, "s_base", SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE, t0, k.what);
            expectBinding(b, "smp_base", SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER, s0, k.what);
            c.expect(b.bindings.size() == 2 && b.info.svTargets == 1 && b.depth.discards,
                     std::string("S2.5 live: ") + k.what + " binds exactly t0 + s0, writes SV_Target0 and discards");
        }
    }

    // (b) #define main bus_particle_main + #include "particle.ps": compiles, the entry stays `main`, the
    // included shader's bindings come through, one SV_Target
    {
        static const struct { const char* key; const char* what; } kParticle[] = {
            {"r3/bus_mask_particle.ps", "bus_mask_particle.ps"},
            {"r3/bus_mask_particle_add.ps", "bus_mask_particle_add.ps"},
            {"r3/bus_mask_particle_alpha_add.ps", "bus_mask_particle_alpha_add.ps (include chain + BUS_ADD_ALPHA)"},
        };
        for (const auto& k : kParticle)
        {
            PsBuild b;
            if (!build(k.key, b, k.what))
                continue;
            c.expect(b.info.svTargets == 1, std::string("S2.5 live: ") + k.what + " writes SV_Target0");
            expectBinding(b, "s_base", SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE, t0, k.what);
            expectBinding(b, "smp_base", SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER, s0, k.what);
            c.expect(b.depth.discards, std::string("S2.5 live: ") + k.what + " can discard (clip / threshold)");
        }
    }

    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Invariant Position (vkInterfaceFill r5_spirv_invariant_position)
// ---------------------------------------------------------------------------
// The words of a module with one entry point (`model`) and one BuiltIn Position variable of `storage`
// (1 = Input, 3 = Output), the layout DXC emits: capability, memory model, entry point, annotations,
// types, the variable, a one-block function. With `already`, the variable is decorated Invariant too.
std::vector<u32> BuildPositionModule(u32 model, u32 storage, bool already)
{
    std::vector<u32> w = {0x07230203u, 0x00010300u, 0u, 9u, 0u};
    auto push = [&w](std::initializer_list<u32> ops) { w.insert(w.end(), ops); };
    push({(2u << 16) | 17u, 1u});                              // OpCapability Shader
    push({(3u << 16) | 14u, 0u, 1u});                          // OpMemoryModel Logical GLSL450
    push({(6u << 16) | 15u, model, 4u, 0x6E69616Du, 0u, 6u}); // OpEntryPoint model %4 "main" %6
    push({(4u << 16) | 71u, 6u, 11u, 0u});                     // OpDecorate %6 BuiltIn Position
    if (already)
        push({(3u << 16) | 71u, 6u, 18u});                     // OpDecorate %6 Invariant
    push({(2u << 16) | 19u, 1u});                              // %1 = OpTypeVoid
    push({(3u << 16) | 33u, 2u, 1u});                          // %2 = OpTypeFunction %1
    push({(3u << 16) | 22u, 3u, 32u});                         // %3 = OpTypeFloat 32
    push({(4u << 16) | 23u, 5u, 3u, 4u});                      // %5 = OpTypeVector %3 4
    push({(4u << 16) | 32u, 7u, storage, 5u});                 // %7 = OpTypePointer storage %5
    push({(4u << 16) | 59u, 7u, 6u, storage});                 // %6 = OpVariable %7 storage
    push({(5u << 16) | 54u, 1u, 4u, 0u, 2u});                  // %4 = OpFunction %1 None %2
    push({(2u << 16) | 248u, 8u});                             // %8 = OpLabel
    push({(1u << 16) | 253u});                                 // OpReturn
    push({(1u << 16) | 56u});                                   // OpFunctionEnd
    return w;
}

// Every id in `words` that is BuiltIn Position / Invariant-decorated / an Output or Input variable, as the
// pass's own scan sees them but read independently (instruction by instruction, no early exit at OpFunction).
struct PositionFacts
{
    std::set<u32> position, invariant, outputs, inputs;
};

PositionFacts ReadPositionFacts(const u32* words, size_t count)
{
    PositionFacts f;
    for (size_t i = 5; i < count;)
    {
        const u32 op = words[i] & 0xFFFFu;
        const u32 n = words[i] >> 16;
        if (n == 0 || i + n > count)
            break;
        if (op == 71 && n >= 4 && words[i + 2] == 11 && words[i + 3] == 0)
            f.position.insert(words[i + 1]);
        else if (op == 71 && n >= 3 && words[i + 2] == 18)
            f.invariant.insert(words[i + 1]);
        else if (op == 59 && n >= 4 && words[i + 3] == 3)
            f.outputs.insert(words[i + 2]);
        else if (op == 59 && n >= 4 && words[i + 3] == 1)
            f.inputs.insert(words[i + 2]);
        i += n;
    }
    return f;
}

// Every Position Output carries Invariant and no Position Input does.
bool PositionOutputsInvariantOnly(const std::vector<uint8_t>& spv)
{
    if (spv.size() % 4 != 0)
        return false;
    const u32* w = reinterpret_cast<const u32*>(spv.data());
    const PositionFacts f = ReadPositionFacts(w, spv.size() / 4);
    size_t outs = 0;
    for (const u32 id : f.position)
    {
        if (f.outputs.count(id))
        {
            ++outs;
            if (!f.invariant.count(id))
                return false;
        }
        else if (f.invariant.count(id))
            return false;
    }
    return outs > 0;
}

void RunSpirvPassCases(Checker& c)
{
    constexpr u32 vertex = 0, hull = 1, domain = 2, geometry = 3, fragment = 4;
    constexpr u32 input = 1, output = 3;

    // Output Position in a vertex module: one OpDecorate %6 Invariant lands at the end of the annotation section
    // (before the first type), the bound is untouched and nothing else moves.
    const std::vector<u32> vs = BuildPositionModule(vertex, output, false);
    xr_vector<u32> out;
    const bool rewrote = r5_spirv_invariant_position(vs.data(), vs.size(), out);
    c.expect(rewrote && out.size() == vs.size() + 3, "invariant position: a vertex Position output gains one OpDecorate");
    if (rewrote && out.size() == vs.size() + 3)
    {
        const size_t at = 5 + 2 + 3 + 6 + 4; // header, capability, memory model, entry point, BuiltIn decoration
        c.expect(out[at] == ((3u << 16) | 71u) && out[at + 1] == 6u && out[at + 2] == 18u,
                 "invariant position: OpDecorate %6 Invariant sits right after the last annotation");
        c.expect(out[3] == vs[3] && std::equal(vs.begin(), vs.begin() + at, out.begin()) &&
                     std::equal(vs.begin() + at, vs.end(), out.begin() + at + 3),
                 "invariant position: id bound and every other word are unchanged");

        xr_vector<u32> again;
        c.expect(!r5_spirv_invariant_position(out.data(), out.size(), again) && again.empty(),
                 "invariant position: the pass is idempotent");
    }

    xr_vector<u32> sink;
    const std::vector<u32> already = BuildPositionModule(vertex, output, true);
    c.expect(!r5_spirv_invariant_position(already.data(), already.size(), sink),
             "invariant position: an already-Invariant variable is left alone");

    for (const u32 model : {domain, geometry})
    {
        const std::vector<u32> m = BuildPositionModule(model, output, false);
        xr_vector<u32> o;
        c.expect(r5_spirv_invariant_position(m.data(), m.size(), o),
                 model == domain ? "invariant position: a tessellation-evaluation module is decorated"
                                 : "invariant position: a geometry module is decorated");
    }
    for (const u32 model : {hull, fragment})
    {
        const std::vector<u32> m = BuildPositionModule(model, output, false);
        xr_vector<u32> o;
        c.expect(!r5_spirv_invariant_position(m.data(), m.size(), o),
                 model == hull ? "invariant position: a hull module is not touched"
                               : "invariant position: a fragment module is not touched");
    }

    const std::vector<u32> gsInput = BuildPositionModule(geometry, input, false);
    c.expect(!r5_spirv_invariant_position(gsInput.data(), gsInput.size(), sink),
             "invariant position: a Position Input (geometry input array) is never decorated");

    c.expect(!r5_spirv_invariant_position(vs.data(), 13, sink),
             "invariant position: a stream that ends inside an instruction is refused");
    std::vector<u32> badMagic = vs;
    badMagic[0] = 0;
    c.expect(!r5_spirv_invariant_position(badMagic.data(), badMagic.size(), sink) &&
                 !r5_spirv_invariant_position(nullptr, 0, sink) && sink.empty(),
             "invariant position: bad magic / null input is refused and out stays untouched");
}

void RunLiveCases(Checker& c, const DxcShared* dxc)
{
    DxcWorker worker;
    std::string err;
    if (!worker.Init(dxc, err))
    {
        c.expect(false, "live: DXC worker: " + err);
        return;
    }
    Vfs vfs; // no includes needed

    for (const LiveCase& l : kLiveCases)
    {
        StageInfo info;
        const bool ok = BuildStage(worker, vfs, l.shader, l.source, l.target, info, err);
        c.expect(ok, std::string(l.name) + (ok ? "" : ": " + err));
    }

    // B2b / B4a: texel buffers and UAV outputs compile through the live DXC path, reflect with the
    // validator without a window drop, and carry the descriptor type and storage format the engine decodes
    for (const BusBindingCase& b : kBusBindingCases)
    {
        StageInfo info;
        const bool built = BuildStage(worker, vfs, b.shader, b.source, b.target, info, err);
        c.expect(built && info.drops == 0 && !HasSeverity(info.issues, SEV_FAIL),
                 std::string(b.name) + (built ? ": reflection reports a drop or failure" : ": " + err));
        std::vector<ReflectedBinding> found;
        const bool reflected = ReflectedBindings(worker, vfs, b.shader, b.source, b.target, found, err);
        const ReflectedBinding* hit = nullptr;
        for (const ReflectedBinding& r : found)
            if (r.name == b.binding)
                hit = &r;
        c.expect(reflected && hit && hit->type == b.type,
                 std::string(b.name) + ": '" + b.binding + "' reflects with the wrong descriptor type or not at all");
        if (b.checkFormat)
            c.expect(hit && hit->format == b.format,
                     std::string(b.name) + ": '" + b.binding + "' reflects with another storage image format");
    }

    // An unannotated RWTexture2D<float4> is declared Unknown (the engine's compile flag) and needs the device's
    // read/write-without-format features; DXC older than 1.9 refuses it instead, which is the engine's refusal too.
    if (DxcAcceptsUnknownImageFormat(dxc))
    {
        std::vector<ReflectedBinding> found;
        const bool ok = ReflectedBindings(worker, vfs, "bus_cs_tex_unformatted.cs",
            "RWTexture2D<float4> bus_t : register(u0);\n"
            "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { bus_t[id.xy] = float4(1, 0, 0, 1); }\n",
            "cs_5_0", found, err);
        const bool unknown = ok && found.size() == 1 && found[0].type == SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
            found[0].format == SpvImageFormatUnknown;
        c.expect(unknown, std::string("live bus: unannotated RWTexture2D<float4> is a storage image of Unknown format") +
                              (ok ? "" : ": " + err));
    }

    // R5: the stripped caster compiles and writes no colour attachment
    {
        StageInfo info;
        const bool ok = BuildStage(worker, vfs, "r3/shadow_direct_base_aref.ps",
            "struct p_shadow_direct_aref { float2 tc0 : TEXCOORD1; };\n"
            "Texture2D s_base; SamplerState smp_base;\n"
            "float4 main(p_shadow_direct_aref I): SV_Target\n"
            "{\n"
            "    float4 C = s_base.Sample(smp_base, I.tc0);\n"
            "    clip(C.w - 0.5);\n"
            "    return C;\n"
            "}\n",
            "ps_5_0", info, err);
        c.expect(ok, std::string("live R5: depth-only caster compiles") + (ok ? "" : ": " + err));
        c.expect(ok && info.svTargets == 0, "live R5: the stripped caster has no SV_Target output");
    }

    // binding windows: t/s/u classes, a StructuredBuffer (t) next to an RWStructuredBuffer (u), b window
    static const char kWindows[] =
        "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
        "StructuredBuffer<float4> sb : register(t3);\n"
        "RWStructuredBuffer<float4> ub : register(u1);\n"
        "cbuffer cb : register(b2) { float4 k; }\n";
    {
        StageInfo info;
        const bool ok = BuildStage(worker, vfs, "windows.ps",
            (std::string(kWindows) +
             "float4 main(float4 pos : SV_Position) : SV_Target { ub[0] = sb[0]; return t0.Sample(s0, pos.xy) * k; }\n").c_str(),
            "ps_5_0", info, err);
        c.expect(ok, std::string("live: window test shader compiles") + (ok ? "" : ": " + err));
        c.expect(ok && info.drops == 0 && !HasSeverity(info.issues, SEV_FAIL),
                 "live: bindings in their stage windows report no drops");
        c.expect(ok && info.set0Descriptors == 5, "live: set-0 descriptor count (cb, t0, sb, s0, ub)");
    }
    {
        StageInfo info;
        const bool ok = BuildStage(worker, vfs, "window_drop.ps",
            (std::string(kWindows) + "cbuffer big : register(b20) { float4 kk; }\n"
             "float4 main(float4 pos : SV_Position) : SV_Target { ub[0] = sb[0]; return t0.Sample(s0, pos.xy) * k + kk; }\n").c_str(),
            "ps_5_0", info, err);
        c.expect(ok, std::string("live: out-of-window shader compiles") + (ok ? "" : ": " + err));
        c.expect(ok && info.drops == 1 && HasSeverity(info.issues, SEV_FAIL),
                 "live: a uniform block outside the b window is a reflection drop (register b20)");
    }
    {
        StageInfo info;
        const bool ok = BuildStage(worker, vfs, "mrt.ps",
            "struct O { float4 a : SV_Target0; float4 e : SV_Target4; };\n"
            "O main(float4 pos : SV_Position, float2 tc : TEXCOORD0) { O o; o.a = float4(tc,0,1); o.e = pos; return o; }\n",
            "ps_5_0", info, err);
        c.expect(ok, std::string("live: MRT shader compiles") + (ok ? "" : ": " + err));
        c.expect(ok && info.svTargets == 5 && HasSeverity(info.issues, SEV_WARN),
                 "live: SV_Target4 is flagged (slot >= 4)");
    }

    // The engine's sampler probe (r5_pp_prog_samplers) depends on this: DXC
    // keeps only SAMPLED samplers, so a body that fetches by texel declares
    // none however many the shared headers declare, and must not be failed
    // for lacking one.
    {
        static const char kDecls[] = "Texture2D img; sampler smp_nofilter; sampler smp_linear;\n";
        std::vector<std::string> fetched, sampled;
        const bool okFetch = ReflectedSamplers(worker, vfs, "texel_fetch.ps",
            (std::string(kDecls) +
             "float4 main(float4 pos : SV_Position) : SV_Target { return img[int2(pos.xy)]; }\n").c_str(),
            fetched, err);
        const bool okSample = ReflectedSamplers(worker, vfs, "sampled.ps",
            (std::string(kDecls) +
             "float4 main(float4 pos : SV_Position) : SV_Target { return img.SampleLevel(smp_nofilter, pos.xy, 0); }\n").c_str(),
            sampled, err);
        c.expect(okFetch && okSample, std::string("live: sampler-reflection shaders compile") + (okFetch && okSample ? "" : ": " + err));
        c.expect(okFetch && fetched.empty(), "live: a texel-fetch-only body reflects no sampler");
        c.expect(okSample && sampled.size() == 1 && sampled[0] == "smp_nofilter",
                 "live: only the sampled sampler reflects, the unused smp_linear is dropped");
    }

    // cross-stage: the VUID-08743 shape
    StageInfo psTc, vsNone, vsTc;
    const bool okPs = BuildStage(worker, vfs, "cross.ps",
        "float4 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target { return float4(tc, 0, 1); }\n",
        "ps_5_0", psTc, err);
    const bool okVs0 = BuildStage(worker, vfs, "cross0.vs",
        "float4 main(float4 p : POSITION) : SV_Position { return p; }\n", "vs_5_0", vsNone, err);
    const bool okVs1 = BuildStage(worker, vfs, "cross1.vs",
        "struct VO { float2 tc : TEXCOORD0; float4 pos : SV_Position; };\n"
        "VO main(float4 p : POSITION) { VO o; o.tc = p.xy; o.pos = p; return o; }\n",
        "vs_5_0", vsTc, err);
    c.expect(okPs && okVs0 && okVs1, "live: cross-stage shaders compile");
    if (okPs && okVs0 && okVs1)
    {
        std::vector<Issue> issues;
        CrossStageCheck(vsNone, psTc, issues);
        c.expect(HasSeverity(issues, SEV_FAIL) && issues[0].text.find("08743") != std::string::npos,
                 "cross-stage: a PS input with no VS output is VUID-08743");
        issues.clear();
        CrossStageCheck(vsTc, psTc, issues);
        c.expect(!HasSeverity(issues, SEV_FAIL) && !HasSeverity(issues, SEV_WARN),
                 "cross-stage: matching TEXCOORD0 passes clean");
    }

    // interface zero-fill (vkInterfaceFill): the models_selflight -> accum_emissive shape. D3D11 reads a PS input
    // with no VS output as 0; the engine rewrites such an input into a zero-initialised Private variable.
    {
        const DefineList none;
        std::vector<uint8_t> psSpv, vsNoneSpv, vsTcSpv;
        std::string e1, e2, e3;
        const bool okPs2 = worker.Compile(vfs, "fill.ps",
            "float4 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target { return float4(tc, 0, 1); }\n",
            "ps_5_0", none, 1, psSpv, e1) == DxcWorker::COMPILED;
        const bool okVs2 = worker.Compile(vfs, "fill0.vs",
            "float4 main(float4 p : POSITION) : SV_Position { return p; }\n", "vs_5_0", none, 1, vsNoneSpv, e2) ==
            DxcWorker::COMPILED;
        const bool okVs3 = worker.Compile(vfs, "fill1.vs",
            "struct VO { float2 tc : TEXCOORD0; float4 pos : SV_Position; };\n"
            "VO main(float4 p : POSITION) { VO o; o.tc = p.xy; o.pos = p; return o; }\n",
            "vs_5_0", none, 1, vsTcSpv, e3) == DxcWorker::COMPILED;
        c.expect(okPs2 && okVs2 && okVs3, "live: zero-fill shaders compile");
        if (okPs2 && okVs2 && okVs3)
        {
            const u32* ps = reinterpret_cast<const u32*>(psSpv.data());
            const size_t psN = psSpv.size() / 4;
            const u32 vsNoneOut = r5_spirv_vertex_output_locations(reinterpret_cast<const u32*>(vsNoneSpv.data()),
                                                                   vsNoneSpv.size() / 4);
            const u32 vsTcOut = r5_spirv_vertex_output_locations(reinterpret_cast<const u32*>(vsTcSpv.data()),
                                                                 vsTcSpv.size() / 4);
            const u32 cand = r5_spirv_fragment_fill_candidates(ps, psN);
            c.expect(vsNoneOut == 0 && vsTcOut == 1 && cand == 1,
                     "zero-fill: SV_Position-only VS writes no location, TEXCOORD0 VS writes 1, PS reads location 0");

            xr_vector<u32> patched;
            c.expect(r5_spirv_zero_fill_inputs(ps, psN, cand & ~vsNoneOut, patched),
                     "zero-fill: the unmatched TEXCOORD0 input is rewritten");
            xr_vector<u32> untouched;
            c.expect((cand & ~vsTcOut) == 0 && !r5_spirv_zero_fill_inputs(ps, psN, cand & ~vsTcOut, untouched),
                     "zero-fill: a matched interface needs no rewrite");

            std::vector<uint8_t> bytes(patched.size() * sizeof(u32));
            memcpy(bytes.data(), patched.data(), bytes.size());
            StageInfo patchedPs, vsInfo;
            std::string err2;
            const bool reflected = !bytes.empty() && ReflectSpirv(bytes, R5_VK_STAGE_PIXEL, patchedPs, err2) &&
                ReflectSpirv(vsNoneSpv, R5_VK_STAGE_VERTEX, vsInfo, err2);
            c.expect(reflected, std::string("zero-fill: the rewritten module parses") + (reflected ? "" : ": " + err2));
            if (reflected)
            {
                std::vector<Issue> issues;
                CrossStageCheck(vsInfo, patchedPs, issues);
                c.expect(patchedPs.inputs.empty() && !HasSeverity(issues, SEV_FAIL),
                         "zero-fill: the rewritten PS has no input left for the VS to miss (no 08743)");
            }
        }
    }

    // zero-fill must leave an interpolated input alone: EvaluateAttributeCentroid/Snapped compile to OpExtInst
    // InterpolateAt*, whose interpolant has to stay an Input variable (VUID-StandaloneSpirv-OpExtInst-04672); a Private
    // rewrite would make the module invalid. The plainly loaded TEXCOORD1 next to it is still rewritten.
    {
        const DefineList none;
        std::vector<uint8_t> evSpv, vsNoneSpv;
        std::string e1, e2;
        const bool okEv = worker.Compile(vfs, "fill_eval.ps",
            "struct P { float4 a : TEXCOORD0; float4 b : TEXCOORD1; float4 c : TEXCOORD2; };\n"
            "float4 main(P I) : SV_Target { return EvaluateAttributeCentroid(I.a) + I.b + "
            "EvaluateAttributeSnapped(I.c, int2(1, 1)); }\n",
            "ps_5_0", none, 1, evSpv, e1) == DxcWorker::COMPILED;
        const bool okVs = worker.Compile(vfs, "fill_eval.vs",
            "float4 main(float4 p : POSITION) : SV_Position { return p; }\n", "vs_5_0", none, 1, vsNoneSpv, e2) ==
            DxcWorker::COMPILED;
        c.expect(okEv && okVs, std::string("live: interpolant zero-fill shaders compile") + (okEv && okVs ? "" : ": " + e1));
        if (okEv && okVs)
        {
            const u32* ps = reinterpret_cast<const u32*>(evSpv.data());
            const size_t psN = evSpv.size() / 4;
            const u32 cand = r5_spirv_fragment_fill_candidates(ps, psN);
            c.expect(cand == 2, "zero-fill: InterpolateAt* inputs (locations 0, 2) are not candidates, the loaded one is");

            xr_vector<u32> patched;
            const bool rewrote = r5_spirv_zero_fill_inputs(ps, psN, cand, patched);
            c.expect(rewrote, "zero-fill: the loaded input beside the interpolants is rewritten");
            if (rewrote)
            {
                std::vector<uint8_t> bytes(patched.size() * sizeof(u32));
                memcpy(bytes.data(), patched.data(), bytes.size());
                StageInfo info;
                std::string err3;
                const bool reflected = ReflectSpirv(bytes, R5_VK_STAGE_PIXEL, info, err3);
                bool keptInputs = reflected && info.inputs.size() == 2;
                for (const IoVar& in : info.inputs)
                    keptInputs = keptInputs && (in.location == 0 || in.location == 2);
                c.expect(keptInputs, "zero-fill: the interpolants stay Input variables, the loaded one is gone");
            }
        }
    }

    // Invariant Position through the real compiler path: DxcWorker::Compile applies r5_spirv_invariant_position
    // to what DXC returns, exactly as CShaderCompilerVK does, so every compiled vertex / domain / geometry module
    // must come back with its Position output decorated and its Position input (geometry) untouched.
    {
        struct PositionCase
        {
            const char* name;
            const char* shader;
            const char* target;
            const char* source;
        };
        static const PositionCase kPositionCases[] = {
            {"vertex", "inv.vs", "vs_5_0", "float4 main(float4 p : POSITION) : SV_Position { return p; }\n"},
            {"domain", "inv.ds", "ds_5_0",
             "struct PCF { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };\n"
             "struct CP { float4 pos : POSITION; };\n"
             "[domain(\"tri\")]\n"
             "float4 main(PCF pcf, float3 bary : SV_DomainLocation, const OutputPatch<CP, 3> patch) : SV_Position\n"
             "{ return patch[0].pos * bary.x + patch[1].pos * bary.y + patch[2].pos * bary.z; }\n"},
            {"geometry", "inv.gs", "gs_5_0",
             "struct GSV { float4 pos : SV_Position; };\n"
             "[maxvertexcount(3)]\n"
             "void main(triangle float4 ip[3] : SV_Position, inout TriangleStream<GSV> os)\n"
             "{ for (int i = 0; i < 3; ++i) { GSV o; o.pos = ip[i]; os.Append(o); } }\n"},
        };
        const DefineList none;
        for (const PositionCase& pc : kPositionCases)
        {
            std::vector<uint8_t> spv;
            std::string e;
            const bool ok = worker.Compile(vfs, pc.shader, pc.source, pc.target, none, 1, spv, e) == DxcWorker::COMPILED;
            c.expect(ok, std::string("live: invariant position ") + pc.name + " shader compiles" + (ok ? "" : ": " + e));
            if (!ok)
                continue;
            c.expect(PositionOutputsInvariantOnly(spv),
                     std::string("invariant position: compiled ") + pc.name + " module has an Invariant Position output");
            xr_vector<u32> again;
            c.expect(!r5_spirv_invariant_position(reinterpret_cast<const u32*>(spv.data()), spv.size() / 4, again),
                     std::string("invariant position: compiled ") + pc.name + " module needs no second pass");
        }

        // A pixel shader reads SV_Position as FragCoord (an Input): the pass never touches a fragment module.
        std::vector<uint8_t> psSpv;
        std::string e;
        const bool okPs = worker.Compile(vfs, "inv.ps", "float4 main(float4 p : SV_Position) : SV_Target { return p; }\n",
                                         "ps_5_0", none, 1, psSpv, e) == DxcWorker::COMPILED;
        xr_vector<u32> psOut;
        c.expect(okPs && !r5_spirv_invariant_position(reinterpret_cast<const u32*>(psSpv.data()), psSpv.size() / 4, psOut),
                 "invariant position: a compiled pixel shader is not decorated");
    }

    RunBusMaskLiveCases(c, worker);
}

} // namespace

int RunSelfTest(const DxcShared* dxc)
{
    SetQuietLog(true); // rule 5's impure-return report is provoked on purpose
    Checker c;

    printf("r5_shader_validator --selftest\n");
    RunShimCases(c);
    printf("  shim rules:   %d checks, %d failed\n", c.checks, c.failed);

    const int shimChecks = c.checks;
    const int shimFailed = c.failed;
    RunVfsCases(c);
    printf("  vfs/scripts:  %d checks, %d failed\n", c.checks - shimChecks, c.failed - shimFailed);

    const int hdrChecks = c.checks;
    const int hdrFailed = c.failed;
    RunHdr10Cases(c);
    printf("  hdr10 shots:  %d checks, %d failed\n", c.checks - hdrChecks, c.failed - hdrFailed);

    const int spvChecks = c.checks;
    const int spvFailed = c.failed;
    RunSpirvPassCases(c);
    printf("  spirv passes: %d checks, %d failed\n", c.checks - spvChecks, c.failed - spvFailed);

    const int liveChecks = c.checks;
    const int liveFailed = c.failed;
    if (dxc)
    {
        RunLiveCases(c, dxc);
        printf("  live DXC:     %d checks, %d failed (%s)\n", c.checks - liveChecks, c.failed - liveFailed,
               DxcPath(dxc).c_str());
    }
    else
        printf("  live DXC:     skipped (dxcompiler.dll not found)\n");

    printf("selftest: %d checks, %d failed - %s\n", c.checks, c.failed, c.failed == 0 ? "PASS" : "FAIL");
    SetQuietLog(false);
    return c.failed;
}

// ---------------------------------------------------------------------------
// --bus-mask-compat: does each bus_mask*.ps fit the descriptor layout of the pass it would replace?
//
// R5 builds a draw's descriptor layout from the constant table bound with the pixel shader (the source pass's
// table), and D3D11-style "swap only the pixel shader" (Option A in the S2.5 design) is valid only when
// the mask shader's texture / sampler bindings are a subset of that table at the SAME binding numbers. This
// compiles every bus_mask*.ps and every other r3 pixel shader of the VFS and reports, per mask shader, how
// many corpus shaders it is a subset of. The "relevant" column narrows the corpus to the shaders the mask
// is meant to replace (cutout: *_aref, particle masks: *particle*, others: everything). A report: it exits
// 0 whatever the counts say, and 1 only when a bus_mask*.ps itself fails to compile.
// ---------------------------------------------------------------------------
namespace
{
typedef std::set<uint32_t> BindSet; // (class << 16) | slot; class 0 = t, 1 = s, 3 = outside every window

BindSet SlotsOf(const std::vector<ReflectedBinding>& bindings)
{
    BindSet s;
    for (const ReflectedBinding& b : bindings)
    {
        int cls = -1;
        switch (b.type)
        {
        case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER:
            cls = 1;
            break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            cls = 0;
            break;
        default:
            break;
        }
        if (cls < 0)
            continue;
        const uint32_t base = r5_vk_resource_binding_base(cls == 0 ? R5_VK_RESOURCE_TEXTURE : R5_VK_RESOURCE_SAMPLER,
                                                          R5_VK_STAGE_PIXEL);
        if (b.binding >= base && b.binding < base + R5_VK_RESOURCE_SLOT_COUNT)
            s.insert((uint32_t(cls) << 16) | (b.binding - base));
        else
            s.insert((3u << 16) | b.binding);
    }
    return s;
}

std::string SlotsText(const BindSet& s)
{
    if (s.empty())
        return "nothing";
    std::string t;
    for (uint32_t v : s)
    {
        const uint32_t cls = v >> 16;
        t += (t.empty() ? "" : " ");
        t += cls == 0 ? "t" : cls == 1 ? "s" : "?";
        t += std::to_string(v & 0xFFFFu);
    }
    return t;
}

struct CompatJob
{
    std::string key;
    bool mask = false;
    bool compiled = false;
    bool blank = false;
    std::string error;
    BindSet slots;
};
} // namespace

int RunBusMaskCompat(const DxcShared* dxc, const Vfs& vfs, const DefineList& defines, int threads, int optLevel,
                     const std::string& corpusFilter, bool verbose)
{
    static const char* const psExt[] = {".ps"};
    std::vector<CompatJob> jobs;
    size_t maskCount = 0;
    for (const std::string& key : vfs.KeysWithExt(psExt, 1))
    {
        if (key.compare(0, 3, "r3/") != 0)
            continue;
        CompatJob j;
        j.key = key;
        if (key.compare(0, 11, "r3/bus_mask") == 0)
        {
            j.mask = true;
            ++maskCount;
        }
        else if (key.compare(0, 7, "r3/bus_") == 0 || key.find("_msaa") != std::string::npos ||
                 (!corpusFilter.empty() && key.find(corpusFilter) == std::string::npos))
            continue; // the bus helpers are not a pass to replace; R5 pins MSAA off
        jobs.push_back(std::move(j));
    }
    if (!maskCount)
    {
        fprintf(stderr, "error: no r3/bus_mask*.ps in the VFS - pass the gamedata directory that holds them\n");
        return 2;
    }
    if (jobs.size() == maskCount)
    {
        fprintf(stderr, "error: no corpus pixel shaders to compare against - add --base <unpacked shaders.db0 tree>\n");
        return 2;
    }

    std::atomic<size_t> next(0);
    std::atomic<bool> initFailed(false);
    std::string initError;
    std::mutex errMutex;
    int n = threads > 0 ? threads : int(std::thread::hardware_concurrency());
    n = std::max(1, std::min(n, 64));
    n = int(std::min<size_t>(size_t(n), jobs.size()));
    auto work = [&]() {
        DxcWorker worker;
        std::string werr;
        if (!worker.Init(dxc, werr))
        {
            std::lock_guard<std::mutex> lock(errMutex);
            initError = werr;
            initFailed = true;
            return;
        }
        std::vector<uint8_t> spirv;
        for (;;)
        {
            const size_t i = next.fetch_add(1);
            if (i >= jobs.size())
                break;
            CompatJob& j = jobs[i];
            std::string source;
            if (!vfs.Read(j.key, source))
            {
                j.error = "unreadable";
                continue;
            }
            spirv.clear();
            const DxcWorker::Result r = worker.Compile(vfs, j.key, source, "ps_5_0", defines, optLevel, spirv, j.error);
            if (r == DxcWorker::BLANK)
            {
                j.blank = true;
                continue;
            }
            if (r != DxcWorker::COMPILED)
                continue;
            std::vector<ReflectedBinding> bindings;
            if (!ReflectBindingsOfSpirv(spirv, bindings, j.error))
                continue;
            j.compiled = true;
            j.slots = SlotsOf(bindings);
        }
    };
    std::vector<std::thread> pool;
    for (int i = 0; i < n; ++i)
        pool.emplace_back(work);
    for (std::thread& t : pool)
        t.join();
    if (initFailed)
    {
        fprintf(stderr, "error: %s\n", initError.c_str());
        return 2;
    }

    size_t corpusOk = 0, corpusFailed = 0;
    for (const CompatJob& j : jobs)
        if (!j.mask)
        {
            if (j.compiled)
                ++corpusOk;
            else if (!j.blank)
                ++corpusFailed;
        }

    printf("bus-mask-compat: %zu mask shader(s) against %zu corpus pixel shader(s) (%zu failed to compile and are skipped)\n",
           maskCount, corpusOk, corpusFailed);
    printf("  a mask shader is Option-A safe (pixel-shader swap) for a pass when its texture/sampler slots are a subset of "
           "that pass's pixel shader's\n\n");

    int maskFailures = 0;
    size_t unsafeMasks = 0;
    for (const CompatJob& m : jobs)
    {
        if (!m.mask)
            continue;
        const std::string shortName = m.key.substr(3);
        if (!m.compiled)
        {
            printf("FAIL %-34s does not compile%s\n%s", shortName.c_str(), m.blank ? " (blank source)" : "",
                   m.error.empty() ? "" : ("      " + m.error.substr(0, m.error.find('\n')) + "\n").c_str());
            ++maskFailures;
            continue;
        }
        const char* relevant = m.key.find("cutout") != std::string::npos ? "_aref"
                               : m.key.find("particle") != std::string::npos ? "particle" : "";
        size_t allSubset = 0, allTotal = 0, relSubset = 0, relTotal = 0;
        std::vector<const CompatJob*> relBad;
        for (const CompatJob& p : jobs)
        {
            if (p.mask || !p.compiled)
                continue;
            const bool subset = std::includes(p.slots.begin(), p.slots.end(), m.slots.begin(), m.slots.end());
            ++allTotal;
            allSubset += subset;
            if (!*relevant || p.key.find(relevant) != std::string::npos)
            {
                ++relTotal;
                relSubset += subset;
                if (!subset)
                    relBad.push_back(&p);
            }
        }
        const bool safe = relTotal > 0 && relSubset == relTotal;
        if (!safe)
            ++unsafeMasks;
        printf("%s %-34s needs %-12s subset of %zu/%zu corpus; relevant (%s) %zu/%zu%s\n", safe ? "ok  " : "WARN",
               shortName.c_str(), SlotsText(m.slots).c_str(), allSubset, allTotal, *relevant ? relevant : "all",
               relSubset, relTotal, relTotal == 0 ? "  (no relevant shader in the corpus)" : "");
        const size_t show = verbose ? relBad.size() : std::min<size_t>(relBad.size(), 5);
        for (size_t i = 0; i < show; ++i)
            printf("       not a subset of %-40s which binds %s\n", relBad[i]->key.substr(3).c_str(),
                   SlotsText(relBad[i]->slots).c_str());
        if (show < relBad.size())
            printf("       ... %zu more (-v lists all)\n", relBad.size() - show);
    }

    printf("\nbus-mask-compat summary: %zu mask shader(s), %d compile failure(s), %zu with relevant passes it does not fit "
           "(those need the merged (src_vs, mask_ps) constant table, Option B-light)\n",
           maskCount, maskFailures, unsafeMasks);
    return maskFailures ? 1 : 0;
}

} // namespace r5v
