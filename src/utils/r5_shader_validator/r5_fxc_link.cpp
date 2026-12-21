// r5_fxc_link.cpp : --fxc-link, the FXC register-linkage regression mode of the
// offline validator.
//
// D3D11 links a vertex/geometry/domain output to a pixel input by register and
// component; DXC numbers Vulkan Locations by declaration order. The engine
// asks FXC (d3dcompiler_47) at pipeline build and moves the pixel Locations
// where the two disagree (vkInterfaceFill.cpp, VK_HW::CreatePatchedFragment).
// This mode runs the very same functions (vkInterfaceFill.cpp is compiled into
// the validator) over a corpus of stage pairs:
//
//   for every pair x preset x variant
//     DXC both stages, FXC both stages from the raw source (the shim is not
//     applied: D3D11 compiles what is on disk), then
//       - gate  (r5_iface_fxc_gate):  would the engine ask FXC at all, and for
//         which reason (slot / builtin-order / interpolation)?
//       - plan  (r5_fxc_plan_link):   the Location moves the engine would make
//       - compare (r5_fxc_compare):   per consumed pixel component, what D3D11
//         delivers against what R5 delivers, before and after the moves
//
// and reports every pair as agree / retargeted / unresolved.
//
// Pair sources: the .s scripts of the VFS (shader:begin), the C++ r_Pass
// literals under --fxc-src, the names uber_deffer() can build (built in), and
// --fxc-pairs, a text file with one `vs=<name> ps=<name> [gs=<name>] [ds=<name>]
// [def=NAME[=VALUE]]...` pair per line (names are shader file stems under r3).

#include "r5_validator.h"

#include "vkInterfaceFill.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <thread>

namespace r5v
{
namespace
{
struct RawPair
{
    std::string origin;
    std::string vs, ps, gs, ds; // file stems under r3/, no extension
    DefineList extra;
};

std::string StemOf(std::string s)
{
    const size_t paren = s.find('(');
    if (paren != std::string::npos)
        s.resize(paren);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    return ToLowerSlash(s);
}

// ---- pair sources -----------------------------------------------------------

// The names CRender uber_deffer() builds for the call sites that exist (uber_deffer.cpp).
void AddUberDefferPairs(std::vector<RawPair>& out)
{
    struct Caller
    {
        std::string vspec;
        std::string pspec;
        int aref;
        int hq_mask; // bit 0: hq=0 is called, bit 1: hq=1 is called
    };
    std::vector<Caller> callers = {
        {"impl", "impl", 0, 2},           {"base", "impl", 0, 1},          {"terrain", "terrain_high", 0, 2},
        {"base", "terrain_mid", 0, 1},    {"base", "terrain_low", 0, 1},   {"model", "base", 0, 3},
        {"model", "base", 1, 3},          {"model", "base_atoc", 0, 3},    {"model", "base_atoc", 1, 3},
        {"model_hud", "base_hud", 0, 2},  {"model_hud", "base_hud", 1, 2}, {"detail_w", "base", 1, 1},
        {"detail_s", "base", 1, 1},       {"detail_w", "base_atoc", 1, 1}, {"detail_s", "base_atoc", 1, 1},
        {"base", "base", 0, 3},           {"base", "base", 1, 3},          {"base", "base_atoc", 1, 3},
    };
    for (const char* tv : {"tree", "tree_s"})
        for (const std::string& tp : {std::string("base"), std::string("base_atoc"), std::string(tv) + "_atoc"})
            for (int a = 0; a < 2; ++a)
                callers.push_back({tv, tp, a, 3});
    for (int a = 0; a < 2; ++a)
        callers.push_back({"tree_branch", "tree_branch", a, 3});

    std::set<std::pair<std::string, std::string>> seen;
    static const char* const dets[] = {"", "d", "db"};
    for (const Caller& c : callers)
        for (int lmap = 0; lmap < 2; ++lmap)
            for (int bump = 0; bump < 2; ++bump)
                for (int hq = 0; hq < 2; ++hq)
                    for (int steep = 0; steep < 2; ++steep)
                        for (const char* det : dets)
                        {
                            if (!((c.hq_mask >> hq) & 1))
                                continue;
                            if (!hq && (steep || det[0]))
                                continue;
                            if (!bump && steep)
                                continue;
                            std::string vs = "deffer_" + c.vspec + (lmap ? "_lmh" : "");
                            std::string ps = "deffer_" + c.pspec + (lmap ? "_lmh" : "") + (c.aref ? "_aref" : "");
                            if (!bump)
                            {
                                vs += "_flat";
                                ps += "_flat";
                                if (hq && det[0])
                                {
                                    vs += "_d";
                                    ps += "_d";
                                }
                            }
                            else
                            {
                                vs += "_bump";
                                ps += (hq && steep) ? "_steep" : "_bump";
                                if (hq && det[0])
                                {
                                    vs += "_d";
                                    ps += std::string(det) == "db" ? "_db" : "_d";
                                }
                                if (hq)
                                {
                                    vs += "-hq";
                                    ps += "-hq";
                                }
                            }
                            if (!seen.insert({vs, ps}).second)
                                continue;
                            RawPair p;
                            p.origin = "uber_deffer(enum)";
                            p.vs = vs;
                            p.ps = ps;
                            out.push_back(p);
                        }
}

void AddScriptPairs(const Vfs& vfs, std::vector<RawPair>& out)
{
    static const char* const scriptExt[] = {".s"};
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
            RawPair p;
            p.origin = "script:" + skey.substr(3);
            p.vs = pp.vs;
            p.ps = pp.ps;
            if (!pp.gs.empty() && ToLowerSlash(pp.gs) != "null")
                p.gs = pp.gs;
            out.push_back(p);
        }
    }
}

