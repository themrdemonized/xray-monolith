//---------------------------------------------------------------------------
#include "stdafx.h"
#pragma hdrstop

#include "SkeletonCustom.h"
#include "SkeletonX.h"
#include "WallmarksEngine.h"
#include "../../xrEngine/fmesh.h"
#ifndef _EDITOR
#include "../../xrEngine/Render.h"
#endif

int psSkeletonUpdate = 32;
xrCriticalSection wallmarks_cs;

#ifndef _EDITOR
#include "../../xrServerEntities/smart_cast.h"
#else
#include "../../Include/xrAPI/xrAPI.h"
#endif

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
bool pred_N(const std::pair<shared_str, u32>& N, LPCSTR B)
{
    return xr_strcmp(*N.first, B) < 0;
}

u16 CKinematics::LL_BoneID(LPCSTR B)
{
    accel::iterator I = std::lower_bound(bone_map_N->begin(), bone_map_N->end(), B, pred_N);
    if (I == bone_map_N->end())
        return BI_NONE;
    if (0 != xr_strcmp(*(I->first), B))
        return BI_NONE;
    return u16(I->second);
}

bool pred_P(const std::pair<shared_str, u32>& N, const shared_str& B)
{
    return N.first._get() < B._get();
}

u16 CKinematics::LL_BoneID(const shared_str& B)
{
    accel::iterator I = std::lower_bound(bone_map_P->begin(), bone_map_P->end(), B, pred_P);
    if (I == bone_map_P->end())
        return BI_NONE;
    if (I->first._get() != B._get())
        return BI_NONE;
    return u16(I->second);
}

//
LPCSTR CKinematics::LL_BoneName_dbg(u16 ID)
{
    CKinematics::accel::iterator _I, _E = bone_map_N->end();
    for (_I = bone_map_N->begin(); _I != _E; ++_I)
        if (_I->second == ID)
            return *_I->first;
    return 0;
}

#ifdef DEBUG
void CKinematics::DebugRender(Fmatrix& XFORM)
{
    CalculateBones();

    CBoneData::BoneDebug dbgLines;
    (*bones)[iRoot]->DebugQuery(dbgLines);

    Fvector Z;
    Z.set(0, 0, 0);
    Fvector H1;
    H1.set(0.01f, 0.01f, 0.01f);
    Fvector H2;
    H2.mul(H1, 2);
    for (u32 i = 0; i < dbgLines.size(); i += 2)
    {
        Fmatrix& M1 = bone_instances[dbgLines[i]].mTransform;
        Fmatrix& M2 = bone_instances[dbgLines[i + 1]].mTransform;

        Fvector P1, P2;
        M1.transform_tiny(P1, Z);
        M2.transform_tiny(P2, Z);
        RCache.dbg_DrawLINE(XFORM, P1, P2, D3DCOLOR_XRGB(0, 255, 0));

        Fmatrix M;
        M.mul_43(XFORM, M2);
        RCache.dbg_DrawOBB(M, H1, D3DCOLOR_XRGB(255, 255, 255));
        RCache.dbg_DrawOBB(M, H2, D3DCOLOR_XRGB(255, 255, 255));
    }

    for (u32 b = 0; b < bones->size(); b++)
    {
        Fobb& obb = (*bones)[b]->obb;
        Fmatrix& Mbone = bone_instances[b].mTransform;
        Fmatrix Mbox;
        obb.xform_get(Mbox);
        Fmatrix X;
        X.mul(Mbone, Mbox);
        Fmatrix W;
        W.mul(XFORM, X);
        RCache.dbg_DrawOBB(W, obb.m_halfsize, D3DCOLOR_XRGB(0, 0, 255));
    }
}
#endif

CKinematics::CKinematics()
{
#ifdef DEBUG
    dbg_single_use_marker = FALSE;
#endif

    m_is_original_lod = false;
    UCalc_ThisFrame = false;
}

CKinematics::~CKinematics()
{
    // wallmarks
    ClearWallmarks();
    if (::RImplementation.Wallmarks)
        ::RImplementation.Wallmarks->RemoveSkeletonWallmarksFromModel(this);
    IBoneInstances_Destroy();

    if (m_lod)
    {
        if (CKinematics* lod_kinematics = fast_dynamic_cast<CKinematics*>(m_lod))
        {
            if (lod_kinematics->m_is_original_lod)
            {
                lod_kinematics->Release();
            }
        }

        xr_delete(m_lod);
    }
}

void CKinematics::IBoneInstances_Create()
{
    // VERIFY2				(bones->size() < 64, "More than 64 bones is a crazy thing!");
    u32 size = bones->size();
    bone_instances = xr_alloc<CBoneInstance>(size);
    for (u32 i = 0; i < size; i++)
        bone_instances[i].construct();
}

