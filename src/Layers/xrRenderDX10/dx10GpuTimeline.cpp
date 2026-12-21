#include "stdafx.h"
#pragma hdrstop
#include "dx10GpuTimeline.h"
#include "../xrRender/HW.h"

// The D3D11 timestamp queries behind the Performance window. Each frame's queries are read back without waiting,
// resolved to milliseconds and handed to the API neutral window.
namespace gpu_timeline
{
namespace
{
	// Frames in flight before a frame's results are read, a frame still unready then is dropped
	const u32 ring = 6;

	struct scope_rec
	{
		LPCWSTR name;
		u32 parent;
		u32 depth;
		u64 cpu_begin;
		u64 cpu_end;
		// RCache counters at the begin, their change by the end
		u32 draws;
		u32 polys;
		u32 verts;
		u32 pipe;
	};

	struct frame_slot
	{
		ID3D11Query* disjoint = nullptr;
		// Frame start, frame end, after Present, and the next frame's first stamp
		ID3D11Query* bracket[4] = {};
		xr_vector<ID3D11Query*> stamps;
		xr_vector<ID3D11Query*> pipes;
		u32 pipes_used = 0;
		xr_vector<scope_rec> scopes;
		u64 cpu_begin = 0;
		u64 cpu_end = 0;
		u32 frame = 0;
		bool started = false;
		bool ended = false;
		bool presented = false;
		bool followed = false;
		bool pending = false;
	};

	frame_slot slots[ring];
	frame_slot* cur = nullptr;
	u32 cur_index = 0;
	xr_vector<u32> stack;
	DWORD thread = 0;

	xr_vector<UINT64> poll_stamps;
	xr_vector<D3D11_QUERY_DATA_PIPELINE_STATISTICS> poll_pipes;
	xr_vector<ResolvedScope> resolved;
	xr_vector<PipelineStats> resolved_pipes;

	// Local and non-local video memory against the budget the OS gives the game
	IDXGIAdapter3* vram_adapter = nullptr;