// r_Pass("vs", "ps") and r_Pass("vs", "gs", "ps") literals of the engine's C++.
void AddCppPairs(const std::string& dir, std::vector<RawPair>& out)
{
    static const std::regex re("r_Pass\\s*\\(\\s*\"([^\"]+)\"\\s*,\\s*\"([^\"]+)\"\\s*(?:,\\s*\"([^\"]+)\")?");
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
    {
        if (!it->is_regular_file(ec) || it->path().extension() != ".cpp")
            continue;
        std::string text;
        if (!ReadFile(it->path().string(), text))
            continue;
        size_t pos = 0, line = 0;
        while (pos < text.size())
        {
            size_t eol = text.find('\n', pos);
            if (eol == std::string::npos)
                eol = text.size();
            std::string l = text.substr(pos, eol - pos);
            pos = eol + 1;
            ++line;
            const size_t c = l.find("//");
            if (c != std::string::npos)
                l.resize(c);
            std::smatch m;
            if (!std::regex_search(l, m, re))
                continue;
            RawPair p;
            p.origin = "cpp:" + it->path().filename().string() + ":" + std::to_string(line);
            if (m[3].matched)
            {
                p.vs = m[1];
                p.gs = m[2];
                p.ps = m[3];
            }
            else
            {
                p.vs = m[1];
                p.ps = m[2];
            }
            out.push_back(p);
        }
    }
}

bool AddFilePairs(const std::string& path, std::vector<RawPair>& out, std::string& err)
{
    std::string text;
    if (!ReadFile(path, text))
    {
        err = "cannot read " + path;
        return false;
    }
    size_t pos = 0, line = 0;
    while (pos < text.size())
    {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string l = text.substr(pos, eol - pos);
        pos = eol + 1;
        ++line;
        const size_t hash = l.find('#');
        if (hash != std::string::npos)
            l.resize(hash);
        RawPair p;
        p.origin = "file:" + std::to_string(line);
        size_t i = 0;
        bool any = false;
        while (i < l.size())
        {
            while (i < l.size() && isspace((unsigned char)l[i]))
                ++i;
            size_t j = i;
            while (j < l.size() && !isspace((unsigned char)l[j]))
                ++j;
            if (j == i)
                break;
            const std::string tok = l.substr(i, j - i);
            i = j;
            const size_t eq = tok.find('=');
            if (eq == std::string::npos)
            {
                err = Fmt("%s:%u: expected key=value, got '%s'", path.c_str(), unsigned(line), tok.c_str());
                return false;
            }
            const std::string k = tok.substr(0, eq), v = tok.substr(eq + 1);
            if (k == "vs") p.vs = v;
            else if (k == "ps") p.ps = v;
            else if (k == "gs") p.gs = v;
            else if (k == "ds") p.ds = v;
            else if (k == "def")
            {
                Define d;
                const size_t e2 = v.find('=');
                d.name = v.substr(0, e2);
                d.value = e2 == std::string::npos ? std::string("1") : v.substr(e2 + 1);
                p.extra.push_back(d);
            }
            else
            {
                err = Fmt("%s:%u: unknown key '%s'", path.c_str(), unsigned(line), k.c_str());
                return false;
            }
            any = true;
        }
        if (!any)
            continue;
        if (p.vs.empty() || p.ps.empty())
        {
            err = Fmt("%s:%u: a pair needs vs= and ps=", path.c_str(), unsigned(line));
            return false;
        }
        out.push_back(p);
    }
    return true;
}