void CKinematics::IBoneInstances_Destroy()
{
    if (bone_instances)
    {
        xr_free(bone_instances);
        bone_instances = NULL;
    }
}

bool pred_sort_N(const std::pair<shared_str, u32>& A, const std::pair<shared_str, u32>& B)
{
    return xr_strcmp(A.first, B.first) < 0;
}

bool pred_sort_P(const std::pair<shared_str, u32>& A, const std::pair<shared_str, u32>& B)
{
    return A.first._get() < B.first._get();
}

CSkeletonX* CKinematics::LL_GetChild(u32 idx)
{
    IRenderVisual* V = children[idx];
    CSkeletonX* B = fast_dynamic_cast<CSkeletonX*>(V);
    return B;
}

void CKinematics::Load(const char* N, IReader* data, u32 dwFlags)
{
    //Msg				("skeleton: %s",N);
    inherited::Load(N, data, dwFlags);

    pUserData = NULL;
    m_lod = NULL;
    // loading lods

    IReader* LD = data->open_chunk(OGF_S_LODS);
    if (LD)
    {
        string_path short_name;
        xr_strcpy(short_name, sizeof(short_name), N);

        if (strext(short_name))
            *strext(short_name) = 0;
        // From stream
        {
            string_path lod_name;
            LD->r_string(lod_name, sizeof(lod_name));
            //.         strconcat		(sizeof(name_load),name_load, short_name, ":lod:", lod_name.c_str());
            m_lod = (dxRender_Visual*)::Render->model_CreateChild(lod_name, NULL);

            if (CKinematics* lod_kinematics = fast_dynamic_cast<CKinematics*>(m_lod))
            {
                lod_kinematics->m_is_original_lod = true;
            }

            VERIFY3(m_lod, "Cant create LOD model for", N);
            //.			VERIFY2			(m_lod->Type==MT_HIERRARHY || m_lod->Type==MT_PROGRESSIVE || m_lod->Type==MT_NORMAL,lod_name.c_str());
            /*
                        strconcat		(name_load, short_name, ":lod:1");
                        m_lod 			= ::Render->model_CreateChild(name_load,LD);
                        VERIFY			(m_lod->Type==MT_SKELETON_GEOMDEF_PM || m_lod->Type==MT_SKELETON_GEOMDEF_ST);
            */
        }
        LD->close();
    }

#ifndef _EDITOR
    // User data
    IReader* UD = data->open_chunk(OGF_S_USERDATA);
    pUserData = UD ? xr_new<CInifile>(UD, FS.get_path("$game_config$")->m_Path) : 0;
    if (UD)
        UD->close();
#endif

    // Globals
    bone_map_N = xr_new<accel>();
    bone_map_P = xr_new<accel>();
    bones = xr_new<vecBones>();
    bone_instances = nullptr;
    bones_size = u16(0);

    // Load bones
#pragma todo("container is created in stack!")
    xr_vector<shared_str> L_parents;

    R_ASSERT(data->find_chunk(OGF_S_BONE_NAMES));

    hidden_bones.zero();
    visimask.zero();
    int dwCount = data->r_u32();
    // Msg				("!!! %d bones",dwCount);
    // if (dwCount >= 64)	Msg			("!!! More than 64 bones is a crazy thing! (%d), %s",dwCount,N);
    VERIFY3(dwCount <= 64, "More than 64 bones is a crazy thing!", N);
    for (; dwCount; dwCount--)
    {
        string256 buf;

        // Bone
        u16 ID = u16(bones->size());
        data->r_stringZ(buf, sizeof(buf));
        strlwr(buf);
        CBoneData* pBone = CreateBoneData(ID);
        pBone->name = shared_str(buf);
        pBone->child_faces.resize(children.size());
        bones->push_back(pBone);
        bone_map_N->push_back(mk_pair(pBone->name, ID));
        bone_map_P->push_back(mk_pair(pBone->name, ID));

        // It's parent
        data->r_stringZ(buf, sizeof(buf));
        strlwr(buf);
        L_parents.push_back(buf);

        data->r(&pBone->obb, sizeof(Fobb));
        visimask.set(u64(1) << ID, TRUE);
        hidden_bones.set(u64(1) << ID, TRUE);
    }
    std::sort(bone_map_N->begin(), bone_map_N->end(), pred_sort_N);
    std::sort(bone_map_P->begin(), bone_map_P->end(), pred_sort_P);

    // Attach bones to their parents
    iRoot = BI_NONE;
    for (u32 i = 0; i < bones->size(); i++)
    {
        shared_str P = L_parents[i];
        CBoneData* B = (*bones)[i];
        if (!P || !P[0])
        {
            // no parent - this is root bone
            R_ASSERT(BI_NONE == iRoot);
            iRoot = u16(i);
            B->SetParentID(BI_NONE);
            continue;
        }
        else
        {
            u16 ID = LL_BoneID(P);
            R_ASSERT(ID != BI_NONE);
            (*bones)[ID]->children.push_back(B);
            B->SetParentID(ID);
        }
    }
    R_ASSERT(BI_NONE != iRoot);

    // Free parents
    L_parents.clear();

    // IK data
    IReader* IKD = data->open_chunk(OGF_S_IKDATA);
    if (IKD)
    {
        for (u32 i = 0; i < bones->size(); i++)
        {
            CBoneData* B = (*bones)[i];
            u16 vers = (u16)IKD->r_u32();
            IKD->r_stringZ(B->game_mtl_name);
            IKD->r(&B->shape, sizeof(SBoneShape));
            B->IK_data.Import(*IKD, vers);
            Fvector vXYZ, vT;
            IKD->r_fvector3(vXYZ);
            IKD->r_fvector3(vT);
            B->bind_transform.setXYZi(vXYZ);
            B->bind_transform.translate_over(vT);
            B->mass = IKD->r_float();
            IKD->r_fvector3(B->center_of_mass);
        }
        // calculate model to bone converting matrix
        (*bones)[LL_GetBoneRoot()]->CalculateM2B(Fidentity);
        IKD->close();
    }

    // after load process
    {
        for (u16 child_idx = 0; child_idx < (u16)children.size(); child_idx++)
            LL_GetChild(child_idx)->AfterLoad(this, child_idx);
    }

    // unique bone faces
    {
        for (u32 bone_idx = 0; bone_idx < bones->size(); bone_idx++)
        {
            CBoneData* B = (*bones)[bone_idx];
            for (u32 child_idx = 0; child_idx < children.size(); child_idx++)
            {
                CBoneData::FacesVec faces = B->child_faces[child_idx];
                std::sort(faces.begin(), faces.end());
                CBoneData::FacesVecIt new_end = std::unique(faces.begin(), faces.end());
                faces.erase(new_end, faces.end());
                B->child_faces[child_idx].clear_and_free();
                B->child_faces[child_idx] = faces;
            }
        }
    }

    // reset update_callback
    Update_Callback = NULL;
    // reset update frame
    wm_frame = u32(-1);

    LL_Validate();

    bones_size = bones->size();
}

