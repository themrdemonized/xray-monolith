# Masked Occlusion Culling

Intel GameTechDev [revision 1fd7974](https://github.com/GameTechDev/MaskedOcclusionCulling/tree/1fd7974456cffa481a1a534328a1d02523d19ce8), under [Apache 2.0](license.txt).

X-Ray builds the CPU dispatcher, SSE2, SSE4.1 and AVX2 implementations.
The AVX512 translation unit supplies the upstream stub with USE_AVX512 disabled.
The optional recorder, thread pool and examples are omitted.

The local GetCoveredPixelCount extension counts depth samples for Optick without
unpacking the depth image. It requires a whole number of tiles.
The dispatcher includes the last supported CPUID leaf in each table and
bounds its feature checks by the number of entries.
