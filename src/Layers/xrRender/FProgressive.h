// FProgressive.h: interface for the FProgressive class.
//
//////////////////////////////////////////////////////////////////////

#ifndef FProgressiveH
#define FProgressiveH
#pragma once

#include "FVisual.h"
struct FSlideWindowItem;

class FProgressive : public Fvisual
{
protected:
	FSlideWindowItem nSWI;
	FSlideWindowItem* xSWI;
	u32 last_lod;
public:
	FProgressive();
	virtual ~FProgressive();
	virtual void Render(float LOD); // LOD - Level Of Detail  [0.0f - min, 1.0f - max], -1 = Ignored
#if defined(USE_VK)
	// Resolves the arguments a shadow-phase Render() would pass to RCache.Render without drawing,
	// from m_fast when the level has fast geometry. Without m_fast it returns (vBase, SW.num_verts,
	// iBase + SW.offset, SW.num_tris) and, like Render(), updates last_lod when LOD >= 0.
	// Keep in sync with FProgressive::Render.
	void vk_resolve_draw(float LOD, u32& baseV, u32& countV, u32& startI, u32& PC);
#endif
	virtual void Load(const char* N, IReader* data, u32 dwFlags);
	virtual void Copy(dxRender_Visual* pFrom);
	virtual void Release();
private:
	FProgressive(const FProgressive& other);
	void operator=(const FProgressive& other);
};

#endif
