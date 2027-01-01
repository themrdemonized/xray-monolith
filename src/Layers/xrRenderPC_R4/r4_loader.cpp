#include "stdafx.h"
#include "r4.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/fbasicvisual.h"
#include "../../xrEngine/fmesh.h"
#include "../../xrEngine/xrLevel.h"
#include "../../xrEngine/x_ray.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/Environment.h"
#include "../../xrCore/stream_reader.h"

#include "../xrRender/dxEnvironmentRender.h"
#include "../xrRender/dxRenderDeviceRender.h"

#include "../xrRenderDX10/dx10BufferUtils.h"
#include "../xrRenderDX10/3DFluid/dx103DFluidVolume.h"

#include "../xrRender/FHierrarhyVisual.h"
#include "../xrRender/FTreeVisual.h"
#include "r4_leaf_shadows.h"

#pragma warning(push)
#pragma warning(disable : 4995)
#include <malloc.h>
#pragma warning(pop)

extern xr_task_group textures_load_tasks;

// Both features use the same CPU copy of the main index buffers. Release the
// staging data before loading details, even when automatic HOM is disabled.
struct CRender::LevelGeometry : AutoHOM::Geometry
{
    xr_vector<xr_vector<LeafShadows::Vertex>> leaf_vertices;

    void capture_leaf_vertices(u32 id, const VertexDeclarator& decl, const BYTE* data, u32 count, u32 stride)
    {
        // Only accept the standard packed tree layout. Normal, tangent and
        // binormal can differ on the reverse side of a card.
        if (stride != 32 || decl.size() != 6 || decl[0].Stream || decl[0].Offset || decl[0].UsageIndex ||
            decl[0].Usage != D3DDECLUSAGE_POSITION || decl[0].Type != D3DDECLTYPE_FLOAT3 ||
            decl[4].Stream || decl[4].Offset != 24 || decl[4].UsageIndex ||
            decl[4].Usage != D3DDECLUSAGE_TEXCOORD || decl[4].Type != D3DDECLTYPE_SHORT4)
            return;

        auto& dst = leaf_vertices[id];
        dst.resize(count);
        for (auto& vertex : dst)
        {
            memcpy(vertex.data(), data, 12);
            memcpy(vertex.data() + 3, data + 24, 8);
            data += stride;
        }
    }
};

void CRender::level_Load(IReader* fs)
{
    R_ASSERT(0 != g_pGameLevel);
    R_ASSERT(!b_loaded);

    // Begin
    pApp->LoadBegin();
    dxRenderDeviceRender::Instance().Resources->DeferredLoad(TRUE);
    IReader* chunk;

    LevelGeometry buffers;
    xr_task_group geometryTasks;
    auto* geometry = ps_r__hom_auto && !g_dedicated_server ? &buffers : nullptr;

    // Shaders
    //	g_pGamePersistent->LoadTitle		("st_loading_shaders");
    g_pGamePersistent->LoadTitle();
    {
        chunk = fs->open_chunk(fsL_SHADERS);
        R_ASSERT2(chunk, "Level doesn't builded correctly.");
        u32 count = chunk->r_u32();
        Shaders.resize(count);
        if (geometry)
            geometry->walls.resize(count);

        // The size of walls is fixed before the workers start. Only shader creation
        // writes its flags. Each stream has its own declarations and GPU buffers.
        if (!g_dedicated_server)
        {
            geometryTasks.run([this, &buffers]
            {
                CStreamReader* geom = FS.rs_open("$level$", "level.geom");
                R_ASSERT2(geom, "level.geom");
                LoadBuffers(geom, FALSE, &buffers);
                LoadSWIs(geom);
                FS.r_close(geom);
            });
            geometryTasks.run([this]
            {
                CStreamReader* geom = FS.rs_open("$level$", "level.geomx");
                R_ASSERT2(geom, "level.geomx");
                LoadBuffers(geom, TRUE);
                FS.r_close(geom);
            });
        }

        for (u32 i = 0; i < count; i++) // skip first shader as "reserved" one
        {
            string512 n_sh, n_tlist;
            LPCSTR n = LPCSTR(chunk->pointer());
            chunk->skip_stringZ();
            if (0 == n[0])
                continue;
            xr_strcpy(n_sh, n);
            LPSTR delim = strchr(n_sh, '/');
            *delim = 0;
            xr_strcpy(n_tlist, delim + 1);
            Shaders[i] = dxRenderDeviceRender::Instance().Resources->Create(n_sh, n_tlist);
            // Only static level meshes can qualify. AutoHOM::add also checks
            // both compiled quality variants for opacity and depth writes.
            if (geometry && !xr_strcmp(n_sh, "default"))
                geometry->walls[i] = !strncmp(n_tlist, "crete\\", 6) || !strncmp(n_tlist, "ston\\", 5) ||
                                     !strncmp(n_tlist, "sign\\", 5) || !strncmp(n_tlist, "door\\", 5) ||
                                     !strncmp(n_tlist, "mtl\\", 4) || !strncmp(n_tlist, "wood\\", 5);
        }
        chunk->close();
    }

    // Components
    Wallmarks = xr_new<CWallmarksEngine>();
    Details = xr_new<CDetailManager>();

    if (!g_dedicated_server)
    {
        // VB,IB,SWI
        //		g_pGamePersistent->LoadTitle("st_loading_geometry");
        g_pGamePersistent->LoadTitle();
        geometryTasks.wait();

        // Visuals
        //		g_pGamePersistent->LoadTitle("st_loading_spatial_db");
        g_pGamePersistent->LoadTitle();
        chunk = fs->open_chunk(fsL_VISUALS);
        LoadVisuals(chunk, buffers);
        buffers = {};
        if (geometry)
            auto_hom.finish_load();
        chunk->close();

        // Details
        //		g_pGamePersistent->LoadTitle("st_loading_details");
        g_pGamePersistent->LoadTitle();
        Details->Load();

        // Create Water Shader & Terrain height data
        if (RImplementation.o.ssfx_water)
            Target->s_ssfx_water.create("ssfx_water");

        if (RImplementation.o.ssfx_terrain)
        {
            UpdateSSFXTerrain_Textures = true;
            Target->s_ssfx_terrain.create(Target->b_ssfx_terrain, "ssfx_terrain_build");
        }
    }

    // Sectors
    //	g_pGamePersistent->LoadTitle("st_loading_sectors_portals");
    g_pGamePersistent->LoadTitle();
    LoadSectors(fs);

    // 3D Fluid
    Load3DFluid();

    // HOM
    HOM.Load();

    // Lights
    // pApp->LoadTitle			("Loading lights...");
    LoadLights(fs);

    // End
    pApp->LoadEnd();

    // signal loaded
    b_loaded = TRUE;
}

