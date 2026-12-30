// WallmarksEngine.h: interface for the CWallmarksEngine class.
//
//////////////////////////////////////////////////////////////////////
#pragma once

namespace WallmarksEngine
{
    struct wm_slot;
}

class CSkeletonWallmark;
class CKinematics;

class CWallmarksEngine
{
public:
    typedef WallmarksEngine::wm_slot wm_slot;

public:
    struct static_wallmark
    {
        Fsphere bounds;
        xr_vector<FVF::LIT> verts;
        float m_fTimeStart;

        float m_fTimeEnd;

        IC float TimeStart()
        {
            return m_fTimeStart;
        }
        IC float TimeEnd()
        {
            return m_fTimeEnd;
        }
    };

    typedef xr_vector<static_wallmark*> StaticWMVec;
    typedef xr_unordered_map<IRender_Sector*, StaticWMVec> StaticWMSectorMap;
    typedef xr_vector<wm_slot*> WMSlotVec;

private:
    StaticWMVec static_pool;
    WMSlotVec marks;
    ref_geom hGeom;

    Fvector sml_normal;
    CFrustum sml_clipper;
    sPoly sml_poly_dest;
    sPoly sml_poly_src;

    xrXRC xrc;
    CDB::Collector sml_collector;
    xr_vector<u32> sml_adjacency;

    xrCriticalSection lock;

private:
    wm_slot* FindSlot(ref_shader shader);
    wm_slot* AppendSlot(ref_shader shader);

private:
    void BuildMatrix(Fmatrix& dest, float invsz, const Fvector& from);
    void RecurseTri(u32 T, Fmatrix& mView, static_wallmark& W);
    void AddWallmark_internal(CDB::TRI* pTri, const Fvector* pVerts, const Fvector& contact_point, ref_shader hTexture, float sz, float ttl = 0.f, bool random_rotation = true);
    void AddWallmark_internal(CDB::TRI* pTri, const Fvector* pVerts, const Fvector& contact_point, ref_shader hTexture, float sz, float ttl, float rotation);

    static_wallmark* static_wm_allocate();
    void static_wm_render(static_wallmark* W, FVF::LIT*& V, u32 first, u32 count);
    void static_wm_destroy(static_wallmark* W);

    void skeleton_wm_render(intrusive_ptr<CSkeletonWallmark>, FVF::LIT*& V);

public:
    CWallmarksEngine();
    ~CWallmarksEngine();
    // edit wallmarks
    void AddStaticWallmark(CDB::TRI* pTri, const Fvector* pVerts, const Fvector& contact_point, ref_shader hTexture, float sz, float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true);

    // demonized: add user defined rotation to wallmark
    void AddStaticWallmark(CDB::TRI* pTri, const Fvector* pVerts, const Fvector& contact_point, ref_shader hTexture, float sz, float ttl, bool ignore_opt, float rotation);

    void AddSkeletonWallmark(intrusive_ptr<CSkeletonWallmark> wm);
    void AddSkeletonWallmark(const Fmatrix* xf, CKinematics* obj, ref_shader& sh, const Fvector& start,
                             const Fvector& dir, float size, float ttl = 0.f, bool ignore_opt = false);

    void RemoveSkeletonWallmarksFromObject(const Fmatrix* xf);
    void RemoveSkeletonWallmarksFromModel(const CKinematics* K);

    // gives the object's marks to its new model, returns when the last one expires
    float MoveSkeletonWallmarks(const Fmatrix* xf, CKinematics* K);

    void UpdateWallmarks();

    // render
    void Render();

    void clear();
};
