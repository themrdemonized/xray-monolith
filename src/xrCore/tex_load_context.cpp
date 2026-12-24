#include "stdafx.h"
#pragma hdrstop

#include "tex_load_context.h"

int g_tex_res_tagging = 0;

// Not exported directly: MSVC can't give thread_local data a DLL interface
static thread_local tex_load_context t_tex_load_context = tlc_unknown;

tex_load_context tex_load_context_get()
{
	return t_tex_load_context;
}

tex_load_scope::tex_load_scope(tex_load_context context)
	: m_previous(tlc_unknown), m_active(tex_tagging_active())
{
	if (!m_active)
		return;
	m_previous = t_tex_load_context;
	t_tex_load_context = context;
}

tex_load_scope::~tex_load_scope()
{
	if (!m_active)
		return;
	t_tex_load_context = m_previous;
}
