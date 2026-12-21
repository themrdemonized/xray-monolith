// r5_shader_validator.cpp : offline VFS shader-permutation validator for R5.
//
// Compiles the shader corpus a GAMMA install would hand the Vulkan renderer -
// the unpacked shaders.db0 tree with the MO2 VFS winners (or overlay
// directories) on top - through the engine's own CShaderShimVK and the
// engine's canonical DXC arguments, then reflects every module with
// spirv-reflect. No engine, no renderer, no Vulkan device.
//
// Checks, per shader permutation:
//   1. CShaderShimVK::Apply + DXC compile (any DXC error fails; 0-byte files
//      are skipped with a warning).
//   2. spirv-reflect: stage binding windows, class mismatches, substituted
//      dimensions, unformatted storage images, SV_Target slots >= 4, set-0
//      descriptor count over max_push_descriptors.
//   3. Per .s pass (shader:begin("vs","ps")): vertex outputs against pixel
//      inputs - the VUID-...-Input-08743 class, caught offline.
//
// Exit code: 0 pass, 1 any failure (warnings too with --strict), 2 bad usage
// or setup.

#include "r5_validator.h"
#include "vkSpvSetRemap.h"

#include <spirv_reflect.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>

BOOL g_vkdebug = FALSE;

static std::mutex g_logMutex;
static bool g_quietLog = false;

