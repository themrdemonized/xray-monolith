// vkShaderModules.cpp - VK_HW's shader-module layer: SPIR-V word-stream scans
// (discard / shading-rate / stage / fragment-output queries), FXC register linkage
// (shader origins, signatures, link plans), CreateShaderModule and the module registry
// with its retire-and-destroy path.

#include "stdafx.h"
#include "vkHW.h"
#include "vkPipeline.h" // PipelineManagerVK.PurgeModule on module destroy
#include "vkConstantTable.h" // RemapGraphicsSets on the way into vkCreateShaderModule
#include "vkBarrier.h"
#include "vkGpuPhaseTimer.h"
#include "vkGpuProfiler.h"
#include "vkInterfaceFill.h" // VS->PS interface scan at module creation, zero-fill at pipeline build
#include "vkShaderCache.h" // include resolution and atomic writes for the FXC signature cache
#include "vkRenderTarget.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkTexture.h"
#include "vkLog.h"
#include "vkStreamline.h"
#include "vkDraw.h"
#include "vkFeatureBits.h"
#include "vkHash.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/xrRender_console.h" // ps_r4_hdr10_on
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

// ---------------------------------------------------------------------------
// Raw SPIR-V word-stream scan for OpKill/OpTerminateInvocation/OpDemoteToHelperInvocation(EXT) plus a
// BuiltIn FragDepth decoration: can this module ever discard a fragment or write its depth? Not a general
// SPIR-V walker: only the header layout and the opcode/decoration forms this decision needs.
//
// A depth-only smap scope binds zero colour attachments, so a pixel shader that never discards and never
// writes depth has no observable effect there and its stage can be dropped (the "return 0" shadow
// shaders). One that discards (alpha-tested foliage/detail casters) MUST keep running: clip()/discard
// stops a killed texel writing depth, so dropping it would shadow those casters as fully opaque. An
// SV_Depth writer (models_scope_zwrite.ps) is likewise the draw's depth output through BuiltIn FragDepth.
//
// The "discard" name (also in ModuleHasDiscard) stands for "has a depth-visible effect"; every caller is
// in vkPipeline.cpp and asks the omit-or-keep question.
static bool r5_spirv_has_discard(const void* spv, size_t spv_size)
{
	// Header is 5 words (20 bytes); anything shorter cannot hold one instruction.
	if (!spv || spv_size < 20)
		return false;

	const u32* words = (const u32*)spv;
	const size_t word_count_total = spv_size / 4;
	size_t i = 5;   // skip magic, version, generator, bound, schema
	while (i < word_count_total)
	{
		const u32 op_word = words[i];
		const u32 opcode = op_word & 0xFFFFu;
		const u32 instr_words = op_word >> 16;
		if (0 == instr_words)
			break;   // malformed stream - stop rather than loop forever
		if (252 == opcode ||    // SpvOpKill
		    4416 == opcode ||   // SpvOpTerminateInvocation
		    5380 == opcode)     // SpvOpDemoteToHelperInvocation(EXT)
			return true;
		// SpvOpDecorate <target> BuiltIn FragDepth: words are [op|count, target, decoration, builtin].
		// Decoration 11 = BuiltIn, built-in 22 = FragDepth.
		if (71 == opcode && instr_words >= 4 && i + 3 < word_count_total &&
		    11 == words[i + 2] && 22 == words[i + 3])
			return true;
		i += instr_words;
	}
	return false;
}

// What a module does with per-primitive shading rate. `declares` is true when it needs the
// FragmentShadingRateKHR capability: it declares the capability, or decorates a variable or a struct
// member with the PrimitiveShadingRateKHR or ShadingRateKHR built-in. `writes` is true when it decorates
// something with PrimitiveShadingRateKHR, which is what HLSL SV_ShadingRate becomes in a vertex shader.
struct R5ShadingRateUse
{
	bool declares = false;
	bool writes = false;
};

static R5ShadingRateUse r5_spirv_shading_rate_use(const void* spv, size_t spv_size)
{
	constexpr u32 k_capability_fragment_shading_rate = 4422;
	constexpr u32 k_builtin_primitive_shading_rate = 4432;
	constexpr u32 k_builtin_shading_rate = 4444;

	R5ShadingRateUse use;
	if (!spv || spv_size < 20)
		return use;

	const u32* words = (const u32*)spv;
	const size_t word_count_total = spv_size / 4;
	size_t i = 5;   // past the header
	while (i < word_count_total)
	{
		const u32 opcode = words[i] & 0xFFFFu;
		const u32 instr_words = words[i] >> 16;
		if (0 == instr_words)
			break;
		// SpvOpCapability <capability>.
		if (17 == opcode && instr_words >= 2 && i + 1 < word_count_total &&
		    k_capability_fragment_shading_rate == words[i + 1])
			use.declares = true;
		// SpvOpDecorate <target> BuiltIn <builtin> and SpvOpMemberDecorate <struct> <member> BuiltIn
		// <builtin>; decoration 11 = BuiltIn. Members are what DXC emits for a built-in inside a
		// stage-output struct.
		u32 builtin = 0;
		if (71 == opcode && instr_words >= 4 && i + 3 < word_count_total && 11 == words[i + 2])
			builtin = words[i + 3];
		else if (72 == opcode && instr_words >= 5 && i + 4 < word_count_total && 11 == words[i + 3])
			builtin = words[i + 4];
		if (k_builtin_primitive_shading_rate == builtin)
			use.declares = use.writes = true;
		else if (k_builtin_shading_rate == builtin)
			use.declares = true;
		i += instr_words;
	}
	return use;
}

// The stage this module declares, read out of its own OpEntryPoint. Read from the words rather than passed
// in because CreateShaderModule is the single funnel every stage arrives through and its callers (the
// shared shader traits, R5's create_shader_vk family, the fluid/output-grade/render-target embedded
// shaders) share no parameter that could carry it. Same walk shape and non-general-walker caveat as
// r5_spirv_has_discard.
// "n/a" when no OpEntryPoint is reachable: a truncated or malformed stream, which is what
// VUID-VkShaderModuleCreateInfo-pCode-08740 reports, so the absence is the finding and must not read as a
// stage.
static LPCSTR r5_spirv_stage_name(const void* spv, size_t spv_size)
{
	if (!spv || spv_size < 20)
		return "n/a";

	const u32* words = (const u32*)spv;
	const size_t word_count_total = spv_size / 4;
	size_t i = 5;   // skip magic, version, generator, bound, schema
	while (i < word_count_total)
	{
		const u32 op_word = words[i];
		const u32 opcode = op_word & 0xFFFFu;
		const u32 instr_words = op_word >> 16;
		if (0 == instr_words)
			break;   // malformed stream: stop rather than loop forever
		// SpvOpEntryPoint. Word 1 is the execution model; entry points are declared before any function
		// body, so the first one found is this module's stage.
		if (15 == opcode && instr_words >= 2 && i + 1 < word_count_total)
		{
			switch (words[i + 1])
			{
			case 0: return "vertex";
			case 1: return "tess_control";
			case 2: return "tess_eval";
			case 3: return "geometry";
			case 4: return "fragment";
			case 5: return "compute";
			default: return "other";
			}
		}
		i += instr_words;
	}
	return "n/a";
}