// ---- compile helpers --------------------------------------------------------

const char* ProfileFor(const std::string& key)
{
    if (EndsWith(key, ".vs")) return "vs_5_0";
    if (EndsWith(key, ".ps")) return "ps_5_0";
    if (EndsWith(key, ".gs")) return "gs_5_0";
    if (EndsWith(key, ".ds")) return "ds_5_0";
    return nullptr;
}

// The entry the engine's resource manager picks from the source text
// (dx10ResourceManager_Resources.cpp); everything in r3 uses "main".
std::string EntryFor(const std::string& key, const std::string& source)
{
    std::string e = "main";
    if (EndsWith(key, ".vs"))
    {
        for (const char* n : {"main_vs_1_1", "main_vs_2_0"})
            if (source.find(n) != std::string::npos)
                e = n;
    }
    else if (EndsWith(key, ".ps"))
    {
        for (const char* n : {"main_ps_1_1", "main_ps_1_2", "main_ps_1_3", "main_ps_1_4", "main_ps_2_0"})
            if (source.find(n) != std::string::npos)
                e = n;
    }
    return e;
}

std::string DefinesKey(const DefineList& defines)
{
    std::string s;
    for (const Define& d : defines)
    {
        s += d.name;
        s += '=';
        s += d.value;
        s += ';';
    }
    return s;
}

class VfsIncludes final : public R5FxcIncludeSource
{
public:
    explicit VfsIncludes(const Vfs& vfs) : m_vfs(vfs) {}
    bool Read(const char* name, xr_vector<char>& bytes) override
    {
        std::string key, text;
        if (!m_vfs.ResolveInclude(name, key) || !m_vfs.Read(key, text))
            return false;
        bytes.assign(text.begin(), text.end());
        return true;
    }

private:
    const Vfs& m_vfs;
};

struct DxcStage
{
    bool ok = false;
    std::string error;
    std::vector<uint32_t> words;
    R5StageIface iface;
};

struct FxcStage
{
    bool ok = false;
    std::string error;
    R5FxcSignature sig;
};

enum class Status
{
    Agree,
    Retargeted,
    Unresolved,
    Failed,
};

struct Record
{
    std::string preset, origin, vs, ps, gs, ds, variant;
    Status status = Status::Failed;
    uint32_t gateMask = 0; // R5_GATE_* reasons, 0 = the engine would not ask FXC
    bool gate = false;
    bool gateMiss = false; // gate said "no FXC needed" but the pair disagrees
    R5LinkStats before, after;
    std::vector<std::string> rewrites, notes, detail;
    std::string failure;
    bool reticle = false;
    bool roundTripBad = false; // the rewritten module did not read back as the plan says
};

struct Task
{
    uint32_t pair, preset, variant;
};

struct CacheState
{
    std::mutex lock;
    std::map<std::string, std::shared_ptr<DxcStage>> dxc;
    std::map<std::string, std::shared_ptr<FxcStage>> fxc;
};
} // namespace