void CRender::level_Unload()
{
    if (0 == g_pGameLevel)
        return;
    if (!b_loaded)
        return;

    clear_level_graphs();

    u32 I;

    // HOM
    auto_hom.unload();
    HOM.Unload();

    //*** Details
    Details->Unload();

    //*** Sectors
    // 1.
    xr_delete(rmPortals);
    pLastSector = 0;
    pOutdoorSector = 0;
    vLastCameraPos.set(0, 0, 0);
    // 2.
    for (I = 0; I < Sectors.size(); I++)
        xr_delete(Sectors[I]);
    Sectors.clear();
    // 3.
    for (I = 0; I < Portals.size(); I++)
        xr_delete(Portals[I]);
    Portals.clear();

    //*** Lights
    // Glows.Unload			();
    Lights.Unload();

    //*** Visuals
    for (I = 0; I < Visuals.size(); I++)
    {
        Visuals[I]->Release();
        xr_delete(Visuals[I]);
    }
    Visuals.clear();

    //*** SWI
    for (I = 0; I < SWIs.size(); I++)
        xr_free(SWIs[I].sw);
    SWIs.clear();

    //*** VB/IB
    _RELEASE(leaf_shadow_ib);
    for (I = 0; I < nVB.size(); I++)
        _RELEASE(nVB[I]);
    for (I = 0; I < xVB.size(); I++)
        _RELEASE(xVB[I]);
    nVB.clear();
    xVB.clear();
    for (I = 0; I < nIB.size(); I++)
        _RELEASE(nIB[I]);
    for (I = 0; I < xIB.size(); I++)
        _RELEASE(xIB[I]);
    nIB.clear();
    xIB.clear();
    nDC.clear();
    xDC.clear();

    //*** Components
    xr_delete(Details);
    xr_delete(Wallmarks);

    //*** Shaders
    Shaders.clear_and_free();
    dxRenderDeviceRender::Instance().Resources->ReleasePinnedShaders();

    const bool clearResources = psDeviceFlags2.test(rsClearAllResources);
    if (psDeviceFlags2.test(rsClearModels) || clearResources)
    {
        Models->ClearPool(true);
        Visuals.clear_and_free();
        if (clearResources)
        {
            // Drain queued uploads before taking the unload snapshot. A late
            // worker must not restore a surface after we release its owner.
            textures_load_tasks.wait();
            auto& env = g_pGamePersistent->Environment();
            static_cast<dxEnvironmentRender&>(*env.m_pRender).ReleaseSkies(env);
            Target->t_envmap_0->surface_set(nullptr);
            Target->t_envmap_1->surface_set(nullptr);
            dxRenderDeviceRender::Instance().Resources->UnloadAllTexturesOnLevelUnload();
            dxRenderDeviceRender::Instance().ResourcesDestroyNecessaryTextures();
            dxRenderDeviceRender::Instance().Resources->Evict();
        }
        dxRenderDeviceRender::Instance().Resources->Dump(false);
        //static int unload_counter = 0;
        //Msg("The Level Unloaded.======================== %d", ++unload_counter);
    }

    b_loaded = FALSE;
}