//--DSR-- SilencerOverheat_start
IRenderVisual* CKinematics::GetVisualByBone(u16 bone_id)
{
    for (u32 it = 0; it < children.size(); it++)
    {
        IRenderVisual* child = children[it];
        CSkeletonX* childSkel = smart_cast<CSkeletonX*>(child);
        if (childSkel->has_bone_id(bone_id))
        {
            return child;
        }
    }
    return 0;
}

IRenderVisual* CKinematics::GetVisualByBone(LPCSTR bone_name)
{
    u16 bone_id = LL_BoneID(bone_name);
    if (bone_id != BI_NONE)
    {
        return GetVisualByBone(bone_id);
    }
    return 0;
}
//--DSR-- SilencerOverheat_end

IC void iBuildGroups(CBoneData* B, U16Vec& tgt, u16 id, u16& last_id)
{
    if (B->IK_data.ik_flags.is(SJointIKData::flBreakable))
        id = ++last_id;
    tgt[B->GetSelfID()] = id;
    for (xr_vector<CBoneData*>::iterator bone_it = B->children.begin(); bone_it != B->children.end(); bone_it++)
        iBuildGroups(*bone_it, tgt, id, last_id);
}

void CKinematics::LL_Validate()
{
    // check breakable
    BOOL bCheckBreakable = FALSE;
    for (u16 k = 0; k < LL_BoneCount(); k++)
    {
        if (LL_GetData(k).IK_data.ik_flags.is(SJointIKData::flBreakable) && (LL_GetData(k).IK_data.type != jtNone))
        {
            bCheckBreakable = TRUE;
            break;
        }
    }

    if (bCheckBreakable)
    {
        BOOL bValidBreakable = TRUE;

#pragma todo("container is created in stack!")
        xr_vector<xr_vector<u16>> groups;
        LL_GetBoneGroups(groups);

#pragma todo("container is created in stack!")
        xr_vector<u16> b_parts(LL_BoneCount(), BI_NONE);
        CBoneData* root = &LL_GetData(LL_GetBoneRoot());
        u16 last_id = 0;
        iBuildGroups(root, b_parts, 0, last_id);

        for (u16 g = 0; g < (u16)groups.size(); ++g)
        {
            xr_vector<u16>& group = groups[g];
            u16 bp_id = b_parts[group[0]];
            for (u32 b = 1; b < groups[g].size(); b++)
                if (bp_id != b_parts[groups[g][b]])
                {
                    bValidBreakable = FALSE;
                    break;
                }
        }

        if (bValidBreakable == FALSE)
        {
            for (u16 k = 0; k < LL_BoneCount(); k++)
            {
                CBoneData& BD = LL_GetData(k);
                if (BD.IK_data.ik_flags.is(SJointIKData::flBreakable))
                    BD.IK_data.ik_flags.set(SJointIKData::flBreakable, FALSE);
            }
            Msg("! ERROR: Invalid breakable object: '%s'", *dbg_name);
        }
    }
}

