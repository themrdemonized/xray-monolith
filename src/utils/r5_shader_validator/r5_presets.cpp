// r5_presets.cpp : define sets the validator compiles under.
//
// Mirrors r5_build_shader_defines (src/Layers/xrRenderPC_R5/r5_stubs.cpp) for the
// default R5 boot: the same names, the same values, the same always-on set.
// What that function reads from console variables is pinned here per preset;
// the SSFX_* quality values are the ones it clamps (SSR 0..5, water 0..4,
// water parallax 0..3, IL 0..64, AO 2..8, POM 0..1, SSS dir 1..24, omni 1..12).
//
// Not auto-synced: if r5_build_shader_defines gains a define, add it to
// EngineBase() or pass it with --define NAME=VALUE.

#include "r5_validator.h"

namespace r5v
{

static void Put(DefineList& d, const char* name, const char* value)
{
    for (Define& x : d)
    {
        if (x.name == name)
        {
            x.value = value;
            return;
        }
    }
    Define def;
    def.name = name;
    def.value = value;
    d.push_back(def);
}

// The part of r5_build_shader_defines that does not depend on the console:
// SMAP/FP16/HW smap flags, branching, VTF, SM_5, the advanced post-process
// block at its defaults, SKIN_NONE (the skinning mode is -1 at boot).
static DefineList EngineBase()
{
    DefineList d;
    Put(d, "SMAP_size", "2048");
    Put(d, "FP16_FILTER", "1");
    Put(d, "FP16_BLEND", "1");
    Put(d, "USE_HWSMAP", "1");
    Put(d, "USE_HWSMAP_PCF", "1");
    Put(d, "USE_BRANCHING", "1");
    Put(d, "USE_VTF", "1");
    Put(d, "USE_MBLUR", "1");
    Put(d, "SKIN_NONE", "1");
    Put(d, "USE_SOFT_WATER", "1");
    Put(d, "USE_SOFT_PARTICLES", "1");
    Put(d, "USE_DOF", "1");
    Put(d, "SUN_SHAFTS_QUALITY", "2");
    Put(d, "SSAO_QUALITY", "3");
    Put(d, "SUN_QUALITY", "2");
    Put(d, "ALLOW_STEEPPARALLAX", "1");
    Put(d, "USE_REFLECTIONS", "1");
    Put(d, "SMAA_QUALITY", "3");
    Put(d, "INT_RENDER_NVIDIA", "1");
    Put(d, "SM_5", "1");
    Put(d, "SSFX_MODEXE", "1");
    // The validator does not link xrEngine: keep equal to ShaderBus::version().
    Put(d, "SHADER_BUS", "8");
    // r5_build_shader_defines adds it while r__vk_skin_bone_ubo is on, and that
    // latch defaults to 1 (xrRender_console.cpp). It selects the bone-block UBO
    // path in vkShaderShim.cpp, so the default boot never compiles without it.
    Put(d, "R5_SKIN_BONE_UBO", "1");
    // r5_build_shader_defines adds it unconditionally, as R4 does.
    Put(d, "USE_DX11", "1");
    // r5_build_shader_defines adds it on a device with VK_KHR_fragment_shading_rate.
    Put(d, "R5_SHADING_RATE", "1");
    return d;
}

static void SsfxLow(DefineList& d)
{
    Put(d, "SSFX_SSR_QUALITY", "0");
    Put(d, "SSFX_WATER_QUALITY", "0");
    Put(d, "SSFX_WATER_PARALLAX", "0");
    Put(d, "SSFX_IL_QUALITY", "0");
    Put(d, "SSFX_AO_QUALITY", "2");
    Put(d, "SSFX_POM_REFINE", "0");
    Put(d, "SSFX_TERRA_POM_REFINE", "0");
    Put(d, "SSFX_SSS_DIR_QUALITY", "1");
    Put(d, "SSFX_SSS_OMNI_QUALITY", "1");
}

static void SsfxMid(DefineList& d)
{
    Put(d, "SSFX_RAIN_QUALITY", "3");
    Put(d, "SSFX_INT_GRASS", "1");
    Put(d, "SSFX_SSR_QUALITY", "3");
    Put(d, "SSFX_WATER_QUALITY", "2");
    Put(d, "SSFX_WATER_PARALLAX", "2");
    Put(d, "SSFX_IL_QUALITY", "16");
    Put(d, "SSFX_AO_QUALITY", "4");
    Put(d, "SSFX_POM_REFINE", "1");
    Put(d, "SSFX_TERRA_POM_REFINE", "1");
    Put(d, "SSFX_SSS_DIR_QUALITY", "12");
    Put(d, "SSFX_SSS_OMNI_QUALITY", "6");
}

static void SsfxMax(DefineList& d)
{
    Put(d, "SSFX_RAIN_QUALITY", "3");
    Put(d, "SSFX_INT_GRASS", "1");
    Put(d, "SSFX_SSR_QUALITY", "5");
    Put(d, "SSFX_WATER_QUALITY", "4");
    Put(d, "SSFX_WATER_PARALLAX", "3");
    Put(d, "SSFX_IL_QUALITY", "64");
    Put(d, "SSFX_AO_QUALITY", "8");
    Put(d, "SSFX_POM_REFINE", "1");
    Put(d, "SSFX_TERRA_POM_REFINE", "1");
    Put(d, "SSFX_SSS_DIR_QUALITY", "24");
    Put(d, "SSFX_SSS_OMNI_QUALITY", "12");
}

bool BuildPresets(const std::string& selector, std::vector<Preset>& out, std::string& err)
{
    out.clear();

    Preset vanilla;
    vanilla.name = "vanilla";
    vanilla.defines = EngineBase();
    SsfxLow(vanilla.defines);

    Preset sss23;
    sss23.name = "gamma-sss23";
    sss23.defines = EngineBase();
    SsfxMid(sss23.defines);

    Preset bloom;
    bloom.name = "gamma-bloom";
    bloom.defines = sss23.defines;
    Put(bloom.defines, "SSFX_BLOOM", "1");

    Preset sss24;
    sss24.name = "sss24";
    sss24.defines = EngineBase();
    SsfxMax(sss24.defines);
    Put(sss24.defines, "SSFX_BLOOM", "1");

    // One preset per shadow-map bucket. The engine compiles the shadow-sampling
    // elements once per SMAP_size rung (r5_rendertarget.cpp, s_smap_bucket_sizes),
    // so every rung is its own compile target: the 2048 default above never
    // reaches the 768, 1280 or 1536 bodies. The rungs are the ones the bucket
    // cache allocates, and each is emitted with plain decimal (never %04d).
    static const uint32_t smapBuckets[] = {768, 1024, 1280, 1536};
    auto smapPreset = [](uint32_t size)
    {
        Preset p;
        p.name = "smap-" + std::to_string(size);
        p.defines = EngineBase();
        SsfxLow(p.defines);
        const std::string value = std::to_string(size);
        Put(p.defines, "SMAP_size", value.c_str());
        return p;
    };

    if (selector == "vanilla")
        out.push_back(vanilla);
    else if (selector == "gamma-sss23")
        out.push_back(sss23);
    else if (selector == "gamma-bloom")
        out.push_back(bloom);
    else if (selector == "sss24")
        out.push_back(sss24);
    else if (selector == "smap-buckets")
    {
        for (uint32_t size : smapBuckets)
            out.push_back(smapPreset(size));
    }
    else if (selector == "all")
    {
        out.push_back(vanilla);
        out.push_back(sss23);
        out.push_back(bloom);
        out.push_back(sss24);
    }
    else
    {
        err = "unknown preset '" + selector + "' (vanilla, gamma-sss23, gamma-bloom, sss24, smap-buckets, all)";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Per-shader permutations. The engine adds these per blender pass
// (addShaderOption) rather than globally, so the base compile cannot see them:
//   skinning  - SKIN_0..SKIN_4 for the skinned model vertex shaders
//   tessellation - TESS_PN / TESS_HM on the deffer_* family and dx11\tess*
//   static lighting - USE_LM_HEMI / USE_TDETAIL / USE_TDETAIL_BUMP on deffer_*
// ---------------------------------------------------------------------------
static bool Contains(const std::string& s, const char* needle)
{
    return s.find(needle) != std::string::npos;
}

static Variant MakeVariant(const char* label, std::initializer_list<const char*> names)
{
    Variant v;
    v.label = label;
    for (const char* n : names)
    {
        Define d;
        d.name = n;
        d.value = "1";
        v.extra.push_back(d);
    }
    return v;
}

DefineList MergeDefines(const DefineList& base, const DefineList& extra)
{
    DefineList out = base;
    for (const Define& e : extra)
    {
        size_t at = out.size();
        for (size_t i = 0; i < out.size(); ++i)
        {
            if (out[i].name == e.name)
            {
                at = i;
                break;
            }
        }
        if (e.value.empty())
        {
            if (at < out.size())
                out.erase(out.begin() + std::ptrdiff_t(at));
        }
        else if (at < out.size())
            out[at].value = e.value;
        else
            out.push_back(e);
    }
    return out;
}

std::vector<Variant> VariantsFor(const std::string& key, const std::string& source, bool permute)
{
    std::vector<Variant> v;
    v.push_back(Variant()); // base permutation

    if (!permute)
        return v;

    const size_t slash = key.rfind('/');
    const std::string file = slash == std::string::npos ? key : key.substr(slash + 1);
    const bool isVs = EndsWith(key, ".vs");
    const bool isDeffer = file.compare(0, 7, "deffer_") == 0;
    const bool isTess = Contains(key, "/dx11/tess") || EndsWith(key, ".hs") || EndsWith(key, ".ds");

    // Skinned model vertex shaders. The file name or its own text names the skinning.
    if (isVs && (Contains(file, "model") || Contains(file, "skin") || Contains(source, "SKIN_")))
    {
        static const char* const skins[] = {"SKIN_0", "SKIN_1", "SKIN_2", "SKIN_3", "SKIN_4"};
        for (const char* s : skins)
        {
            // SKIN_NONE is part of the base set; a skinned permutation replaces it
            Variant sv = MakeVariant(s, {s});
            Define none;
            none.name = "SKIN_NONE";
            none.value = ""; // empty value = "remove from the base set"
            sv.extra.push_back(none);
            v.push_back(sv);
        }
    }

    if (isDeffer || isTess)
    {
        v.push_back(MakeVariant("TESS_PN", {"TESS_PN"}));
        v.push_back(MakeVariant("TESS_HM", {"TESS_HM"}));
    }
    if (isDeffer)
        v.push_back(MakeVariant("LM_HEMI+TDETAIL", {"USE_LM_HEMI", "USE_TDETAIL", "USE_TDETAIL_BUMP"}));

    // HBAO (r2_ssao_hbao, off by default). Not part of the base set because it
    // is a console flag, but r5_build_shader_defines emits exactly this when it
    // is on: USE_HBAO, SSAO_OPT_DATA, and texture2D=Texture2D, which ssao_hbao.ps
    // needs (it spells `uniform texture2D jitter4;`, rejected by DXC).
    // ssao_blur.ps only mentions USE_HBAO in an #ifndef and fails the same way
    // with or without the define, so the variant would just duplicate its failure.
    const bool ssaoBlur = key.size() >= 12 && 0 == key.compare(key.size() - 12, 12, "ssao_blur.ps");
    if (!ssaoBlur && (Contains(source, "USE_HBAO") || Contains(source, "ssao_hbao")))
    {
        Variant hv = MakeVariant("HBAO", {"USE_HBAO", "SSAO_OPT_DATA"});
        Define tex;
        tex.name = "texture2D";
        tex.value = "Texture2D";
        hv.extra.push_back(tex);
        v.push_back(hv);
    }

    return v;
}

} // namespace r5v
