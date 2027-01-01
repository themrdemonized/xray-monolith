#pragma once

// GPU grass (r__grass_gpu 1). The blades of an 8 x 8 m cluster (4 x 4 detail slots) are generated once into a pool on the GPU
// (grass_gpu_gen.cs: the rules of CDetailManager::cache_Decompress, the ground from the slot triangles given by the CPU); every frame
// the CPU culls the clusters (frustum and HOM per 64 m block, frustum per cluster) and grass_gpu_cull.cs copies the visible blades (in the
// frustum, not behind the geometry drawn before them) into a list per detail model, drawn by DrawIndexedInstancedIndirect with the list as
// the instance stream (deffer_grass_gpu.vs reads no buffer: the input assembler gives every vertex its blade). Nothing per blade on the CPU.
//
// The cells of a cluster have ranks (bit-reversed Morton, grass_gpu.h): the density is the fraction of the ranks drawn, r__detail_density
// up to the near distance, then falling as (near / d)^2 to 0 at r__detail_radius (Threshold). A cluster holds the ranks it needs at its
// distance (pages of 64 blades), more are appended when the camera comes closer, the far ones freed.
//
// The sun shadows have their own lists: the blades in the last cascade with grass (ssfx_grass_shadows.x) of the frame before, seen or
// not, as dense as the grass itself at their distance, to 0 towards the edges of the cascade (ShadowFade).

#include "DetailManager.h"

class DetailGPU
{
public:
    static constexpr u32 page_blades = 64; // grass_gpu.h GG_PAGE
    static constexpr u32 cluster_side = 4; // slots
    static constexpr float cluster_size = cluster_side * DETAIL_SLOT_SIZE;
    static constexpr u32 cluster_ranks = 128 * 128;
    static constexpr u32 cluster_pages = cluster_ranks / page_blades;
    static constexpr u32 block_side = 8; // clusters per side of a block (64 m), culled first
    static constexpr u32 max_types = 64; // the last id is "no model" (DetailSlot_v3::ID_Empty)
    // The lists, in groups of one per detail model: the view, its blades of a few petals (CreatePetals; the same room as the view's,
    // from the end), the sun shadows
    static constexpr u32 far_lists = 1, shadow_lists = 2, list_groups = 3;
    static constexpr u32 max_lists = list_groups * max_types;
    static constexpr u32 max_slot_tris = 1024;
    static constexpr u32 max_gen_tris = 131072;  // per frame
    static constexpr u32 max_gen_jobs = 64;      // per frame
    static constexpr u32 max_pool_pages = 65535; // u16 page numbers
    static constexpr u32 args_stride = 5 * sizeof(u32);
    static constexpr u32 tile_size = 16;    // grass_gpu.h GG_TILE
    static constexpr float widen = 4.f;     // grass_gpu.h GG_WIDEN
    static constexpr u32 depth_element = 4; // details_gpu.s l_special: the shadow maps

    static constexpr u32 cover_mips = 13, cover_rays = 4096; // grass_gpu.h GG_COVER_MIPS, GG_COVER_RAYS

    // The page record of the cull: first rank and the lists it goes to
    static constexpr u32 page_view = 1u << 31, page_shadow = 1u << 30;

    struct Blade // grass_gpu.h gg_blade
    {
        float pos[3];
        u32 a, b;
    };
    static_assert(sizeof(Blade) == 20);
    static constexpr u32 instance_size = 20; // grass_gpu.h GG_INSTANCE: a blade in a list

    struct SlotIn // grass_gpu_gen.cs gg_slot_in
    {
        DetailSlot_v3 raw;
        u32 tri_first, tri_count;
        u32 ground_count; // the triangles past them (indoor) only stop the ray
        u32 pad;
    };
    static_assert(sizeof(SlotIn) == 32);

    struct TriIn
    {
        Fvector v[3];
    };
    static_assert(sizeof(TriIn) == 36);

    explicit DetailGPU(CDetailManager& dm);
    ~DetailGPU();

    // false: no GPU path (shaders missing, a resource failed); the reason is in the log
    bool ok() const
    {
        return m_ok;
    }

    bool CanBindTexturesAsync() const;