void CKinematics::Copy(dxRender_Visual* P)
{
    inherited::Copy(P);

    CKinematics* pFrom = (CKinematics*)P->dcast_PKinematics();
    VERIFY(pFrom);
    pUserData = pFrom->pUserData;
    bones = pFrom->bones;
    bones_size = pFrom->bones_size;
    iRoot = pFrom->iRoot;
    bone_map_N = pFrom->bone_map_N;
    bone_map_P = pFrom->bone_map_P;
    visimask = pFrom->visimask;
    hidden_bones = pFrom->hidden_bones;

    IBoneInstances_Create();

    for (u32 i = 0; i < children.size(); i++)
        LL_GetChild(i)->SetParent(this);

    CalculateBones_Invalidate();

    m_lod = (pFrom->m_lod) ? (dxRender_Visual*)::Render->model_Duplicate(pFrom->m_lod) : 0;
}

void CKinematics::CalculateBones_Invalidate()
{
    UCalc_Time = 0x0;
    UCalc_Visibox = psSkeletonUpdate;
}

void CKinematics::Spawn()
{
    inherited::Spawn();
    // bones
    for (u32 i = 0; i < bones->size(); i++)
        bone_instances[i].construct();
    Update_Callback = NULL;
    CalculateBones_Invalidate();
    // wallmarks
    ClearWallmarks();
    Visibility_Invalidate();
    LL_SetBoneRoot(0);
}

void CKinematics::Depart()
{
    inherited::Depart();
    // wallmarks
    ClearWallmarks();

    // unmask all bones
    hidden_bones.zero();
    visimask.zero();
    if (bones)
    {
        u32 count = bones->size();
#ifdef DEBUG
        if (count > 64)
            Msg("ahtung !!! %d", count);
#endif // #ifdef DEBUG
        for (u32 b = 0; b < count; b++)
        {
            visimask.set((u64(1) << b), TRUE);
            hidden_bones.set((u64(1) << b), TRUE);
        }
    }
    // visibility
    children.insert(children.end(), children_invisible.begin(), children_invisible.end());
    children_invisible.clear();
}

void CKinematics::Release()
{
    // xr_free bones
    for (u32 i = 0; i < bones->size(); i++)
    {
        CBoneData*& B = (*bones)[i];
        xr_delete(B);
    }

    // destroy shared data
    xr_delete(pUserData);
    xr_delete(bones);
    xr_delete(bone_map_N);
    xr_delete(bone_map_P);

    inherited::Release();
}

void CKinematics::LL_SetBoneVisible(u16 bone_id, BOOL val, BOOL bRecursive)
{
    VERIFY(bone_id < LL_BoneCount());
    if (bone_id >= LL_BoneCount())
        return;
    u64 mask = u64(1) << bone_id;
    visimask.set(mask, val);
    if (!visimask.is(mask))
    {
        bone_instances[bone_id].mTransformHidden = bone_instances[bone_id].mTransform;
        bone_instances[bone_id].mTransform.scale(0.f, 0.f, 0.f);
        u16 parent_id = LL_GetData(bone_id).GetParentID();
        if (parent_id < LL_BoneCount() && parent_id != BI_NONE)
            bone_instances[bone_id].mTransform.c = LL_GetBoneInstance(parent_id).mTransform.c;

        bone_instances[bone_id].mRenderTransform.mul_43(bone_instances[bone_id].mTransform,
                                                        (*bones)[bone_id]->m2b_transform);
    }
    else
    {
        bone_instances[bone_id].mTransform = bone_instances[bone_id].mTransformHidden;
        CalculateBones_Invalidate();
    }

    if (bRecursive)
    {
        for (xr_vector<CBoneData*>::iterator C = (*bones)[bone_id]->children.begin(); C != (*bones)[bone_id]
                                                                                               ->children.end();
             C++)
            LL_SetBoneVisible((*C)->GetSelfID(), val, bRecursive);
    }
    Visibility_Invalidate();
}