void CRender::LoadBuffers(CStreamReader* base_fs, BOOL _alternative, LevelGeometry* geometry)
{
    R_ASSERT2(base_fs, "Could not load geometry. File not found.");
    dxRenderDeviceRender::Instance().Resources->Evict();
    //	u32	dwUsage					= D3DUSAGE_WRITEONLY;

    xr_vector<VertexDeclarator>& _DC = _alternative ? xDC : nDC;
    xr_vector<ID3DVertexBuffer*>& _VB = _alternative ? xVB : nVB;
    xr_vector<ID3DIndexBuffer*>& _IB = _alternative ? xIB : nIB;

    // Vertex buffers
    {
        // Use DX9-style declarators
        CStreamReader* fs = base_fs->open_chunk(fsL_VB);
        R_ASSERT2(fs, "Could not load geometry. File 'level.geom?' corrupted.");
        u32 count = fs->r_u32();
        _DC.resize(count);
        _VB.resize(count);
        if (geometry)
        {
            geometry->leaf_vertices.resize(count);
            if (!geometry->walls.empty())
                geometry->vertices.resize(count);
        }
        u32 bufferSize = (MAXD3DDECLLENGTH + 1) * sizeof(D3DVERTEXELEMENT9);
        D3DVERTEXELEMENT9* dcl = (D3DVERTEXELEMENT9*)_alloca(bufferSize);
        for (u32 i = 0; i < count; i++)
        {
            // decl
            //			D3DVERTEXELEMENT9*	dcl		= (D3DVERTEXELEMENT9*) fs().pointer();
            fs->r(dcl, bufferSize);
            fs->advance(-(int)bufferSize);

            u32 dcl_len = D3DXGetDeclLength(dcl) + 1;
            _DC[i].resize(dcl_len);
            fs->r(_DC[i].begin(), dcl_len * sizeof(D3DVERTEXELEMENT9));

            // count, size
            u32 vCount = fs->r_u32();
            u32 vSize = D3DXGetDeclVertexSize(dcl, 0);
            Msg("* [Loading VB] %d verts, %d Kb", vCount, (vCount * vSize) / 1024);

            // Create and fill
            //BYTE*	pData		= 0;
            //R_CHK				(HW.pDevice->CreateVertexBuffer(vCount*vSize,dwUsage,0,D3DPOOL_MANAGED,&_VB[i],0));
            //R_CHK				(_VB[i]->Lock(0,0,(void**)&pData,0));
            //			CopyMemory			(pData,fs().pointer(),vCount*vSize);
            //fs->r				(pData,vCount*vSize);
            //_VB[i]->Unlock		();
            //	TODO: DX10: Check fragmentation.
            //	Check if buffer is less then 2048 kb
            BYTE* pData = xr_alloc<BYTE>(vCount * vSize);
            fs->r(pData, vCount * vSize);
            if (geometry)
                geometry->capture_leaf_vertices(i, _DC[i], pData, vCount, vSize);
            if (geometry && !geometry->walls.empty() && dcl[0].Stream == 0 && dcl[0].Usage == D3DDECLUSAGE_POSITION &&
                dcl[0].Type == D3DDECLTYPE_FLOAT3 && dcl[0].Offset + sizeof(Fvector) <= vSize)
            {
                auto& positions = geometry->vertices[i];
                positions.resize(vCount);
                for (u32 j = 0; j < vCount; ++j)
                    memcpy(&positions[j], pData + j * vSize + dcl[0].Offset, sizeof(Fvector));
            }
            dx10BufferUtils::CreateVertexBuffer(&_VB[i], pData, vCount * vSize);
            xr_free(pData);

            //			fs->advance			(vCount*vSize);
        }
        fs->close();
    }

    // Index buffers
    {
        CStreamReader* fs = base_fs->open_chunk(fsL_IB);
        u32 count = fs->r_u32();
        _IB.resize(count);
        if (geometry)
            geometry->indices.resize(count);
        for (u32 i = 0; i < count; i++)
        {
            u32 iCount = fs->r_u32();
            Msg("* [Loading IB] %d indices, %d Kb", iCount, (iCount * 2) / 1024);

            // Create and fill
            //BYTE*	pData		= 0;
            //R_CHK				(HW.pDevice->CreateIndexBuffer(iCount*2,dwUsage,D3DFMT_INDEX16,D3DPOOL_MANAGED,&_IB[i],0));
            //R_CHK				(_IB[i]->Lock(0,0,(void**)&pData,0));
            //			CopyMemory			(pData,fs().pointer(),iCount*2);
            //fs->r				(pData,iCount*2);
            //_IB[i]->Unlock		();

            //	TODO: DX10: Check fragmentation.
            //	Check if buffer is less then 2048 kb
            BYTE* pData = xr_alloc<BYTE>(iCount * 2);
            fs->r(pData, iCount * 2);
            if (geometry)
            {
                const auto* indices = reinterpret_cast<const u16*>(pData);
                geometry->indices[i].assign(indices, indices + iCount);
            }
            dx10BufferUtils::CreateIndexBuffer(&_IB[i], pData, iCount * 2);
            xr_free(pData);

            //			fs().advance		(iCount*2);
        }
        fs->close();
    }
}