// Colour output locations a fragment module writes, from its own words: bit L set = an Output-class
// OpVariable decorated Location L (an OpTypeArray of outputs sets every location it covers). Returns ~0u
// (unknown, never mask) for a non-fragment module, a malformed stream, an Output variable that is neither
// Location- nor BuiltIn-decorated, a struct-typed output (member locations are not modelled) or an array
// whose length is not an OpConstant. DXC emits one scalar/vector Output variable per SV_Target, so the
// corpus stays within the modelled shapes; anything else degrades to "do not mask". Same
// non-general-walker caveat as r5_spirv_has_discard: the scan does not rely on the logical layout (every
// annotation before every type and variable); it walks the stream a few times (outputs are a handful).
static u32 r5_spirv_fragment_outputs(const void* spv, size_t spv_size)
{
	constexpr u32 k_unknown = ~0u;
	if (!spv || spv_size < 20)
		return k_unknown;
	const u32* words = (const u32*)spv;
	const size_t total = spv_size / 4;

	// Walks every instruction; fn(index, opcode, instr_words) returns false to stop.
	auto walk = [&](auto&& fn) -> bool
	{
		size_t i = 5;
		while (i < total)
		{
			const u32 instr_words = words[i] >> 16;
			if (0 == instr_words || instr_words > total - i)
				return false; // malformed
			if (!fn(i, words[i] & 0xFFFFu, instr_words))
				return true;
			i += instr_words;
		}
		return true;
	};

	// Execution model of the first entry point: 4 = Fragment.
	u32 exec_model = ~0u;
	if (!walk([&](size_t i, u32 op, u32 n) {
		if (15 == op && n >= 2) { exec_model = words[i + 1]; return false; }
		return true;
	}) || 4 != exec_model)
		return k_unknown;

	u32 mask = 0;
	bool ok = true;
	if (!walk([&](size_t i, u32 op, u32 n) {
		// OpVariable [op|n, resultType, resultId, storageClass, ...]; 3 = Output.
		if (59 != op || n < 4 || 3 != words[i + 3])
			return true;
		const u32 var_type = words[i + 1];
		const u32 var_id = words[i + 2];

		// Its decorations: Location (30) or BuiltIn (11).
		u32 location = ~0u;
		bool builtin = false;
		walk([&](size_t j, u32 dop, u32 dn) {
			if (71 == dop && dn >= 3 && words[j + 1] == var_id)
			{
				if (30 == words[j + 2] && dn >= 4)
					location = words[j + 3];
				else if (11 == words[j + 2])
					builtin = true;
			}
			return true;
		});
		if (builtin)
			return true; // FragDepth / SampleMask: not a colour attachment write
		if (~0u == location)
		{
			ok = false;
			return false;
		}

		// Pointee of the pointer type: OpTypePointer [op|n, resultId, storageClass, type].
		u32 pointee = 0;
		walk([&](size_t j, u32 pop, u32 pn) {
			if (32 == pop && pn >= 4 && words[j + 1] == var_type)
			{
				pointee = words[j + 3];
				return false;
			}
			return true;
		});
		if (0 == pointee)
		{
			ok = false;
			return false;
		}

		// Locations covered: 1, or the OpTypeArray length (an OpConstant).
		u32 count = 1;
		u32 length_id = 0;
		bool is_struct = false;
		walk([&](size_t j, u32 top, u32 tn) {
			if (tn >= 2 && words[j + 1] == pointee)
			{
				if (28 == top && tn >= 4)
					length_id = words[j + 3]; // OpTypeArray [op|n, resultId, elemType, lengthId]
				else if (30 == top)
					is_struct = true;          // OpTypeStruct
				return false;
			}
			return true;
		});
		if (is_struct)
		{
			ok = false;
			return false;
		}
		if (length_id)
		{
			count = 0;
			walk([&](size_t j, u32 cop, u32 cn) {
				// OpConstant [op|n, resultType, resultId, value...]
				if (43 == cop && cn >= 4 && words[j + 2] == length_id)
				{
					count = words[j + 3];
					return false;
				}
				return true;
			});
		}
		if (0 == count || count > 32 || location >= 32 || location + count > 32)
		{
			ok = false;
			return false;
		}
		for (u32 k = 0; k < count; ++k)
			mask |= 1u << (location + k);
		return true;
	}))
		return k_unknown;
	return ok ? mask : k_unknown;
}

// ---------------------------------------------------------------------------
// FXC register linkage: where each module came from (NoteShaderOrigin), FXC's signatures of that source,
// and the Location plan per (producer, pixel) pair of SPIR-V modules. The rule itself lives in
// vkInterfaceFill.cpp, which the offline validator compiles too (--fxc-link).
//
// Only the Windows D3D11 compiler is asked, as the D3D11 renderer would: raw source text (never the DXC
// shim's copy), the shader's own define set minus the two defines only R5 passes, entry and a 5_0
// profile. Without d3dcompiler_47.dll, or when a compile fails, a pair keeps DXC's declaration-order
// Locations.
// ---------------------------------------------------------------------------
namespace
{
struct FxcOrigin
{
	xr_string name;
	xr_string entry;
	xr_string profile;
	std::shared_ptr<const xr_string> source;       // the raw HLSL, shared by every define set of one file
	std::shared_ptr<const R5FxcDefines> defines;   // shared by every shader built with one define set
	uint64_t key = 0;                              // identity of everything FXC reads except the includes
};

struct FxcSignatureResult
{
	std::shared_ptr<const R5FxcSignature> sig; // null = the compile failed
};

struct FxcLinkState
{
	std::mutex tables;  // guards the maps below
	std::mutex resolve; // one plan resolution, hence one FXC compile, at a time
	std::unordered_map<uint64_t, std::shared_ptr<const FxcOrigin>> origins;        // SPIR-V hash -> origin
	std::unordered_map<uint64_t, std::shared_ptr<const xr_string>> sources;        // source hash -> text
	std::unordered_map<uint64_t, std::shared_ptr<const R5FxcDefines>> define_sets; // defines hash -> set
	std::unordered_map<uint64_t, std::shared_ptr<const FxcSignatureResult>> signatures; // origin key -> signature
	// (producer SPIR-V hash, pixel SPIR-V hash) -> plan; null = no rewrite (agrees, unresolved, or no
	// origin): remembered so the answer is one lookup.
	std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<const R5LinkPlan>> plans;

