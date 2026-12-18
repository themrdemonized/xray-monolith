// FVisual.h: interface for the FVisual class.
//
//////////////////////////////////////////////////////////////////////
#ifndef FVisualH
#define FVisualH
#pragma once

#ifdef _EDITOR
#	include "fbasicvisual.h"
#else
#	include "fbasicvisual.h"
#endif

class Fvisual : public dxRender_Visual, public IRender_Mesh
{
public:
	IRender_Mesh* m_fast;
public:
	virtual void Render(float LOD); // LOD - Level Of Detail  [0.0f - min, 1.0f - max], Ignored ?
#if defined(USE_VK)
	// Resolves the arguments a shadow-phase Render() would pass to RCache.Render without drawing,
	// from m_fast when the level has fast geometry.
	// Returns (vBase, vCount, iBase, dwPrimitives). Keep in sync with Fvisual::Render.
	void vk_resolve_draw(float LOD, u32& baseV, u32& countV, u32& startI, u32& PC);
#endif
	virtual void Load(LPCSTR N, IReader* data, u32 dwFlags);
	virtual void Copy(dxRender_Visual* pFrom);
	virtual void Release();

	Fvisual();
	virtual ~Fvisual();
};

#endif
