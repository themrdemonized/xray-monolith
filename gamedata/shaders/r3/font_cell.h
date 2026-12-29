#ifndef FONT_CELL_H
#define FONT_CELL_H

// Font vertices carry tc0 = (u, v, atlas width, atlas height) and the glyph's atlas cell as
// texel-centre bounds (u0, v0, u1, v1). Sample at font_tc and scale alpha by font_fade: together
// they equal bilinear filtering against a transparent border around the cell.

struct v_font
{
	float4 P     : POSITIONT;
	float4 Tex0  : TEXCOORD0;
	float4 Cell  : TEXCOORD1;
	float4 Color : COLOR;
};

struct v2p_font
{
	float4 Tex0                  : TEXCOORD0;
	nointerpolation float4 Cell  : TEXCOORD1;
	float4 Color                 : COLOR;
	float4 HPos                  : SV_Position;
};

struct p_font
{
	float4 Tex0                  : TEXCOORD0;
	nointerpolation float4 Cell  : TEXCOORD1;
	float4 Color                 : COLOR;
};

float2 font_tc(p_font I)
{
	return clamp(I.Tex0.xy, I.Cell.xy, I.Cell.zw);
}

float font_fade(p_font I)
{
	float2 w = saturate(1 - abs(I.Tex0.xy - font_tc(I)) * I.Tex0.zw);
	return w.x * w.y;
}

#endif