	std::atomic<u32> pairs_retargeted{0}, pairs_unresolved{0}, pairs_no_origin{0};
	std::atomic<u32> pipelines_retargeted{0}, pipelines_filled_after_ds_gs{0};
	std::atomic<u32> fxc_compiles{0}, fxc_cache_hits{0}, fxc_failures{0};
	std::atomic<u32> gate_builtin{0}, gate_interp{0}, inputs_parked{0};
	std::atomic<u64> summary_seen{0}, summary_logged{0}, summary_changed_at{0};
};

//	Never destroyed: a prewarm worker may still be inside a pipeline build while static destructors run at
//	exit.
FxcLinkState& Fxc()
{
	static FxcLinkState* s = new FxcLinkState;
	return *s;
}

//	R4's includer (class `includer` in r4.cpp) over the engine's shader VFS.
class EngineFxcIncludes final : public R5FxcIncludeSource
{
public:
	bool Read(const char* name, xr_vector<char>& bytes) override
	{
		string_path full;
		if (!VK_ShaderCache::ResolveInclude(name, full))
			return false;
		IReader* file = FS.r_open(full);
		if (!file)
			return false;
		const char* p = static_cast<const char*>(file->pointer());
		bytes.assign(p, p + file->length());
		FS.r_close(file);
		return true;
	}
};

constexpr char k_fxc_sig_magic[8] = {'R', '5', 'F', 'X', 'S', 'I', 'G', '1'};

void r5_fxc_sig_path(uint64_t key, string_path& path)
{
	FS.update_path(path, "$app_data_root$", "shaders_cache\\vk\\fxc\\");
	char name[32];
	xr_sprintf(name, sizeof(name), "%016llx.sig", (unsigned long long)key);
	xr_strcat(path, name);
}

//	Most includes one record names. A compile of one shader opens each header the closure reaches, and the
//	closure is not deduplicated by every writer, so the cap is far above a real count.
constexpr u32 k_fxc_max_includes = 4096;

//	On-disk record: magic, origin key, the includes the compile opened as (name, hash of bytes), the
//	signature, then a hash of everything before it. Any mismatch, including an include file that changed
//	since, is a miss.
bool r5_fxc_load_signature(const FxcOrigin& o, R5FxcSignature& sig)
{
	string_path path;
	r5_fxc_sig_path(o.key, path);
	FILE* f = fopen(path, "rb");
	if (!f)
		return false;
	xr_vector<u8> data;
	fseek(f, 0, SEEK_END);
	const long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	bool read_ok = len > 24 && len < (4 << 20);
	if (read_ok)
	{
		data.resize(size_t(len));
		read_ok = 1 == fread(data.data(), data.size(), 1, f);
	}
	fclose(f);
	if (!read_ok)
		return false;

	size_t at = 0;
	auto get = [&](void* dst, size_t n) {
		if (at + n > data.size())
			return false;
		memcpy(dst, data.data() + at, n);
		at += n;
		return true;
	};
	char magic[8];
	uint64_t key = 0, trailer = 0;
	u32 includes_n = 0;
	if (!get(magic, 8) || 0 != memcmp(magic, k_fxc_sig_magic, 8) || !get(&key, 8) || key != o.key)
		return false;
	//	A torn or corrupt record is rejected here, before any include is resolved or hashed from the VFS.
	memcpy(&trailer, data.data() + data.size() - 8, 8);
	if (trailer != r5_fxc_hash(R5_FXC_HASH_SEED, data.data(), data.size() - 8))
		return false;
	if (!get(&includes_n, 4) || includes_n > k_fxc_max_includes)
		return false;
	for (u32 i = 0; i < includes_n; ++i)
	{
		u32 name_len = 0;
		uint64_t hash = 0;
		char name[260];
		if (!get(&name_len, 4) || name_len == 0 || name_len >= sizeof(name) || !get(name, name_len) || !get(&hash, 8))
			return false;
		name[name_len] = 0;
		//	FileHash is FNV-1a-64 from the same seed as r5_fxc_hash, and remembers each file once per run, so a
		//	header named by many records, or twice by one, is read once and InvalidateSources reaches it.
		string_path full;
		uint64_t now = 0;
		if (!VK_ShaderCache::ResolveInclude(name, full) || !VK_ShaderCache::FileHash(full, nullptr, 0, now) || now != hash)
			return false;
	}
	u32 sig_size = 0;
	if (!get(&sig_size, 4) || at + sig_size + 8 != data.size())
		return false;
	return r5_fxc_deserialise_signature(data.data() + at, sig_size, sig);
}

void r5_fxc_store_signature(const FxcOrigin& o, const xr_vector<std::pair<xr_string, uint64_t>>& closure,
                            const R5FxcSignature& sig)
{
	//	A record with more includes than a load accepts would never be read back.
	if (closure.size() > k_fxc_max_includes)
		return;
	xr_vector<u8> out;
	auto put = [&](const void* src, size_t n) {
		const u8* p = static_cast<const u8*>(src);
		out.insert(out.end(), p, p + n);
	};
	put(k_fxc_sig_magic, 8);
	put(&o.key, 8);
	const u32 n = u32(closure.size());
	put(&n, 4);
	for (const auto& c : closure)
	{
		const u32 len = u32(c.first.size());
		put(&len, 4);
		put(c.first.data(), len);
		put(&c.second, 8);
	}
	xr_vector<u8> body;
	r5_fxc_serialise_signature(sig, body);
	const u32 body_size = u32(body.size());
	put(&body_size, 4);
	put(body.data(), body.size());
	const uint64_t trailer = r5_fxc_hash(R5_FXC_HASH_SEED, out.data(), out.size());
	put(&trailer, 8);

	string_path path;
	r5_fxc_sig_path(o.key, path);
	VK_ShaderCache::WriteFileAtomic(path, out.data(), u32(out.size()), nullptr, 0);
}

//	FXC's signatures of one origin: memory, then disk, then a compile. The caller holds Fxc().resolve, so a
//	compile is never run twice for one key.
std::shared_ptr<const FxcSignatureResult> r5_fxc_acquire_signature(const FxcOrigin& o)
{
	FxcLinkState& s = Fxc();
	{
		std::lock_guard<std::mutex> lock(s.tables);
		const auto it = s.signatures.find(o.key);
		if (it != s.signatures.end())
		{
			s.fxc_cache_hits.fetch_add(1, std::memory_order_relaxed);
			return it->second;
		}
	}

	auto result = std::make_shared<FxcSignatureResult>();
	EngineFxcIncludes includes;
	R5FxcSignature sig;
	if (r5_fxc_load_signature(o, sig))
	{
		s.fxc_cache_hits.fetch_add(1, std::memory_order_relaxed);
		result->sig = std::make_shared<const R5FxcSignature>(std::move(sig));
	}
	else
	{
		xr_vector<std::pair<xr_string, uint64_t>> closure;
		xr_string err;
		bool ok;
		{
			PROF_EVENT("VK::FxcSignature", PROF_CAT(Rendering));
#if XR_PROFILER_ENABLED
			ZoneTextF("%s %s", o.name.c_str(), o.entry.c_str());
#endif
			ok = r5_fxc_compile_signature(o.source->data(), o.source->size(), o.entry.c_str(), o.profile.c_str(),
			                              *o.defines, includes, sig, closure, err);
		}
		s.fxc_compiles.fetch_add(1, std::memory_order_relaxed);
		if (ok)
		{
			r5_fxc_store_signature(o, closure, sig);
			result->sig = std::make_shared<const R5FxcSignature>(std::move(sig));
		}
		else
		{
			s.fxc_failures.fetch_add(1, std::memory_order_relaxed);
			const size_t eol = err.find('\n');
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
				"VK FXC link: FXC could not compile '%s' (%s, %s): %s - the pairs it is in keep DXC's Locations",
				o.name.c_str(), o.entry.c_str(), o.profile.c_str(), err.substr(0, eol).c_str());
		}
	}
	std::lock_guard<std::mutex> lock(s.tables);
	s.signatures[o.key] = result;
	return result;
}