void Msg(const char* format, ...)
{
    char buf[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    buf[sizeof(buf) - 1] = 0;
    if (g_quietLog)
        return;
    std::lock_guard<std::mutex> lock(g_logMutex);
    fprintf(stderr, "%s\n", buf);
}

namespace r5v
{
void SetQuietLog(bool quiet)
{
    g_quietLog = quiet;
}
} // namespace r5v

// r5_selftest.cpp: the --bus-mask-compat report (kept beside the reflection helpers it shares)
namespace r5v
{
int RunBusMaskCompat(const DxcShared* dxc, const Vfs& vfs, const DefineList& defines, int threads, int optLevel,
                     const std::string& corpusFilter, bool verbose);
}

using namespace r5v;

namespace
{

// -vkcbdyn decides the cb set from the module alone (r5_spv_scan_cbuffers / r5_spv_remap_graphics_sets in vkSpvSetRemap.h)
// and the engine's layout builder decides it from the reflected table (VK_PipelineManager::GetLayoutEntry). Both count the
// stage's uniform blocks the way VK_ConstantTable::ParseMembers does: spirv-reflect UNIFORM_BUFFER, at least one member, binding
// inside the stage's b window. A module where the two counts differ would be renumbered for a layout it does not get, which is
// a pipeline that fails to create. This compares the remap with spirv-reflect on every compiled module, for the cap of a
// device at the Vulkan minimum (4 per stage) and at the highest (8), and reports a disagreement as a failure of the module.
struct CbAgreement
{
    std::atomic<uint32_t> checked{0};
    std::atomic<uint32_t> dynamic{0}; // modules whose cbuffers the remap moves at cap 4
    std::atomic<uint32_t> bad{0};
};

// (id, set 1) decorations of a module, as the binding numbers they carry.
void BindingsInSet(const uint32_t* words, size_t count, uint32_t set, std::vector<uint32_t>& out)
{
    std::vector<uint32_t> ids;
    std::map<uint32_t, uint32_t> binding;
    for (size_t i = 5; i < count;)
    {
        const uint32_t op = words[i] & 0xFFFFu;
        const uint32_t n = words[i] >> 16;
        if (0 == n || n > count - i)
            break;
        if (71 == op && n >= 4)
        {
            if (34 == words[i + 2] && set == words[i + 3])
                ids.push_back(words[i + 1]);
            else if (33 == words[i + 2])
                binding[words[i + 1]] = words[i + 3];
        }
        i += n;
    }
    for (uint32_t id : ids)
    {
        const auto it = binding.find(id);
        if (it != binding.end())
            out.push_back(it->second);
    }
    std::sort(out.begin(), out.end());
}

void CheckCbSetAgreement(const std::vector<uint8_t>& spirv, R5_VK_StageOrdinal stage, StageInfo& info, CbAgreement& tally)
{
    SpvReflectShaderModule module;
    if (spvReflectCreateShaderModule(spirv.size(), spirv.data(), &module) != SPV_REFLECT_RESULT_SUCCESS)
        return; // ReflectSpirv reported it
    std::vector<uint32_t> reflected;
    uint32_t bindingCount = 0;
    spvReflectEnumerateDescriptorBindings(&module, &bindingCount, nullptr);
    std::vector<SpvReflectDescriptorBinding*> bindings(bindingCount);
    if (bindingCount)
        spvReflectEnumerateDescriptorBindings(&module, &bindingCount, bindings.data());
    const uint32_t base = r5_vk_b_binding_base(stage);
    for (const SpvReflectDescriptorBinding* b : bindings)
        if (b && b->descriptor_type == SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->block.member_count > 0 &&
            b->binding >= base && b->binding < base + R5_VK_SHIFT_B_STRIDE)
            reflected.push_back(b->binding);
    spvReflectDestroyShaderModule(&module);
    std::sort(reflected.begin(), reflected.end());

    ++tally.checked;
    auto fail = [&](const std::string& text) {
        ++tally.bad;
        Issue i;
        i.sev = SEV_FAIL;
        i.text = "cb set: " + text;
        info.issues.push_back(i);
    };

    const uint32_t* words = reinterpret_cast<const uint32_t*>(spirv.data());
    const size_t count = spirv.size() / 4;
    R5_SpvCbScan scan;
    if (!r5_spv_scan_cbuffers(words, count, scan))
    {
        fail("the remap's cbuffer scan refuses the module");
        return;
    }
    std::vector<uint32_t> scanned = scan.bindings;
    std::sort(scanned.begin(), scanned.end());
    if (scan.has_stage && scan.stage != stage)
        fail(Fmt("entry point is stage %u, the unit is stage %u", unsigned(scan.stage), unsigned(stage)));
    if (scanned != reflected)
        fail(Fmt("the remap counts %u cbuffers in the b window, spirv-reflect %u", unsigned(scanned.size()),
                 unsigned(reflected.size())));

    for (const uint32_t cap : {4u, R5_CB_MAX_STAGE_DYN})
    {
        std::vector<uint32_t> out;
        const R5_SetRemap r = r5_spv_remap_graphics_sets(words, spirv.size(), out, cap);
        if (R5_SETREMAP_FAILED == r)
        {
            fail(Fmt("remap refuses the module at cap %u", unsigned(cap)));
            continue;
        }
        const bool eligible = r5_cb_stage_dynamic(stage, uint32_t(reflected.size()), cap);
        if (4u == cap && eligible)
            ++tally.dynamic;
        std::vector<uint32_t> moved;
        BindingsInSet(R5_SETREMAP_DONE == r ? out.data() : words, count, R5_SET_GRAPHICS_CB, moved);
        if (R5_VK_STAGE_COMPUTE == stage)
        {
            if (R5_SETREMAP_NONE != r)
                fail("a compute module is rewritten");
        }
        else if (moved != (eligible ? reflected : std::vector<uint32_t>()))
            fail(Fmt("at cap %u the remap moves %u bindings to the cb set, the layout declares %u", unsigned(cap),
                     unsigned(moved.size()), unsigned(eligible ? reflected.size() : 0)));
    }
}

struct Options
{
    std::string base;
    std::vector<std::string> vfsFiles;
    std::string mods;
    std::vector<std::string> overlays;
    std::string dxc;
    std::string preset = "gamma-sss23";
    std::string jsonPath;
    std::string filter;
    std::string busMaskCompat; // gamedata directory holding shaders\r3\bus_mask*.ps
    std::string emitSpv;       // directory receiving every compiled module as <key>.spv
    FxcLinkOptions fxc;        // --fxc-pairs / --fxc-src / threads / opt / permute / verbose
    bool fxcLink = false;
    DefineList userDefines;
    int threads = 0;
    int opt = 3;
    bool permute = false;
    bool strict = false;
    bool verbose = false;
    bool noPairs = false;
    bool includeMsaa = false;
    bool selftest = false;
    bool help = false;
};

void PrintUsage()
{
    fputs(
        "r5_shader_validator - offline R5 shader permutation validator\n"
        "\n"
        "  --base <dir>         unpacked shaders.db0 tree (e.g. C:\\Anomaly\\tools\\_unpacked\\shaders)\n"
        "  --vfs <vfs.txt>      MO2 VFS dump; repeatable. Winners resolve under --mods\n"
        "  --mods <dir>         MO2 mods directory for --vfs (default <vfs dir>\\mods; required when that does not exist)\n"
        "  --overlay <dir>      directory laid out like gamedata\\shaders; repeatable, later wins\n"
        "  --dxc <dll>          dxcompiler.dll (default: beside the exe, PATH, %VULKAN_SDK%\\Bin)\n"
        "  --preset <name>      vanilla | gamma-sss23 | gamma-bloom | sss24 | smap-buckets | all | none (default gamma-sss23;\n"
        "                       none = no base defines, only --define)\n"
        "  --emit-spv <dir>     write each compiled module to <dir>\\<key with / as ->.spv (as the engine would hand it to the driver);\n"
        "                       with --fxc-link: the pixel module of each retargeted pair after retarget, zero-fill and pad\n"
        "  --permute            also compile skinning (SKIN_0..4), tessellation and static-light variants\n"
        "  --define NAME=VALUE  extra define for every compile; repeatable\n"
        "  --threads <N>        worker threads (default: logical cores)\n"
        "  --opt <0-3>          DXC optimisation level (default 3, the engine's)\n"
        "  --filter <text>      only shaders whose VFS path contains <text>\n"
        "  --no-pairs           skip the .s vertex/pixel pairing check (DXC Locations only; linkage FAILs it reports for pairs\n"
        "                       the engine retargets, e.g. models_xdistort*, models_foodbag, models_selflight, ssfx_water, are\n"
        "                       resolved at runtime: --fxc-link decides)\n"
        "  --include-msaa       also compile the *_msaa shaders (R5 pins MSAA off, so they are skipped by default)\n"
        "  --json <file>        write a JSON report\n"
        "  --strict             warnings fail the run\n"
        "  -v, --verbose        list every warning and shim rule that fired\n"
        "  --selftest           run the built-in shim, binding and reflection checks\n"
        "  --fxc-link           report only: FXC register linkage against DXC Locations. For every vertex/geometry/domain ->\n"
        "                       pixel pair (the .s scripts, the names uber_deffer() builds, plus --fxc-src and --fxc-pairs) x\n"
        "                       preset: compile both stages with DXC and with FXC (d3dcompiler_47, raw source, the D3D11\n"
        "                       renderer's includer and flags), run the engine's retarget (vkInterfaceFill.cpp) and report\n"
        "                       each pair as agree / retargeted / unresolved with the consumed-component counts before and\n"
        "                       after. Expected: zero register disagreements after the retarget, models_reflex_reticle pairs\n"
        "                       agree with no retarget, and no gate misses. exit 0 unless that breaks (1). This is the authority\n"
        "                       on stage linkage; the pair check of a normal run is DXC-only. Pairs where D3D11 feeds a pixel\n"
        "                       TEXCOORD from the vertex SV_Position register (stub_screen_space -> copy_nomsaa, models_selflight\n"
        "                       -> accum_emissive) report unresolved: known and harmless in vanilla and GAMMA, not a regression.\n"
        "                       Honours --preset, --vfs/--overlay, --permute, --filter, --threads, --opt, -v.\n"
        "  --fxc-src <dir>      with --fxc-link: also take the r_Pass(\"vs\", \"ps\"[, \"gs\"]) literals of the C++ under <dir>\n"
        "  --fxc-pairs <file>   with --fxc-link: extra pairs, one per line: vs=<name> ps=<name> [gs=<name>] [ds=<name>]\n"
        "                       [def=NAME[=VALUE]]...  (file stems under r3\\, '#' comments); ds pairs want def=TESS_PN etc.\n"
        "  --bus-mask-compat <gamedata dir>\n"
        "                       report only: compile every r3\\bus_mask*.ps found there (layered over --base/--vfs/--overlay)\n"
        "                       and check its texture/sampler slots are a subset of the corpus pixel shaders' at the same\n"
        "                       slots (the Option-A pixel-shader-swap precondition). --filter narrows the corpus.\n"
        "                       exit 0 unless a bus_mask*.ps fails to compile (1) or the setup is unusable (2)\n"
        "\n"
        "exit code: 0 pass, 1 failures, 2 usage or setup error\n",
        stdout);
}

bool ParseArgs(int argc, char** argv, Options& o, std::string& err)
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        auto value = [&](std::string& out) -> bool {
            if (i + 1 >= argc)
            {
                err = "missing value after " + a;
                return false;
            }
            out = argv[++i];
            return true;
        };

        std::string v;
        if (a == "--help" || a == "-h" || a == "/?")
            o.help = true;
        else if (a == "--selftest")
            o.selftest = true;
        else if (a == "--fxc-link")
            o.fxcLink = true;
        else if (a == "--fxc-src")
        {
            if (!value(o.fxc.srcDir))
                return false;
        }
        else if (a == "--fxc-pairs")
        {
            if (!value(o.fxc.pairsFile))
                return false;
        }
        else if (a == "--permute")
            o.permute = true;
        else if (a == "--strict")
            o.strict = true;
        else if (a == "--no-pairs")
            o.noPairs = true;
        else if (a == "--include-msaa")
            o.includeMsaa = true;
        else if (a == "-v" || a == "--verbose")
            o.verbose = true;
        else if (a == "--base")
        {
            if (!value(o.base))
                return false;
        }
        else if (a == "--vfs")
        {
            if (!value(v))
                return false;
            o.vfsFiles.push_back(v);
        }
        else if (a == "--mods")
        {
            if (!value(o.mods))
                return false;
        }
        else if (a == "--overlay")
        {
            if (!value(v))
                return false;
            o.overlays.push_back(v);
        }
        else if (a == "--dxc")
        {
            if (!value(o.dxc))
                return false;
        }
        else if (a == "--preset")
        {
            if (!value(o.preset))
                return false;
        }
        else if (a == "--json")
        {
            if (!value(o.jsonPath))
                return false;
        }
        else if (a == "--emit-spv")
        {
            if (!value(o.emitSpv))
                return false;
        }
        else if (a == "--bus-mask-compat")
        {
            if (!value(o.busMaskCompat))
                return false;
        }
        else if (a == "--filter")
        {
            if (!value(o.filter))
                return false;
            o.filter = ToLowerSlash(o.filter);
        }
        else if (a == "--define")
        {
            if (!value(v))
                return false;
            Define d;
            const size_t eq = v.find('=');
            d.name = v.substr(0, eq);
            d.value = eq == std::string::npos ? std::string("1") : v.substr(eq + 1);
            if (d.name.empty())
            {
                err = "--define needs NAME=VALUE";
                return false;
            }
            o.userDefines.push_back(d);
        }
        else if (a == "--threads")
        {
            if (!value(v))
                return false;
            o.threads = atoi(v.c_str());
        }
        else if (a == "--opt")
        {
            if (!value(v))
                return false;
            o.opt = atoi(v.c_str());
            if (o.opt < 0 || o.opt > 3)
            {
                err = "--opt must be 0..3";
                return false;
            }
        }
        else
        {
            err = "unknown argument: " + a;
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
struct Unit
{
    std::string key;     // VFS key, e.g. "r3/accum_base.ps"
    std::string source;
    const char* target;  // "ps_5_0"
    R5_VK_StageOrdinal stage;
    std::vector<Variant> variants;
};

struct Task
{
    uint32_t unit;
    uint32_t preset;
    uint32_t variant;
};

struct Slot
{
    uint32_t unit = 0;
    uint32_t preset = 0;
    std::string variant;
    std::string real;
    DxcWorker::Result status = DxcWorker::FAILED_COMPILE;
    StageInfo info;
    bool reflectFailed = false;
};

const char* TargetFor(const std::string& key, R5_VK_StageOrdinal& stage)
{
    if (EndsWith(key, ".vs")) { stage = R5_VK_STAGE_VERTEX; return "vs_5_0"; }
    if (EndsWith(key, ".ps")) { stage = R5_VK_STAGE_PIXEL; return "ps_5_0"; }
    if (EndsWith(key, ".gs")) { stage = R5_VK_STAGE_GEOMETRY; return "gs_5_0"; }
    if (EndsWith(key, ".hs")) { stage = R5_VK_STAGE_HULL; return "hs_5_0"; }
    if (EndsWith(key, ".ds")) { stage = R5_VK_STAGE_DOMAIN; return "ds_5_0"; }
    if (EndsWith(key, ".cs")) { stage = R5_VK_STAGE_COMPUTE; return "cs_5_0"; }
    return nullptr;
}

// first `lines` non-empty lines of DXC's text, indented
std::string Head(const std::string& text, size_t lines)
{
    std::string out;
    size_t pos = 0, shown = 0;
    while (pos < text.size() && shown < lines)
    {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty())
            continue;
        out += "      " + line + "\n";
        ++shown;
    }
    return out;
}

std::string JsonEscape(const std::string& s)
{
    std::string o;
    for (char c : s)
    {
        switch (c)
        {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if ((unsigned char)c < 0x20)
                o += Fmt("\\u%04x", unsigned(c));
            else
                o.push_back(c);
        }
    }
    return o;
}

struct PairResult
{
    std::string preset;
    std::string script;
    uint32_t line = 0;
    std::string vs;
    std::string ps;
    std::string variant;
    std::vector<Issue> issues;
};

struct PresetTotals
{
    uint32_t compiled = 0, pass = 0, warn = 0, fail = 0, blank = 0;
    uint32_t pairsChecked = 0, pairsFail = 0, pairsWarn = 0;
};

Severity Worst(const std::vector<Issue>& issues)
{
    Severity w = SEV_INFO;
    for (const Issue& i : issues)
        if (i.sev > w)
            w = i.sev;
    return w;
}

} // namespace

int main(int argc, char** argv)
{
    Options opt;
    std::string err;
    if (!ParseArgs(argc, argv, opt, err))
    {
        fprintf(stderr, "error: %s\n\n", err.c_str());
        PrintUsage();
        return 2;
    }
    if (opt.help)
    {
        PrintUsage();
        return 0;
    }

    // ---- DXC
    DxcShared* dxc = LoadDxc(opt.dxc, err);
    if (opt.selftest)
    {
        if (!dxc)
            fprintf(stderr, "note: %s - the live DXC checks are skipped\n", err.c_str());
        const int failed = RunSelfTest(dxc);
        UnloadDxc(dxc);
        return failed == 0 ? 0 : 1;
    }
    if (!dxc)
    {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    if (opt.base.empty() && opt.busMaskCompat.empty())
    {
        fprintf(stderr, "error: --base is required\n\n");
        PrintUsage();
        UnloadDxc(dxc);
        return 2;
    }
    g_vkdebug = opt.verbose ? TRUE : FALSE;

    // ---- VFS
    Vfs vfs;
    VfsStats st;
    if (!opt.base.empty() && !vfs.AddBase(opt.base, st, err))
    {
        fprintf(stderr, "error: %s\n", err.c_str());
        UnloadDxc(dxc);
        return 2;
    }
    for (const std::string& v : opt.vfsFiles)
    {
        std::string mods = opt.mods;
        if (mods.empty())
        {
            std::error_code ec;
            const std::filesystem::path beside = std::filesystem::path(v).parent_path() / "mods";
            if (!std::filesystem::is_directory(beside, ec))
            {
                fprintf(stderr, "error: --vfs %s needs --mods <dir> (no mods directory beside it)\n", v.c_str());
                UnloadDxc(dxc);
                return 2;
            }
            mods = beside.string();
        }
        if (!vfs.AddVfsTxt(v, mods, st, err))
        {
            fprintf(stderr, "error: %s\n", err.c_str());
            UnloadDxc(dxc);
            return 2;
        }
    }
    for (const std::string& o : opt.overlays)
    {
        if (!vfs.AddOverlay(o, st, err))
        {
            fprintf(stderr, "error: %s\n", err.c_str());
            UnloadDxc(dxc);
            return 2;
        }
    }
    // the mask shaders come last so they win over any same-named file below
    if (!opt.busMaskCompat.empty() && !vfs.AddOverlay(opt.busMaskCompat, st, err))
    {
        fprintf(stderr, "error: %s\n", err.c_str());
        UnloadDxc(dxc);
        return 2;
    }

    std::vector<Preset> presets;
    if (!BuildPresets(opt.preset, presets, err))
    {
        fprintf(stderr, "error: %s\n", err.c_str());
        UnloadDxc(dxc);
        return 2;
    }
    for (Preset& p : presets)
        p.defines = MergeDefines(p.defines, opt.userDefines);

    if (!opt.busMaskCompat.empty())
    {
        // one preset: the first the selector names (the default gamma-sss23 compiles what R5 ships)
        const int rc = RunBusMaskCompat(dxc, vfs, presets[0].defines, opt.threads, opt.opt, opt.filter, opt.verbose);
        UnloadDxc(dxc);
        return rc;
    }

    if (opt.fxcLink)
    {
        opt.fxc.threads = opt.threads;
        opt.fxc.optLevel = opt.opt;
        opt.fxc.permute = opt.permute;
        opt.fxc.verbose = opt.verbose;
        opt.fxc.filter = opt.filter;
        opt.fxc.emitDir = opt.emitSpv;
        const int rc = RunFxcLink(dxc, vfs, presets, opt.fxc);
        UnloadDxc(dxc);
        return rc;
    }

    const auto tStart = std::chrono::steady_clock::now();

    // ---- units
    static const char* const stageExts[] = {".vs", ".ps", ".gs", ".hs", ".ds", ".cs"};
    std::vector<Unit> units;
    uint32_t skippedMsaa = 0;
    for (const std::string& key : vfs.KeysWithExt(stageExts, 6))
    {
        if (key.compare(0, 3, "r3/") != 0)
            continue;
        if (!opt.filter.empty() && key.find(opt.filter) == std::string::npos)
            continue;
        if (!opt.includeMsaa && key.find("_msaa") != std::string::npos)
        {
            ++skippedMsaa;
            continue;
        }
        Unit u;
        u.key = key;
        u.target = TargetFor(key, u.stage);
        if (!u.target)
            continue;
        vfs.Read(key, u.source);
        u.variants = VariantsFor(key, u.source, opt.permute || opt.preset == "all");
        units.push_back(std::move(u));
    }
    if (units.empty())
    {
        fprintf(stderr, "error: no r3 shaders found in the VFS (--base %s)\n", opt.base.c_str());
        UnloadDxc(dxc);
        return 2;
    }

    std::vector<Task> tasks;
    for (uint32_t u = 0; u < units.size(); ++u)
        for (uint32_t p = 0; p < presets.size(); ++p)
            for (uint32_t v = 0; v < units[u].variants.size(); ++v)
            {
                Task t;
                t.unit = u;
                t.preset = p;
                t.variant = v;
                tasks.push_back(t);
            }

    // ---- compile + reflect on a worker pool
    std::vector<Slot> slots(tasks.size());
    std::atomic<size_t> next(0);
    CbAgreement cbAgreement;
    std::atomic<bool> workerInitFailed(false);
    std::string workerError;
    int threadCount = opt.threads > 0 ? opt.threads : int(std::thread::hardware_concurrency());
    threadCount = std::max(1, std::min(threadCount, 64));
    threadCount = int(std::min<size_t>(size_t(threadCount), tasks.size()));

    auto work = [&]() {
        DxcWorker worker;
        std::string werr;
        if (!worker.Init(dxc, werr))
        {
            std::lock_guard<std::mutex> lock(g_logMutex);
            workerError = werr;
            workerInitFailed = true;
            return;
        }
        std::vector<uint8_t> spirv;
        std::string errors;
        for (;;)
        {
            const size_t i = next.fetch_add(1);
            if (i >= tasks.size())
                break;
            const Task& t = tasks[i];
            const Unit& u = units[t.unit];
            const Variant& var = u.variants[t.variant];
            Slot& s = slots[i];
            s.unit = t.unit;
            s.preset = t.preset;
            s.variant = var.label;
            if (const std::string* realPath = vfs.Find(u.key))
                s.real = *realPath;

            const DefineList defines = MergeDefines(presets[t.preset].defines, var.extra);
            s.status = worker.Compile(vfs, u.key, u.source, u.target, defines, opt.opt, spirv, errors);
            if (s.status == DxcWorker::COMPILED)
            {
                s.info.compiled = true;
                if (!opt.emitSpv.empty())
                {
                    // The preset is part of the name: with --preset all every preset compiles the same key on
                    // another worker, and two writers of one path would leave whichever finished last.
                    std::string name = presets[t.preset].name + "__" + u.key;
                    for (char& c : name)
                        if (c == '/' || c == '\\' || c == ':')
                            c = '-';
                    if (!var.label.empty())
                        name += "." + var.label;
                    const std::string path = opt.emitSpv + "\\" + name + ".spv";
                    if (FILE* f = fopen(path.c_str(), "wb"))
                    {
                        fwrite(spirv.data(), 1, spirv.size(), f);
                        fclose(f);
                    }
                }
                std::string rerr;
                if (!ReflectSpirv(spirv, u.stage, s.info, rerr))
                {
                    s.reflectFailed = true;
                    Issue iss;
                    iss.sev = SEV_FAIL;
                    iss.text = "spirv-reflect cannot parse the module: " + rerr;
                    s.info.issues.push_back(iss);
                }
                else
                    CheckCbSetAgreement(spirv, u.stage, s.info, cbAgreement);
            }
            else if (s.status == DxcWorker::BLANK)
                s.info.blank = true;
            else
                s.info.compileError = errors;
        }
    };

    std::vector<std::thread> pool;
    for (int i = 0; i < threadCount; ++i)
        pool.emplace_back(work);
    for (std::thread& th : pool)
        th.join();

    if (workerInitFailed)
    {
        fprintf(stderr, "error: %s\n", workerError.c_str());
        UnloadDxc(dxc);
        return 2;
    }

    // ---- aggregate per-shader results
    std::vector<PresetTotals> totals(presets.size());
    for (const Slot& s : slots)
    {
        PresetTotals& tot = totals[s.preset];
        ++tot.compiled;
        if (s.info.blank)
        {
            ++tot.blank;
            continue;
        }
        if (!s.info.compiled)
        {
            ++tot.fail;
            continue;
        }
        const Severity w = Worst(s.info.issues);
        if (w == SEV_FAIL)
            ++tot.fail;
        else if (w == SEV_WARN)
            ++tot.warn;
        else
            ++tot.pass;
    }

    // ---- .s pairs
    std::vector<PairResult> pairResults;
    uint32_t pairsUnresolved = 0;
    if (!opt.noPairs)
    {
        // key|preset -> slot indices (base permutation first, as tasks were built)
        std::unordered_map<std::string, std::vector<size_t>> byKey;
        for (size_t i = 0; i < slots.size(); ++i)
            byKey[units[slots[i].unit].key + "|" + std::to_string(slots[i].preset)].push_back(i);

        static const char* const scriptExt[] = {".s"};
        std::set<std::string> seen;
        for (const std::string& skey : vfs.KeysWithExt(scriptExt, 1))
        {
            if (skey.compare(0, 3, "r3/") != 0)
                continue;
            std::string text;
            if (!vfs.Read(skey, text))
                continue;
            std::vector<PassPair> pairs;
            ParseScriptPairs(skey, text, pairs);
            for (const PassPair& pp : pairs)
            {
                const std::string vsKey = "r3/" + ToLowerSlash(pp.vs) + ".vs";
                const std::string psKey = "r3/" + ToLowerSlash(pp.ps) + ".ps";
                for (uint32_t p = 0; p < presets.size(); ++p)
                {
                    const auto vsIt = byKey.find(vsKey + "|" + std::to_string(p));
                    const auto psIt = byKey.find(psKey + "|" + std::to_string(p));
                    if (vsIt == byKey.end() || psIt == byKey.end())
                    {
                        // not compiled: missing from the VFS, or filtered out
                        if (opt.filter.empty() && p == 0)
                            ++pairsUnresolved;
                        continue;
                    }
                    const Slot& ps = slots[psIt->second[0]];
                    if (!ps.info.compiled)
                        continue;
                    for (size_t vi : vsIt->second)
                    {
                        const Slot& vs = slots[vi];
                        if (!vs.info.compiled)
                            continue;
                        const std::string id = vsKey + "|" + psKey + "|" + std::to_string(p) + "|" + vs.variant;
                        if (!seen.insert(id).second)
                            continue;

                        PairResult pr;
                        pr.preset = presets[p].name;
                        pr.script = skey;
                        pr.line = pp.line;
                        pr.vs = vsKey;
                        pr.ps = psKey;
                        pr.variant = vs.variant;
                        CrossStageCheck(vs.info, ps.info, pr.issues);
                        if (vs.info.set0Descriptors + ps.info.set0Descriptors > MAX_SET0_DESCRIPTORS)
                        {
                            Issue iss;
                            iss.sev = SEV_FAIL;
                            iss.text = Fmt("%u set-0 descriptors across the pass (VS %u + PS %u), over "
                                           "max_push_descriptors (%u)",
                                           vs.info.set0Descriptors + ps.info.set0Descriptors,
                                           vs.info.set0Descriptors, ps.info.set0Descriptors, MAX_SET0_DESCRIPTORS);
                            pr.issues.push_back(iss);
                        }
                        PresetTotals& tot = totals[p];
                        ++tot.pairsChecked;
                        const Severity w = Worst(pr.issues);
                        if (w == SEV_FAIL)
                            ++tot.pairsFail;
                        else if (w == SEV_WARN)
                            ++tot.pairsWarn;
                        pairResults.push_back(pr);
                    }
                }
            }
        }
    }

    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();

    // ---- report
    uint32_t totalFail = 0, totalWarn = 0;
    for (const PresetTotals& t : totals)
    {
        totalFail += t.fail + t.pairsFail;
        totalWarn += t.warn + t.pairsWarn;
    }

    std::string rep;
    rep += Fmt("r5_shader_validator: %u units, %u compiles, %d threads, %.1f s, DXC %s (unknown-image-format %s)\n",
               unsigned(units.size()), unsigned(tasks.size()), threadCount, seconds, DxcPath(dxc).c_str(),
               DxcAcceptsUnknownImageFormat(dxc) ? "yes" : "no");
    rep += Fmt("VFS: %u files (base %u, vfs winners %u of %u, overlay %u", unsigned(vfs.Size()), st.baseFiles,
               st.fromMods, st.vfsEntries, st.overlayFiles);
    rep += Fmt("), %u vfs files not on disk, %u *_msaa shaders skipped\n", st.missing, skippedMsaa);
    if (st.missing && opt.verbose)
        for (const std::string& m : st.missingSample)
            rep += "  missing " + m + "\n";

    // failures
    rep += "\n== failures ==\n";
    uint32_t listed = 0;
    for (const Slot& s : slots)
    {
        const Unit& u = units[s.unit];
        if (s.info.blank)
            continue;
        const std::string tag = "[" + presets[s.preset].name + "] " + u.key +
                                (s.variant.empty() ? "" : " (" + s.variant + ")");
        if (!s.info.compiled)
        {
            rep += "FAIL " + tag + "\n      file: " + s.real + "\n" + Head(s.info.compileError, 3);
            ++listed;
            continue;
        }
        for (const Issue& i : s.info.issues)
        {
            if (i.sev == SEV_FAIL || (i.sev == SEV_WARN && (opt.verbose || opt.strict)))
            {
                rep += (i.sev == SEV_FAIL ? "FAIL " : "WARN ") + tag + "\n      " + i.text + "\n      file: " + s.real + "\n";
                ++listed;
            }
        }
    }
    if (!listed)
        rep += "(none)\n";

    rep += "\n== blank shaders (skipped) ==\n";
    uint32_t blankListed = 0;
    for (const Slot& s : slots)
    {
        if (s.info.blank && s.preset == 0 && s.variant.empty())
        {
            rep += "WARN " + units[s.unit].key + ": empty or whitespace-only source\n";
            ++blankListed;
        }
    }
    if (!blankListed)
        rep += "(none)\n";

    if (!opt.noPairs)
    {
        rep += "\n== vertex/pixel pairs (from .s scripts) ==\n";
        rep += "note: Location linkage here is DXC's, before the engine's FXC register retarget. A linkage FAIL\n"
               "      can be a pair the retarget resolves at pipeline build; --fxc-link is the authority on that.\n";
        uint32_t pairListed = 0;
        for (const PairResult& pr : pairResults)
        {
            for (const Issue& i : pr.issues)
            {
                if (i.sev == SEV_FAIL || (i.sev == SEV_WARN && (opt.verbose || opt.strict)))
                {
                    rep += (i.sev == SEV_FAIL ? "FAIL " : "WARN ");
                    rep += Fmt("[%s] %s:%u  vs=%s ps=%s%s%s\n      %s\n", pr.preset.c_str(), pr.script.c_str(),
                               pr.line, pr.vs.c_str(), pr.ps.c_str(), pr.variant.empty() ? "" : " vs-variant=",
                               pr.variant.c_str(), i.text.c_str());
                    ++pairListed;
                }
            }
        }
        if (!pairListed)
            rep += "(none)\n";
        if (pairsUnresolved)
            rep += Fmt("(%u script pass(es) name a vs/ps that is not in the VFS)\n", pairsUnresolved);
    }

    rep += "\n== summary ==\n";
    rep += "preset         | shaders | pass | warn | fail | blank | pairs | pair fail | pair warn\n";
    for (size_t p = 0; p < presets.size(); ++p)
    {
        const PresetTotals& t = totals[p];
        rep += Fmt("%-14s | %7u | %4u | %4u | %4u | %5u | %5u | %9u | %9u\n", presets[p].name.c_str(), t.compiled,
                   t.pass, t.warn, t.fail, t.blank, t.pairsChecked, t.pairsFail, t.pairsWarn);
    }
    const bool failed = totalFail > 0 || (opt.strict && totalWarn > 0);
    rep += Fmt("cb set (-vkcbdyn): %u modules checked against spirv-reflect, %u move their cbuffers at cap 4, %u disagree\n",
               cbAgreement.checked.load(), cbAgreement.dynamic.load(), cbAgreement.bad.load());
    rep += Fmt("RESULT: %s (%u failures, %u warnings%s)\n", failed ? "FAIL" : "PASS", totalFail, totalWarn,
               opt.strict ? ", strict" : "");
    fputs(rep.c_str(), stdout);

    // ---- JSON
    if (!opt.jsonPath.empty())
    {
        std::string js = "{\n";
        js += Fmt("  \"units\": %u, \"compiles\": %u, \"seconds\": %.2f, \"dxc\": \"%s\",\n", unsigned(units.size()),
                  unsigned(tasks.size()), seconds, JsonEscape(DxcPath(dxc)).c_str());
        js += Fmt("  \"result\": \"%s\", \"failures\": %u, \"warnings\": %u,\n", failed ? "fail" : "pass", totalFail,
                  totalWarn);
        js += "  \"presets\": [\n";
        for (size_t p = 0; p < presets.size(); ++p)
        {
            const PresetTotals& t = totals[p];
            js += Fmt("    {\"name\": \"%s\", \"shaders\": %u, \"pass\": %u, \"warn\": %u, \"fail\": %u, \"blank\": %u, "
                      "\"pairs\": %u, \"pairFail\": %u, \"pairWarn\": %u}%s\n",
                      presets[p].name.c_str(), t.compiled, t.pass, t.warn, t.fail, t.blank, t.pairsChecked,
                      t.pairsFail, t.pairsWarn, p + 1 < presets.size() ? "," : "");
        }
        js += "  ],\n  \"issues\": [\n";
        bool first = true;
        auto emit = [&](const char* kind, const std::string& preset, const std::string& where,
                        const std::string& file, Severity sev, const std::string& text) {
            if (!first)
                js += ",\n";
            first = false;
            js += "    {\"kind\": \"" + std::string(kind) + "\", \"severity\": \"" +
                  (sev == SEV_FAIL ? "fail" : sev == SEV_WARN ? "warn" : "info") + "\", \"preset\": \"" +
                  JsonEscape(preset) + "\", \"where\": \"" + JsonEscape(where) + "\", \"file\": \"" +
                  JsonEscape(file) + "\", \"text\": \"" + JsonEscape(text) + "\"}";
        };
        for (const Slot& s : slots)
        {
            const Unit& u = units[s.unit];
            const std::string where = u.key + (s.variant.empty() ? "" : " (" + s.variant + ")");
            if (s.info.blank)
                emit("blank", presets[s.preset].name, where, s.real, SEV_WARN, "empty or whitespace-only source");
            else if (!s.info.compiled)
                emit("compile", presets[s.preset].name, where, s.real, SEV_FAIL, s.info.compileError);
            for (const Issue& i : s.info.issues)
                if (i.sev >= SEV_WARN)
                    emit("reflect", presets[s.preset].name, where, s.real, i.sev, i.text);
        }
        for (const PairResult& pr : pairResults)
            for (const Issue& i : pr.issues)
                if (i.sev >= SEV_WARN)
                    emit("pair", pr.preset, pr.script + ":" + std::to_string(pr.line) + " vs=" + pr.vs + " ps=" + pr.ps,
                         "", i.sev, i.text);
        js += "\n  ]\n}\n";

        FILE* f = fopen(opt.jsonPath.c_str(), "wb");
        if (f)
        {
            fwrite(js.data(), 1, js.size(), f);
            fclose(f);
        }
        else
            fprintf(stderr, "warning: cannot write %s\n", opt.jsonPath.c_str());
    }

    UnloadDxc(dxc);
    return failed ? 1 : 0;
}
