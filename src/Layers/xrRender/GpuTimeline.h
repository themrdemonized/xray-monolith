#pragma once

// The Performance window: frame stats of the device's frame record, and a timeline of the GPU scopes of the last
// frames. The window is API neutral. A backend that owns the timestamp queries resolves each finished frame to
// milliseconds and hands it over through SubmitResolvedFrame.
namespace gpu_timeline
{
constexpr u32 no_scope = u32(-1);

// Counts of the pipeline statistics query a backend may attach to a scope
struct PipelineStats
{
	u64 vs;
	u64 clip_in;
	u64 clip_out;
	u64 ps;
	u64 cs;
};

struct ResolvedScope
{
	// Must outlive the process, scope names are string literals
	LPCWSTR name;
	// Index of the enclosing scope in the same frame, no_scope at the top level
	u32 parent;
	// Milliseconds from the frame's first stamp
	double start;
	double end;
	// CPU::QPC ticks around the scope's recording
	u64 cpu_begin;
	u64 cpu_end;
	// Counts recorded inside the scope, nested scopes included
	u32 draws;
	u32 polys;
	u32 verts;
	const PipelineStats* pipe;
};

struct ResolvedFrame
{
	u32 frame;
	// The frame has start and end stamps, so span is the frame's GPU length and the gap is measured
	bool bracketed;
	// Present returned for this frame, present is the milliseconds from the frame end to the stamp after it
	bool presented;
	double present;
	// The next frame stamped its start, between is the milliseconds from the stamp after Present to it
	bool followed;
	double between;
	// Milliseconds from the frame's first stamp to its last
	double span;
	u64 cpu_begin;
	u64 cpu_end;
	const ResolvedScope* scopes;
	u32 scope_count;
};

struct VramInfo
{
	u64 local_usage;
	u64 local_budget;
	u64 nonlocal_usage;
	u64 nonlocal_budget;
	bool valid;
};

// What a backend contributes besides resolved frames, every entry is optional
struct Backend
{
	// Frees the backend's GPU objects and thread state, destroy() calls it
	void (*release)() = nullptr;
	// Present returned for the frame in recording
	void (*frame_presented)() = nullptr;
	// Local and non-local video memory against the budget the OS gives the game
	VramInfo (*query_vram)() = nullptr;
};

void SetBackend(const Backend& backend);

enum class Drop
{
	// A frame whose results were still not ready when its slot came round, or could not be read
	Unready,
	// The timestamp counter's clock changed during the frame
	Disjoint,
	// A scope that could not get its queries
	Scope,
	// A scope begun off the render thread
	Foreign,
};

// Render thread, from the backend
void SubmitResolvedFrame(const ResolvedFrame& frame);
void NoteDrop(Drop kind);
// Once per frame after finished frames were submitted, writes the log a log request asked for
void ServiceRequests();

// Render thread, after Present returned
void frame_presented();

// Opens the window, on the overview, cpu or gpu tab when one is given
void open(LPCSTR tab);
void toggle_freeze();
void request_log();
// Drops the backend's objects and every frame held for display
void destroy();
}
