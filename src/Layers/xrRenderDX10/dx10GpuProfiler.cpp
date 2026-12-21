#include "stdafx.h"
#pragma hdrstop
#include "dx10GpuProfiler.h"

#if XR_PROFILER_ENABLED

#include <tracy/TracyD3D11.hpp>
#include <deque>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>

namespace dx10GpuProfiler
{
namespace
{
	constexpr u32 max_depth = 32;
	constexpr u32 max_name = 128;

	// Tracy keeps the source location pointer and its name until the profiler shuts down, so each
	// distinct scope name is interned once and lives for the rest of the process
	struct Zone
	{
		std::wstring wide;
		char name[max_name];
		tracy::SourceLocationData loc;
	};

	struct Zones
	{
		std::deque<Zone> storage; // stable addresses
		std::unordered_map<std::wstring_view, Zone*> by_name;
	};

	Zone* intern(LPCWSTR name, u32 color)
	{
		// Never destroyed: the profiler thread can still read a source location during static destruction
		static Zones* const zones = new Zones;

		const std::wstring_view key(name);
		const auto it = zones->by_name.find(key);
		if (it != zones->by_name.end())
			return it->second;

		zones->storage.emplace_back();
		Zone& z = zones->storage.back();
		z.wide.assign(key);

		// Scope names are identifiers, so narrowing each character is enough
		u32 n = 0;
		for (; n < max_name - 1 && n < z.wide.size(); ++n)
			z.name[n] = char(z.wide[n]);
		z.name[n] = '\0';

		// Tracy colors are 0xRRGGBB, 0 for the default, and the marker colors carry an alpha byte
		z.loc = {z.name, "dx10GpuProfiler::BeginScope", __FILE__, uint32_t(__LINE__), color & 0x00ffffffu};
		zones->by_name.emplace(std::wstring_view(z.wide), &z);
		return &z;
	}

	using Scope = tracy::D3D11ZoneScope;

	TracyD3D11Ctx s_ctx = nullptr;
	// Non-owning, valid between Init and Destroy
	ID3D11Device* s_device = nullptr;
	ID3D11DeviceContext* s_context = nullptr;
	DWORD s_thread = 0;
	alignas(Scope) unsigned char s_scopes[max_depth][sizeof(Scope)];
	u32 s_depth = 0;
	// Calls to Collect since Tracy was last polled
	u32 s_collect_calls = 0;
	// AMD D3D11 often reports the disjoint query ready before the trailing timestamp queries in that
	// checkpoint finish, dropping the rest of the batch (wolfpld/tracy#947). Three frames gives the GPU
	// ~50 ms at 60 fps before GetData polls, well inside the 64K query ring.
	constexpr u32 collect_period = 3;

	// Zones are RAII on the render thread alone, the immediate context is not shared
	bool render_thread() { return GetCurrentThreadId() == s_thread; }

	void pop_to(u32 depth)
	{
		while (s_depth > depth)
			reinterpret_cast<Scope*>(s_scopes[--s_depth])->~Scope();
	}
} // namespace

void Init(ID3D11Device* device, ID3D11DeviceContext* context)
{
	if (s_ctx)
		Destroy();
	s_ctx = TracyD3D11Context(device, context);
	TracyD3D11ContextName(s_ctx, "D3D11", 5);
	s_device = device;
	s_context = context;
	s_thread = GetCurrentThreadId();
	s_collect_calls = 0;
}

void Destroy()
{
	if (!s_ctx)
		return;
	// Closing a zone only records a timestamp query and queues the end event, it never waits on the GPU
	pop_to(0);

	if (s_device && FAILED(s_device->GetDeviceRemovedReason()))
	{
		// The context destructor spins until every pending query reads back, which a lost device never
		// completes. The host object and its queries are left behind to avoid hanging teardown, and the
		// two direct references D3D11Ctx took on the device and immediate context are returned here.
		if (s_context)
			s_context->Release();
		s_device->Release();
	}
	else
	{
		if (s_context)
			s_context->Flush();
		TracyD3D11Destroy(s_ctx);
	}

	s_ctx = nullptr;
	s_device = nullptr;
	s_context = nullptr;
	s_thread = 0;
	s_collect_calls = 0;
}

void Collect()
{
	if (!s_ctx || !render_thread())
		return;
	// Unconnected, Tracy only drops its checkpoints, so that runs every frame
	if (TracyIsConnected && ++s_collect_calls < collect_period)
		return;
	s_collect_calls = 0;
	TracyD3D11Collect(s_ctx);
}

u32 BeginScope(LPCWSTR name, u32 color)
{
	// An unconnected profiler makes Tracy's scope inert, so skip the intern lookup too
	if (!s_ctx || !name || s_depth >= max_depth || !TracyIsConnected || !render_thread())
		return no_scope;

	new (s_scopes[s_depth]) Scope(s_ctx, &intern(name, color)->loc, true);
	return s_depth++;
}

void EndScope(u32 scope)
{
	// A handle at or above the depth belongs to a zone that unwinding already closed
	if (scope == no_scope || scope >= s_depth || !render_thread())
		return;
	pop_to(scope);
}
} // namespace dx10GpuProfiler

#endif // XR_PROFILER_ENABLED