//	One line naming the moves, for the log and the Tracy timeline. Built by appending: the length follows
//	the plan, and xr_sprintf aborts on overflow in non-MASTER_GOLD builds.
xr_string r5_fxc_describe_plan(const R5LinkPlan& plan)
{
	xr_string text;
	for (const R5LocationRewrite& rw : plan.rewrites)
	{
		if (!text.empty())
			text += ", ";
		text += rw.semantic;
		text += ' ';
		text += std::to_string(rw.from).c_str();
		text += "->";
		text += std::to_string(rw.to).c_str();
		text += " (reads ";
		text += rw.source;
		text += ')';
	}
	for (const xr_string& u : plan.unresolved)
	{
		if (!text.empty())
			text += "; ";
		text += "unresolved: ";
		text += u;
	}
	return text;
}

//	The plan for one (producer, pixel) pair, or null when the pair needs no rewrite. The cheap gate
//	(r5_iface_fxc_gate) runs on every call; everything behind it runs once per pair.
std::shared_ptr<const R5LinkPlan> r5_resolve_link_plan(uint64_t producer_hash, uint64_t ps_hash,
                                                       const R5StageIface& producer, const R5StageIface& ps)
{
	const u32 gate = r5_iface_fxc_gate(producer, ps);
	if (!gate)
		return nullptr;
	FxcLinkState& s = Fxc();
	const std::pair<uint64_t, uint64_t> pair_key(producer_hash, ps_hash);
	//	A known pair answers from the table without taking `resolve`, so workers that hit plans do not queue behind
	//	one that is compiling.
	{
		std::lock_guard<std::mutex> lock(s.tables);
		const auto known = s.plans.find(pair_key);
		if (known != s.plans.end())
			return known->second;
	}
	std::lock_guard<std::mutex> resolve(s.resolve);
	std::shared_ptr<const FxcOrigin> up_origin, ps_origin;
	{
		//	Another worker may have resolved this pair while this one waited for `resolve`.
		std::lock_guard<std::mutex> lock(s.tables);
		const auto known = s.plans.find(pair_key);
		if (known != s.plans.end())
			return known->second;
		const auto a = s.origins.find(producer_hash);
		const auto b = s.origins.find(ps_hash);
		if (a != s.origins.end())
			up_origin = a->second;
		if (b != s.origins.end())
			ps_origin = b->second;
	}

	//	First resolution of this pair: count why the gate fired (the builtin and interpolation reasons fire
	//	on pairs FXC often agrees with).
	if (gate & R5_GATE_BUILTIN)
		s.gate_builtin.fetch_add(1, std::memory_order_relaxed);
	if (gate & R5_GATE_INTERP)
		s.gate_interp.fetch_add(1, std::memory_order_relaxed);

	std::shared_ptr<const R5LinkPlan> result;
	if (!up_origin || !ps_origin)
		s.pairs_no_origin.fetch_add(1, std::memory_order_relaxed);
	else
	{
		const std::shared_ptr<const FxcSignatureResult> up_sig = r5_fxc_acquire_signature(*up_origin);
		const std::shared_ptr<const FxcSignatureResult> ps_sig = r5_fxc_acquire_signature(*ps_origin);
		if (!up_sig->sig || !ps_sig->sig)
		{
			s.pairs_unresolved.fetch_add(1, std::memory_order_relaxed);
			xr_string text = "VK FXC link: unresolved producer='";
			text += up_origin->name;
			text += "' ps='";
			text += ps_origin->name;
			text += "': no FXC signature";
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly, "%s", text.c_str());
			PROF_MSG_C(text.c_str(), 0xFF8800);
		}
		else
		{
			auto plan = std::make_shared<R5LinkPlan>();
			r5_fxc_plan_link(producer, ps, *up_sig->sig, *ps_sig->sig, *plan);
			for (const R5LocationRewrite& rw : plan->rewrites)
				if (0 == rw.source.compare(0, 7, "(parked"))
					s.inputs_parked.fetch_add(1, std::memory_order_relaxed);
			if (!plan->rewrites.empty() || !plan->unresolved.empty())
			{
				const bool moved = !plan->rewrites.empty();
				if (moved)
					s.pairs_retargeted.fetch_add(1, std::memory_order_relaxed);
				if (!plan->unresolved.empty())
					s.pairs_unresolved.fetch_add(1, std::memory_order_relaxed);
				xr_string text = moved ? "VK FXC link: retargeted producer='" : "VK FXC link: unresolved producer='";
				text += up_origin->name;
				text += "' ps='";
				text += ps_origin->name;
				text += "': ";
				text += r5_fxc_describe_plan(*plan);
				text += " [gate: ";
				text += r5_iface_gate_describe(gate);
				text += ']';
				RendererLog(ELogCategory::Pipeline, moved ? ELogSeverity::Info : ELogSeverity::Warning,
					ERendererLogVisibility::DedicatedOnly, "%s", text.c_str());
				PROF_MSG_C(text.c_str(), moved ? 0x44CCFF : 0xFF8800);
			}
			else if (!(gate & R5_GATE_SLOT))
			{
				//	Fired only by the builtin/interpolation reasons and FXC agrees: counted and logged so the
				//	rule can be narrowed if it fires too often.
				xr_string text = "VK FXC link: agrees producer='";
				text += up_origin->name;
				text += "' ps='";
				text += ps_origin->name;
				text += "' [gate: ";
				text += r5_iface_gate_describe(gate);
				text += ']';
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "%s", text.c_str());
				PROF_MSG_C(text.c_str(), 0x888888);
			}
			if (!plan->rewrites.empty())
				result = std::move(plan);
		}
	}
	std::lock_guard<std::mutex> lock(s.tables);
	s.plans[pair_key] = result;
	return result;
}

//	Hash of the module's SPIR-V when NoteShaderOrigin recorded an origin for it, else 0 in `hash` and
//	FALSE.
bool r5_fxc_has_origin(const void* spv, size_t spv_size, uint64_t& hash)
{
	hash = 0;
	FxcLinkState& s = Fxc();
	{
		std::lock_guard<std::mutex> lock(s.tables);
		if (s.origins.empty())
			return false;
	}
	const uint64_t h = r5_fxc_hash(R5_FXC_HASH_SEED, spv, spv_size);
	std::lock_guard<std::mutex> lock(s.tables);
	if (0 == s.origins.count(h))
		return false;
	hash = h;
	return true;
}
} // namespace

