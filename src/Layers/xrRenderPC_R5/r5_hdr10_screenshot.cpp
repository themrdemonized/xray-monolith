// HDR10 screenshot helpers on R5. Contract in r5_hdr10_screenshot.h.
//
// Pure CPU on purpose: this file holds the one PNG writer R5 has (8-bit SDR screenshots and the 16-bit HDR10
// one), and the PQ -> SDR conversion is R4's HDR10ToSDR math without its D3D11 staging readback, so both run
// in the offline validator's --selftest. WIC (what R4's HDR10 writer uses) is not an option here: its
// compressed IDAT is not byte-stable across Windows versions, and the selftest decodes the stored-block
// stream and checks the exact chunk layout.
//
// Compiled WITHOUT the precompiled header (vcxproj: PrecompiledHeader NotUsing) because the validator
// builds this very file: a quoted #include "stdafx.h" here resolves to this directory's engine stdafx.h
// before any include path, so the validator's stand-in could never be reached; and /Yu would discard the
// #ifdef below. Without /Yu the conditional is ordinary preprocessing.

#ifdef R5_STANDALONE_VALIDATOR
#include "r5_standalone_shim.h" // u8 / u16 / u32 / xr_vector
#else
#include "stdafx.h"
#endif

#include <algorithm>
#include <cmath>

#include "r5_hdr10_screenshot.h"