    // In this order in a frame
    void Calc();                                                                                // CDetailManager::PrepareVisibility, any thread: the camera and HOM of the frame are known
    void Cull(CBackend& cmd_list);                                                              // render thread, after the opaque geometry: the generation, the culling against its depth
    u32 Render(CBackend& cmd_list, bool shadow, const CDetailManager::LocalGrass* local) const; // any thread, after Calc; the blades at most
    void SunCascades(bool sun);                                                                 // render thread, after the sun of the frame: the shadows of the next

private:
    struct Cluster // from level.details
    {
        Fbox box;
        u64 types{};           // detail models of its slots; 0: no grass
        u32 resident{u32(-1)}; // in m_residents
        u32 share_first{};     // in m_shares
    };

    struct Block // block_side x block_side clusters
    {
        vis_data vis;
        bool grass{};
    };

    struct Resident
    {
        u32 cluster;
        u32 pages_n;
        u16 pages[cluster_pages];
    };

    struct Job
    {
        u32 cluster;
        u32 rank_first;
        u32 pages_n;
        u16 pages[cluster_pages];
        u32 slot_first; // in m_gen_slots
    };

    struct Ground // a cluster ready to generate: its slots, its triangles in m_ground_tris
    {
        u32 cluster;
        u32 tri_first, tri_count;
        SlotIn slots[cluster_side * cluster_side]; // tri_first relative to the cluster's
    };

    struct Visible
    {
        float d;
        u32 cluster;
        u32 view;   // pages (PagesNeeded), 0 out of the view
        u32 shadow; // pages (ShadowPages)
    };

    CDetailManager& m_dm;
    const Fvector& m_eye; // the camera of the frame
    bool m_ok{};
    xr_vector<bool> m_ground_mtl; // per game material: the grass may stand on it
    bool m_pool_full_logged{};

    // The slots of level.details, with r__grass_gpu_fill their small holes filled (FillHoles): read by the generation instead of the level's
    xr_vector<DetailSlot> m_slots;

    // Level grid of clusters, of blocks
    u32 m_cx{}, m_cz{};
    xr_vector<Cluster> m_clusters;
    xr_vector<float> m_shares; // the part of the cells of a cluster with a blade of each of its types
    u32 m_bx{}, m_bz{};
    xr_vector<Block> m_blocks;

    xr_vector<Resident> m_residents;
    xr_vector<u16> m_free_pages;
    u32 m_pool_pages{};
    u32 m_pool_limit{max_pool_pages}; // lowered when the pool can't grow (video memory)

    // Frame data: written by Calc, read by Prepare, Cull, Render
    xr_vector<u32> m_vis_pages; // pairs: pool page, first rank | lists
    bool m_jobs_done{true};     // Prepare has dispatched m_jobs: a frame can end without it
    xr_vector<Job> m_jobs;
    xr_vector<SlotIn> m_gen_slots;
    xr_vector<TriIn> m_gen_tris;
    u32 m_lists{};                 // list_groups * the detail models
    u32 m_type_count[max_lists]{}; // list capacity
    u32 m_type_base[max_lists]{};

    // Culling constants of the frame (Calc)
    Fvector4 m_planes[6]{};
    u32 m_planes_n{};
    // The sun shadows (SunCascades): grass_gpu_cull.cs gg_shadow_box; false: no grass in them
    Fvector4 m_shadow_box[2]{};
    bool m_shadows{};

    // The density (Threshold): r__detail_density to the near distance, beyond it (near / d)^2: the same blades per pixel at every
    // distance, each wider as d / near; to 0 at the radius. The near distance is the farthest that fits the radius into the pool (FitPool),
    // eased; 0 until the first fit
    float m_near_fraction{}; // the ranks drawn near: the positions of a slot of cache_Decompress
    float m_radius{}, m_fade_inv{};
    float m_near{};
    float m_near_target{};
    xr_vector<float> m_fit_d; // FitPool: the distance of every cluster in the radius, gen_ahead closer (gathered over fit_frames)
    u32 m_fit_phase{};
    u32 m_trim_cursor{};  // TrimResidents: the next resident, a part of them per frame
    Fvector m_trim_eye{}; // the camera and the density of the round (the needs of the clusters)
    Fvector m_trim_key{};

    // The generation settings of the blades in the pool: all the grass is generated again when they change
    float m_gen_fill{};
    float m_gen_slope{};
    float m_still[4]{}; // the detail models kept out of the fill (DO_NO_WAVING: leaves, litter, stones), 16 bits per value

    xr_vector<Visible> m_visible, m_sorted; // m_sorted: the counting sort of m_visible
    xr_vector<u32> m_bucket_first;
    xr_vector<std::pair<float, u32>> m_wanted; // clusters with fewer ranks than their distance needs

