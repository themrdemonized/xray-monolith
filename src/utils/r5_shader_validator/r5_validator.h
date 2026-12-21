// r5_validator.h : declarations shared by the offline R5 shader validator.
//
// Everything here is standalone: no xrCore, no xrRender, no Vulkan device.
// The engine sources it compiles are vkShaderShim.cpp (see
// r5_standalone_shim.h), vkInterfaceFill.cpp and r5_hdr10_screenshot.cpp.

#pragma once

#include "r5_standalone_shim.h"
#include "vkBindingLayout.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace r5v
{

// ---------------------------------------------------------------------------
// text / file helpers
// ---------------------------------------------------------------------------
// Lower case, '\\' -> '/', leading "./" stripped: the VFS key spelling.
std::string ToLowerSlash(const std::string& s);
bool ReadFile(const std::string& path, std::string& out);
bool EndsWith(const std::string& s, const char* suffix);
// printf into a std::string (1 KiB cap).
std::string Fmt(const char* format, ...);

// ---------------------------------------------------------------------------
// VFS: the shader tree the engine would see, as key -> real file.
//   key = path under gamedata\shaders, lower case, '/' separators ("r3/common.h").
// Layers are applied in call order, a later layer replacing an earlier file.
// Read-only once built, so workers share it without locking.
// ---------------------------------------------------------------------------
struct VfsStats
{
    uint32_t baseFiles = 0;
    uint32_t vfsEntries = 0;     // gamedata\shaders lines seen in vfs.txt
    uint32_t fromMods = 0;       // of those, resolved to a mod file
    uint32_t missing = 0;        // owner folder or file not on disk
    std::vector<std::string> missingSample;
    uint32_t overlayFiles = 0;
};

class Vfs
{
public:
    // The unpacked shaders.db0 tree. Accepts the shaders root itself, or a
    // directory above it (gamedata, or one holding shaders\).
    bool AddBase(const std::string& dir, VfsStats& st, std::string& err);
    // vfs.txt from the MO2 VFS dump: "Data\<path>\t(<winning mod>)" per line.
    // Winners other than "(data)" resolve to <modsDir>\<mod>\gamedata\shaders.
    bool AddVfsTxt(const std::string& vfsPath, const std::string& modsDir, VfsStats& st, std::string& err);
    // A directory laid out like gamedata\shaders (or holding gamedata\shaders).
    bool AddOverlay(const std::string& dir, VfsStats& st, std::string& err);

    // nullptr when absent. `key` must already be in key spelling.
    const std::string* Find(const std::string& key) const;
    // Reads the file for `key`. realPath, when given, receives where it came from.
    bool Read(const std::string& key, std::string& out, std::string* realPath = nullptr) const;
    // Include resolution as the engine does it: "r3/<name>" first, then "<name>".
    bool ResolveInclude(const std::string& includeName, std::string& outKey) const;

    // Keys ending in one of `exts` (".ps", ".vs", ...), sorted.
    std::vector<std::string> KeysWithExt(const char* const* exts, size_t extCount) const;
    size_t Size() const { return m_files.size(); }

private:
    void AddTree(const std::string& root, uint32_t& counter);
    std::unordered_map<std::string, std::string> m_files;
};

// ---------------------------------------------------------------------------
// .s scripts: shader:begin("<vs>", "<ps>"[, "<gs>"])
// ---------------------------------------------------------------------------
struct PassPair
{
    std::string script; // VFS key of the .s file
    std::string vs;
    std::string ps;
    std::string gs;
    uint32_t line = 0;
};
void ParseScriptPairs(const std::string& scriptKey, const std::string& text, std::vector<PassPair>& out);

// ---------------------------------------------------------------------------
// Define presets (mirror of r5_build_shader_defines for typical setups)
// ---------------------------------------------------------------------------
struct Define
{
    std::string name;
    std::string value;
};
typedef std::vector<Define> DefineList;

struct Preset
{
    std::string name;
    DefineList defines;
};
// selector: vanilla | gamma-sss23 | gamma-bloom | sss24 | smap-buckets | all
bool BuildPresets(const std::string& selector, std::vector<Preset>& out, std::string& err);

// One compile permutation of a shader on top of a preset (skinning, tessellation, ...).
struct Variant
{
    std::string label; // "" for the base permutation
    DefineList extra;
};
// The permutations worth compiling for `key`. `permute` off gives the base only.
std::vector<Variant> VariantsFor(const std::string& key, const std::string& source, bool permute);

// `extra` applied over `base`: same name replaces, an empty value removes.
DefineList MergeDefines(const DefineList& base, const DefineList& extra);

// ---------------------------------------------------------------------------
// reflection results
// ---------------------------------------------------------------------------
enum Severity
{
    SEV_INFO = 0,
    SEV_WARN = 1,
    SEV_FAIL = 2,
};

struct Issue
{
    Severity sev = SEV_INFO;
    std::string text;
};

// Base scalar type of a stage input/output, for the cross-stage check.
enum IoBase : uint32_t
{
    IO_FLOAT = 0,
    IO_SINT = 1,
    IO_UINT = 2,
    IO_OTHER = 3,
};

struct IoVar
{
    uint32_t location = 0;
    uint32_t base = IO_FLOAT;
    uint32_t comps = 4;
    std::string semantic; // normalised: upper case, explicit index
};

struct StageInfo
{
    bool compiled = false;
    bool blank = false;        // 0-byte / whitespace-only source: skipped, not failed
    std::string compileError;  // DXC's text on failure
    std::vector<IoVar> inputs;
    std::vector<IoVar> outputs;
    uint32_t set0Descriptors = 0;
    uint32_t svTargets = 0;    // highest SV_Target slot + 1 (pixel stage)
    uint32_t drops = 0;        // bindings reflection would silently drop
    std::vector<Issue> issues;
};

// Parses `spv` with spirv-reflect and fills `out` (inputs/outputs/issues/...).
// FALSE when the module does not parse; `err` says why.
bool ReflectSpirv(const std::vector<uint8_t>& spv, R5_VK_StageOrdinal stage, StageInfo& out, std::string& err);

// VS outputs against PS inputs, as the pipeline would see them
// (VUID-VkGraphicsPipelineCreateInfo-Input-08743 and friends).
void CrossStageCheck(const StageInfo& vs, const StageInfo& ps, std::vector<Issue>& out);

// Combined descriptor count over the stages of one pass (max_push_descriptors).
static const uint32_t MAX_SET0_DESCRIPTORS = 32;

// ---------------------------------------------------------------------------
// DXC
// ---------------------------------------------------------------------------
struct DxcShared;

// Loads dxcompiler.dll (explicitPath, else beside the exe, else the process
// search path, else %VULKAN_SDK%\Bin) and probes the optional flags.
DxcShared* LoadDxc(const std::string& explicitPath, std::string& err);
void UnloadDxc(DxcShared* shared);
const std::string& DxcPath(const DxcShared* shared);
bool DxcAcceptsUnknownImageFormat(const DxcShared* shared);

class DxcWorker
{
public:
    DxcWorker();
    ~DxcWorker();
    DxcWorker(const DxcWorker&) = delete;
    DxcWorker& operator=(const DxcWorker&) = delete;

    bool Init(const DxcShared* shared, std::string& err);

    enum Result
    {
        COMPILED = 0,
        BLANK = 1,    // empty / whitespace-only source: no DXC call
        FAILED_COMPILE = 2,
    };

    // Shims `source` (top level), then compiles with the engine's canonical
    // DXC arguments. `vfs` resolves #include as the engine does. `optLevel`
    // 0..3 replaces the canonical -O3. spirv receives the module on COMPILED.
    Result Compile(const Vfs& vfs, const std::string& shaderName, const std::string& source,
                   const char* targetProfile, const DefineList& defines, int optLevel,
                   std::vector<uint8_t>& spirv, std::string& errors);

private:
    struct Impl;
    Impl* m_impl;
};

// ---------------------------------------------------------------------------
// self test (r5_selftest.cpp). Returns the number of failed checks. `dxc` may
// be null: the live-DXC checks are then skipped and reported as skipped.
// ---------------------------------------------------------------------------
int RunSelfTest(const DxcShared* dxc);

// Mutes Msg() (the shim's log) - used while the self test provokes rules on purpose.
void SetQuietLog(bool quiet);

// ---------------------------------------------------------------------------
// --fxc-link (r5_fxc_link.cpp): FXC register linkage against DXC Locations for
// every vertex/geometry/domain -> pixel pair, with the engine's own retarget
// code. Returns 0 pass, 1 expectation broken, 2 setup error.
// ---------------------------------------------------------------------------
struct FxcLinkOptions
{
    std::string pairsFile; // extra pairs, one `vs=<n> ps=<n> [gs=<n>] [ds=<n>] [def=NAME=VALUE]` per line
    std::string srcDir;    // scanned for r_Pass("vs", "ps"[, "gs"]) literals (the engine's src\Layers)
    std::string filter;    // only pairs whose vs or ps path contains this
    std::string emitDir;   // receives the pixel module of every retargeted pair after retarget + fill + pad (for spirv-val),
                           // as <preset>__<vs>__<ps>[.<variant>].ps.spv
    int threads = 0;
    int optLevel = 3;
    bool permute = false;  // also the vertex shader's SKIN_n / TESS_* / HBAO variants
    bool verbose = false;
};
int RunFxcLink(const DxcShared* dxc, const Vfs& vfs, const std::vector<Preset>& presets, const FxcLinkOptions& opt);

} // namespace r5v
