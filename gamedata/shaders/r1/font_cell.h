#ifndef FONT_CELL_H
#define FONT_CELL_H

// Font vertices carry tc0 = (u, v, atlas width, atlas height) and the glyph's atlas cell as
// texel-centre bounds (u0, v0, u1, v1). Sample at font_tc and scale alpha by font_fade: together
// they equal bilinear filtering against a transparent border around the cell.

struct p_font
{
	float4 tc0  : TEXCOORD0;
	float4 cell : TEXCOORD1;
	float4 c0   : COLOR0;
};

float2 font_tc(p_font I)
{
	return clamp(I.tc0.xy, I.cell.xy, I.cell.zw);
}

float font_fade(p_font I)
{
	float2 w = saturate(1 - abs(I.tc0.xy - font_tc(I)) * I.tc0.zw);
	return w.x * w.y;
}

#endif