void CKinematics::LL_SetBonesVisible(u64 mask)
{
    visimask.assign(0);
    for (u32 bone_id = 0; bone_id < bones->size(); bone_id++)
    {
        u64 bm = u64(1) << bone_id;
        if (mask & bm)
        {
            visimask.set(bm, TRUE);
        }
        else
        {
            bone_instances[bone_id].mTransformHidden = bone_instances[bone_id].mTransform;
            bone_instances[bone_id].mTransform.scale(0.f, 0.f, 0.f);

            u16 parent_id = LL_GetData(bone_id).GetParentID();
            if (parent_id < LL_BoneCount() && parent_id != BI_NONE)
                bone_instances[bone_id].mTransform.c = LL_GetBoneInstance(parent_id).mTransform.c;

            bone_instances[bone_id].mRenderTransform.mul_43(bone_instances[bone_id].mTransform,
                                                            (*bones)[bone_id]->m2b_transform);
        }
    }
    CalculateBones_Invalidate();
    Visibility_Invalidate();
}

bool CKinematics::CopyBonesFrom(IKinematics* _from)
{
    CKinematics* from = smart_cast<CKinematics*>(_from);
    if (!from || from == this)
        return false;

    // Calculate now, so that the renderer doesn't recalculate the bones this frame and overwrite the copy
    CalculateBones_Invalidate();
    CalculateBones(TRUE);

    CBoneInstance& root = bone_instances[iRoot];
    root.mTransform.identity();
    root.mRenderTransform.mul_43(root.mTransform, (*bones)[iRoot]->m2b_transform);

    auto copy_bone = [&](u16 dst_id, u16 src_id)
    {
        CBoneInstance& dst = bone_instances[dst_id];
        const Fmatrix& pose = from->LL_GetTransform(src_id);

        // Hidden bones stay collapsed, but keep the pose for when they are shown again
        dst.mTransformHidden = pose;
        if (LL_GetBoneVisible(dst_id))
        {
            dst.mTransform = pose;
            dst.mRenderTransform = from->bone_instances[src_id].mRenderTransform;
        }
    };

    if (LL_BoneCount() == from->LL_BoneCount())
    {
        for (u16 i = 0; i < LL_BoneCount(); ++i)
            copy_bone(i, i);
    }
    else
    {
        for (const auto& [name, id] : *bone_map_N)
        {
            u16 src_id = from->LL_BoneID(name);
            if (src_id != BI_NONE)
                copy_bone(id, src_id);
        }
    }

    // Bounds of the copied pose
    vis.box = from->vis.box;
    vis.sphere = from->vis.sphere;

    return true;
}

void CKinematics::Visibility_Update()
{
    Update_Visibility = FALSE;
    // check visible
    for (u32 c_it = 0; c_it < children.size();)
    {
        CSkeletonX* _c = smart_cast<CSkeletonX*>(children[c_it]);
        VERIFY(_c);
        if (!_c->has_visible_bones())
        {
            // move into invisible list
            children_invisible.push_back((dxRender_Visual*)children[c_it]);
            swap(children[c_it], children.back());
            children.pop_back();
            Update_Visibility = TRUE;
        }
        else
            c_it++; // the last child was swapped into a removed one's place: check that one too
    }

    // check invisible
    for (u32 _it = 0; _it < children_invisible.size();)
    {
        CSkeletonX* _c = smart_cast<CSkeletonX*>(children_invisible[_it]);
        VERIFY(_c);
        if (_c->has_visible_bones())
        {
            // move into visible list
            children.push_back(children_invisible[_it]);
            swap(children_invisible[_it], children_invisible.back());
            children_invisible.pop_back();
            Update_Visibility = TRUE;
        }
        else
            _it++;
    }
}

IC static void RecursiveBindTransform(CKinematics* K, xr_vector<Fmatrix>& matrices, u16 bone_id, const Fmatrix& parent)
{
    CBoneData& BD = K->LL_GetData(bone_id);
    Fmatrix& BM = matrices[bone_id];
    // Build matrix
    BM.mul_43(parent, BD.bind_transform);
    for (xr_vector<CBoneData*>::iterator C = BD.children.begin(); C != BD.children.end(); C++)
        RecursiveBindTransform(K, matrices, (*C)->GetSelfID(), BM);
}

void CKinematics::LL_GetBindTransform(xr_vector<Fmatrix>& matrices)
{
    matrices.resize(LL_BoneCount());
    RecursiveBindTransform(this, matrices, iRoot, Fidentity);
}

void BuildMatrix(Fmatrix& mView, float invsz, const Fvector norm, const Fvector& from)
{
    // build projection
    Fmatrix mScale;
    Fvector at, up, right, y;
    at.sub(from, norm);
    y.set(0, 1, 0);
    if (_abs(norm.y) > .99f)
        y.set(1, 0, 0);
    right.crossproduct(y, norm);
    up.crossproduct(norm, right);
    mView.build_camera(from, at, up);
    mScale.scale(invsz, invsz, invsz);
    mView.mulA_43(mScale);
}

void CKinematics::EnumBoneVertices(SEnumVerticesCallback& C, u16 bone_id)
{
    for (u32 i = 0; i < children.size(); i++)
        LL_GetChild(i)->EnumBoneVertices(C, bone_id);
}

