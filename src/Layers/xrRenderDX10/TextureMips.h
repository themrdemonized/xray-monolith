#pragma once

// Sizes of mip levels and the rules for loading a texture without its top mips. Only
// arithmetic on the format and the size, so it depends on nothing but dxgiformat.h.

#include <dxgiformat.h>

namespace texture_mips
{
using uint = unsigned int;
using bytes_t = unsigned long long;

// Bytes of a 4x4 block, 0 for a format that isn't block-compressed
inline uint block_bytes(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_BC1_TYPELESS:
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC4_TYPELESS:
	case DXGI_FORMAT_BC4_UNORM:
	case DXGI_FORMAT_BC4_SNORM:
		return 8;
	case DXGI_FORMAT_BC2_TYPELESS:
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_TYPELESS:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC5_TYPELESS:
	case DXGI_FORMAT_BC5_UNORM:
	case DXGI_FORMAT_BC5_SNORM:
	case DXGI_FORMAT_BC6H_TYPELESS:
	case DXGI_FORMAT_BC6H_UF16:
	case DXGI_FORMAT_BC6H_SF16:
	case DXGI_FORMAT_BC7_TYPELESS:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return 16;
	default:
		return 0;
	}
}

// Bytes of a pixel, 0 for a block-compressed format and for one textures aren't stored in
inline uint pixel_bytes(DXGI_FORMAT format)
{
	switch (format)
	{
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
		return 16;
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_UNORM:
	case DXGI_FORMAT_R32G32_FLOAT:
		return 8;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_SNORM:
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
	case DXGI_FORMAT_R10G10B10A2_UNORM:
	case DXGI_FORMAT_R11G11B10_FLOAT:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16_UNORM:
	case DXGI_FORMAT_R32_FLOAT:
		return 4;
	case DXGI_FORMAT_B5G6R5_UNORM:
	case DXGI_FORMAT_B5G5R5A1_UNORM:
	case DXGI_FORMAT_R8G8_UNORM:
	case DXGI_FORMAT_R8G8_SNORM:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_R16_UNORM:
		return 2;
	case DXGI_FORMAT_R8_UNORM:
	case DXGI_FORMAT_A8_UNORM:
		return 1;
	default:
		return 0;
	}
}

// Size of a mip in either dimension
inline uint mip_size(uint size, uint mip)
{
	const uint reduced = mip < 32 ? size >> mip : 0;
	return reduced ? reduced : 1;
}

// Bytes of one level, 0 when the format's size isn't known
inline bytes_t level_bytes(DXGI_FORMAT format, uint width, uint height)
{
	width = mip_size(width, 0);
	height = mip_size(height, 0);
	if (const uint block = block_bytes(format))
		return bytes_t((width + 3) / 4) * ((height + 3) / 4) * block;
	return bytes_t(width) * height * pixel_bytes(format);
}

// Bytes of `mips` levels from a top of width x height, 0 when the format's size isn't known
inline bytes_t chain_bytes(DXGI_FORMAT format, uint width, uint height, uint mips)
{
	bytes_t total = 0;
	for (uint mip = 0; mip < mips; ++mip)
		total += level_bytes(format, mip_size(width, mip), mip_size(height, mip));
	return total;
}

// D3DX encodes these again when the top isn't made of whole blocks, which is slow and lossy
inline bool needs_whole_blocks(DXGI_FORMAT format)
{
	return format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB;
}

// The most top mips a load can skip. The last mip always stays. A block-compressed texture
// keeps a top of at least 4x4, and BC6H and BC7 one of whole blocks.
inline uint max_skip(DXGI_FORMAT format, uint width, uint height, uint file_mips)
{
	const uint last = file_mips ? file_mips - 1 : 0;
	if (!block_bytes(format))
		return last;
	uint skip = 0;
	// Stops at the first mip that can't be a top, so every smaller skip is allowed too
	while (skip < last)
	{
		const uint w = mip_size(width, skip + 1), h = mip_size(height, skip + 1);
		if (w < 4 || h < 4)
			break;
		if (needs_whole_blocks(format) && (w % 4 != 0 || h % 4 != 0))
			break;
		++skip;
	}
	return skip;
}

// Mips this load skips. `normal` is what the quality settings ask for and is not changed
// here. `exact` >= 0 replaces it. Otherwise `floor` >= 0 skips at least that many, but only
// when the file can skip that many.
inline uint pick_skip(uint normal, uint most, int exact, int floor)
{
	if (exact >= 0)
		return uint(exact) < most ? uint(exact) : most;
	if (floor >= 0 && uint(floor) <= most)
		return uint(floor) > normal ? uint(floor) : normal;
	return normal;
}
}