namespace
{
struct R5Hdr10CrcTable
{
    u32 t[256];
    R5Hdr10CrcTable()
    {
        for (u32 n = 0; n < 256; ++n)
        {
            u32 c = n;
            for (int k = 0; k < 8; ++k)
                c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
            t[n] = c;
        }
    }
};

u32 r5_hdr10_crc32(const u8* data, size_t len)
{
    static const R5Hdr10CrcTable table; // function-local: initialised once, thread-safely
    u32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i)
        crc = table.t[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

void r5_hdr10_put_u32be(xr_vector<u8>& out, u32 v)
{
    out.push_back(u8(v >> 24));
    out.push_back(u8(v >> 16));
    out.push_back(u8(v >> 8));
    out.push_back(u8(v));
}

void r5_hdr10_chunk(xr_vector<u8>& out, const char type[4], const u8* data, u32 len)
{
    r5_hdr10_put_u32be(out, len);
    const size_t crc_start = out.size();
    out.insert(out.end(), type, type + 4);
    if (len)
        out.insert(out.end(), data, data + len);
    r5_hdr10_put_u32be(out, r5_hdr10_crc32(out.data() + crc_start, out.size() - crc_start));
}

// Running Adler-32 with the modulo deferred to every 5552 bytes (RFC 1950's NMAX).
struct R5Hdr10Adler
{
    u32 a = 1, b = 0;
    void update(const u8* p, size_t n)
    {
        while (n)
        {
            const size_t step = n < 5552 ? n : 5552;
            for (size_t i = 0; i < step; ++i)
            {
                a += p[i];
                b += a;
            }
            a %= 65521u;
            b %= 65521u;
            p += step;
            n -= step;
        }
    }
    u32 value() const { return (b << 16) | a; }
};
} // namespace

namespace
{
// The one PNG writer: 8- or 16-bit RGB, one IDAT of stored (uncompressed) deflate blocks, an optional cICP
// chunk after IHDR. `fill_row(y, dst)` writes one scanline's width * 3 samples (no filter byte). The pixels
// stream straight into the stored blocks, so no copy of the scanline stream (tens of MB at 4K) is held.
template <class FillRow>
bool r5_png_encode_rgb(u32 width, u32 height, u32 bit_depth, bool with_cicp, FillRow&& fill_row,
                       xr_vector<u8>& out_png)
{
    out_png.clear();
    if (!width || !height)
        return false;
    // A PNG IHDR dimension is 31 bits, and the size arithmetic below must not wrap.
    if (width > 0x7FFFFFFFu || height > 0x7FFFFFFFu)
        return false;

    // Scanline: one filter byte (0 = None) + width * 3 samples.
    const size_t row_bytes = 1 + size_t(width) * 3 * (bit_depth / 8);
    const size_t raw_size = row_bytes * height;
    if (raw_size / height != row_bytes)
        return false;
    // zlib: 2-byte header, stored blocks of <= 65535 B (5-byte header each), Adler-32 trailer.
    const size_t block_count = (raw_size + 65534) / 65535;
    const size_t zlib_size = 2 + block_count * 5 + raw_size + 4;
    if (zlib_size > 0x7FFFFFFFu) // a PNG chunk length is 31 bits
        return false;

    out_png.reserve(8 + 25 + 16 + 12 + zlib_size + 12);
    static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out_png.insert(out_png.end(), sig, sig + 8);

    u8 ihdr[13];
    ihdr[0] = u8(width >> 24); ihdr[1] = u8(width >> 16); ihdr[2] = u8(width >> 8); ihdr[3] = u8(width);
    ihdr[4] = u8(height >> 24); ihdr[5] = u8(height >> 16); ihdr[6] = u8(height >> 8); ihdr[7] = u8(height);
    ihdr[8] = u8(bit_depth);
    ihdr[9] = 2;   // colour type: RGB
    ihdr[10] = 0;  // compression: deflate
    ihdr[11] = 0;  // filter method
    ihdr[12] = 0;  // interlace: none
    r5_hdr10_chunk(out_png, "IHDR", ihdr, sizeof(ihdr));

    if (with_cicp)
    {
        // Coding-independent code points (PNG 3rd edition): BT.2020 primaries, PQ, RGB, full range.
        static const u8 cicp[4] = {9, 16, 0, 1};
        r5_hdr10_chunk(out_png, "cICP", cicp, sizeof(cicp));
    }

    r5_hdr10_put_u32be(out_png, u32(zlib_size));
    const size_t crc_start = out_png.size();
    out_png.push_back('I'); out_png.push_back('D'); out_png.push_back('A'); out_png.push_back('T');
    out_png.push_back(0x78);
    out_png.push_back(0x01); // CMF/FLG: 32K window, no preset dictionary, fastest

    R5Hdr10Adler adler;
    size_t raw_left = raw_size;
    size_t block_left = 0;
    auto emit = [&](const u8* p, size_t n) {
        adler.update(p, n);
        while (n)
        {
            if (!block_left)
            {
                block_left = raw_left < 65535 ? raw_left : 65535;
                const u16 len = u16(block_left);
                const u16 nlen = u16(~len);
                out_png.push_back(u8(block_left == raw_left ? 1 : 0)); // BFINAL, BTYPE 00
                out_png.push_back(u8(len));
                out_png.push_back(u8(len >> 8));
                out_png.push_back(u8(nlen));
                out_png.push_back(u8(nlen >> 8));
            }
            const size_t take = n < block_left ? n : block_left;
            out_png.insert(out_png.end(), p, p + take);
            p += take;
            n -= take;
            block_left -= take;
            raw_left -= take;
        }
    };

    xr_vector<u8> row(row_bytes);
    row[0] = 0; // filter: None
    for (u32 y = 0; y < height; ++y)
    {
        fill_row(y, row.data() + 1);
        emit(row.data(), row_bytes);
    }
    r5_hdr10_put_u32be(out_png, adler.value());
    r5_hdr10_put_u32be(out_png, r5_hdr10_crc32(out_png.data() + crc_start, out_png.size() - crc_start));

    r5_hdr10_chunk(out_png, "IEND", nullptr, 0);
    return true;
}
} // namespace

bool r5_hdr10_encode_png16(const u32* a2b10g10r10, u32 width, u32 height, xr_vector<u8>& out_png)
{
    out_png.clear();
    if (!a2b10g10r10)
        return false;
    return r5_png_encode_rgb(width, height, 16, true, [&](u32 y, u8* dst) {
        const u32* src = a2b10g10r10 + size_t(y) * width;
        for (u32 x = 0; x < width; ++x)
        {
            const u32 p = src[x];
            for (u32 c = 0; c < 3; ++c)
            {
                const u32 v = (p >> (10 * c)) & 1023u;
                const u32 s = (v << 6) | (v >> 4);
                *dst++ = u8(s >> 8); // PNG samples are big-endian
                *dst++ = u8(s);
            }
        }
    }, out_png);
}

bool r5_png_encode_bgra8(const u8* bgra, u32 width, u32 height, xr_vector<u8>& out_png)
{
    out_png.clear();
    if (!bgra)
        return false;
    return r5_png_encode_rgb(width, height, 8, false, [&](u32 y, u8* dst) {
        const u8* src = bgra + size_t(y) * width * 4;
        for (u32 x = 0; x < width; ++x)
        {
            dst[0] = src[x * 4 + 2]; // R
            dst[1] = src[x * 4 + 1]; // G
            dst[2] = src[x * 4 + 0]; // B
            dst += 3;
        }
    }, out_png);
}

void r5_hdr10_to_sdr_bgra(const u32* a2b10g10r10, u32 width, u32 height, u32* out_bgra, float ui_nits, float whitepoint_nits)
{
    if (!a2b10g10r10 || !out_bgra || !width || !height || !(ui_nits > 0.f))
        return;

    // SDR white is the UI brightness, highlights roll off above the knee. A whitepoint at or
    // below SDR white (or NaN, which fails the comparison) means no roll-off: t_peak = 1.
    const float white_nits = ui_nits, knee = 0.8f;
    const float peak_nits = whitepoint_nits > white_nits ? whitepoint_nits : white_nits;
    const float t_peak = (peak_nits / white_nits - knee) / (1.f - knee);

    // ST2084 PQ code -> linear (1 = SDR white); sqrt(linear) -> 8-bit 2.2 gamma, sqrt keeps precision in the darks.
    float lin[1024];
    u8 gamma[1024];
    for (u32 i = 0; i < 1024; i++)
    {
        const float p = powf(i / 1023.f, 32.f / 2523.f);
        const float n = std::max(p - 3424.f / 4096.f, 0.f) / (2413.f / 128.f - 2392.f / 128.f * p);
        lin[i] = powf(n, 16384.f / 2610.f) * 10000.f / white_nits;
        gamma[i] = u8(powf(i / 1023.f, 2.f / 2.2f) * 255.f + .5f);
    }

    const size_t count = size_t(width) * height;
    for (size_t k = 0; k < count; ++k)
    {
        const u32 px = a2b10g10r10[k];
        const float R = lin[px & 1023], G = lin[(px >> 10) & 1023], B = lin[(px >> 20) & 1023];

        // Rec.2020 -> Rec.709
        const float c[3] = {
            1.66049100f * R - 0.58764114f * G - 0.07284986f * B,
            -0.12455047f * R + 1.13289990f * G - 0.00834942f * B,
            -0.01815076f * R - 0.10057890f * G + 1.11872966f * B};

        // c[0..2] = R, G, B. R4 packs them to RGBA (R in byte 0) for its R8G8B8A8 texture; the R5
        // thumbnail is the A8R8G8B8 DDS, so R lands in byte 2 and B in byte 0.
        u32 out = 0xff000000u;
        for (u32 i = 0; i < 3; i++)
        {
            // Extended Reinhard above the knee, peak maps to 1. NaN input reads as black; a NaN
            // roll-off (infinite input) compares false and clamps to 1.
            float v = c[i] > 0.f ? c[i] : 0.f;
            const float t = (v - knee) / (1.f - knee);
            if (t > 0.f)
            {
                const float rolled = knee + (1.f - knee) * t * (1.f + t / (t_peak * t_peak)) / (1.f + t);
                v = rolled < 1.f ? rolled : 1.f;
            }
            out |= u32(gamma[std::min(u32(sqrtf(v) * 1023.f + .5f), 1023u)]) << (16 - 8 * i);
        }
        out_bgra[k] = out;
    }
}