#include "cl_intersect.h"

DEFINE_VECTOR(Fobb, OBBVec, OBBVecIt);

bool CKinematics::PickBone(const Fmatrix& parent_xform, IKinematics::pick_result& r, float dist, const Fvector& start,
                           const Fvector& dir, u16 bone_id)
{
    Fvector S, D; //normal		= {0,0,0}
    // transform ray from world to model
    Fmatrix P;
    P.invert(parent_xform);
    P.transform_tiny(S, start);
    P.transform_dir(D, dir);
    for (u32 i = 0; i < children.size(); i++)
        if (LL_GetChild(i)->PickBone(r, dist, S, D, bone_id))
        {
            parent_xform.transform_dir(r.normal);
            parent_xform.transform_tiny(r.tri[0]);
            parent_xform.transform_tiny(r.tri[1]);
            parent_xform.transform_tiny(r.tri[2]);
            return true;
        }
    return false;
}

void CKinematics::AddWallmark(const Fmatrix* parent_xform, const Fvector3& start, const Fvector3& dir,
                              ref_shader shader, float size, float ttl)
{
    Fvector S, D, normal = {0, 0, 0};
    // transform ray from world to model
    Fmatrix P;
    P.invert(*parent_xform);
    P.transform_tiny(S, start);
    P.transform_dir(D, dir);
    // find pick point
    float dist = flt_max;
    BOOL picked = FALSE;

    DEFINE_VECTOR(Fobb, OBBVec, OBBVecIt);
    OBBVec cache_obb;
    cache_obb.resize(LL_BoneCount());
    IKinematics::pick_result r;
    r.normal = normal;
    r.dist = dist;
    for (u16 k = 0; k < LL_BoneCount(); k++)
    {
        CBoneData& BD = LL_GetData(k);
        if (LL_GetBoneVisible(k) && !BD.shape.flags.is(SBoneShape::sfNoPickable))
        {
            Fobb& obb = cache_obb[k];
            obb.transform(BD.obb, LL_GetBoneInstance(k).mTransform);
            if (CDB::TestRayOBB(S, D, obb))
                for (u32 i = 0; i < children.size(); i++)
                {
                    if (LL_GetChild(i)->PickBone(r, dist, S, D, k))
                    {
                        picked = TRUE;
                        dist = r.dist;
                        normal = r.normal;
                        //dynamics set wallmarks bug fix
                    }
                }
        }
    }
    if (!picked)
        return;

    // calculate contact point
    Fvector cp;
    cp.mad(S, D, dist);

    // collect collide boxes
    Fsphere test_sphere;
    test_sphere.set(cp, size);
    U16Vec test_bones;
    test_bones.reserve(LL_BoneCount());
    for (u16 k = 0; k < LL_BoneCount(); k++)
    {
        CBoneData& BD = LL_GetData(k);
        if (LL_GetBoneVisible(k) && !BD.shape.flags.is(SBoneShape::sfNoPickable))
        {
            Fobb& obb = cache_obb[k];
            if (CDB::TestSphereOBB(test_sphere, obb))
                test_bones.push_back(k);
        }
    }

    xrCriticalSectionGuard guard(wallmarks_cs);
    // find similar wm
    for (u32 wm_idx = 0; wm_idx < wallmarks.size(); wm_idx++)
    {
        intrusive_ptr<CSkeletonWallmark>& wm = wallmarks[wm_idx];
        if (wm->Similar(shader, cp, 0.02f))
        {
            if (wm_idx < wallmarks.size() - 1)
                wm = wallmarks.back();
            wallmarks.pop_back();
            break;
        }
    }

    // ok. allocate wallmark
    intrusive_ptr<CSkeletonWallmark> wm = xr_new<CSkeletonWallmark>(this, parent_xform, shader, cp, RDEVICE.fTimeGlobal, ttl ? ttl : ps_r__WallmarkTTL);
    wm->m_LocalBounds.set(cp, size * 2.f);
    wm->XFORM()->transform_tiny(wm->m_Bounds.P, cp);
    wm->m_Bounds.R = wm->m_LocalBounds.R;

    Fvector tmp;
    tmp.invert(D);
    normal.add(tmp).normalize();

    // build UV projection matrix
    Fmatrix mView, mRot;
    BuildMatrix(mView, 1 / (0.9f * size), normal, cp);
    mRot.rotateZ(::Random.randF(deg2rad(-20.f), deg2rad(20.f)));
    mView.mulA_43(mRot);

    // fill vertices
    for (u32 i = 0; i < children.size(); i++)
    {
        CSkeletonX* S = LL_GetChild(i);
        for (U16It b_it = test_bones.begin(); b_it != test_bones.end(); b_it++)
            S->FillVertices(mView, *wm, normal, size, *b_it);
    }
    wm->WeldFaces();

    wm_end_time = _max(wm_end_time, wm->Deadline());
    wallmarks.push_back(wm);
}