    // The ground task (PrepareGround), run by Prepare: its data is touched by Calc only while no task runs
    xr_task_group m_ground_task;
    xr_atomic_bool m_ground_idle{true};
    bool m_ground_start{};           // a new request
    xr_vector<u32> m_ground_request; // clusters, nearest first
    xr_vector<Ground> m_ground_done;
    xr_vector<TriIn> m_ground_tris;
    xrXRC m_xrc;
    xr_vector<TriIn> m_slot_tris[cluster_side * cluster_side];

    // GPU
    ID3D11Buffer* m_pool{};
    ID3D11ShaderResourceView* m_pool_srv{};
    ID3D11UnorderedAccessView* m_pool_uav{};
    ID3D11Buffer* m_pool_old{}; // the pool before it grew: copied into the new one by Prepare

    ID3D11Buffer* m_list{}; // the instances of all the lists (stream 1 of m_decl)
    ID3D11UnorderedAccessView* m_list_uav{};
    u32 m_list_capacity{};

    ID3D11Buffer* m_args{};
    u32 m_args_cpu[max_lists * 5]{}; // m_args with no instances: the index count, the first index and vertex, the first instance
    ID3D11UnorderedAccessView* m_args_uav{};

    ID3D11Buffer* m_pages{};
    ID3D11ShaderResourceView* m_pages_srv{};
    u32 m_pages_capacity{};

    ID3D11Buffer* m_slots_in{};
    ID3D11ShaderResourceView* m_slots_in_srv{};
    ID3D11Buffer* m_tris_in{};
    ID3D11ShaderResourceView* m_tris_in_srv{};

    // The farthest depth per tile of the scene before the grass (grass_gpu_tiles.cs)
    ID3D11Texture2D* m_tiles{};
    ID3D11ShaderResourceView* m_tiles_srv{};
    ID3D11UnorderedAccessView* m_tiles_uav{};
    u32 m_tiles_w{}, m_tiles_h{};

    ref_cs m_cs_gen, m_cs_cover, m_cs_cull, m_cs_tiles;
    xr_vector<ref_shader> m_shaders; // per detail model: details_gpu.s with its texture

    // The detail models by petals (CreatePetals)
    ID3D11Buffer* m_vb{};
    ID3D11ShaderResourceView* m_vb_srv{};
    ID3D11Buffer* m_ib{};
    ID3D11ShaderResourceView* m_ib_srv{};
    ref_declaration m_decl; // decl_gpu
    // The area from the side at a scale of 1 per ray of m_cover, 0 until it is known; the fraction of the petals in the first one, in the ones
    // of the far list; log2 of the texels per m (until x is known, the area of the texture in uv per m2)
    Fvector4 m_petals[max_types]{};
    ID3D11Buffer* m_cover{}; // grass_gpu_cover.cs: the rays that meet the model, per mip of its texture
    ID3D11ShaderResourceView* m_cover_srv{};
    ID3D11UnorderedAccessView* m_cover_uav{};
    u32 m_covered{}; // the models done

    void Prepare(CBackend& cmd_list);
    void Cover(CBackend& cmd_list);
    static Fvector4 BendersBox();

    float FillGain() const
    {
        return 1.f + 4.f * m_gen_fill;
    } // grass_gpu.h gg_fill
    void FillHoles();
    bool CreatePetals();
    void LoadClusters();
    bool CreateResources();
    bool GrowPool(u32 pages); // Calc: a bigger pool, the old one kept for the copy
    bool EnsureList(u32 size);
    bool EnsurePages(u32 pairs);

    void BlockRange(float R, int& x0, int& x1, int& z0, int& z1) const; // the blocks around the camera within R
    float Threshold(float dist, float d0) const;                        // fraction of the ranks drawn at a distance
    void FitPool(float R);                                              // m_near_target: the near distance that fits the radius into the pool (a part of the radius per frame)
    u32 PagesNeeded(float dist) const;
    u32 PagesAhead(float dist) const;                   // PagesNeeded gen_ahead closer
    float ShadowFade(const Fbox& box) const;            // the density factor of the sun shadows over a box
    u32 ShadowPages(const Fbox& box, float dist) const; // the pages of a cluster in the sun shadows, 0 out of them
    void TrimResidents(float R);
    void FreePages(Resident& r, u32 keep);
    void RemoveResident(u32 index);
    void FreeAll();
    void PrepareGround(); // background task
    bool BuildGround(u32 cluster_id);
    bool AddJob(const Ground& g, Resident& r, u32 pages_to);
};