void CRender::LoadVisuals(IReader* fs, const LevelGeometry& geometry)
{
    // One result per shared geometry range, including failed matches.
    using Range = std::array<u32, 6>;
    xr_map<Range, u32> ranges;
    xr_vector<u16> shadow_indices;
    u32 placements = 0;
    IReader* chunk = 0;
    u32 index = 0;
    dxRender_Visual* V = 0;
    ogf_header H;

    while ((chunk = fs->open_chunk(index)) != 0)
    {
        chunk->r_chunk_safe(OGF_HEADER, &H, sizeof(H));
        V = Models->Instance_Create(H.type);
        V->Load(0, chunk, 0);
        Visuals.push_back(V);
        if (H.type == MT_NORMAL && H.shader_id < geometry.walls.size() &&
            geometry.walls[H.shader_id] && !chunk->find_chunk(OGF_TEXTURE))
            auto_hom.add(geometry, V, *chunk);

        if (H.type == MT_TREE_ST && V->shader && V->shader->E[SE_R2_SHADOW] &&
            V->shader->E[SE_R2_SHADOW]->passes.size() == 1 &&
            V->shader->E[SE_R2_SHADOW]->passes[0] && V->shader->E[SE_R2_SHADOW]->passes[0]->leaf_shadow_state &&
            chunk->find_chunk(OGF_GCONTAINER) >= sizeof(Range))
        {
            Range range;
            chunk->r(range.data(), sizeof(range));
            const auto [vb, base, verts, ib, first, count] = range;
            const auto [it, inserted] = ranges.emplace(range, u32(-1));
            if (inserted && vb < geometry.leaf_vertices.size() && ib < geometry.indices.size())
            {
                const auto& vertices = geometry.leaf_vertices[vb];
                const auto& indices = geometry.indices[ib];
                const u32 offset = u32(shadow_indices.size());
                if (base < vertices.size() && verts <= vertices.size() - base &&
                    first < indices.size() && count <= indices.size() - first &&
                    LeafShadows::compact(vertices.data() + base, verts, indices.data() + first, count, shadow_indices))
                    it->second = offset;
            }
            static_cast<FTreeVisual_ST*>(V)->leaf_shadow_start = it->second;
            placements += it->second != u32(-1);
        }

        chunk->close();
        index++;
    }

    if (!shadow_indices.empty())
    {
        const u32 bytes = u32(shadow_indices.size() * sizeof(u16));
        if (SUCCEEDED(dx10BufferUtils::CreateIndexBuffer(&leaf_shadow_ib, shadow_indices.data(), bytes)))
            Msg("* Compact leaf shadows: %u placements, %u KB", placements, bytes / 1024);
        else
            Msg("! Could not create compact leaf shadow buffer, using original geometry");
    }
}

void CRender::LoadLights(IReader* fs)
{
    // lights
    Lights.Load(fs);
    Lights.LoadHemi();
}

struct b_portal
{
    u16 sector_front;
    u16 sector_back;
    svector<Fvector, 6> vertices;
};

