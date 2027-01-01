#pragma once

#include "r4_hom_raster.h"

extern int ps_r__hom_auto;

// Only the main static capture writes this depth buffer. The shared authored
// HOM remains read-only for concurrent grass, portal and dynamic visibility.
class AutoHOM
{
public:
    struct Geometry
    {
        xr_vector<u8> walls;
        xr_vector<xr_vector<Fvector>> vertices;
        xr_vector<xr_vector<u16>> indices;
    };

    void add(const Geometry& geometry, dxRender_Visual* visual, IReader& chunk);
    void finish_load();
    void unload();
    void filter(CDSGraphManager& graph);
    void draw_overlay(bool authored) const;

private:
    using Wall = AutoHOMRaster::Wall;
    using Candidate = AutoHOMRaster::Candidate;

    struct Range
    {
        u32 first, count;
        const Shader* shader;
    };

    xr_unordered_flat_map<dxRender_Visual*, Range> ranges;
    xr_vector<Wall> walls;
    xr_vector<Candidate> candidates;
    AutoHOMRaster raster;
    bool active = false;
};