	VramInfo query_vram()
	{
		VramInfo info = {};
		DXGI_QUERY_VIDEO_MEMORY_INFO local = {}, shared = {};
		if (!vram_adapter && FAILED(HW.m_pAdapter->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&vram_adapter)))
			return info;
		if (FAILED(vram_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) ||
			FAILED(vram_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared)))
			return info;
		info = {local.CurrentUsage, local.Budget, shared.CurrentUsage, shared.Budget, true};
		return info;
	}

	bool render_thread()
	{
		const DWORD id = GetCurrentThreadId();
		if (!thread)
			thread = id;
		return id == thread;
	}

	// Resolves a read back frame to milliseconds for the window
	void publish(const frame_slot& s, const UINT64* stamps, const UINT64* bracket, const D3D11_QUERY_DATA_PIPELINE_STATISTICS* pipes, double freq)
	{
		const u32 n = s.scopes.size();
		UINT64 first = s.started ? bracket[0] : stamps[0];
		UINT64 last = s.ended ? bracket[1] : first;
		for (u32 i = 0; i < n; ++i)
		{
			first = _min(first, stamps[2 * i]);
			last = _max(last, _max(stamps[2 * i], stamps[2 * i + 1]));
		}

		resolved_pipes.resize(s.pipes_used);
		for (u32 i = 0; i < s.pipes_used; ++i)
			resolved_pipes[i] = {pipes[i].VSInvocations, pipes[i].CInvocations, pipes[i].CPrimitives, pipes[i].PSInvocations, pipes[i].CSInvocations};
		resolved.clear();
		for (u32 i = 0; i < n; ++i)
		{
			const scope_rec& r = s.scopes[i];
			const UINT64 b = stamps[2 * i];
			const UINT64 e = _max(b, stamps[2 * i + 1]);
			resolved.push_back({r.name, r.parent, double(b - first) * freq, double(e - first) * freq, r.cpu_begin, r.cpu_end, r.draws, r.polys,
				r.verts, r.pipe == no_scope ? nullptr : &resolved_pipes[r.pipe]});
		}

		ResolvedFrame f = {s.frame, s.started && s.ended, s.presented, 0.0, s.followed, 0.0, double(last - first) * freq, s.cpu_begin, s.cpu_end,
			resolved.data(), n};
		// From the frame end to the stamp after Present, then on to the next frame's first stamp
		if (s.presented)
			f.present = bracket[2] > bracket[1] ? double(bracket[2] - bracket[1]) * freq : 0.0;
		if (s.followed)
			f.between = bracket[3] > bracket[2] ? double(bracket[3] - bracket[2]) * freq : 0.0;
		SubmitResolvedFrame(f);
	}

	// Reads finished frames oldest first without flushing, never waits
	void poll()
	{
		for (u32 k = 1; k <= ring; ++k)
		{
			frame_slot& s = slots[(cur_index + k) % ring];
			if (!s.pending)
				continue;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
			if (HW.pContext->GetData(s.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
				continue;
			s.pending = false;
			if (dj.Disjoint || !dj.Frequency)
			{
				NoteDrop(Drop::Disjoint);
				continue;
			}
			poll_stamps.resize(s.scopes.size() * 2);
			UINT64 bracket[4] = {};
			bool ok = true;
			for (u32 i = 0; ok && i < poll_stamps.size(); ++i)
				ok = HW.pContext->GetData(s.stamps[i], &poll_stamps[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
			const bool written[4] = {s.started, s.ended, s.presented, s.followed};
			for (u32 i = 0; ok && i < 4; ++i)
				if (written[i])
					ok = HW.pContext->GetData(s.bracket[i], &bracket[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
			poll_pipes.resize(s.pipes_used);
			for (u32 i = 0; ok && i < s.pipes_used; ++i)
				ok = HW.pContext->GetData(s.pipes[i], &poll_pipes[i], sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
			if (!ok)
			{
				NoteDrop(Drop::Unready);
				continue;
			}
			if (!s.scopes.empty() || (s.started && s.ended))
				publish(s, poll_stamps.data(), bracket, poll_pipes.data(), 1000.0 / double(dj.Frequency));
		}
	}

	bool frame_begin()
	{
		if (cur)
		{
			// The presented frame's last stamp marks where this frame's GPU work begins
			if (cur->presented)
			{
				HW.pContext->End(cur->bracket[3]);
				cur->followed = true;
			}
			HW.pContext->End(cur->disjoint);
			// Frames left open while recording was off are stale, their slots are reused unread
			cur->pending = cur->frame + 1 == Device.dwFrame;
		}
		poll();
		ServiceRequests();

		cur_index = (cur_index + 1) % ring;
		frame_slot& s = slots[cur_index];
		if (s.pending)
		{
			NoteDrop(Drop::Unready);
			s.pending = false;
		}
		D3D11_QUERY_DESC stamp = {D3D11_QUERY_TIMESTAMP, 0};
		for (ID3D11Query*& q : s.bracket)
		{
			if (!q && FAILED(HW.pDevice->CreateQuery(&stamp, &q)))
			{
				cur = nullptr;
				return false;
			}
		}
		if (!s.disjoint)
		{
			D3D11_QUERY_DESC desc = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
			if (FAILED(HW.pDevice->CreateQuery(&desc, &s.disjoint)))
			{
				cur = nullptr;
				return false;
			}
		}
		s.frame = Device.dwFrame;
		s.scopes.clear();
		s.pipes_used = 0;
		s.started = false;
		s.ended = false;
		s.presented = false;
		s.followed = false;
		HW.pContext->Begin(s.disjoint);
		cur = &s;
		return true;
	}

	// The stamp after Present, so the wait for the next frame follows it
	void presented()
	{
		if (!cur || !cur->ended || cur->presented || cur->frame != Device.dwFrame || !stack.empty() || GetCurrentThreadId() != thread)
			return;
		HW.pContext->End(cur->bracket[2]);
		cur->presented = true;
		// Submit it now so the wait for the next frame follows it
		PROF_EVENT("gpu_timeline present flush", PROF_CAT(Debug));
		HW.pContext->Flush();
	}

	void release()
	{
		for (frame_slot& s : slots)
		{
			_RELEASE(s.disjoint);
			for (ID3D11Query*& q : s.bracket)
				_RELEASE(q);
			for (ID3D11Query*& q : s.stamps)
				_RELEASE(q);
			for (ID3D11Query*& q : s.pipes)
				_RELEASE(q);
			s.stamps.clear();
			s.pipes.clear();
			s.pipes_used = 0;
			s.scopes.clear();
			s.started = false;
			s.ended = false;
			s.presented = false;
			s.followed = false;
			s.pending = false;
		}
		_RELEASE(vram_adapter);
		cur = nullptr;
		stack.clear();
		thread = 0;
	}

	const bool registered = []() {
		Backend b;
		b.release = release;
		b.frame_presented = presented;
		b.query_vram = query_vram;
		SetBackend(b);
		return true;
	}();
}

void frame_start()
{
	if (!render_thread() || !stack.empty())
		return;
	if ((!cur || cur->frame != Device.dwFrame) && !frame_begin())
		return;
	if (!cur->started)
	{
		HW.pContext->End(cur->bracket[0]);
		cur->cpu_begin = CPU::QPC();
		cur->started = true;
	}
}

void frame_end()
{
	if (!cur || !cur->started || cur->ended || cur->frame != Device.dwFrame || !stack.empty() || GetCurrentThreadId() != thread)
		return;
	cur->cpu_end = CPU::QPC();
	HW.pContext->End(cur->bracket[1]);
	cur->ended = true;
}

u32 scope_begin(LPCWSTR name)
{
	if (!render_thread())
	{
		NoteDrop(Drop::Foreign);
		return no_scope;
	}

	if ((!cur || cur->frame != Device.dwFrame) && stack.empty() && !frame_begin())
		return no_scope;
	if (!cur)
		return no_scope;

	frame_slot& s = *cur;
	const u32 index = s.scopes.size();
	while (s.stamps.size() < 2 * index + 2)
	{
		ID3D11Query* q = nullptr;
		D3D11_QUERY_DESC desc = {D3D11_QUERY_TIMESTAMP, 0};
		if (FAILED(HW.pDevice->CreateQuery(&desc, &q)))
		{
			NoteDrop(Drop::Scope);
			return no_scope;
		}
		s.stamps.push_back(q);
	}

	s.scopes.push_back({name, stack.empty() ? no_scope : stack.back(), u32(stack.size()), 0, 0, RCache.stat.calls, RCache.stat.polys,
		RCache.stat.verts, no_scope});
	HW.pContext->End(s.stamps[2 * index]);
	// Scopes one level below the top never overlap, so one statistics query runs at a time
	if (stack.size() == 1)
	{
		D3D11_QUERY_DESC desc = {D3D11_QUERY_PIPELINE_STATISTICS, 0};
		ID3D11Query* q = nullptr;
		if (s.pipes_used < s.pipes.size() || SUCCEEDED(HW.pDevice->CreateQuery(&desc, &q)))
		{
			if (q)
				s.pipes.push_back(q);
			HW.pContext->Begin(s.pipes[s.pipes_used]);
			s.scopes.back().pipe = s.pipes_used++;
		}
	}
	s.scopes.back().cpu_begin = CPU::QPC();
	stack.push_back(index);
	return index;
}

void scope_end(u32 scope)
{
	if (!cur || scope >= cur->scopes.size())
		return;
	scope_rec& r = cur->scopes[scope];
	r.cpu_end = CPU::QPC();
	if (r.pipe != no_scope)
		HW.pContext->End(cur->pipes[r.pipe]);
	HW.pContext->End(cur->stamps[2 * scope + 1]);
	r.draws = RCache.stat.calls - r.draws;
	r.polys = RCache.stat.polys - r.polys;
	r.verts = RCache.stat.verts - r.verts;
	while (!stack.empty())
	{
		const u32 top = stack.back();
		stack.pop_back();
		if (top == scope)
			break;
	}
}
} // namespace gpu_timeline