struct wm_vertex_hash
{
    size_t operator()(const CSkeletonWallmark::WMVertex& v) const
    {
        return xr_hash<std::string_view>()(std::string_view(reinterpret_cast<const char*>(&v), sizeof(v)));
    }
};

// a face that moves with several bones is collected once per bone
void CSkeletonWallmark::WeldFaces()
{
    static_assert(sizeof(WMVertex) == 40, "WMVertex can't have padding");

    xr_unordered_flat_map<WMVertex, u32, wm_vertex_hash> vertex_ids;
    xr_unordered_flat_set<u64> face_ids;
    vertex_ids.reserve(m_Faces.size());
    face_ids.reserve(m_Faces.size());

    for (const WMFace& F : m_Faces)
    {
        u32 id[3];
        for (u32 k = 0; k < 3; k++)
        {
            WMVertex v;
            v.vert = F.vert[k];
            v.uv = F.uv[k];
            CopyMemory(v.bone_id, F.bone_id[k], sizeof(v.bone_id));
            CopyMemory(v.weight, F.weight[k], sizeof(v.weight));

            auto [it, added] = vertex_ids.emplace(v, u32(m_Vertices.size()));
            if (added)
                m_Vertices.push_back(v);
            id[k] = it->second;
        }

        if (face_ids.insert(u64(id[0]) | u64(id[1]) << 21 | u64(id[2]) << 42).second)
            m_Indices.insert(m_Indices.end(), id, id + 3);
    }

    WMFacesVec().swap(m_Faces);
}

struct zero_wm_pred
{
    bool operator()(const intrusive_ptr<CSkeletonWallmark> x) const
    {
        return x == 0;
    }
};

void CKinematics::CalculateWallmarks()
{
    PROF_EVENT("Calculate Wallmarks", PROF_CAT(VFX));
    // marks are skinned after the body, keep both on the same pose
    float end_time;
    {
        xrCriticalSectionGuard guard(wallmarks_cs);
        end_time = wm_end_time;
    }
    if (end_time > RDEVICE.fTimeGlobal)
        CalculateBones(TRUE);

    SkeletonWMVec visible;
    {
        xrCriticalSectionGuard guard(wallmarks_cs);
        if (wm_frame == RDEVICE.dwFrame)
            return;

        wm_frame = RDEVICE.dwFrame;
        for (SkeletonWMVecIt it = wallmarks.begin(); it != wallmarks.end();)
        {
            intrusive_ptr<CSkeletonWallmark>& wm = *it;

            if (wm == 0)
            {
                it = wallmarks.erase(it);
                continue;
            }

            float w = wm->TimeEnd() == -1.f ? 0.f : (RDEVICE.fTimeGlobal - wm->TimeStart()) / wm->TimeEnd();
            if (w < 1.f)
            {
                // append wm to WallmarkEngine
                wm->UpdateBounds();
                if (::Render->ViewBase.testSphere_dirty(wm->m_Bounds.P, wm->m_Bounds.R))
                {
                    visible.push_back(std::move(wm));
                    it = wallmarks.erase(it);
                }
                else
                {
                    it++;
                }
            }
            else
            {
                // remove wallmark
                it = wallmarks.erase(it);
            }
        }
    }

    // AddWallmark runs under the engine lock and takes wallmarks_cs, so hand over without it
    for (intrusive_ptr<CSkeletonWallmark>& wm : visible)
        ::RImplementation.add_SkeletonWallmark(std::move(wm));
}

