#include "stdafx.h"

#include "DetailManager_GPU.h"
#include "../../xrEngine/GameMtlLib.h"
#include "../../xrEngine/IGame_Persistent.h"

namespace
{
    // The vertices of a model (stream 0) and the blade from the list (stream 1, per instance: grass_gpu.h GG_INSTANCE); the
    // class of the instance stream and its integer words are set on the declaration (CreateResources): D3D9 declarations have neither
    D3DVERTEXELEMENT9 decl_gpu[]{
        {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
        {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
        {0, 24, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1},
        {0, 40, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2},
        {1, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
        {1, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 1},
        D3DDECL_END(),
    };
    struct Vertex // stream 0: deffer_grass_gpu.vs v_grass_gpu
    {
        Fvector P;
        float before; // the fraction of the petals that open before its own
        float u, v;
        Fvector across;           // along its petal from the middle to the vertex
        float share_inv;          // 1 / the fraction of the petals that open with it
        float across_u, across_v; // the texture along it
    };
    constexpr u32 pool_pages_start = 8192;                     // 0.5 M blades, 10 MB; then sized by FitPool, up to DetailGPU::max_pool_pages
    constexpr float shrink_width = 0.3f;                       // fraction of the density threshold over which a blade shrinks to 0
    constexpr u32 pool_reserve = 4 * DetailGPU::cluster_pages; // free pages; with fewer the clusters keep only what they need
    constexpr float radius_fade = 0.2f;                        // fraction of the radius over which the density goes to 0
    // Fraction of the way from the camera to the edge of the cascade over which the density of the sun shadows goes to 0: all of them in the near
    // half. By the way from the camera, not to the nearest edge: the camera stands on one, the shadows at its feet would fade too
    constexpr float shadow_fade = 0.5f;
    constexpr u32 fit_frames = 16;          // FitPool: the radius gathered over this many frames
    constexpr float far_check = 200.f;      // m: blocks out of sight farther than this are checked for missing ranks every 16th frame
    constexpr float gen_ahead = 16.f;       // m: a cluster gets the ranks it needs this much closer, fewer appends when the camera runs
    constexpr float ground_budget = 0.006f; // s per background task of the ground (the CDB queries)
    constexpr float sway_margin = 1.5f;     // the bounding sphere of a blade grown for the wind and the benders: no flicker at the screen edges

    ID3D11Buffer* create_buffer(const u32 size, const u32 bind, const D3D11_USAGE usage, const u32 misc, const u32 stride, LPCSTR name, const void* data = nullptr)
    {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = size;
        desc.Usage = usage;
        desc.BindFlags = bind;
        desc.CPUAccessFlags = usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
        desc.MiscFlags = misc;
        desc.StructureByteStride = stride;

        const D3D11_SUBRESOURCE_DATA init{data};
        ID3D11Buffer* buffer{};
        if (FAILED(HW.pDevice->CreateBuffer(&desc, data ? &init : nullptr, &buffer)))
        {
            Msg("! [%s] can't create the buffer [%s] of [%u] bytes", __FUNCTION__, name, size);
            return nullptr;
        }
        return buffer;
    }

    ID3D11ShaderResourceView* create_srv(ID3D11Buffer* buffer, const u32 elements, const DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = format;
        desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        desc.Buffer.FirstElement = 0;
        desc.Buffer.NumElements = elements;

        ID3D11ShaderResourceView* srv{};
        if (!buffer || FAILED(HW.pDevice->CreateShaderResourceView(buffer, &desc, &srv)))
            return nullptr;
        return srv;
    }

    ID3D11UnorderedAccessView* create_uav(ID3D11Buffer* buffer, const u32 elements, const bool raw)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
        desc.Format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
        desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        desc.Buffer.FirstElement = 0;
        desc.Buffer.NumElements = elements;
        desc.Buffer.Flags = raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0;

        ID3D11UnorderedAccessView* uav{};
        if (!buffer || FAILED(HW.pDevice->CreateUnorderedAccessView(buffer, &desc, &uav)))
            return nullptr;
        return uav;
    }

    // A structured buffer and its views in place of the old ones (no UAV when uav is null; the old buffer kept in *old when given): all of them
    // or none
    bool replace_structured(const u32 elements, const u32 stride, const D3D11_USAGE usage, LPCSTR name, ID3D11Buffer*& buffer, ID3D11ShaderResourceView*& srv,
                            ID3D11UnorderedAccessView** uav, ID3D11Buffer** old = nullptr)
    {
        ID3D11Buffer* b = create_buffer(elements * stride, D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0), usage,
                                        D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride, name);
        ID3D11ShaderResourceView* s = create_srv(b, elements);
        ID3D11UnorderedAccessView* u = uav && s ? create_uav(b, elements, false) : nullptr;
        if (!s || (uav && !u))
        {
            _RELEASE(s);
            _RELEASE(b);
            return false;
        }

        _RELEASE(srv);
        srv = s;
        if (uav)
        {
            if (*uav)
                (*uav)->Release();
            *uav = u;
        }
        if (old)
            *old = buffer;
        else
            _RELEASE(buffer);
        buffer = b;
        return true;
    }

    float distance_to_box(const Fvector& P, const Fbox& B)
    {
        const float dx = std::max({B.min.x - P.x, 0.f, P.x - B.max.x});
        const float dy = std::max({B.min.y - P.y, 0.f, P.y - B.max.y});
        const float dz = std::max({B.min.z - P.z, 0.f, P.z - B.max.z});
        return _sqrt(dx * dx + dy * dy + dz * dz);
    }

    // The reach of a blade of the largest scale from its axis
    float blade_radius(const CDetail& object)
    {
        const Fsphere& S = object.bv_sphere;
        return (S.R + _sqrt(_sqr(S.P.x) + _sqr(S.P.z))) * sway_margin;
    }

    // Pages of a cluster for a fraction of its ranks
    u32 pages_of(const float fraction)
    {
        return std::min(DetailGPU::cluster_pages, u32(std::ceil(fraction * DetailGPU::cluster_pages)));
    }

    u32 lowest_bit(const u64 mask)
    {
        unsigned long i;
        _BitScanForward64(&i, mask);
        return i;
    }

    bool slot_empty(const DetailSlot& S)
    {
        return S.id0 == DetailSlot::ID_Empty && S.id1 == DetailSlot::ID_Empty && S.id2 == DetailSlot::ID_Empty && S.id3 == DetailSlot::ID_Empty;
    }

    // The chance of each model of a slot to be the one of a cell, as grass_gpu_gen.cs picks it: one threshold for all, one of the models above it
    // evenly. The mean of 2 x 2 points (Gauss): exact on average, short by up to 15%
    // over a 64 m block of a real level with r__grass_gpu_fill 1
    void slot_chances(const DetailSlot& S, const float (&gain)[dm_obj_in_slot], float (&chance)[dm_obj_in_slot])
    {
        constexpr float points[]{0.2113249f, 0.7886751f};
        for (const float z : points)
        {
            for (const float x : points)
            {
                std::pair<float, u32> d[dm_obj_in_slot]; // density, model
                for (u32 i = 0; i < dm_obj_in_slot; ++i)
                {
                    const DetailPalette& p = S.palette[i];
                    const float a = float(p.a0) + (float(p.a1) - float(p.a0)) * x, b = float(p.a2) + (float(p.a3) - float(p.a2)) * x;
                    d[i] = {std::min((a + (b - a) * z) / 15.f * gain[i], 1.f), i};
                }
                std::sort(std::begin(d), std::end(d));
                // Between two densities the threshold is below the models from i on
                float sum{}, below{};
                for (u32 i = 0; i < dm_obj_in_slot; ++i)
                {
                    sum += (d[i].first - below) / float(dm_obj_in_slot - i);
                    below = d[i].first;
                    chance[d[i].second] += sum * 0.25f;
                }
            }
        }
    }

    // A slot of grass next to an empty one: 4 sides first, then the corners
    constexpr int hole_dx[8]{1, -1, 0, 0, 1, -1, 1, -1}, hole_dz[8]{0, 0, 1, -1, 1, 1, -1, -1};
    constexpr u32 hole_min_neighbours = 5; // of 8 with grass: a hole in a field, not the edge of a road or of a building

    // A dynamic buffer from the start; a failed map: the content of the frame before
    template <class T>
    void upload(CBackend& cmd_list, ID3D11Buffer* buffer, const xr_vector<T>& data)
    {
        ID3D11DeviceContext* context = HW.get_context(cmd_list.context_id);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (data.empty() || FAILED(context->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return;
        CopyMemory(mapped.pData, data.data(), data.size() * sizeof(T));
        context->Unmap(buffer, 0);
    }

    void bind_cs(CBackend& cmd_list, ref_cs& cs, std::initializer_list<ID3D11ShaderResourceView*> srvs, ID3D11UnorderedAccessView* uav0, ID3D11UnorderedAccessView* uav1 = nullptr)
    {
        cmd_list.set_CS(cs);
        cmd_list.set_Constants(&cs->constants);
        u32 slot{};
        for (ID3D11ShaderResourceView* srv : srvs)
            cmd_list.SRVSManager.SetCSResource(slot++, srv);
        ID3D11UnorderedAccessView* const uavs[]{uav0, uav1};
        HW.get_context(cmd_list.context_id)->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    }

    void unbind_cs(CBackend& cmd_list)
    {
        ID3D11UnorderedAccessView* const none[2]{};
        HW.get_context(cmd_list.context_id)->CSSetUnorderedAccessViews(0, 2, none, nullptr);
        cmd_list.clear_cs_resources();
    }

    bool shader_exists(LPCSTR file)
    {
        string_path name;
        strconcat(sizeof(name), name, RImplementation.getShaderPath(), file);
        return FS.exist("$game_shaders$", name);
    }
} // namespace

DetailGPU::DetailGPU(CDetailManager& dm)
    : m_dm(dm), m_eye(dm.m_detail_camera_position)
{
    // The grass of Screen Space Shaders
    if (HW.FeatureLevel < D3D_FEATURE_LEVEL_11_0 || !RImplementation.o.ssfx_motionvectors)
    {
        Msg("! [%s] no Direct3D 11.0 or no Screen Space Shaders: the CPU grass", __FUNCTION__);
        return;
    }
    for (LPCSTR file : {"grass_gpu_gen.cs", "grass_gpu_cover.cs", "grass_gpu_cull.cs", "grass_gpu_tiles.cs", "deffer_grass_gpu.vs", "deffer_grass_gpu_depth.vs",
                        "deffer_grass_gpu_depth.ps", "details_gpu.s"})
    {
        if (!shader_exists(file))
        {
            Msg("! [%s] no shader [%s]: the CPU grass", __FUNCTION__, file);
            return;
        }
    }
    if (m_dm.objects.size() >= max_types)
    {
        Msg("! [%s] [%u] detail models, at most [%u] on the GPU: the CPU grass", __FUNCTION__, u32(m_dm.objects.size()), max_types - 1);
        return;
    }
    for (const CDetail* object : m_dm.objects)
    {
        ref_shader& shader = m_shaders.emplace_back();
        shader.create("details_gpu", *object->texture);
        if (!shader || !shader->E[0] || !shader->E[depth_element])
        {
            Msg("! [%s] a detail model has no GPU shader: the CPU grass", __FUNCTION__);
            return;
        }
    }

    m_lists = list_groups * u32(m_dm.objects.size());
    if (!CreateResources() || !CreatePetals() || !EnsureList(65536) || !EnsurePages(4096))
    {
        Msg("! [%s] the GPU resources failed: the CPU grass", __FUNCTION__);
        return;
    }

    m_cs_gen = DEV->_CreateCS("grass_gpu_gen");
    m_cs_cover = DEV->_CreateCS("grass_gpu_cover");
    m_cs_cull = DEV->_CreateCS("grass_gpu_cull");
    m_cs_tiles = DEV->_CreateCS("grass_gpu_tiles");

    for (u32 t = 0; t < m_dm.objects.size(); ++t)
        if (m_dm.objects[t]->m_Flags.is(DO_NO_WAVING))
            m_still[t >> 4] += float(1u << (t & 15));

    // The ground of the grass: not passable, not a tree (the collision of a trunk near the roots would hold the grass above the ground)
    for (u32 i = 0; i < GMLib.CountMaterial(); ++i)
    {
        const SGameMtl* mtl = GMLib.GetMaterialByIdx(u16(i));
        m_ground_mtl.push_back(!mtl->Flags.test(SGameMtl::flPassable) && strncmp(*mtl->m_Name, "materials\\tree", 14) != 0);
    }

    m_gen_fill = ps_r__grass_gpu_fill;
    m_gen_slope = ps_ssfx_terrain_grass_slope;
    FillHoles();
    LoadClusters();
    m_ok = true;

    Msg("* [%s] GPU grass: [%u] x [%u] clusters, pool [%u] blades", __FUNCTION__, m_cx, m_cz, m_pool_pages * page_blades);
}

DetailGPU::~DetailGPU()
{
    m_ground_task.wait();

    _RELEASE(m_pool_srv);
    _RELEASE(m_pool_uav);
    _RELEASE(m_pool);
    _RELEASE(m_pool_old);
    _RELEASE(m_list_uav);
    _RELEASE(m_list);
    _RELEASE(m_args_uav);
    _RELEASE(m_args);
    _RELEASE(m_tiles_srv);
    _RELEASE(m_tiles_uav);
    _RELEASE(m_tiles);
    _RELEASE(m_vb_srv);
    _RELEASE(m_vb);
    _RELEASE(m_ib_srv);
    _RELEASE(m_ib);
    _RELEASE(m_cover_srv);
    _RELEASE(m_cover_uav);
    _RELEASE(m_cover);
    _RELEASE(m_pages_srv);
    _RELEASE(m_pages);
    _RELEASE(m_slots_in_srv);
    _RELEASE(m_slots_in);
    _RELEASE(m_tris_in_srv);
    _RELEASE(m_tris_in);
}

bool DetailGPU::CreateResources()
{
    if (!GrowPool(pool_pages_start))
        return false;

    constexpr u32 args_misc = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    m_args = create_buffer(m_lists * args_stride, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, args_misc, 0, "grass args");
    m_args_uav = create_uav(m_args, m_lists * args_stride / sizeof(u32), true);

    const u32 slots_in = max_gen_jobs * cluster_side * cluster_side;
    m_slots_in = create_buffer(slots_in * sizeof(SlotIn), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(SlotIn), "grass slots");
    m_slots_in_srv = create_srv(m_slots_in, slots_in);
    m_tris_in = create_buffer(max_gen_tris * sizeof(TriIn), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(TriIn), "grass tris");
    m_tris_in_srv = create_srv(m_tris_in, max_gen_tris);

    m_decl = DEV->_CreateDecl(decl_gpu);
    for (const u32 e : {4u, 5u})
    {
        D3D11_INPUT_ELEMENT_DESC& d = m_decl->dx10_dcl_code[e];
        d.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
        d.InstanceDataStepRate = 1;
    }
    m_decl->dx10_dcl_code[5].Format = DXGI_FORMAT_R32G32_UINT;

    return m_args_uav && m_slots_in_srv && m_tris_in_srv;
}

// The detail models by petals: the separate quads (or strips) they are made of, in the order the far blades keep them: the largest first,
// then the ones least parallel to them. A model in the far list is its first petals only, a quarter of them
bool DetailGPU::CreatePetals()
{
    struct Petal
    {
        float area{};
        Fvector normal{}, across{}; // of its triangles; the horizontal axis in it
        xr_vector<u16> indices;
    };
    xr_vector<Vertex> vertices;
    xr_vector<u16> indices;

    const u32 types = u32(m_dm.objects.size());
    for (u32 t = 0; t < types; ++t)
    {
        const CDetail& object = *m_dm.objects[t];
        const auto* V = object.vertices;

        // The petal of a vertex: the lowest vertex it is joined to by triangles or by the same place
        xr_vector<u16> petal_of(object.number_vertices);
        for (u32 v = 0; v < object.number_vertices; ++v)
            petal_of[v] = u16(std::find_if(V, V + v, [&](const auto& w)
                                           {
                                               return w.P.similar(V[v].P) && w.u == V[v].u && w.v == V[v].v;
                                           }) -
                              V);
        const auto join = [&](const u16 a, const u16 b)
        {
            std::replace(petal_of.begin(), petal_of.end(), std::max(a, b), std::min(a, b));
        };
        for (u32 i = 0; i < object.number_indices; i += 3)
            for (const u32 k : {1u, 2u})
                join(petal_of[object.indices[i]], petal_of[object.indices[i + k]]);

        xr_map<u16, Petal> petals;
        float area{}, uv_area{};
        for (u32 i = 0; i < object.number_indices; i += 3)
        {
            const u16* I = object.indices + i;
            Petal& p = petals[petal_of[I[0]]];
            Fvector n;
            n.mknormal_non_normalized(V[I[0]].P, V[I[1]].P, V[I[2]].P);
            p.area += n.magnitude() * 0.5f;
            area += n.magnitude() * 0.5f;
            uv_area += std::abs((V[I[1]].u - V[I[0]].u) * (V[I[2]].v - V[I[0]].v) - (V[I[2]].u - V[I[0]].u) * (V[I[1]].v - V[I[0]].v)) * 0.5f;
            p.normal.mad(n, p.normal.dotproduct(n) < 0.f ? -1.f : 1.f);
            p.indices.insert(p.indices.end(), I, I + 3);
        }
        for (auto& [first, p] : petals)
        {
            p.across.set(p.normal.z, 0.f, -p.normal.x);
            if (p.across.square_magnitude() > EPS_S * p.normal.square_magnitude())
                p.across.normalize();
            else
                p.across.set(1.f, 0.f, 0.f);
        }

        const u32 base_vertex = vertices.size(), base_index = indices.size(), petals_n = petals.size(), far_n = (petals_n + 3) / 4;
        for (u32 v = 0; v < object.number_vertices; ++v)
            vertices.push_back({V[v].P, 0.f, V[v].u, V[v].v, {}, 0.f, 0.f, 0.f});

        float before{};
        u32 far_indices{};
        xr_vector<Fvector> chosen;
        for (u32 n = 0; n < petals_n; ++n)
        {
            const auto rank = [&](const Petal& p)
            {
                float turn = 1.f;
                for (const Fvector& c : chosen)
                    turn = std::min(turn, std::abs(c.x * p.across.z - c.z * p.across.x) + 0.05f);
                return p.area * turn;
            };
            const auto it = std::max_element(petals.begin(), petals.end(), [&](const auto& a, const auto& b)
                                             {
                                                 return rank(a.second) < rank(b.second);
                                             });
            const Petal& p = it->second;

            // The point of it that holds a point of the texture (the triangle nearest to it)
            const auto surface = [&](const float u, const float v)
            {
                Fvector at{};
                float inside = -flt_max;
                for (u32 i = 0; i < p.indices.size(); i += 3)
                {
                    const auto &a = V[p.indices[i]], &b = V[p.indices[i + 1]], &c = V[p.indices[i + 2]];
                    const float bu = b.u - a.u, bv = b.v - a.v, cu = c.u - a.u, cv = c.v - a.v, det = bu * cv - cu * bv;
                    if (det == 0.f)
                        continue;
                    const float kb = ((u - a.u) * cv - cu * (v - a.v)) / det, kc = (bu * (v - a.v) - (u - a.u) * bv) / det, ka = 1.f - kb - kc;
                    if (const float m = std::min({ka, kb, kc}); m > inside)
                    {
                        inside = m;
                        at.mul(a.P, ka).mad(b.P, kb).mad(c.P, kc);
                    }
                }
                return at;
            };
            // It is cut along the axis of the texture that lies flatter: a vertex goes along its row to the point of the petal at the middle
            float flattest = 2.f; // the rise over the length, at most 1
            for (const bool by_v : {false, true})
            {
                const auto at = [&](const u16 v)
                {
                    return by_v ? V[v].v : V[v].u;
                };
                const auto [lo, hi] = std::minmax_element(p.indices.begin(), p.indices.end(), [&](const u16 a, const u16 b)
                                                          {
                                                              return at(a) < at(b);
                                                          });
                const float middle = (at(*lo) + at(*hi)) * 0.5f;
                xr_vector<Fvector> across;
                float rise{}, length{};
                for (const u16 v : p.indices)
                {
                    Fvector& to = across.emplace_back();
                    to.sub(V[v].P, by_v ? surface(V[v].u, middle) : surface(middle, V[v].v));
                    rise += std::abs(to.y);
                    length += to.magnitude();
                }
                if (rise >= flattest * length)
                    continue;
                flattest = rise / length;
                for (u32 i = 0; i < p.indices.size(); ++i)
                {
                    Vertex& d = vertices[base_vertex + p.indices[i]];
                    d.across = across[i];
                    d.across_u = by_v ? 0.f : at(p.indices[i]) - middle;
                    d.across_v = by_v ? at(p.indices[i]) - middle : 0.f;
                }
            }
            indices.insert(indices.end(), p.indices.begin(), p.indices.end());

            before += p.area / std::max(area, EPS_S);
            if (n == 0)
                m_petals[t].y = before;
            if (n + 1 == far_n)
            {
                m_petals[t].z = before;
                far_indices = indices.size() - base_index;
            }
            chosen.push_back(p.across);
            petals.erase(it);
        }
        // The petals of the far list open together, then the others: slowly, over most of the way to the camera, not one by one in a step each
        for (u32 i = base_index; i < indices.size(); ++i)
        {
            Vertex& d = vertices[base_vertex + indices[i]];
            const bool few = i - base_index < far_indices;
            d.before = few ? 0.f : m_petals[t].z;
            d.share_inv = 1.f / std::max(few ? m_petals[t].z : 1.f - m_petals[t].z, EPS);
        }
        m_petals[t].w = uv_area / std::max(area, EPS_S);

        // The indirect args with no instances (Cull: the first instance of each list, then the instance counts)
        for (u32 g = 0; g < list_groups; ++g)
        {
            u32* args = &m_args_cpu[(g * types + t) * 5];
            args[0] = g == far_lists ? far_indices : object.number_indices;
            args[2] = base_index;
            args[3] = base_vertex;
        }
    }

    m_vb = create_buffer(vertices.size() * sizeof(Vertex), D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE, 0, 0, "grass vertices", vertices.data());
    m_vb_srv = create_srv(m_vb, vertices.size() * sizeof(Vertex) / sizeof(float), DXGI_FORMAT_R32_FLOAT);
    m_ib = create_buffer(indices.size() * sizeof(u16), D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE, 0, 0, "grass indices", indices.data());
    m_ib_srv = create_srv(m_ib, indices.size(), DXGI_FORMAT_R16_UINT);
    return m_vb_srv && m_ib_srv && replace_structured(types * cover_mips, sizeof(u32), D3D11_USAGE_DEFAULT, "grass cover", m_cover, m_cover_srv, &m_cover_uav);
}

// The pool grows (from the worker thread, before any pass of the frame records a draw): the new pages are free, the old pool is copied
// into the new one by Prepare before anything else reads or writes it
bool DetailGPU::GrowPool(const u32 pages)
{
    VERIFY(!m_pool_old && pages > m_pool_pages && pages <= max_pool_pages);
    if (!replace_structured(pages * page_blades, sizeof(Blade), D3D11_USAGE_DEFAULT, "grass pool", m_pool, m_pool_srv, &m_pool_uav, &m_pool_old))
        return false;

    // Taken from the back: the lowest new page first
    m_free_pages.reserve(pages);
    for (u32 p = pages; p > m_pool_pages; --p)
        m_free_pages.push_back(u16(p - 1));
    m_pool_pages = pages;
    return true;
}

// The visible list: grows (from the worker thread, before any pass of the frame records a draw)
bool DetailGPU::EnsureList(const u32 size)
{
    if (size <= m_list_capacity)
        return true;
    const u32 capacity = std::max(size * 2, 1u << 20); // grown rarely: a new buffer in a frame is a hitch
    // Written by the cull, read by the input assembler: a raw buffer (D3D11 binds no structured one as vertices)
    ID3D11Buffer* list = create_buffer(capacity * instance_size, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                                       D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, "grass list");
    ID3D11UnorderedAccessView* uav = create_uav(list, capacity * instance_size / sizeof(u32), true);
    if (!uav)
    {
        _RELEASE(list);
        return false;
    }
    _RELEASE(m_list_uav);
    _RELEASE(m_list);
    m_list = list;
    m_list_uav = uav;
    m_list_capacity = capacity;
    return true;
}

bool DetailGPU::EnsurePages(const u32 pairs)
{
    if (pairs <= m_pages_capacity)
        return true;
    const u32 capacity = std::max(pairs * 2, 65536u);
    if (!replace_structured(capacity, 2 * sizeof(u32), D3D11_USAGE_DYNAMIC, "grass pages", m_pages, m_pages_srv, nullptr))
        return false;
    m_pages_capacity = capacity;
    return true;
}

// The level's grass; with r__grass_gpu_fill no single-slot holes (an empty 2 x 2 m slot amid grass): the grass of a neighbour, its height
// range covering the neighbours' (the ground of the hole is found by the generation's ray between them)
void DetailGPU::FillHoles()
{
    const DetailHeader& H = m_dm.dtH;
    const DetailSlot* level = m_dm.dtSlots;
    m_slots.assign(level, level + size_t(H.size_x) * H.size_z);
    if (m_gen_fill == 0.f)
        return;

    u32 filled{};
    for (u32 z = 1; z + 1 < H.size_z; ++z)
    {
        for (u32 x = 1; x + 1 < H.size_x; ++x)
        {
            if (!slot_empty(level[z * H.size_x + x]))
                continue;

            u32 neighbours{};
            const DetailSlot* from{};
            float y_lo = flt_max, y_hi = -flt_max;
            for (u32 n = 0; n < 8; ++n)
            {
                const DetailSlot* N = &level[(z + hole_dz[n]) * H.size_x + (x + hole_dx[n])];
                DetailSlot S = *N; // its getters are not const
                if (slot_empty(S))
                    continue;
                ++neighbours;
                if (!from)
                    from = N;
                y_lo = std::min(y_lo, S.r_ybase());
                y_hi = std::max(y_hi, S.r_ybase() + S.r_yheight());
            }
            if (neighbours < hole_min_neighbours)
                continue;

            DetailSlot& D = m_slots[z * H.size_x + x];
            D = *from;
            D.y_base = u32(std::clamp(std::floor((y_lo + 200.f) / 0.2f), 0.f, 4095.f));
            D.y_height = u32(std::clamp(std::ceil((y_hi - D.r_ybase()) / 0.1f), 0.f, 255.f));
            ++filled;
        }
    }
    Msg("* [%s] grass: [%u] holes of one slot filled", __FUNCTION__, filled);
}

void DetailGPU::LoadClusters()
{
    const DetailHeader& H = m_dm.dtH;
    m_cx = (H.size_x + cluster_side - 1) / cluster_side;
    m_cz = (H.size_z + cluster_side - 1) / cluster_side;
    m_clusters.assign(m_cx * m_cz, {});

    m_bx = (m_cx + block_side - 1) / block_side;
    m_bz = (m_cz + block_side - 1) / block_side;
    m_blocks.assign(m_bx * m_bz, {});
    m_shares.clear();
    for (Block& B : m_blocks)
        B.vis.clear();

    for (u32 cz = 0; cz < m_cz; ++cz)
    {
        for (u32 cx = 0; cx < m_cx; ++cx)
        {
            Cluster& C = m_clusters[cz * m_cx + cx];
            C.box.invalidate();
            float shares[max_types]{};

            for (u32 z = 0; z < cluster_side; ++z)
            {
                for (u32 x = 0; x < cluster_side; ++x)
                {
                    const u32 db_x = cx * cluster_side + x, db_z = cz * cluster_side + z;
                    if (db_x >= H.size_x || db_z >= H.size_z)
                        continue;

                    DetailSlot& S = m_slots[db_z * H.size_x + db_x];
                    if (slot_empty(S))
                        continue;

                    float gain[dm_obj_in_slot]{}, chance[dm_obj_in_slot]{};
                    for (u32 i = 0; i < dm_obj_in_slot; ++i)
                    {
                        const u32 id = S.r_id(i);
                        if (id != DetailSlot::ID_Empty && id < m_dm.objects.size())
                        {
                            C.types |= u64(1) << id;
                            gain[i] = m_dm.objects[id]->m_Flags.is(DO_NO_WAVING) ? 1.f : FillGain();
                        }
                    }
                    slot_chances(S, gain, chance);
                    for (u32 i = 0; i < dm_obj_in_slot; ++i)
                        if (chance[i] > 0.f)
                            shares[S.r_id(i)] += chance[i] / float(cluster_side * cluster_side);

                    const float sx = float(int(db_x) - H.offs_x) * DETAIL_SLOT_SIZE, sz = float(int(db_z) - H.offs_z) * DETAIL_SLOT_SIZE;
                    C.box.modify(Fvector{sx, S.r_ybase(), sz});
                    C.box.modify(Fvector{sx + DETAIL_SLOT_SIZE, S.r_ybase() + S.r_yheight(), sz + DETAIL_SLOT_SIZE});
                }
            }

            if (C.types)
            {
                // Blades stand up from the ground: up to the tallest model above the slot top
                float top{};
                C.share_first = m_shares.size();
                for (u64 m = C.types; m; m &= m - 1)
                {
                    const u32 t = lowest_bit(m);
                    m_shares.push_back(shares[t]);
                    const CDetail& object = *m_dm.objects[t];
                    top = std::max(top, object.bv_bb.max.y * object.m_fMaxScale * 2.f);
                }
                C.box.max.y += top;
                C.box.grow(EPS_L);

                Block& B = m_blocks[(cz / block_side) * m_bx + cx / block_side];
                B.vis.box.merge(C.box);
                B.grass = true;
            }
        }
    }

    for (Block& B : m_blocks)
        if (B.grass)
            B.vis.box.getsphere(B.vis.sphere.P, B.vis.sphere.R);
}

void DetailGPU::BlockRange(const float R, int& x0, int& x1, int& z0, int& z1) const
{
    const DetailHeader& H = m_dm.dtH;
    const auto block_of = [](const float w, const int offs, const u32 count)
    {
        return std::clamp(iFloor((w / DETAIL_SLOT_SIZE + float(offs)) / float(cluster_side * block_side)), 0, int(count) - 1);
    };
    x0 = block_of(m_eye.x - R, H.offs_x, m_bx);
    x1 = block_of(m_eye.x + R, H.offs_x, m_bx);
    z0 = block_of(m_eye.z - R, H.offs_z, m_bz);
    z1 = block_of(m_eye.z + R, H.offs_z, m_bz);
}

// The curve of grass_gpu_cull.cs
float DetailGPU::Threshold(const float dist, const float d0) const
{
    const float fade = std::min((m_radius - dist) * m_fade_inv, 1.f);
    if (fade <= 0.f)
        return 0.f;
    return m_near_fraction * fade * (dist <= d0 ? 1.f : _sqr(d0 / dist));
}

// The pages of all the clusters with grass in the radius (as they are generated: gen_ahead closer) against the pool: the farthest near
// distance that leaves a tenth of it free.
void DetailGPU::FitPool(const float R)
{
    // Every frame the block rows of its phase; the scale when all the phases are gathered
    if (m_fit_phase == 0)
        m_fit_d.clear();
    int x0, x1, z0, z1;
    BlockRange(R, x0, x1, z0, z1);
    for (int bz = z0; bz <= z1; ++bz)
    {
        if (u32(bz) % fit_frames != m_fit_phase)
            continue;
        for (int bx = x0; bx <= x1; ++bx)
        {
            const Block& B = m_blocks[u32(bz) * m_bx + u32(bx)];
            if (!B.grass || distance_to_box(m_eye, B.vis.box) >= R)
                continue;
            const u32 cx_end = std::min(u32(bx + 1) * block_side, m_cx), cz_end = std::min(u32(bz + 1) * block_side, m_cz);
            for (u32 cz = u32(bz) * block_side; cz < cz_end; ++cz)
            {
                for (u32 cx = u32(bx) * block_side; cx < cx_end; ++cx)
                {
                    const Cluster& C = m_clusters[cz * m_cx + cx];
                    if (!C.types)
                        continue;
                    const float d = distance_to_box(m_eye, C.box);
                    if (d < R)
                        m_fit_d.push_back(std::max(d - gen_ahead, 0.f));
                }
            }
        }
    }

    if (++m_fit_phase < fit_frames)
        return;
    m_fit_phase = 0;

    const auto pages_at = [&](const float d0)
    {
        u64 n{};
        for (const float d : m_fit_d)
            n += pages_of(Threshold(d, d0));
        return n;
    };

    const u64 budget = u64(m_pool_limit) * 9 / 10;
    u64 need = pages_at(R);
    if (need <= budget)
        m_near_target = R;
    else
    {
        float lo = 0.f, hi = R;
        for (int i = 0; i < 10; ++i)
        {
            const float d0 = 0.5f * (lo + hi);
            (pages_at(d0) <= budget ? lo : hi) = d0;
        }
        // Nearer at once (the pool), farther only by 2% (no churn as the camera moves)
        if (lo < m_near_target || lo > m_near_target * 1.02f)
            m_near_target = lo;
        need = budget;
    }

    // The pool sized for the radius now, not when the camera runs into the grass: a buffer of tens of MB made then is a hitch
    const u32 want = u32(std::min<u64>(m_pool_limit, need + need / 8 + pool_reserve));
    if (want > m_pool_pages && !m_pool_old)
    {
        if (!GrowPool(want))
        {
            Msg("! [%s] the grass pool can't grow to [%u] blades", __FUNCTION__, want * page_blades);
            m_pool_limit = m_pool_pages;
        }
    }
}

u32 DetailGPU::PagesNeeded(const float dist) const
{
    return pages_of(Threshold(dist, m_near));
}

u32 DetailGPU::PagesAhead(const float dist) const
{
    return PagesNeeded(std::max(dist - gen_ahead, 0.f));
}

// The blades in the sun shadows: the last cascade with grass (render_sun_cascade) of this frame, read by the Calc and the Cull of the next
void DetailGPU::SunCascades(const bool sun)
{
    m_shadows = sun && psDeviceFlags2.test(rsGrassShadow) && ps_ssfx_grass_shadows.x > 0.f;
    if (!m_shadows)
        return;

    const Fmatrix& M = RImplementation.m_sun_cascades[iCeil(ps_ssfx_grass_shadows.x) - 1].cull_xform;
    const Fvector4 rows[]{{M._11, M._21, M._31, M._41}, {M._12, M._22, M._32, M._42}};
    for (u32 i = 0; i < 2; ++i)
    {
        const Fvector4& r = rows[i];
        const float at = r.x * m_eye.x + r.y * m_eye.y + r.z * m_eye.z + r.w; // the camera: often on an edge, the cascade lies ahead of it
        const float to_max = std::max(1.f - at, EPS_L), to_min = std::max(1.f + at, EPS_L), k = 1.f / (shadow_fade * to_max);
        m_shadow_box[i].set(r.x * k, r.y * k, r.z * k, -to_max / to_min);
    }
}

// The point of the box nearest to the camera on the way to the cascade edges, as grass_gpu_cull.cs: > 0 in the cascade, at most 1
float DetailGPU::ShadowFade(const Fbox& box) const
{
    Fvector c, h;
    box.get_CD(c, h);
    c.sub(m_eye);
    float edge{};
    for (const Fvector4& r : m_shadow_box)
    {
        const float at = r.x * c.x + r.y * c.y + r.z * c.z, reach = std::abs(r.x * h.x) + std::abs(r.y * h.y) + std::abs(r.z * h.z);
        edge = std::max({edge, at - reach, (at + reach) * r.w});
    }
    return std::clamp(1.f / shadow_fade - edge, 0.f, 1.f);
}

u32 DetailGPU::ShadowPages(const Fbox& box, const float dist) const
{
    return pages_of(Threshold(dist, m_near) * std::min(ShadowFade(box) / (1.f - shrink_width), 1.f));
}

void DetailGPU::FreePages(Resident& r, const u32 keep)
{
    while (r.pages_n > keep)
        m_free_pages.push_back(r.pages[--r.pages_n]);
}

void DetailGPU::RemoveResident(const u32 index)
{
    m_clusters[m_residents[index].cluster].resident = u32(-1);
    if (index != m_residents.size() - 1)
    {
        m_residents[index] = m_residents.back();
        m_clusters[m_residents[index].cluster].resident = index;
    }
    m_residents.pop_back();
}

void DetailGPU::FreeAll()
{
    for (Resident& r : m_residents)
    {
        FreePages(r, 0);
        m_clusters[r.cluster].resident = u32(-1);
    }
    m_residents.clear();
}

// Free the far clusters, trim the ones over their need by a half (against back and forth; exactly when the pool is short)
void DetailGPU::TrimResidents(const float R)
{
    // The pool nearly full: no slack, the pages go to the clusters short of them
    const bool pressed = m_free_pages.size() < pool_reserve;
    // A round once the needs changed (the camera moved by a quarter of a cluster, the density), at once when pressed;
    // a part of the residents per frame: all of them in 8 frames, 4 when pressed
    if (m_trim_cursor >= m_residents.size())
    {
        const Fvector key{m_near, m_near_fraction, m_radius};
        if (!pressed && m_trim_key.similar(key) && m_eye.distance_to_sqr(m_trim_eye) < _sqr(cluster_size / 4))
            return;
        m_trim_cursor = 0;
        m_trim_eye = m_eye;
        m_trim_key = key;
    }
    u32 count = u32(m_residents.size()) / (pressed ? 4 : 8) + 1;
    while (count-- && m_trim_cursor < m_residents.size())
    {
        const u32 i = m_trim_cursor;
        Resident& r = m_residents[i];
        const float d = distance_to_box(m_eye, m_clusters[r.cluster].box);
        const u32 need = d > R * 1.1f ? 0 : PagesAhead(d);
        if (r.pages_n > (pressed ? need : need + need / 2 + 1) || need == 0)
            FreePages(r, need);
        if (!r.pages_n)
        {
            RemoveResident(i); // the last one moved here: the next
            continue;
        }
        ++m_trim_cursor;
    }
}

// Background task: the slots and the ground triangles of the requested clusters (nearest first), in a time budget
void DetailGPU::PrepareGround()
{
    PROF_EVENT("Grass ground", PROF_CAT(Visibility));
    CTimer timer;
    timer.Start();

    for (const u32 cluster_id : m_ground_request)
    {
        if (!m_ground_done.empty() && timer.GetElapsed_sec() > ground_budget)
            break;
        if (!BuildGround(cluster_id))
            break;
    }
    m_ground_idle = true;
}

bool DetailGPU::BuildGround(const u32 cluster_id)
{
    const DetailHeader& H = m_dm.dtH;
    const u32 cx = cluster_id % m_cx, cz = cluster_id / m_cx;
    const float ox = float(int(cx * cluster_side) - H.offs_x) * DETAIL_SLOT_SIZE, oz = float(int(cz * cluster_side) - H.offs_z) * DETAIL_SLOT_SIZE;
    constexpr u32 slots_n = cluster_side * cluster_side;

    Ground g{};
    g.cluster = cluster_id;
    Fbox boxes[slots_n];
    bool empty[slots_n];
    for (u32 z = 0; z < cluster_side; ++z)
    {
        for (u32 x = 0; x < cluster_side; ++x)
        {
            const u32 s = z * cluster_side + x, db_x = cx * cluster_side + x, db_z = cz * cluster_side + z;
            DetailSlot S{};
            if (db_x < H.size_x && db_z < H.size_z)
                S = m_slots[db_z * H.size_x + db_x];
            else
                for (u32 i = 0; i < dm_obj_in_slot; ++i)
                    S.w_id(i, DetailSlot::ID_Empty);
            pack_v3(g.slots[s].raw, S);
            empty[s] = slot_empty(S);

            Fbox& box = boxes[s];
            box.min.set(ox + x * DETAIL_SLOT_SIZE, S.r_ybase(), oz + z * DETAIL_SLOT_SIZE);
            box.max.set(box.min.x + DETAIL_SLOT_SIZE, S.r_ybase() + S.r_yheight(), box.min.z + DETAIL_SLOT_SIZE);
            box.grow(EPS_L);
        }
    }

    // The ground: one query of the cluster box, each triangle to the slots its bounds reach (cache_Decompress queries each slot box;
    // a few more triangles change nothing, the ray test is exact). Only the ones of the ground (m_ground_mtl) a ray down can hit; no grass
    // in the indoor sectors: their triangles go behind the ground ones
    for (auto& list : m_slot_tris)
        list.clear();

    CDB::MODEL* model = g_pGameLevel->ObjectSpace.GetStaticModel();
    const CDB::TRI* tris = g_pGameLevel->ObjectSpace.GetStaticTris();
    const Fvector* verts = g_pGameLevel->ObjectSpace.GetStaticVerts();

    Fvector bC, bD;
    m_clusters[cluster_id].box.get_CD(bC, bD);
    m_xrc.box_options(CDB::OPT_FULL_TEST);
    m_xrc.box_query(model, bC, bD);

    u32 total{};
    for (u32 i = 0, n = m_xrc.r_count(); i < n; ++i)
    {
        const CDB::TRI& T = tris[m_xrc.r_begin()[i].id];
        if (!m_ground_mtl[T.material])
            continue;

        const TriIn tri{{verts[T.verts[0]], verts[T.verts[1]], verts[T.verts[2]]}};
        Fvector e1, e2, n_up;
        e1.sub(tri.v[1], tri.v[0]);
        e2.sub(tri.v[2], tri.v[0]);
        n_up.crossproduct(e1, e2);
        if (n_up.y <= 0.f)
            continue;

        const bool ground = !RImplementation.pOutdoorSector || RImplementation.getSector(T.sector) == RImplementation.pOutdoorSector;

        Fbox tb;
        tb.invalidate();
        for (const Fvector& v : tri.v)
            tb.modify(v);

        const auto slot_of = [](const float w, const float o)
        {
            return std::clamp(iFloor((w - o) / DETAIL_SLOT_SIZE), 0, int(cluster_side) - 1);
        };
        const int x0 = slot_of(tb.min.x, ox), x1 = slot_of(tb.max.x, ox), z0 = slot_of(tb.min.z, oz), z1 = slot_of(tb.max.z, oz);
        for (int z = z0; z <= z1; ++z)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const u32 s = u32(z) * cluster_side + u32(x);
                xr_vector<TriIn>& list = m_slot_tris[s];
                if (empty[s] || !tb.intersect(boxes[s]) || list.size() == max_slot_tris)
                    continue;
                list.push_back(tri);
                if (ground)
                    std::swap(list[g.slots[s].ground_count++], list.back());
                ++total;
            }
        }
    }

    // All the ground of a task fits the generation of one frame
    if (m_ground_tris.size() + total > max_gen_tris)
        return false;

    g.tri_first = m_ground_tris.size();
    for (u32 s = 0; s < slots_n; ++s)
    {
        g.slots[s].tri_first = m_ground_tris.size() - g.tri_first; // relative to the cluster's first triangle
        g.slots[s].tri_count = m_slot_tris[s].size();
        m_ground_tris.insert(m_ground_tris.end(), m_slot_tris[s].begin(), m_slot_tris[s].end());
    }
    g.tri_count = total;
    m_ground_done.push_back(g);
    return true;
}

// A generation job of the ranks [r.pages_n, pages_to) of a cluster with its ground ready
bool DetailGPU::AddJob(const Ground& g, Resident& r, const u32 pages_to)
{
    if (m_free_pages.empty())
    {
        if (!m_pool_full_logged)
        {
            m_pool_full_logged = true;
            Msg("! [%s] the grass pool is full ([%u] blades)", __FUNCTION__, m_pool_pages * page_blades);
        }
        return false;
    }
    VERIFY(m_jobs.size() < max_gen_jobs && m_gen_tris.size() + g.tri_count <= max_gen_tris); // a task's ground: at most these

    Job& job = m_jobs.emplace_back();
    job.cluster = g.cluster;
    job.rank_first = r.pages_n * page_blades;
    job.pages_n = 0;
    job.slot_first = m_gen_slots.size();

    const u32 tri_base = m_gen_tris.size();
    for (const SlotIn& slot : g.slots)
    {
        SlotIn& in = m_gen_slots.emplace_back(slot);
        in.tri_first += tri_base;
    }
    m_gen_tris.insert(m_gen_tris.end(), m_ground_tris.begin() + g.tri_first, m_ground_tris.begin() + g.tri_first + g.tri_count);

    while (r.pages_n < pages_to && !m_free_pages.empty())
    {
        const u16 page = m_free_pages.back();
        m_free_pages.pop_back();
        r.pages[r.pages_n++] = page;
        job.pages[job.pages_n++] = page;
    }

    return true;
}

void DetailGPU::Calc()
{
    PROF_EVENT("Grass clusters", PROF_CAT(Visibility));

    m_vis_pages.clear();

    // The last jobs not dispatched (no Cull in that frame): kept, their pages already count as generated
    const bool can_generate = m_jobs_done;
    if (can_generate)
    {
        m_jobs.clear();
        m_gen_slots.clear();
        m_gen_tris.clear();
    }

    CFrustum view;
    view.CreateFromMatrix(m_dm.m_detail_full_transform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
    m_planes_n = std::min(u32(view.p_count), u32(std::size(m_planes)));
    for (u32 i = 0; i < m_planes_n; ++i)
        m_planes[i].set(view.planes[i].n.x, view.planes[i].n.y, view.planes[i].n.z, view.planes[i].d);

    const float R = float(ps_r__detail_radius);
    // The positions of CDetailManager::cache_Decompress: (size + 1)^2 per slot, its edges shared with the neighbours
    m_near_fraction = std::min(1.f, _sqr(float(iCeil(DETAIL_SLOT_SIZE / ps_current_detail_density) + 1)) * _sqr(cluster_side) / float(cluster_ranks));
    m_radius = R;
    m_fade_inv = 1.f / (radius_fade * R);

    // The clusters in the view: a blade reaches past the edge of its cluster
    float reach{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = *m_dm.objects[t];
        reach = std::max(reach, blade_radius(object) * object.m_fMaxScale * 0.9f * ps_current_detail_height);
    }
    reach *= std::clamp(R / std::max(m_near, 1.f), 1.f, widen); // the farthest are the widest
    for (int i = 0; i < view.p_count; ++i)
        view.planes[i].d -= reach;

    FitPool(R);
    // Eased: the threshold moves slowly, the blades shrink and grow instead of popping; the first fit at once
    m_near = m_near > 0.f ? m_near + (m_near_target - m_near) * 0.1f : m_near_target;
    if (std::abs(m_near_target - m_near) < 0.005f * m_near_target)
        m_near = m_near_target;

    TrimResidents(R);

    // Clusters in the radius, block by block: the ones to cull for the view (frustum, HOM of the block; nearest first) and for the sun
    // shadows (in the cascade), the ones short of ranks (to generate, seen or not: no pop-in when the camera turns; out of sight checked
    // every 4th frame, far blocks every 16th)
    m_visible.clear();
    m_wanted.clear();
    {
        int x0, x1, z0, z1;
        BlockRange(R, x0, x1, z0, z1);
        for (int bz = z0; bz <= z1; ++bz)
        {
            for (int bx = x0; bx <= x1; ++bx)
            {
                Block& B = m_blocks[u32(bz) * m_bx + u32(bx)];
                if (!B.grass)
                    continue;
                const float db = distance_to_box(m_eye, B.vis.box);
                if (db >= R)
                    continue;

                u32 block_mask = view.getMask();
                const bool in_view = view.testAABB(&B.vis.box.min.x, block_mask) != fcvNone && RImplementation.HOM.visible(B.vis);
                const bool in_shadow = m_shadows && ShadowFade(B.vis.box) > 0.f;
                // Out of sight: every 4th frame, far blocks every 16th (their need changes slowly), spread over the frames
                const u32 period_mask = db < far_check ? 3 : 15;
                if (!in_view && !in_shadow && ((u32(bx + bz * 5) + Device.dwFrame) & period_mask) != 0)
                    continue;

                const u32 cx_end = std::min(u32(bx + 1) * block_side, m_cx), cz_end = std::min(u32(bz + 1) * block_side, m_cz);
                for (u32 cz = u32(bz) * block_side; cz < cz_end; ++cz)
                {
                    for (u32 cx = u32(bx) * block_side; cx < cx_end; ++cx)
                    {
                        const u32 id = cz * m_cx + cx;
                        const Cluster& C = m_clusters[id];
                        if (!C.types)
                            continue;

                        const float d = distance_to_box(m_eye, C.box);
                        if (d >= R)
                            continue;

                        const u32 need = PagesNeeded(d), shadow = in_shadow ? ShadowPages(C.box, d) : 0;
                        if (need > (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                            m_wanted.emplace_back(d, id);

                        u32 mask = block_mask;
                        const u32 seen = in_view && view.testAABB(&C.box.min.x, mask) != fcvNone ? need : 0;
                        if (seen || shadow)
                            m_visible.push_back({d, id, seen, shadow});
                    }
                }
            }
        }

        // Nearest first, to 2 m (finer order does not matter): a counting sort
        constexpr float bucket = 2.f;
        m_bucket_first.assign(u32(R / bucket) + 2, 0);
        for (const Visible& v : m_visible)
            ++m_bucket_first[u32(v.d / bucket) + 1];
        for (u32 i = 1; i < m_bucket_first.size(); ++i)
            m_bucket_first[i] += m_bucket_first[i - 1];
        m_sorted.resize(m_visible.size());
        for (const Visible& v : m_visible)
            m_sorted[m_bucket_first[u32(v.d / bucket)]++] = v;
        m_visible.swap(m_sorted);
    }

    // Generation of the missing ranks, nearest first: the ground of the clusters is prepared by a background task (the CDB queries, any
    // number per frame), its result becomes the jobs of the next Calc; each cluster gets the ranks it needs gen_ahead closer
    if (can_generate && m_ground_idle)
    {
        // New generation settings: all the grass again (no job and no ground of the old ones in flight)
        if (m_gen_fill != ps_r__grass_gpu_fill || m_gen_slope != ps_ssfx_terrain_grass_slope)
        {
            FreeAll();
            m_ground_done.clear();
            m_wanted.clear();
            m_gen_fill = ps_r__grass_gpu_fill;
            m_gen_slope = ps_ssfx_terrain_grass_slope;
            FillHoles();
            LoadClusters();
        }

        for (const Ground& g : m_ground_done)
        {
            Cluster& C = m_clusters[g.cluster];
            const float d = distance_to_box(m_eye, C.box);
            const u32 need = d < R ? PagesAhead(d) : 0;
            if (need <= (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                continue;

            if (C.resident == u32(-1))
            {
                C.resident = m_residents.size();
                Resident& added = m_residents.emplace_back();
                added.cluster = g.cluster;
                added.pages_n = 0;
            }
            Resident& r = m_residents[C.resident];
            if (!AddJob(g, r, need))
                break; // the rest is asked again
        }
        m_ground_done.clear();
        m_ground_tris.clear();

        // The next request: the nearest clusters still short of ranks
        m_ground_request.clear();
        const u32 count = std::min(max_gen_jobs, u32(m_wanted.size()));
        std::partial_sort(m_wanted.begin(), m_wanted.begin() + count, m_wanted.end());
        for (u32 i = 0; i < count; ++i)
        {
            const auto [d, id] = m_wanted[i];
            const Cluster& C = m_clusters[id];
            if (PagesNeeded(d) > (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                m_ground_request.push_back(id);
        }
        m_ground_start = !m_ground_request.empty();
    }
    m_jobs_done = m_jobs.empty();

    // The pages to cull, the list sizes per detail model
    const u32 types = u32(m_dm.objects.size());
    float blades[max_lists]{}; // expected
    for (const Visible& v : m_visible)
    {
        const Cluster& C = m_clusters[v.cluster];
        if (C.resident == u32(-1))
            continue;

        // The pages of each list
        const Resident& r = m_residents[C.resident];
        const u32 view_pages = std::min(r.pages_n, v.view), shadow_pages = std::min(r.pages_n, v.shadow);
        const u32 pages = std::max(view_pages, shadow_pages);
        for (u32 p = 0; p < pages; ++p)
        {
            m_vis_pages.push_back(r.pages[p]);
            m_vis_pages.push_back(p * page_blades | (p < view_pages ? page_view : 0) | (p < shadow_pages ? page_shadow : 0));
        }

        const float* share = &m_shares[C.share_first];
        for (u64 m = C.types; m; m &= m - 1)
        {
            const u32 t = lowest_bit(m);
            const float n = *share++ * float(page_blades);
            blades[t] += n * float(view_pages);
            blades[shadow_lists * types + t] += n * float(shadow_pages);
        }
    }

    // Room for the chance: 5 standard deviations of a count of random blades, the 15% of slot_chances, some for the lists of a few
    u32 base{};
    for (u32 l = 0; l < m_lists; ++l)
    {
        if (l / types == far_lists)
        {
            m_type_count[l] = m_type_count[l - types];
            m_type_base[l] = m_type_base[l - types];
            continue;
        }
        m_type_count[l] = blades[l] > 0.f ? u32(blades[l] * 1.15f + 5.f * _sqrt(blades[l])) + 16 : 0;
        m_type_base[l] = base;
        base += m_type_count[l];
    }

    if (!EnsureList(base) || !EnsurePages(m_vis_pages.size() / 2))
    {
        // Out of video memory: nothing this frame
        m_vis_pages.clear();
        std::fill_n(m_type_count, m_lists, 0);
    }
}

void DetailGPU::Prepare(CBackend& cmd_list)
{
    PIX_EVENT_CTX(cmd_list, GRASS_PREPARE);

    if (m_ground_start)
    {
        m_ground_start = false;
        m_ground_task.wait(); // idle: at its end
        m_ground_idle = false;
        m_ground_task.run([this]
                          {
                              PrepareGround();
                          });
    }

    // The pool grew: its blades into the new one, before the jobs write the new pages
    if (m_pool_old)
    {
        HW.get_context(cmd_list.context_id)->CopySubresourceRegion(m_pool, 0, 0, 0, 0, m_pool_old, 0, nullptr);
        _RELEASE(m_pool_old);
    }
    if (m_jobs_done)
        return;
    m_jobs_done = true;

    upload(cmd_list, m_slots_in, m_gen_slots);
    upload(cmd_list, m_tris_in, m_gen_tris);

    bind_cs(cmd_list, m_cs_gen, {m_slots_in_srv, m_tris_in_srv}, m_pool_uav);
    cmd_list.set_c("gg_still", m_still[0], m_still[1], m_still[2], m_still[3]);

    const DetailHeader& H = m_dm.dtH;
    for (const Job& job : m_jobs)
    {
        const u32 cx = job.cluster % m_cx, cz = job.cluster / m_cx;
        const float ox = float(int(cx * cluster_side) - H.offs_x) * DETAIL_SLOT_SIZE, oz = float(int(cz * cluster_side) - H.offs_z) * DETAIL_SLOT_SIZE;

        // Only the pages of the job: the groups past them do not exist
        float pages[cluster_pages];
        for (u32 p = 0; p < job.pages_n; ++p)
            pages[p] = float(job.pages[p]);

        cmd_list.set_c("gg_gen_origin", ox, oz, float(cx), float(cz));
        cmd_list.set_c("gg_gen_job", float(job.slot_first), float(job.rank_first), m_gen_slope, FillGain());
        cmd_list.set_c_bytes(cmd_list.get_c("gg_gen_pages"), pages, job.pages_n * sizeof(float));
        cmd_list.Compute(job.pages_n, 1, 1);
    }
    unbind_cs(cmd_list);
}

bool DetailGPU::CanBindTexturesAsync() const
{
    // The textures of the depth are among the ones of the view
    return std::all_of(m_shaders.begin(), m_shaders.end(), [](const ref_shader& shader)
                       {
                           return CDetailManager::can_bind_async(shader->E[0]);
                       });
}

// The area each detail model covers from the side (grass_gpu_cover.cs), once its texture is loaded: all its petals are kept until then
void DetailGPU::Cover(CBackend& cmd_list)
{
    // Binding loads the textures, here also of the models not in the view yet: CanBindTexturesAsync is for all of them
    for (u32 t = m_covered; t < m_shaders.size(); ++t)
        cmd_list.set_Element(m_shaders[t]->E[0]);

    for (; m_covered < m_shaders.size() && CDetailManager::can_bind_async(m_shaders[m_covered]->E[0]); ++m_covered)
    {
        const CDetail& object = *m_dm.objects[m_covered];
        CTexture& texture = *m_shaders[m_covered]->E[depth_element]->passes[0]->T->front().second; // s_base: the only one of the PS

        const Fbox& B = object.bv_bb;
        const float half_width = _sqrt(_sqr(std::max(-B.min.x, B.max.x)) + _sqr(std::max(-B.min.z, B.max.z))), height = std::max(B.max.y, 0.f);
        const u32* args = &m_args_cpu[m_covered * 5];
        bind_cs(cmd_list, m_cs_cover, {m_vb_srv, m_ib_srv, texture.get_SRView()}, m_cover_uav);
        cmd_list.set_c("gg_model", float(args[0]), float(args[2]), float(args[3]), float(m_covered * cover_mips));
        cmd_list.set_c("gg_box", half_width, height, 0.f, 0.f);
        cmd_list.Compute(cover_mips, 1, 1);
        unbind_cs(cmd_list);

        Fvector4& P = m_petals[m_covered];
        P.x = 2.f * half_width * height / cover_rays;
        P.w = 0.5f * std::log2(P.w * float(texture.get_Width()) * float(texture.get_Height()));
    }
}

void DetailGPU::Cull(CBackend& cmd_list)
{
    Prepare(cmd_list);

    // No pages: every list count 0, the args not read
    const u32 pages_n = m_vis_pages.size() / 2;
    if (!pages_n || !m_dm.m_detail_frame.outdoor_visible)
        return;

    PIX_EVENT_CTX(cmd_list, GRASS_CULL);
    ID3D11DeviceContext* context = HW.get_context(cmd_list.context_id);

    for (u32 l = 0; l < m_lists; ++l)
    {
        // StartInstanceLocation: the first instance of the list; the far one starts at its end
        m_args_cpu[l * 5 + 4] = m_type_base[l] + (l / u32(m_dm.objects.size()) == far_lists ? m_type_count[l] : 0);
    }
    context->UpdateSubresource(m_args, 0, nullptr, m_args_cpu, 0, 0);

    const u32 width = Device.dwWidth, height = Device.dwHeight;
    const u32 tiles_w = (width + tile_size - 1) / tile_size, tiles_h = (height + tile_size - 1) / tile_size;
    if (tiles_w != m_tiles_w || tiles_h != m_tiles_h)
    {
        _RELEASE(m_tiles_srv);
        _RELEASE(m_tiles_uav);
        _RELEASE(m_tiles);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = tiles_w;
        desc.Height = tiles_h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        R_CHK(HW.pDevice->CreateTexture2D(&desc, nullptr, &m_tiles));
        R_CHK(HW.pDevice->CreateShaderResourceView(m_tiles, nullptr, &m_tiles_srv));
        R_CHK(HW.pDevice->CreateUnorderedAccessView(m_tiles, nullptr, &m_tiles_uav));
        m_tiles_w = tiles_w;
        m_tiles_h = tiles_h;
    }

    Cover(cmd_list);
    upload(cmd_list, m_pages, m_vis_pages);

    Fvector4 types[max_types]{}, petals[max_types]{};
    u32 lists[max_lists][4]{};
    const Fmatrix& P = Device.mProject;
    const float mip = SSManager.GetMipLODBias() - std::log2(P._22 * 0.5f * float(height)); // of a texel per m at 1 m
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = *m_dm.objects[t];
        types[t].set(object.bv_sphere.P.y, blade_radius(object), object.m_fMinScale * 0.5f * ps_current_detail_height,
                     object.m_fMaxScale * 0.9f * ps_current_detail_height);
        // The petals of a typical blade on every cell of the near density
        const float cells = m_near_fraction * float(cluster_ranks) / _sqr(cluster_size);
        const float scale = (types[t].z + types[t].w) * 0.5f;
        petals[t].set(m_petals[t].x * _sqr(scale) * cells, m_petals[t].y, std::ceil(m_petals[t].z * 255.f), m_petals[t].w - std::log2(scale) + mip);
    }
    for (u32 l = 0; l < m_lists; ++l)
    {
        lists[l][0] = m_type_base[l];
        lists[l][1] = m_type_count[l];
    }

    // The farthest depth per tile: the depth target unbound to be read (phase_scene_begin binds it again)
    cmd_list.set_ZB(nullptr);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    bind_cs(cmd_list, m_cs_tiles, {HW.pBaseZB_SRV}, m_tiles_uav);
    cmd_list.Compute(tiles_w, tiles_h, 1);
    unbind_cs(cmd_list);

    bind_cs(cmd_list, m_cs_cull, {m_pool_srv, m_pages_srv, m_tiles_srv, m_cover_srv}, m_list_uav, m_args_uav);
    cmd_list.set_c("gg_eye", m_eye.x, m_eye.y, m_eye.z, float(m_dm.objects.size()));
    cmd_list.set_c_bytes(cmd_list.get_c("gg_planes"), m_planes, sizeof m_planes);
    cmd_list.set_c("gg_thin", m_near_fraction, m_near_fraction * _sqr(m_near), m_radius, m_fade_inv);
    cmd_list.set_c("gg_cull_misc", float(m_planes_n), 1.f / shrink_width, 1.f / std::max(m_near, 1.f), 0.f);
    cmd_list.set_c("gg_vp", m_dm.m_detail_full_transform);
    cmd_list.set_c("gg_occ", float(width) / tile_size, float(height) / tile_size, float(tiles_w - 1), float(tiles_h - 1));
    cmd_list.set_c("gg_occ_depth", P._11 * 0.5f * float(width) / tile_size, P._22 * 0.5f * float(height) / tile_size, P._33, P._43);
    cmd_list.set_c("gg_shadow", 1.f / shadow_fade, m_near_fraction / (1.f - shrink_width), 0.f, 0.f);
    cmd_list.set_c_bytes(cmd_list.get_c("gg_shadow_box"), m_shadow_box, sizeof m_shadow_box);
    cmd_list.set_c_bytes(cmd_list.get_c("gg_types"), types, sizeof types);
    cmd_list.set_c_bytes(cmd_list.get_c("gg_lists"), lists, m_lists * sizeof lists[0]);
    cmd_list.set_c_bytes(cmd_list.get_c("gg_petals"), petals, sizeof petals);
    cmd_list.Compute(pages_n, 1, 1);
    unbind_cs(cmd_list);
}

// The box (min x, z, max x, z) of the benders, of this frame and of the one before: past it the VS skips them (deffer_grass_gpu.vs)
Fvector4 DetailGPU::BendersBox()
{
    Fvector4 box{flt_max, flt_max, -flt_max, -flt_max};
    const auto& B = RImplementation.benders;
    const auto add = [&](const Fvector4& P, const Fvector4& D)
    {
        if (D.w == 0.f) // its strength
            return;
        const float r = P.w > 0.f ? P.w : B.setup.x; // "non_dynamic" of the VS
        box.set(std::min(box.x, P.x - r), std::min(box.y, P.z - r), std::max(box.z, P.x + r), std::max(box.w, P.z + r));
    };
    for (int i = B.count && B.pos[0].w == 0.f ? 1 : 0; i < B.count; ++i) // the first one: the player, if it bends the grass
    {
        add(B.pos[i], B.dir[i]);
        add(B.prev_pos[i], B.prev_dir[i]);
    }
    return box;
}

u32 DetailGPU::Render(CBackend& cmd_list, const bool shadow, const CDetailManager::LocalGrass* local) const
{
    PIX_EVENT_CTX(cmd_list, GRASS_RENDER);

    static shared_str c_draw{"gg_draw"}, c_draw_eye{"gg_draw_eye"}, c_light{"gg_light"}, c_benders{"gg_benders"};

    // The sun shadows: their own lists (in the cascade); the view and the lights: the view lists, the full ones and the far
    const bool sun = shadow && !local;
    const u32 types = u32(m_dm.objects.size());
    constexpr u32 stride = instance_size, offset = 0;
    HW.get_context(cmd_list.context_id)->IASetVertexBuffers(1, 1, &m_list, &stride, &offset); // the engine binds stream 0 only
    cmd_list.set_CullMode(CULL_NONE);
    cmd_list.set_xform_world(Fidentity);

    // The view: the G-buffer by the alpha test, one pass (a depth pass first costs a second pass of the geometry and of the same pixels,
    // more than the shading it spares); the shadows: the depth only
    u32 submitted{};
    const R_constant_table* constants{};
    for (u32 list = sun ? shadow_lists * types : 0, end = (sun ? list_groups : shadow_lists) * types; list < end; ++list)
    {
        if (!m_type_count[list])
            continue;
        if (list / types != far_lists) // in the room of the view's
            submitted += m_type_count[list];

        const u32 t = list % types;
        const CDetail& object = *m_dm.objects[t];
        ref_selement& element = m_shaders[t]->E[shadow ? depth_element : 0];
        cmd_list.set_Element(element);
        if (constants != &*element->passes[0]->constants)
        {
            constants = &*element->passes[0]->constants;
            m_dm.set_frame_constants(cmd_list);
            cmd_list.set_c(c_draw_eye, m_eye.x, m_eye.y, m_eye.z, 0.f);
            if (local)
                cmd_list.set_c(c_light, local->position.x, local->position.y, local->position.z, local->range_sqr);
            else
                cmd_list.set_c(c_light, 0.f, 0.f, 0.f, 0.f);
            cmd_list.set_c(c_benders, BendersBox());
        }

        cmd_list.set_c(c_draw, object.m_Flags.is(DO_NO_WAVING) ? 1.f : 0.f, 1.f / std::max(m_near, 1.f),
                       object.m_fMaxScale * 0.9f * ps_current_detail_height, 0.f);
        cmd_list.set_Format(&*m_decl);
        cmd_list.set_Vertices(m_vb, sizeof(Vertex));
        cmd_list.set_Indices(m_ib);
        cmd_list.RenderIndirect(m_args, list * args_stride);
    }
    cmd_list.set_CullMode(CULL_CCW);
    return submitted;
}
