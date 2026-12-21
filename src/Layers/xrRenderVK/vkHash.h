// vkHash.h : the one FNV-1a implementation for xrRenderVK, xrRenderPC_R5 and
// r5_shader_validator.
//
// FNV-1a by Glenn Fowler, Landon Curt Noll and Kiem-Phong Vo, public domain
// (http://www.isthe.com/chongo/tech/comp/fnv/). The constants are the published
// 32- and 64-bit offset bases and primes. Some results key the on-disk shader
// cache, so changing anything here needs an R5_DXC_CACHE_VERSION bump
// (vkShaderCache.cpp).

#pragma once

#include <cstddef>
#include <cstdint>

namespace vk_hash
{
constexpr std::uint32_t kFnv32Offset = 2166136261u;
constexpr std::uint32_t kFnv32Prime = 16777619u;
constexpr std::uint64_t kFnv64Offset = 14695981039346656037ull;
constexpr std::uint64_t kFnv64Prime = 1099511628211ull;

inline std::uint32_t Fnv1a32(const void* data, std::size_t size, std::uint32_t h = kFnv32Offset)
{
	const unsigned char* p = static_cast<const unsigned char*>(data);
	for (std::size_t i = 0; i < size; ++i)
		h = (h ^ p[i]) * kFnv32Prime;
	return h;
}

inline std::uint64_t Fnv1a64(const void* data, std::size_t size, std::uint64_t h = kFnv64Offset)
{
	const unsigned char* p = static_cast<const unsigned char*>(data);
	for (std::size_t i = 0; i < size; ++i)
		h = (h ^ p[i]) * kFnv64Prime;
	return h;
}

// Folds a whole 64-bit word per step instead of one byte. Faster, weaker
// mixing; fine for in-memory lookup keys, never for anything persisted.
inline std::uint64_t Fnv1a64Word(std::uint64_t h, std::uint64_t v)
{
	return (h ^ v) * kFnv64Prime;
}
} // namespace vk_hash