void CRender::LoadSectors(IReader* fs)
{
    // allocate memory for portals
    u32 size = fs->find_chunk(fsL_PORTALS);
    R_ASSERT(0 == size % sizeof(b_portal));
    u32 count = size / sizeof(b_portal);
    Portals.resize(count);
    for (u32 c = 0; c < count; c++)
        Portals[c] = xr_new<CPortal>();

    // load sectors
    IReader* S = fs->open_chunk(fsL_SECTORS);
    for (u32 i = 0;; i++)
    {
        IReader* P = S->open_chunk(i);
        if (0 == P)
            break;

        CSector* __S = xr_new<CSector>();
        __S->load(*P);
        Sectors.push_back(__S);

        P->close();
    }
    S->close();

    // load portals
    if (count)
    {
        CDB::Collector CL;
        fs->find_chunk(fsL_PORTALS);
        for (u32 i = 0; i < count; i++)
        {
            b_portal P;
            fs->r(&P, sizeof(P));
            CPortal* __P = (CPortal*)Portals[i];
            __P->Setup(P.vertices.begin(), P.vertices.size(),
                       (CSector*)getSector(P.sector_front),
                       (CSector*)getSector(P.sector_back));
            for (u32 j = 2; j < P.vertices.size(); j++)
                CL.add_face_packed_D(
                    P.vertices[0], P.vertices[j - 1], P.vertices[j],
                    u32(i));
        }
        if (CL.getTS() < 2)
        {
            Fvector v1, v2, v3;
            v1.set(-20000.f, -20000.f, -20000.f);
            v2.set(-20001.f, -20001.f, -20001.f);
            v3.set(-20002.f, -20002.f, -20002.f);
            CL.add_face_packed_D(v1, v2, v3, 0);
        }

        // build portal model
        rmPortals = xr_new<CDB::MODEL>();
        rmPortals->build(CL.getV(), int(CL.getVS()), CL.getT(), int(CL.getTS()));
    }
    else
    {
        rmPortals = 0;
    }

    // debug
    //	for (int d=0; d<Sectors.size(); d++)
    //		Sectors[d]->DebugDump	();

    pLastSector = 0;

    // Search for default sector - assume "default" or "outdoor" sector is the largest one
    //. hack: need to know real outdoor sector
    CSector* largest_sector = 0;
    float largest_sector_vol = 0;
    for (u32 s = 0; s < Sectors.size(); s++)
    {
        CSector* S = (CSector*)Sectors[s];
        dxRender_Visual* V = S->root();
        float vol = V->vis.box.getvolume();
        if (vol > largest_sector_vol)
        {
            largest_sector_vol = vol;
            largest_sector = S;
        }
    }
    pOutdoorSector = largest_sector;
}

void CRender::LoadSWIs(CStreamReader* base_fs)
{
    // allocate memory for portals
    if (base_fs->find_chunk(fsL_SWIS))
    {
        CStreamReader* fs = base_fs->open_chunk(fsL_SWIS);
        u32 item_count = fs->r_u32();

        xr_vector<FSlideWindowItem>::iterator it = SWIs.begin();
        xr_vector<FSlideWindowItem>::iterator it_e = SWIs.end();

        for (; it != it_e; ++it)
            xr_free((*it).sw);

        SWIs.clear_not_free();

        SWIs.resize(item_count);
        for (u32 c = 0; c < item_count; c++)
        {
            FSlideWindowItem& swi = SWIs[c];
            swi.reserved[0] = fs->r_u32();
            swi.reserved[1] = fs->r_u32();
            swi.reserved[2] = fs->r_u32();
            swi.reserved[3] = fs->r_u32();
            swi.count = fs->r_u32();
            VERIFY(NULL == swi.sw);
            swi.sw = xr_alloc<FSlideWindow>(swi.count);
            fs->r(swi.sw, sizeof(FSlideWindow) * swi.count);
        }
        fs->close();
    }
}

void CRender::Load3DFluid()
{
    if (!RImplementation.o.volumetricfog)
        return;

    string_path fn_game;
    if (FS.exist(fn_game, "$level$", "level.fog_vol"))
    {
        IReader* F = FS.r_open(fn_game);
        u16 version = F->r_u16();

        if (version == 3)
        {
            u32 cnt = F->r_u32();
            for (u32 i = 0; i < cnt; ++i)
            {
                dx103DFluidVolume* pVolume = xr_new<dx103DFluidVolume>();
                pVolume->Load("", F, 0);

                //	Attach to sector's static geometry
                CSector* pSector = (CSector*)detectSector(pVolume->getVisData().sphere.P);
                //	3DFluid volume must be in render sector
                VERIFY(pSector);

                dxRender_Visual* pRoot = pSector->root();
                //	Sector must have root
                VERIFY(pRoot);
                VERIFY(pRoot->getType() == MT_HIERRARHY);

                ((FHierrarhyVisual*)pRoot)->children.push_back(pVolume);
            }
        }

        FS.r_close(F);
    }
}
