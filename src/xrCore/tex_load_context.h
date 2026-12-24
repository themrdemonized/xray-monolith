#pragma once

// Tags texture creation with what caused it, for the residency classes. The context is per thread:
// a load that finishes on a worker is tagged by the thread that called _CreateTexture.

// Texture residency: 1 while any residency class is enabled. Set by the render module
// from the class cvars.
extern XRCORE_API int g_tex_res_tagging;

// Scopes and bound frames are recorded only while this is true
IC bool tex_tagging_active() { return g_tex_res_tagging; }

enum tex_load_context : u8
{
	tlc_unknown = 0,
	tlc_prefetch,
	tlc_level_load,
	tlc_weather,
	tlc_spawn,
	tlc_script,
	tlc_hud,
	tlc_ui,
	tlc_particles,
	tlc_count
};

XRCORE_API tex_load_context tex_load_context_get();

// Sets the calling thread's context for its lifetime; the innermost scope wins. Does
// nothing unless tex_tagging_active() (checked once, at construction).
class XRCORE_API tex_load_scope
{
public:
	explicit tex_load_scope(tex_load_context context);
	~tex_load_scope();

	tex_load_scope(const tex_load_scope&) = delete;
	tex_load_scope& operator=(const tex_load_scope&) = delete;

private:
	tex_load_context m_previous;
	bool m_active;
};