void VK_HW::NoteShaderOrigin(const void* spv, size_t spv_size, LPCSTR name, const void* source, size_t source_len,
                             LPCSTR entry, LPCSTR target,
                             const xr_vector<std::pair<shared_str, shared_str>>& defines) const
{
	if (!spv || spv_size < 20 || 0 != (spv_size & 3) || !name || !source || !entry || !target || !target[0] || !target[1])
		return;
	//	Hull and compute stages never feed a pixel input.
	if ('v' != target[0] && 'p' != target[0] && 'g' != target[0] && 'd' != target[0])
		return;
	if (!r5_fxc_available())
	{
		static volatile LONG s_reported_no_fxc = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_fxc, 1))
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK FXC link: d3dcompiler_47.dll is not available - pixel inputs keep DXC's declaration-order "
				"Locations (D3D11 links by register, so a few particle and tree pairs differ). Reported once");
		return;
	}

	FxcLinkState& s = Fxc();
	const uint64_t spv_hash = r5_fxc_hash(R5_FXC_HASH_SEED, spv, spv_size);
	{
		std::lock_guard<std::mutex> lock(s.tables);
		if (s.origins.count(spv_hash))
			return;
	}

	//	The D3D11 renderer compiles every stage as 5_0 whatever the legacy profile the resource manager
	//	names (r4.cpp shader_compile).
	auto origin = std::make_shared<FxcOrigin>();
	origin->name = name;
	origin->entry = entry;
	origin->profile.assign(target, 2);
	origin->profile += "_5_0";

	auto set = std::make_shared<R5FxcDefines>();
	set->reserve(defines.size());
	uint64_t defines_hash = R5_FXC_HASH_SEED;
	for (const auto& d : defines)
	{
		const char* n = d.first.c_str();
		if (!n || !n[0] || r5_fxc_skips_define(n))
			continue;
		const char* v = d.second.c_str() ? d.second.c_str() : "";
		defines_hash = r5_fxc_hash(defines_hash, n, strlen(n) + 1);
		defines_hash = r5_fxc_hash(defines_hash, v, strlen(v) + 1);
		set->emplace_back(n, v);
	}
	const uint64_t source_hash = r5_fxc_hash(R5_FXC_HASH_SEED, source, source_len);

	uint64_t key = r5_fxc_hash(R5_FXC_HASH_SEED, "R5FXC1", 7);
	key = r5_fxc_hash(key, &source_hash, sizeof(source_hash));
	key = r5_fxc_hash(key, entry, strlen(entry) + 1);
	key = r5_fxc_hash(key, origin->profile.c_str(), origin->profile.size() + 1);
	key = r5_fxc_hash(key, &defines_hash, sizeof(defines_hash));
	const uint64_t identity = r5_fxc_compiler_identity();
	key = r5_fxc_hash(key, &identity, sizeof(identity));
	origin->key = key;

	std::lock_guard<std::mutex> lock(s.tables);
	if (s.origins.count(spv_hash))
		return;
	std::shared_ptr<const xr_string>& text = s.sources[source_hash];
	if (!text)
		text = std::make_shared<const xr_string>(static_cast<const char*>(source), source_len);
	std::shared_ptr<const R5FxcDefines>& shared_set = s.define_sets[defines_hash];
	if (!shared_set)
		shared_set = std::move(set);
	origin->source = text;
	origin->defines = shared_set;
	s.origins[spv_hash] = std::move(origin);
}

VK_HW::FxcLinkStats VK_HW::GetFxcLinkStats() const
{
	const FxcLinkState& s = Fxc();
	FxcLinkStats r;
	r.pairs_retargeted = s.pairs_retargeted.load(std::memory_order_relaxed);
	r.pairs_unresolved = s.pairs_unresolved.load(std::memory_order_relaxed);
	r.pairs_no_origin = s.pairs_no_origin.load(std::memory_order_relaxed);
	r.pipelines_retargeted = s.pipelines_retargeted.load(std::memory_order_relaxed);
	r.pipelines_filled_after_ds_gs = s.pipelines_filled_after_ds_gs.load(std::memory_order_relaxed);
	r.fxc_compiles = s.fxc_compiles.load(std::memory_order_relaxed);
	r.fxc_cache_hits = s.fxc_cache_hits.load(std::memory_order_relaxed);
	r.fxc_failures = s.fxc_failures.load(std::memory_order_relaxed);
	r.gate_builtin = s.gate_builtin.load(std::memory_order_relaxed);
	r.gate_interp = s.gate_interp.load(std::memory_order_relaxed);
	r.inputs_parked = s.inputs_parked.load(std::memory_order_relaxed);
	return r;
}

void VK_HW::NoteInterfaceLink(bool retargeted, bool filled_after_ds_gs) const
{
	FxcLinkState& s = Fxc();
	if (retargeted)
		s.pipelines_retargeted.fetch_add(1, std::memory_order_relaxed);
	if (filled_after_ds_gs)
		s.pipelines_filled_after_ds_gs.fetch_add(1, std::memory_order_relaxed);
}

void VK_HW::PollFxcLinkSummary(bool force) const
{
	FxcLinkState& s = Fxc();
	const FxcLinkStats st = GetFxcLinkStats();
	//	Every counter only grows, so their sum moves exactly when one does.
	const u64 sum = u64(st.pairs_retargeted) + st.pairs_unresolved + st.pairs_no_origin + st.pipelines_retargeted +
		st.pipelines_filled_after_ds_gs + st.fxc_compiles + st.fxc_cache_hits + st.fxc_failures + st.gate_builtin +
		st.gate_interp + st.inputs_parked;
	const u64 now = ::GetTickCount64();
	if (sum != s.summary_seen.load(std::memory_order_relaxed))
	{
		s.summary_seen.store(sum, std::memory_order_relaxed);
		s.summary_changed_at.store(now, std::memory_order_relaxed);
	}
	if (sum == s.summary_logged.load(std::memory_order_relaxed))
		return;
	//	Still moving: a level's shader and pipeline burst is not over.
	if (!force && now - s.summary_changed_at.load(std::memory_order_relaxed) < 4000)
		return;
	s.summary_logged.store(sum, std::memory_order_relaxed);
	RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK FXC link: pairs retargeted %u, unresolved %u, no origin %u | pipelines retargeted %u, zero-filled "
		"behind DS/GS %u | FXC compiles %u (failed %u), signature cache hits %u | gate builtin-order %u, "
		"interpolation %u | inputs parked %u",
		st.pairs_retargeted, st.pairs_unresolved, st.pairs_no_origin, st.pipelines_retargeted,
		st.pipelines_filled_after_ds_gs, st.fxc_compiles, st.fxc_failures, st.fxc_cache_hits, st.gate_builtin,
		st.gate_interp, st.inputs_parked);
}

// FNV-1a-32 over the SPIR-V bytes: this module's byte identity, one fixed function of its input on every
// CPU and in every run, so two operators' logs join on it. Not the exported crc32(), which dispatches to
// an SSE4.2 instruction or a table depending on the host and so is not stable across machines. Not the
// DXC cache key either: that depends on source path, defines and compiler identity, is not in hand at
// this call site, and does not exist for embedded shaders that bypass the cache. Creation-time SPIR-V
// VUIDs complain about these bytes, so these bytes are what the identity record names.
static u32 r5_spirv_hash(const void* spv, size_t spv_size)
{
	return vk_hash::Fnv1a32(spv, spv_size);
}