int RunFxcLink(const DxcShared* dxc, const Vfs& vfs, const std::vector<Preset>& presets, const FxcLinkOptions& opt)
{
    if (!r5_fxc_available())
    {
        fprintf(stderr, "error: --fxc-link needs d3dcompiler_47.dll, which cannot be loaded\n");
        return 2;
    }

    // ---- pairs
    std::vector<RawPair> raw;
    std::string err;
    AddScriptPairs(vfs, raw);
    AddUberDefferPairs(raw);
    if (!opt.srcDir.empty())
        AddCppPairs(opt.srcDir, raw);
    if (!opt.pairsFile.empty() && !AddFilePairs(opt.pairsFile, raw, err))
    {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }

    struct Resolved
    {
        RawPair raw;
        std::string vsKey, psKey, gsKey, dsKey, producerKey;
        std::vector<Variant> variants;
    };
    std::vector<Resolved> pairs;
    std::set<std::string> seen;
    uint32_t unresolved = 0, filteredOut = 0;
    for (const RawPair& p : raw)
    {
        Resolved r;
        r.raw = p;
        r.vsKey = "r3/" + StemOf(p.vs) + ".vs";
        r.psKey = "r3/" + StemOf(p.ps) + ".ps";
        if (!p.gs.empty())
            r.gsKey = "r3/" + StemOf(p.gs) + ".gs";
        if (!p.ds.empty())
            r.dsKey = "r3/" + StemOf(p.ds) + ".ds";
        if (!vfs.Find(r.vsKey) || !vfs.Find(r.psKey) || (!r.gsKey.empty() && !vfs.Find(r.gsKey)) ||
            (!r.dsKey.empty() && !vfs.Find(r.dsKey)) || r.psKey.find("_msaa") != std::string::npos ||
            r.vsKey.find("_msaa") != std::string::npos)
        {
            ++unresolved;
            continue;
        }
        if (!opt.filter.empty() && (r.vsKey + r.psKey).find(opt.filter) == std::string::npos)
        {
            ++filteredOut;
            continue;
        }
        r.producerKey = !r.gsKey.empty() ? r.gsKey : (!r.dsKey.empty() ? r.dsKey : r.vsKey);
        const std::string id = r.vsKey + "|" + r.psKey + "|" + r.gsKey + "|" + r.dsKey + "|" + DefinesKey(p.extra);
        if (!seen.insert(id).second)
            continue;
        std::string src;
        vfs.Read(r.vsKey, src);
        r.variants = VariantsFor(r.vsKey, src, opt.permute);
        pairs.push_back(std::move(r));
    }

    std::vector<Task> tasks;
    for (uint32_t i = 0; i < pairs.size(); ++i)
        for (uint32_t p = 0; p < presets.size(); ++p)
            for (uint32_t v = 0; v < pairs[i].variants.size(); ++v)
                tasks.push_back({i, p, v});

    // ---- work
    CacheState cache;
    std::vector<Record> records(tasks.size());
    std::atomic<size_t> next(0);
    std::atomic<bool> workerFailed(false);
    std::string workerError;
    std::mutex errLock;
    std::atomic<uint32_t> serialiseBad(0);
    int threads = opt.threads > 0 ? opt.threads : int(std::thread::hardware_concurrency());
    threads = std::max(1, std::min(threads, 64));
    threads = int(std::min<size_t>(size_t(threads), std::max<size_t>(1, tasks.size())));
    VfsIncludes includes(vfs);

    auto work = [&]() {
        DxcWorker worker;
        std::string werr;
        if (!worker.Init(dxc, werr))
        {
            std::lock_guard<std::mutex> g(errLock);
            workerError = werr;
            workerFailed = true;
            return;
        }
        // One stage of one define set, DXC side. Cached across pairs and variants.
        auto dxcStage = [&](const std::string& key, const DefineList& defines) -> std::shared_ptr<DxcStage> {
            const std::string id = key + "|" + DefinesKey(defines);
            {
                std::lock_guard<std::mutex> g(cache.lock);
                const auto it = cache.dxc.find(id);
                if (it != cache.dxc.end())
                    return it->second;
            }
            auto st = std::make_shared<DxcStage>();
            std::string source;
            vfs.Read(key, source);
            std::vector<uint8_t> spirv;
            std::string errors;
            const DxcWorker::Result r = worker.Compile(vfs, key, source, ProfileFor(key), defines, opt.optLevel, spirv, errors);
            if (r != DxcWorker::COMPILED)
                st->error = r == DxcWorker::BLANK ? "blank source" : "DXC: " + errors.substr(0, errors.find('\n'));
            else if (0 != spirv.size() % 4)
                st->error = "odd SPIR-V size";
            else
            {
                st->words.resize(spirv.size() / 4);
                memcpy(st->words.data(), spirv.data(), spirv.size());
                const bool outputs = !EndsWith(key, ".ps");
                st->ok = r5_spirv_stage_interface(st->words.data(), st->words.size(), outputs, st->iface);
                if (!st->ok)
                    st->error = "cannot read the SPIR-V interface";
            }
            std::lock_guard<std::mutex> g(cache.lock);
            return cache.dxc.emplace(id, st).first->second;
        };
        // FXC side, from the raw source.
        auto fxcStage = [&](const std::string& key, const DefineList& defines) -> std::shared_ptr<FxcStage> {
            const std::string id = key + "|" + DefinesKey(defines);
            {
                std::lock_guard<std::mutex> g(cache.lock);
                const auto it = cache.fxc.find(id);
                if (it != cache.fxc.end())
                    return it->second;
            }
            auto st = std::make_shared<FxcStage>();
            std::string source;
            vfs.Read(key, source);
            R5FxcDefines fd;
            for (const Define& d : defines)
                if (!d.name.empty() && !r5_fxc_skips_define(d.name.c_str()))
                    fd.emplace_back(d.name, d.value);
            xr_vector<std::pair<xr_string, uint64_t>> closure;
            xr_string e;
            const std::string entry = EntryFor(key, source);
            st->ok = r5_fxc_compile_signature(source.data(), source.size(), entry.c_str(), ProfileFor(key), fd, includes,
                                              st->sig, closure, e);
            if (!st->ok)
                st->error = "FXC: " + e.substr(0, e.find('\n'));
            else
            {
                // The engine's on-disk signature cache stores exactly this form.
                xr_vector<u8> bytes;
                R5FxcSignature back;
                r5_fxc_serialise_signature(st->sig, bytes);
                auto same = [](const xr_vector<R5FxcElement>& a, const xr_vector<R5FxcElement>& b) {
                    if (a.size() != b.size())
                        return false;
                    for (size_t i = 0; i < a.size(); ++i)
                        if (a[i].semantic != b[i].semantic || a[i].index != b[i].index || a[i].reg != b[i].reg ||
                            a[i].sysval != b[i].sysval || a[i].stream != b[i].stream || a[i].mask != b[i].mask ||
                            a[i].rw != b[i].rw)
                            return false;
                    return true;
                };
                if (!r5_fxc_deserialise_signature(bytes.data(), bytes.size(), back) || !same(back.in, st->sig.in) ||
                    !same(back.out, st->sig.out))
                    ++serialiseBad;
            }
            std::lock_guard<std::mutex> g(cache.lock);
            return cache.fxc.emplace(id, st).first->second;
        };

        for (;;)
        {
            const size_t i = next.fetch_add(1);
            if (i >= tasks.size())
                break;
            const Task& t = tasks[i];
            const Resolved& rp = pairs[t.pair];
            const Variant& var = rp.variants[t.variant];
            Record& rec = records[i];
            rec.preset = presets[t.preset].name;
            rec.origin = rp.raw.origin;
            rec.vs = rp.vsKey;
            rec.ps = rp.psKey;
            rec.gs = rp.gsKey;
            rec.ds = rp.dsKey;
            rec.variant = var.label;
            rec.reticle = rp.vsKey.find("reflex_reticle") != std::string::npos ||
                rp.psKey.find("reflex_reticle") != std::string::npos;

            const DefineList defs = MergeDefines(MergeDefines(presets[t.preset].defines, var.extra), rp.raw.extra);
            const auto up = dxcStage(rp.producerKey, defs);
            const auto px = dxcStage(rp.psKey, defs);
            if (!up->ok || !px->ok)
            {
                rec.failure = !up->ok ? rp.producerKey + ": " + up->error : rp.psKey + ": " + px->error;
                continue;
            }
            const auto fu = fxcStage(rp.producerKey, defs);
            const auto fp = fxcStage(rp.psKey, defs);
            if (!fu->ok || !fp->ok)
            {
                rec.failure = !fu->ok ? rp.producerKey + ": " + fu->error : rp.psKey + ": " + fp->error;
                continue;
            }

            rec.gateMask = r5_iface_fxc_gate(up->iface, px->iface);
            rec.gate = 0 != rec.gateMask;
            R5LinkPlan plan;
            r5_fxc_plan_link(up->iface, px->iface, fu->sig, fp->sig, plan);
            r5_fxc_compare(up->iface, px->iface, fu->sig, fp->sig, nullptr, rec.before, &rec.detail);
            // What the engine would do: it plans only behind the gate.
            const xr_vector<R5LocationRewrite> none;
            const xr_vector<R5LocationRewrite>& applied = rec.gate ? plan.rewrites : none;
            r5_fxc_compare(up->iface, px->iface, fu->sig, fp->sig, &applied, rec.after, nullptr);
            for (const R5LocationRewrite& rw : applied)
                rec.rewrites.push_back(Fmt("%s Location %u->%u (reads %s)", rw.semantic.c_str(), rw.from, rw.to,
                                           rw.source.c_str()));
            for (const xr_string& u : plan.unresolved)
                rec.notes.push_back(u);
            rec.gateMiss = !rec.gate && (!plan.rewrites.empty() || rec.before.Disagree() > 0);

            // The rewrite itself: apply it to the pixel words, read the module back, and run the engine's
            // following passes (zero-fill, pad) on the result.
            if (!applied.empty())
            {
                xr_vector<u32> moved;
                R5StageIface reread;
                R5LinkStats again;
                if (!r5_spirv_retarget_inputs(px->words.data(), px->words.size(), applied, moved) ||
                    !r5_spirv_stage_interface(moved.data(), moved.size(), false, reread) || !reread.modelled)
                    rec.roundTripBad = true;
                else
                {
                    r5_fxc_compare(up->iface, reread, fu->sig, fp->sig, nullptr, again, nullptr);
                    rec.roundTripBad = again.ok != rec.after.ok || again.Disagree() != rec.after.Disagree() ||
                        again.b != rec.after.b || again.c != rec.after.c;

                    u8 psComps[32], vsComps[32];
                    const u32 cand = r5_spirv_fragment_input_components(moved.data(), moved.size(), psComps);
                    const u32 producerOut = r5_spirv_vertex_output_locations(up->words.data(), up->words.size());
                    r5_spirv_vertex_output_components(up->words.data(), up->words.size(), vsComps);
                    xr_vector<u32> filled, padded;
                    const xr_vector<u32>* cur = &moved;
                    const u32 fill = cand & ~producerOut;
                    if (fill && r5_spirv_zero_fill_inputs(cur->data(), cur->size(), fill, filled))
                        cur = &filled;
                    if (r5_spirv_pad_narrow_inputs(cur->data(), cur->size(), vsComps, padded))
                        cur = &padded;
                    if (!opt.emitDir.empty())
                    {
                        // The preset leads the name: a --preset all run emits the same pair once per preset.
                        std::string name = rec.preset + "__" + rp.vsKey + "__" + rp.psKey;
                        for (char& c : name)
                            if (c == '/' || c == '\\' || c == ':')
                                c = '-';
                        name += (var.label.empty() ? "" : "." + var.label) + ".ps.spv";
                        if (FILE* f = fopen((opt.emitDir + "\\" + name).c_str(), "wb"))
                        {
                            fwrite(cur->data(), 4, cur->size(), f);
                            fclose(f);
                        }
                    }
                }
            }
            if (!applied.empty())
                rec.status = Status::Retargeted;
            else if (rec.before.Disagree() > 0 || !plan.unresolved.empty() || rec.gateMiss)
                rec.status = Status::Unresolved;
            else
                rec.status = Status::Agree;
            if (rec.gateMiss && !plan.rewrites.empty())
                for (const R5LocationRewrite& rw : plan.rewrites)
                    rec.notes.push_back(Fmt("GATE MISS would move %s Location %u->%u", rw.semantic.c_str(), rw.from, rw.to));
        }
    };

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    for (int i = 0; i < threads; ++i)
        pool.emplace_back(work);
    for (std::thread& th : pool)
        th.join();
    if (workerFailed)
    {
        fprintf(stderr, "error: %s\n", workerError.c_str());
        return 2;
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    // ---- report
    uint32_t cnt[4] = {};
    R5LinkStats before, after, beforeRetargeted, afterRetargeted;
    auto add = [](R5LinkStats& a, const R5LinkStats& b) {
        a.ok += b.ok; a.a1 += b.a1; a.a1u += b.a1u; a.a2 += b.a2; a.b += b.b; a.c += b.c;
    };
    uint32_t gateFired = 0, gateMisses = 0, retargetedStillBad = 0, reticleBad = 0, fxcFail = 0, roundTripBad = 0;
        // Per gate reason (R5_GATE_SLOT, _BUILTIN, _INTERP): records it fired on, and, for the builtin
        // and interpolation reasons, the records it alone brought to FXC (the slot test did not
        // fire), by what the plan then made of them.
    static const uint32_t kReasons[3] = {R5_GATE_SLOT, R5_GATE_BUILTIN, R5_GATE_INTERP};
    uint32_t reasonFired[3] = {}, reasonOnly[3][3] = {};
    uint32_t withGs = 0, withDs = 0;
    // collapse records that read identically (variants, repeated origins)
    struct Group
    {
        Record first;
        uint32_t records = 0;
        std::set<std::string> origins;
    };
    std::map<std::string, Group> retargeted, unresolvedGroups, failures;
    uint32_t reticleSeen = 0, reticleAgree = 0;
    for (const Record& r : records)
    {
        ++cnt[int(r.status)];
        if (r.status == Status::Failed)
        {
            ++fxcFail;
            Group& g = failures[r.vs + " -> " + r.ps + (r.gs.empty() ? "" : " gs=" + r.gs) + (r.ds.empty() ? "" : " ds=" + r.ds) + ": " + r.failure];
            if (!g.records++)
                g.first = r;
            g.origins.insert(r.origin);
            continue;
        }
        withGs += r.gs.empty() ? 0 : 1;
        withDs += r.ds.empty() ? 0 : 1;
        add(before, r.before);
        add(after, r.after);
        gateFired += r.gate ? 1 : 0;
        gateMisses += r.gateMiss ? 1 : 0;
        for (int k = 0; k < 3; ++k)
        {
            if (!(r.gateMask & kReasons[k]))
                continue;
            ++reasonFired[k];
            if (k > 0 && !(r.gateMask & R5_GATE_SLOT))
                ++reasonOnly[k][int(r.status)];
        }
        roundTripBad += r.roundTripBad ? 1 : 0;
        if (r.reticle)
        {
            ++reticleSeen;
            if (r.status == Status::Agree)
                ++reticleAgree;
            else
                ++reticleBad;
        }
        const std::string id = "[" + r.preset + "] " + r.vs.substr(3) + " -> " + r.ps.substr(3) +
            (r.gs.empty() ? "" : " gs=" + r.gs.substr(3)) + (r.ds.empty() ? "" : " ds=" + r.ds.substr(3));
        if (r.status == Status::Retargeted)
        {
            add(beforeRetargeted, r.before);
            add(afterRetargeted, r.after);
            if (r.after.Disagree() > 0 || r.after.Disagree() > r.before.Disagree())
                ++retargetedStillBad;
            Group& g = retargeted[id];
            if (!g.records++)
                g.first = r;
            g.origins.insert(r.origin);
        }
        else if (r.status == Status::Unresolved)
        {
            Group& g = unresolvedGroups[id + (r.variant.empty() ? "" : " (" + r.variant + ")")];
            if (!g.records++)
                g.first = r;
            g.origins.insert(r.origin);
        }
    }

    std::string rep;
    rep += Fmt("r5_shader_validator --fxc-link: %u pairs (%u names unresolved in the VFS, %u filtered), %u presets, "
               "%u records, %d threads, %.1f s\n",
               unsigned(pairs.size()), unresolved, filteredOut, unsigned(presets.size()), unsigned(records.size()),
               threads, seconds);
    rep += "expectation: after the retarget every consumed component FXC links to a written producer component\n"
           "is delivered by the same element (a1/a1u/a2 = 0 for retargeted pairs), pairs that agree are untouched\n"
           "(models_reflex_reticle: agree, no retarget), and no pair the gate skips disagrees (gate misses = 0)\n";

    auto printGroups = [&](const char* title, std::map<std::string, Group>& groups, bool showRewrites) {
        rep += Fmt("\n== %s (%u) ==\n", title, unsigned(groups.size()));
        for (auto& kv : groups)
        {
            const Group& g = kv.second;
            rep += kv.first + Fmt("  [%u record(s), from %s%s]\n", g.records, g.origins.begin()->c_str(),
                                  g.origins.size() > 1 ? ", ..." : "");
            if (showRewrites)
            {
                for (const std::string& s : g.first.rewrites)
                    rep += "      moved " + s + "\n";
                rep += Fmt("      disagreeing components (a1+a1u+a2): before %u, after %u  (b %u c %u -> b %u c %u)\n",
                           g.first.before.Disagree(), g.first.after.Disagree(), g.first.before.b, g.first.before.c,
                           g.first.after.b, g.first.after.c);
            }
            else
                rep += Fmt("      disagreeing components: %u (gate %s%s)\n", g.first.before.Disagree(),
                           g.first.gate ? "fired: " : "did not fire",
                           g.first.gate ? r5_iface_gate_describe(g.first.gateMask).c_str() : "");
            for (const std::string& s : g.first.notes)
                rep += "      " + s + "\n";
            if (opt.verbose || !showRewrites)
                for (const std::string& s : g.first.detail)
                    rep += "      " + s + "\n";
        }
    };
    printGroups("retargeted", retargeted, true);
    printGroups("unresolved (not moved, still disagreeing or listing unresolved inputs)", unresolvedGroups, false);
    rep += Fmt("\n== stages that did not compile (%u records) ==\n", fxcFail);
    const size_t failShown = opt.verbose ? failures.size() : std::min<size_t>(failures.size(), 15);
    size_t listed = 0;
    for (const auto& kv : failures)
    {
        if (listed++ >= failShown)
            break;
        rep += kv.first + Fmt("  [%u]\n", kv.second.records);
    }
    if (failures.size() > failShown)
        rep += Fmt("... %u more (-v lists all)\n", unsigned(failures.size() - failShown));

    rep += "\n== components (consumed pixel components, all compiled records) ==\n";
    auto row = [&](const char* label, const R5LinkStats& s) {
        rep += Fmt("%-34s ok %6u | a1 %3u a1u %3u a2 %3u (a = %3u) | b %3u | c %3u\n", label, s.ok, s.a1, s.a1u, s.a2,
                   s.Disagree(), s.b, s.c);
    };
    row("before (DXC Locations as today)", before);
    row("after  (engine retarget applied)", after);
    row("retargeted pairs, before", beforeRetargeted);
    row("retargeted pairs, after", afterRetargeted);

    rep += "\n== summary ==\n";
    rep += Fmt("records: agree %u | retargeted %u | unresolved %u | failed %u    (gate fired on %u records)\n",
               cnt[int(Status::Agree)], cnt[int(Status::Retargeted)], cnt[int(Status::Unresolved)],
               cnt[int(Status::Failed)], gateFired);
    rep += Fmt("producer stage of the compiled records: %u vertex, %u geometry, %u domain\n",
               unsigned(records.size()) - fxcFail - withGs - withDs, withGs, withDs);
    rep += Fmt("gate reasons (records): slot %u | builtin-order %u | interpolation %u\n", reasonFired[0], reasonFired[1],
               reasonFired[2]);
    rep += "gate fired by a newer reason alone (the engine asked FXC for these only since that reason existed):\n";
    for (int k = 1; k < 3; ++k)
        rep += Fmt("  %-14s %3u records: %u retargeted, %u unresolved, %u agree (FXC asked, nothing to do)\n",
                   k == 1 ? "builtin-order" : "interpolation",
                   reasonOnly[k][int(Status::Agree)] + reasonOnly[k][int(Status::Retargeted)] +
                       reasonOnly[k][int(Status::Unresolved)],
                   reasonOnly[k][int(Status::Retargeted)], reasonOnly[k][int(Status::Unresolved)],
                   reasonOnly[k][int(Status::Agree)]);
    rep += Fmt("gate misses (gate said agree, pair disagrees): %u\n", gateMisses);
    rep += Fmt("retargeted records that still disagree after the move: %u\n", retargetedStillBad);
    rep += Fmt("retargeted records whose rewritten module does not read back as planned: %u\n", roundTripBad);
    rep += Fmt("FXC signatures that do not survive the on-disk cache form: %u\n", serialiseBad.load());
    rep += Fmt("models_reflex_reticle records: %u seen, %u agree with no retarget, %u not\n", reticleSeen,
               reticleAgree, reticleBad);
    const bool failed = retargetedStillBad > 0 || reticleBad > 0 || gateMisses > 0 || roundTripBad > 0 ||
        serialiseBad.load() > 0 ||
        (after.Disagree() > before.Disagree());
    rep += Fmt("RESULT: %s\n", failed ? "FAIL" : "PASS");
    fputs(rep.c_str(), stdout);
    return failed ? 1 : 0;
}

} // namespace r5v