// skins faces [first_face, first_face + faces) of the mark, three vertices each
void CKinematics::RenderWallmark(intrusive_ptr<CSkeletonWallmark> wm, FVF::LIT*& V, u32 first_face, u32 faces)
{
    PROF_EVENT("CKinematics::RenderWallmark", PROF_CAT(VFX));
    VERIFY(wm);
    VERIFY(V);
    VERIFY2(bones, "Invalid visual. Bones already released.");
    VERIFY2(bone_instances, "Invalid visual. bone_instances already deleted.");

    if ((wm == 0) || (0 == bones) || (0 == bone_instances))
        return;

    // the model wasn't drawn this frame
    if (wm_frame != RDEVICE.dwFrame)
        return;

    float w = wm->TimeEnd() == -1.f ? 0.f : (RDEVICE.fTimeGlobal - wm->TimeStart()) / wm->TimeEnd();
    int aC = iFloor(w * 255.f);
    clamp(aC, 0, 255);
    const u32 color = color_rgba(128, 128, 128, aC);

    // skin vertices, static is safe under the wallmark engine lock
    static xr_vector<FVF::LIT> skinned;
    skinned.resize(wm->m_Vertices.size());
    for (u32 v_idx = 0; v_idx < skinned.size(); v_idx++)
    {
        const CSkeletonWallmark::WMVertex& S = wm->m_Vertices[v_idx];
        Fvector P;
        if (S.bone_id[0] == S.bone_id[1])
        {
            // 1-link
            Fmatrix& xform0 = LL_GetBoneInstance(S.bone_id[0]).mRenderTransform;
            xform0.transform_tiny(P, S.vert);
        }
        else if (S.bone_id[1] == S.bone_id[2])
        {
            // 2-link
            Fvector P0, P1;
            Fmatrix& xform0 = LL_GetBoneInstance(S.bone_id[0]).mRenderTransform;
            Fmatrix& xform1 = LL_GetBoneInstance(S.bone_id[1]).mRenderTransform;
            xform0.transform_tiny(P0, S.vert);
            xform1.transform_tiny(P1, S.vert);
            P.lerp(P0, P1, S.weight[0]);
        }
        else if (S.bone_id[2] == S.bone_id[3])
        {
            // 3-link
            Fvector P0, P1, P2;
            Fmatrix& xform0 = LL_GetBoneInstance(S.bone_id[0]).mRenderTransform;
            Fmatrix& xform1 = LL_GetBoneInstance(S.bone_id[1]).mRenderTransform;
            Fmatrix& xform2 = LL_GetBoneInstance(S.bone_id[2]).mRenderTransform;
            xform0.transform_tiny(P0, S.vert);
            xform1.transform_tiny(P1, S.vert);
            xform2.transform_tiny(P2, S.vert);
            float w0 = S.weight[0];
            float w1 = S.weight[1];
            P0.mul(w0);
            P1.mul(w1);
            P2.mul(1 - w0 - w1);
            P = P0;
            P.add(P1);
            P.add(P2);
        }
        else
        {
            // 4-link
            Fvector PB[4];
            for (int i = 0; i < 4; ++i)
            {
                Fmatrix& xform = LL_GetBoneInstance(S.bone_id[i]).mRenderTransform;
                xform.transform_tiny(PB[i], S.vert);
            }

            float s = 0.f;
            for (int i = 0; i < 3; ++i)
            {
                PB[i].mul(S.weight[i]);
                s += S.weight[i];
            }
            PB[3].mul(1 - s);

            P = PB[0];
            for (int i = 1; i < 4; ++i)
                P.add(PB[i]);
        }
        wm->XFORM()->transform_tiny(skinned[v_idx].p, P);
        skinned[v_idx].t.set(S.uv);
        skinned[v_idx].color = color;
    }

    const u32 last_index = _min((first_face + faces) * 3, u32(wm->m_Indices.size()));
    for (u32 i = first_face * 3; i < last_index; i++)
        *V++ = skinned[wm->m_Indices[i]];
}

void CKinematics::ClearWallmarks()
{
    xrCriticalSectionGuard guard(wallmarks_cs);
    //	for (SkeletonWMVecIt it=wallmarks.begin(); it!=wallmarks.end(); it++)
    //		xr_delete	(*it);
    wallmarks.clear();
    wm_end_time = 0.f;
}

void CKinematics::TakeWallmarks(IKinematics* _from, const Fmatrix* xf)
{
    // marks that were never drawn are still on the old model
    SkeletonWMVec pending;
    if (CKinematics* from = smart_cast<CKinematics*>(_from))
    {
        xrCriticalSectionGuard guard(wallmarks_cs);
        pending.swap(from->wallmarks);
    }
    for (intrusive_ptr<CSkeletonWallmark>& wm : pending)
        ::RImplementation.add_SkeletonWallmark(std::move(wm));

    const float end_time = ::RImplementation.Wallmarks->MoveSkeletonWallmarks(xf, this);

    xrCriticalSectionGuard guard(wallmarks_cs);
    wm_end_time = _max(wm_end_time, end_time);
}

int CKinematics::LL_GetBoneGroups(xr_vector<xr_vector<u16>>& groups)
{
    groups.resize(children.size());
    for (u16 bone_idx = 0; bone_idx < (u16)bones->size(); bone_idx++)
    {
        CBoneData* B = (*bones)[bone_idx];
        for (u32 child_idx = 0; child_idx < children.size(); child_idx++)
        {
            if (!B->child_faces[child_idx].empty())
            {
                groups[child_idx].push_back(bone_idx);
            }
        }
    }
    return groups.size();
}

#ifdef DEBUG
CSkeletonWallmark::~CSkeletonWallmark()
{
    if (used_in_render != u32(-1))
    {
        Msg("used_in_render=%d", used_in_render);
        VERIFY(used_in_render == u32(-1));
    }
}
#endif