// Builds in `out` a copy of the SPIR-V stream with every word the optional SPV_GOOGLE_* extensions need
// removed, for a device that lacks VK_GOOGLE_hlsl_functionality1 / VK_GOOGLE_user_type (DXC's
// -fspv-reflect emits them unconditionally; VUID-VkShaderModuleCreateInfo-pCode-08742). Removed are whole
// instructions that are reflection metadata, have no effect on execution and define no result id (so the
// header's id bound and every other instruction stay valid):
//   OpExtension "SPV_GOOGLE_*"                         opcode 10
//   OpDecorateString / OpMemberDecorateString          opcodes 5632 / 5633
//     (HlslSemanticGOOGLE, UserTypeGOOGLE strings)
//   OpDecorateId <target> HlslCounterBufferGOOGLE ...  opcode 332, decoration 5634
// Returns FALSE (out untouched) when nothing needed removing or the stream is not walkable (bad magic,
// zero/overlong instruction): the caller then keeps the original words and the driver reports whatever
// is wrong with them. Never mutates `words`.
static bool r5_spirv_strip_google(const u32* words, size_t word_count, xr_vector<u32>& out)
{
	constexpr u32 k_spv_magic = 0x07230203u;
	constexpr size_t k_header_words = 5; // magic, version, generator, bound, schema
	if (!words || word_count < k_header_words || k_spv_magic != words[0])
		return false;

	auto removable = [&](size_t i, u32 opcode, u32 instr_words) -> bool {
		if (10 == opcode) // OpExtension: literal string after the opcode word
		{
			static const char k_prefix[] = "SPV_GOOGLE_";
			constexpr size_t k_prefix_len = sizeof(k_prefix) - 1;
			const size_t avail = size_t(instr_words - 1) * 4;
			if (avail < k_prefix_len)
				return false;
			return 0 == memcmp(words + i + 1, k_prefix, k_prefix_len);
		}
		if (5632 == opcode || 5633 == opcode) // OpDecorateString / OpMemberDecorateString
			return true;
		// OpDecorateId: [op|count, target, decoration, ...]
		return 332 == opcode && instr_words >= 3 && 5634 == words[i + 2];
	};

	// Pass 1: validate the walk and see whether anything is removable.
	size_t i = k_header_words;
	size_t removed_words = 0;
	while (i < word_count)
	{
		const u32 opcode = words[i] & 0xFFFFu;
		const u32 instr_words = words[i] >> 16;
		if (0 == instr_words || instr_words > word_count - i)
			return false;
		if (removable(i, opcode, instr_words))
			removed_words += instr_words;
		i += instr_words;
	}
	if (0 == removed_words)
		return false;

	// Pass 2: copy everything else verbatim.
	out.clear();
	out.reserve(word_count - removed_words);
	out.insert(out.end(), words, words + k_header_words);
	i = k_header_words;
	while (i < word_count)
	{
		const u32 opcode = words[i] & 0xFFFFu;
		const u32 instr_words = words[i] >> 16;
		if (!removable(i, opcode, instr_words))
			out.insert(out.end(), words + i, words + i + instr_words);
		i += instr_words;
	}
	return true;
}

VkShaderModule VK_HW::CreateShaderModule(const void* spv, size_t spv_size, LPCSTR debug_name)
{
	// SPIR-V is a word stream: a byte count that is not a multiple of 4, or a misaligned pointer, is a
	// truncated or mis-typed buffer the driver should not be handed.
	if (!spv || 0 == spv_size || 0 != (spv_size % 4))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: bad SPIR-V size %u for %s", u32(spv_size), debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}
	if (0 != (uintptr_t(spv) % alignof(u32)))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: misaligned SPIR-V buffer for %s", debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}

	//	A graphics module gets the graphics descriptor-set numbering in the copy the driver sees (canonical
	//	samplers stay in set 0, the cbuffers of a vertex or pixel module move to the dynamic set with -vkcbdyn,
	//	every other resource moves to the per-draw set); the bytes the caller keeps, hashes and reflects stay
	//	the compiler's output.
	xr_vector<u32> remap_words;
	const R5_SetRemap remap = VK_ConstantTable::RemapGraphicsSets(spv, spv_size, remap_words, cb_dyn_cap);
	if (R5_SETREMAP_FAILED == remap)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK module: descriptor-set remap FAILED for %s", debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}

	//	SV_ShadingRate, written (4432 PrimitiveShadingRateKHR) or read (4444 ShadingRateKHR), needs the
	//	FragmentShadingRateKHR capability, which the device only has with the shading-rate features on. A
	//	shader is meant to test R5_SHADING_RATE first. The refusal returns a null module like every other
	//	module that cannot be created, so the caller decides what follows.
	const R5ShadingRateUse shading_rate_use = r5_spirv_shading_rate_use(spv, spv_size);
	const bool writes_shading_rate = shading_rate_use.writes;
	if (!has_primitive_shading_rate && shading_rate_use.declares)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK module: '%s' uses SV_ShadingRate but this device has no per-primitive shading rate - "
			"the shader has to test R5_SHADING_RATE", debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}

	VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	//	codeSize and pCode describe the same buffer on every path.
	const bool remapped = (R5_SETREMAP_DONE == remap);
	const u32* code = remapped ? remap_words.data() : (const u32*)spv;
	size_t code_words = remapped ? remap_words.size() : spv_size / sizeof(u32);

	//	A device without the GOOGLE decoration extensions gets a copy with the SPV_GOOGLE_* words removed
	//	(in memory only: the compiler's output, its cache entry and the reflection input are never
	//	modified). Free when both extensions are enabled.
	xr_vector<u32> stripped_words;
	if (!(ext_google_hlsl_functionality1 && ext_google_user_type) &&
	    r5_spirv_strip_google(code, code_words, stripped_words))
	{
		code = stripped_words.data();
		code_words = stripped_words.size();
	}
	sci.codeSize = code_words * sizeof(u32);
	sci.pCode = code;

	VkShaderModule module = VK_NULL_HANDLE;
	//	The creation-context window brackets exactly this one call: a VUID-VkShaderModuleCreateInfo-*
	//	report arrives from inside it, and r5_debug_callback tags that report with this number. The number
	//	doubles as the module's identity (one create call mints one context) and is what the pipeline
	//	identity record names its VS and PS by.
	const u32 ctx = r5_creation_context_open("shader module");
	const VkResult res = vkCreateShaderModule(device, &sci, nullptr, &module);
	r5_creation_context_close();

	LPCSTR const stage = r5_spirv_stage_name(spv, spv_size);
	const u32 spv_hash = r5_spirv_hash(spv, spv_size);
	//	The compiler's words, not the remapped/stripped copy: only literal operands of decorations the
	//	remap rewrites (DescriptorSet/Binding) differ, which this scan never reads.
	const u32 frag_outputs = r5_spirv_fragment_outputs(spv, spv_size);
	const bool discards = r5_spirv_has_discard(spv, spv_size);

	//	The VS->PS interface of the words the driver was handed (what the pipeline-time rewrites patch
	//	later): a vertex module's user outputs with their component counts, a fragment module's rewritable
	//	inputs plus a shared copy of its words. A fragment module keeps its words when an input can be
	//	filled or padded, or when it writes colour outputs and discards (an alpha-tested caster that a
	//	depth-only scope strips). Only the stages that take part pay for the scan.
	u32 vs_outputs = R5_IFACE_UNKNOWN;
	u32 fill_candidates = 0;
	u8 vs_output_comps[32];
	u8 ps_input_comps[32];
	memset(vs_output_comps, 0xFF, sizeof(vs_output_comps));
	memset(ps_input_comps, 0, sizeof(ps_input_comps));
	std::shared_ptr<const xr_vector<u32>> fragment_words;
	std::shared_ptr<const R5StageIface> iface;
	uint64_t iface_hash = 0;
	if (VK_SUCCESS == res)
	{
		//	The producer of the pixel inputs is the last pre-rasterisation stage: vertex, tessellation
		//	evaluation or geometry.
		const bool is_producer = 0 == strcmp(stage, "vertex") || 0 == strcmp(stage, "tess_eval") ||
			0 == strcmp(stage, "geometry");
		const bool is_fragment = 0 == strcmp(stage, "fragment");
		if (is_producer)
		{
			vs_outputs = r5_spirv_vertex_output_locations(code, code_words);
			r5_spirv_vertex_output_components(code, code_words, vs_output_comps);
		}
		else if (is_fragment)
			fill_candidates = r5_spirv_fragment_input_components(code, code_words, ps_input_comps);

		//	The user interface with its HLSL semantics, from the compiler's own words (a device without
		//	the GOOGLE decoration extensions strips them from `code`), only for a module NoteShaderOrigin
		//	knows.
		if ((is_producer || is_fragment) && r5_fxc_has_origin(spv, spv_size, iface_hash))
		{
			auto it = std::make_shared<R5StageIface>();
			if (r5_spirv_stage_interface((const u32*)spv, spv_size / sizeof(u32), is_producer, *it))
				iface = std::move(it);
			else
				iface_hash = 0;
		}

		if (is_fragment && (fill_candidates || iface || (0 != frag_outputs && discards)))
		{
			auto words = std::make_shared<xr_vector<u32>>();
			words->assign(code, code + code_words);
			fragment_words = std::move(words);
		}
	}

	if (VK_SUCCESS != res)
	{
		//	Unconditional, no diagnostics gate: a refused module takes every pipeline that would have used
		//	it with it, and this is the only place that can say which shader to look at.
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK module: creation FAILED ctx %u '%s' stage %s spv %08X bytes %u VkResult %d",
			ctx, debug_name ? debug_name : "<unnamed>", stage, spv_hash, u32(spv_size), int(res));
		return VK_NULL_HANDLE;
	}

	//	A record already under this handle means a module that held the same handle value was destroyed
	//	without going through DestroyShaderModule (or the driver recycled the value): its pipelines must not
	//	be reachable through the new module. The fresh uid below already guarantees that for lookups; the
	//	purge retires the stale entries so they do not linger.
	u64 stale_uid = 0;
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		ModuleRecord& rec = m_module_records[module];
		stale_uid = rec.uid;
		rec.discards = discards;
		rec.writes_shading_rate = writes_shading_rate;
		rec.frag_outputs = frag_outputs;
		rec.vs_outputs = vs_outputs;
		memcpy(rec.vs_output_comps, vs_output_comps, sizeof(vs_output_comps));
		rec.fill_candidates = fill_candidates;
		memcpy(rec.ps_input_comps, ps_input_comps, sizeof(ps_input_comps));
		rec.fragment_words = std::move(fragment_words);
		rec.iface = std::move(iface);
		rec.spv_hash = iface_hash;
		rec.id = ctx;
		rec.uid = ++m_module_uid_next;
	}
	if (stale_uid)
		PipelineManagerVK.PurgeModule(stale_uid);
	SetObjectName(VK_OBJECT_TYPE_SHADER_MODULE, u64(uintptr_t(module)), debug_name);

	//	Identity record: one line per module created (a few hundred over a load, never per frame),
	//	DedicatedOnly. Emitted when EITHER debug logging is on OR the validation layer is live: the record
	//	joins a creation-time VUID back to a shader, and those VUIDs only arrive in a validation run, a flag
	//	separate from debug. The failure branch above is ungated.
	//	Visibility follows VkLogSinkEnabled(), not the flag: a validation-only run has diagnostic records
	//	off and RendererLog DROPS a DedicatedOnly record then, so route on it or the record vanishes where it
	//	is needed.
	if (RenderDebug::Enabled() || RenderDebug::ValidationEnabled())
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info,
			VkLogSinkEnabled() ? ERendererLogVisibility::DedicatedOnly
			                   : ERendererLogVisibility::MainAndDedicated,
			"VK module: ctx %u '%s' stage %s spv %08X bytes %u VkResult %d",
			ctx, debug_name ? debug_name : "<unnamed>", stage, spv_hash, u32(spv_size), int(res));
	return module;
}

