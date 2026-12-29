#include "stdafx.h"
#include "dxFontRender.h"

#include "../../xrEngine/GameFont.h"

namespace
{
// uv: (u, v) normalised, then the atlas width and height in texels
// cell: the glyph's own atlas cell as texel-centre bounds (u0, v0, u1, v1); font shaders clamp to it
struct FontVertex
{
	Fvector4 p;
	u32 color;
	Fvector4 uv;
	Fvector4 cell;
};

const u32 F_FONT = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX2 | D3DFVF_TEXCOORDSIZE4(0) | D3DFVF_TEXCOORDSIZE4(1);

IC void put_vertex(FontVertex*& v, float x, float y, u32 c, float u, float t, const Ivector2& size, const Fvector4& cell)
{
	v->p.set(x, y, .0001f, .9999f);
	v->color = c;
	v->uv.set(u, t, float(size.x), float(size.y));
	v->cell = cell;
	++v;
}
}

dxFontRender::dxFontRender()
{
}

dxFontRender::~dxFontRender()
{
	pShader.destroy();
	pGeom.destroy();
}

void dxFontRender::Initialize(LPCSTR cShader, LPCSTR cTexture)
{
	pShader.create(cShader, cTexture);
	pGeom.create(F_FONT, RCache.Vertex.Buffer(), RCache.QuadIB);
}

extern ENGINE_API BOOL g_bRendering;
extern ENGINE_API Fvector2 g_current_font_scale;

void dxFontRender::OnRender(CGameFont& owner)
{
	VERIFY(g_bRendering);
	if (pShader) RCache.set_Shader(pShader);

	if (!(owner.uFlags & CGameFont::fsValid))
	{
		CTexture* T = RCache.get_ActiveTexture(0);
		owner.vTS.set((int)T->get_Width(), (int)T->get_Height());
		owner.fTCHeight = owner.fHeight / float(owner.vTS.y);
		owner.uFlags |= CGameFont::fsValid;
	}

	for (u32 i = 0; i < owner.strings.size();)
	{
		// calculate first-fit
		int count = 1;

		int length = owner.smart_strlen(owner.strings[i].string);

		while ((i + count) < owner.strings.size())
		{
			int L = owner.smart_strlen(owner.strings[i + count].string);

			if ((L + length) < MAX_MB_CHARS)
			{
				count ++;
				length += L;
			}
			else break;
		}

		// lock AGP memory
		u32 vOffset;
		FontVertex* v = (FontVertex*)RCache.Vertex.Lock(length * 4, pGeom.stride(), vOffset);
		FontVertex* start = v;

		// fill vertices
		u32 last = i + count;
		for (; i < last; i++)
		{
			CGameFont::String& PS = owner.strings[i];
			wide_char wsStr[ MAX_MB_CHARS ];

			int len = owner.IsMultibyte() ? mbhMulti2Wide(wsStr, NULL, MAX_MB_CHARS, PS.string) : xr_strlen(PS.string);

			if (len)
			{
				float X = float(iFloor(PS.x));
				float Y = float(iFloor(PS.y));
				float S = PS.height * g_current_font_scale.y;
				float Y2 = Y + S;
				float fSize = 0;

				const float hs = fis_zero(owner.fHeight) ? 1.0f : (PS.height / owner.fHeight);

				if (PS.align)
				{
					fSize = owner.IsMultibyte() ? owner.SizeOf_(wsStr) : owner.SizeOf_(PS.string);
					if (!fis_zero(owner.GetHeight()))
						fSize *= PS.height / owner.GetHeight();
				}

				switch (PS.align)
				{
				case CGameFont::alCenter:
					X -= (iFloor(fSize * 0.5f)) * g_current_font_scale.x;
					break;
				case CGameFont::alRight:
					X -= iFloor(fSize);
					break;
				}

				u32 clr, clr2;
				clr2 = clr = PS.c;
				if (owner.uFlags & CGameFont::fsGradient)
				{
					u32 _R = color_get_R(clr) / 2;
					u32 _G = color_get_G(clr) / 2;
					u32 _B = color_get_B(clr) / 2;
					u32 _A = color_get_A(clr);
					clr2 = color_rgba(_R, _G, _B, _A);
				}

				// half-pixel offset so pixel centres hit texel centres at 1:1; the DX10/11 font VS adds the 0.5 back
				X -= 0.5f;
				Y -= 0.5f;
				Y2 -= 0.5f;

				float tu, tv;
				for (int j = 0; j < len; j++)
				{
					Fvector l;

					l = owner.IsMultibyte() ? owner.GetCharTC(wsStr[1 + j]) : owner.GetCharTC((u16)(u8)PS.string[j]);

					float scw = l.z * hs * g_current_font_scale.x;

					float fTCWidth = l.z / owner.vTS.x;

					if (!fis_zero(l.z))
					{
						//						tu			= ( l.x / owner.vTS.x ) + ( 0.5f / owner.vTS.x );
						//						tv			= ( l.y / owner.vTS.y ) + ( 0.5f / owner.vTS.y );
						tu = (l.x / owner.vTS.x);
						tv = (l.y / owner.vTS.y);

						Fvector4 cell;
						cell.set((l.x + 0.5f) / owner.vTS.x, (l.y + 0.5f) / owner.vTS.y,
						         (l.x + l.z - 0.5f) / owner.vTS.x, (l.y + owner.fHeight - 0.5f) / owner.vTS.y);

						put_vertex(v, X, Y2, clr2, tu, tv + owner.fTCHeight, owner.vTS, cell);
						put_vertex(v, X, Y, clr, tu, tv, owner.vTS, cell);
						put_vertex(v, X + scw, Y2, clr2, tu + fTCWidth, tv + owner.fTCHeight, owner.vTS, cell);
						put_vertex(v, X + scw, Y, clr, tu + fTCWidth, tv, owner.vTS, cell);
					}
					X += scw * owner.vInterval.x;
					if (owner.IsMultibyte())
					{
						X -= 2;
						if (IsNeedSpaceCharacter(wsStr[1 + j]))
							X += owner.fXStep;
					}
				}
			}
		}

		// Unlock and draw
		u32 vCount = (u32)(v - start);
		RCache.Vertex.Unlock(vCount, pGeom.stride());
		if (vCount)
		{
			RCache.set_Geometry(pGeom);
			RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, vCount, 0, vCount / 2);
		}
	}
}
