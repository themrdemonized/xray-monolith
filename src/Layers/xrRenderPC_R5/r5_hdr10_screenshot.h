// r5_hdr10_screenshot.h : pure-CPU screenshot helpers (no Vulkan, no D3D, no WIC): the HDR10 PNG writer, the PQ -> SDR
// conversion and the 8-bit PNG writer that shares the HDR10 one's code.
//
// The HDR10 swapchain is VK_FORMAT_A2B10G10R10_UNORM_PACK32 carrying ST.2084 (PQ) codes in
// Rec.2020 primaries. One pixel is a little-endian u32: R bits 0..9, G 10..19, B 20..29, A 30..31.
//
// Also compiled by src/utils/r5_shader_validator (its stdafx.h supplies u8/u16/u32/xr_vector),
// which runs the encoder and the converter in --selftest.

#pragma once

// Encodes `a2b10g10r10` (width * height pixels, tightly packed, top row first) as a 16-bit RGB PNG
// carrying the raw PQ codes: 10 -> 16 bits by bit replication ((v << 6) | (v >> 4)), samples stored
// big-endian as PNG requires, alpha dropped. A cICP chunk (primaries 9 = BT.2020, transfer 16 = PQ,
// matrix 0 = RGB, full range) follows IHDR so viewers tag the file as HDR10. The deflate stream is
// stored (uncompressed) blocks: ratio is not a goal, and it keeps the encoder free of a codec.
// Returns false (out_png cleared) for a null pointer, a zero dimension or a size a PNG cannot hold.
bool r5_hdr10_encode_png16(const u32* a2b10g10r10, u32 width, u32 height, xr_vector<u8>& out_png);

// The same writer for SDR screenshots: `bgra` is width * height * 4 bytes, top row first, in the screenshot
// readback's order (B,G,R,A per pixel). Output is an 8-bit RGB PNG (alpha dropped, no cICP chunk) with the
// same stored-block IDAT. Same failure contract as r5_hdr10_encode_png16.
bool r5_png_encode_bgra8(const u8* bgra, u32 width, u32 height, xr_vector<u8>& out_png);

// PQ -> SDR for savegame thumbnails: width * height A2B10G10R10 pixels in, the same count of
// 8-bit pixels out, as BGRA u32 values (0xAARRGGBB: blue in byte 0, red in byte 2, alpha 0xFF) -
// the order of the A8R8G8B8 DDS the save thumbnail is written as. Same math as R4's HDR10ToSDR
// (r__screenshot.cpp): PQ code -> linear with 1.0 = SDR white (`ui_nits`), Rec.2020 -> Rec.709,
// extended-Reinhard roll-off above a 0.8 knee that maps `whitepoint_nits` to 1, then a 2.2 gamma
// through sqrt for dark precision. The two nit values default to R4's cvar defaults.
void r5_hdr10_to_sdr_bgra(const u32* a2b10g10r10, u32 width, u32 height, u32* out_bgra,
    float ui_nits = 400.f, float whitepoint_nits = 400.f);