bool VK_HW::ModuleHasDiscard(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return false;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() && it->second.discards;
}

bool VK_HW::ModuleWritesShadingRate(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return false;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() && it->second.writes_shading_rate;
}

u32 VK_HW::ModuleFragmentOutputMask(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return 0;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() ? it->second.frag_outputs : ~0u;
}

bool VK_HW::BuildPatchedFragmentWords(VkShaderModule producer, VkShaderModule ps, bool match_iface,
                                      bool strip_color_outputs, xr_vector<u32>& out_words, u32* out_filled,
                                      bool* out_stripped, bool* out_padded, u64* out_retarget_digest) const
{
	out_words.clear();
	if (out_filled)
		*out_filled = 0;
	if (out_stripped)
		*out_stripped = false;
	if (out_padded)
		*out_padded = false;
	if (out_retarget_digest)
		*out_retarget_digest = 0;
	if (VK_NULL_HANDLE == ps || VK_NULL_HANDLE == device || (match_iface && VK_NULL_HANDLE == producer))
		return false;

	u32 fill = 0;
	bool pad = false;
	u32 candidates = 0;
	u32 producer_outputs = R5_IFACE_UNKNOWN;
	u8 vs_comps[32];
	u8 ps_comps[32];
	memset(vs_comps, 0xFF, sizeof(vs_comps));
	memset(ps_comps, 0, sizeof(ps_comps));
	std::shared_ptr<const xr_vector<u32>> words;
	std::shared_ptr<const R5StageIface> producer_iface, ps_iface;
	uint64_t producer_hash = 0, ps_hash = 0;
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		const xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator pit = m_module_records.find(ps);
		if (pit == m_module_records.end())
			return false;
		if (match_iface)
		{
			const xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator vit =
				m_module_records.find(producer);
			if (vit == m_module_records.end())
				return false;
			//	vs_outputs == R5_IFACE_UNKNOWN (~0) reads as "writes every location": nothing is filled
			//	against an interface we do not model.
			producer_outputs = vit->second.vs_outputs;
			candidates = pit->second.fill_candidates;
			memcpy(vs_comps, vit->second.vs_output_comps, sizeof(vs_comps));
			memcpy(ps_comps, pit->second.ps_input_comps, sizeof(ps_comps));
			producer_iface = vit->second.iface;
			producer_hash = vit->second.spv_hash;
			ps_iface = pit->second.iface;
			ps_hash = pit->second.spv_hash;
		}
		words = pit->second.fragment_words;
	}

	//	What the interface rules below will touch, from the Locations the pixel words declare now (the
	//	Location retarget changes them, so this runs again after it). Worth scanning the words for padding
	//	only when some Location has a modelled, narrower producer output behind a vector input.
	const auto decide = [&]()
	{
		fill = match_iface ? (candidates & ~producer_outputs) : 0;
		pad = false;
		if (match_iface)
			for (u32 loc = 0; loc < 32 && !pad; ++loc)
			{
				const u32 pc = ps_comps[loc];
				pad = pc >= 2 && pc <= 4 && vs_comps[loc] >= 1 && vs_comps[loc] < pc;
			}
	};
	decide();

	//	D3D11 links by register, DXC numbers Locations by declaration order: where FXC's packing of the two
	//	stages says a pixel input is fed from a different producer element than its Location names, the
	//	Location is moved first, so the fill and pad rules judge the corrected interface. A pair that
	//	agrees (the common case) changes nothing; the gate inside is two small table walks.
	xr_vector<u32> retargeted_words;
	bool retargeted = false;
	if (match_iface && words && producer_iface && ps_iface)
	{
		const std::shared_ptr<const R5LinkPlan> plan =
			r5_resolve_link_plan(producer_hash, ps_hash, *producer_iface, *ps_iface);
		if (plan && r5_spirv_retarget_inputs(words->data(), words->size(), plan->rewrites, retargeted_words))
		{
			retargeted = true;
			if (out_retarget_digest)
				*out_retarget_digest = plan->digest;
			candidates = r5_spirv_fragment_input_components(retargeted_words.data(), retargeted_words.size(), ps_comps);
			decide();
		}
	}

	if (0 == fill && !pad && !strip_color_outputs && !retargeted)
		return false;
	if (!words)
		return false;

	//	Each pass reads the previous pass's output, so each keeps its own buffer; the last one that ran is
	//	moved into out_words, never copied.
	xr_vector<u32> filled_words, padded_words, stripped_words;
	xr_vector<u32>* last = retargeted ? &retargeted_words : nullptr;
	const u32* cur = retargeted ? retargeted_words.data() : words->data();
	size_t cur_count = retargeted ? retargeted_words.size() : words->size();
	if (0 != fill && r5_spirv_zero_fill_inputs(cur, cur_count, fill, filled_words))
	{
		cur = filled_words.data();
		cur_count = filled_words.size();
		last = &filled_words;
	}
	else
		fill = 0;
	bool padded = false;
	if (pad && r5_spirv_pad_narrow_inputs(cur, cur_count, vs_comps, padded_words))
	{
		cur = padded_words.data();
		cur_count = padded_words.size();
		last = &padded_words;
		padded = true;
	}
	bool stripped = false;
	if (strip_color_outputs && r5_spirv_strip_fragment_outputs(cur, cur_count, stripped_words))
	{
		cur = stripped_words.data();
		cur_count = stripped_words.size();
		last = &stripped_words;
		stripped = true;
	}
	if (!last)
		return false;

	out_words.swap(*last);
	if (out_filled)
		*out_filled = fill;
	if (out_stripped)
		*out_stripped = stripped;
	if (out_padded)
		*out_padded = padded;
	return true;
}

VkShaderModule VK_HW::CreatePatchedFragment(VkShaderModule producer, VkShaderModule ps, bool match_iface,
                                            bool strip_color_outputs, u32* out_filled, bool* out_stripped,
                                            u64* out_retarget_digest) const
{
	if (out_filled)
		*out_filled = 0;
	if (out_stripped)
		*out_stripped = false;
	if (out_retarget_digest)
		*out_retarget_digest = 0;
	xr_vector<u32> words;
	u32 fill = 0;
	bool stripped = false;
	bool padded = false;
	u64 digest = 0;
	if (!BuildPatchedFragmentWords(producer, ps, match_iface, strip_color_outputs, words, &fill, &stripped, &padded,
	                               &digest))
		return VK_NULL_HANDLE;

	VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	sci.codeSize = words.size() * sizeof(u32);
	sci.pCode = words.data();
	VkShaderModule module = VK_NULL_HANDLE;
	const VkResult res = vkCreateShaderModule(device, &sci, nullptr, &module);
	if (VK_SUCCESS != res)
	{
		//	The pipeline builds with the unpatched module instead: say so once, not per pipeline.
		static volatile LONG s_reported_patch_failed = 0;
		if (0 == ::InterlockedExchange(&s_reported_patch_failed, 1))
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK fragment patch: vkCreateShaderModule refused the patched fragment module "
				"(VkResult %d, fill mask 0x%X, padded %d, colour outputs stripped %d) - building with the "
				"unpatched module", int(res), fill, int(padded), int(stripped));
		return VK_NULL_HANDLE;
	}
	if (out_filled)
		*out_filled = fill;
	if (out_stripped)
		*out_stripped = stripped;
	if (out_retarget_digest)
		*out_retarget_digest = digest;
	return module;
}

u32 VK_HW::ModuleId(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return 0;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() ? it->second.id : 0;
}

u64 VK_HW::ModuleUid(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return 0;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() ? it->second.uid : 0;
}

void VK_HW::ModuleUids(const VkShaderModule* in, u64* out, u32 n) const
{
	xrCriticalSectionGuard guard(m_module_records_guard);
	for (u32 i = 0; i < n; ++i)
	{
		xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it =
			(VK_NULL_HANDLE != in[i]) ? m_module_records.find(in[i]) : m_module_records.end();
		out[i] = it != m_module_records.end() ? it->second.uid : 0;
	}
}

void VK_HW::ForgetShaderModule(VkShaderModule m)
{
	if (VK_NULL_HANDLE == m)
		return;
	u64 uid = 0;
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		xr_unordered_map<VkShaderModule, ModuleRecord>::iterator it = m_module_records.find(m);
		if (it == m_module_records.end())
			return;
		uid = it->second.uid;
		m_module_records.erase(it);
	}
	//	Outside the record lock: the manager takes its own lock and the two are never held together on any
	//	path.
	PipelineManagerVK.PurgeModule(uid);
}

void VK_HW::DestroyShaderModule(VkShaderModule m)
{
	if (VK_NULL_HANDLE == m)
		return;
	ForgetShaderModule(m);
	if (VK_NULL_HANDLE == device)
		return;

	//	Never destroyed inline: a pipeline create may be reading the module with the manager's lock dropped,
	//	and this may be the render thread. It is queued and the flush below destroys it when no create holds
	//	the gate.
	{
		xrCriticalSectionGuard guard(m_retired_modules_guard);
		m_retired_shader_modules.push_back(m);
		m_retired_module_count.fetch_add(1, std::memory_order_release);
	}
	FlushRetiredShaderModules();
}

void VK_HW::FlushRetiredShaderModules(BOOL force)
{
	if (0 == m_retired_module_count.load(std::memory_order_acquire))
		return;
	//	The gate keeps every pipeline create out while the modules die. A non-forced flush never waits: a
	//	create in flight means "later".

	std::unique_lock<std::shared_mutex> gate = PipelineManagerVK.LockBuildGate(FALSE != force);
	if (!gate.owns_lock())
		return;
	xr_vector<VkShaderModule> doomed;
	{
		xrCriticalSectionGuard guard(m_retired_modules_guard);
		doomed.swap(m_retired_shader_modules);
		m_retired_module_count.store(0, std::memory_order_release);
	}
	if (VK_NULL_HANDLE == device)
		return;
	for (VkShaderModule m : doomed)
		vkDestroyShaderModule(device, m, nullptr);
}
