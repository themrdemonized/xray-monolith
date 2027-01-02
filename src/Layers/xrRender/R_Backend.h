#ifndef r_backendH
#define r_backendH
#pragma once

//#define RBackend_PGO

#ifdef RBackend_PGO
#define PGO(a) a
#else
#define PGO(a)
#endif

#include "r_DStreams.h"
#include "r_constants_cache.h"
#include "r_backend_xform.h"
#include "r_backend_hemi.h"
#include "r_backend_tree.h"
#include "../../xrEngine/shader_bus.h"

#if defined(USE_DX10) || defined(USE_DX11)
#include "HW.h"
#endif

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/StateManager/dx10StateManager.h"
#include "../xrRenderDX10/StateManager/dx10SamplerStateCache.h"
#include "../xrRenderDX10/StateManager/dx10ShaderResourceStateCache.h"
#include "../xrRenderDX10/StateManager/dx10StateCache.h"
#endif

#ifdef USE_DX11
#include "..\xrRenderPC_R4\r_backend_lod.h"
#endif

#include "fvf.h"

const u32 CULL_CCW = D3DCULL_CCW;
const u32 CULL_CW = D3DCULL_CW;
const u32 CULL_NONE = D3DCULL_NONE;

///		detailed statistic
struct R_statistics_element
{
    u32 verts, dips;
    ICF void add(u32 _verts)
    {
        verts += _verts;
        dips++;
    }
};

struct R_statistics
{
    R_statistics_element s_static;
    R_statistics_element s_flora;
    R_statistics_element s_flora_lods;
    R_statistics_element s_details;
    R_statistics_element s_ui;
    R_statistics_element s_dynamic;
    R_statistics_element s_dynamic_sw;
    R_statistics_element s_dynamic_inst;
    R_statistics_element s_dynamic_1B;
    R_statistics_element s_dynamic_2B;
    R_statistics_element s_dynamic_3B;
    R_statistics_element s_dynamic_4B;

    void merge(const R_statistics& other)
    {
        auto add = [](R_statistics_element& dst, const R_statistics_element& src)
        {
            dst.verts += src.verts;
            dst.dips += src.dips;
        };
        add(s_static, other.s_static);
        add(s_flora, other.s_flora);
        add(s_flora_lods, other.s_flora_lods);
        add(s_details, other.s_details);
        add(s_ui, other.s_ui);
        add(s_dynamic, other.s_dynamic);
        add(s_dynamic_sw, other.s_dynamic_sw);
        add(s_dynamic_inst, other.s_dynamic_inst);
        add(s_dynamic_1B, other.s_dynamic_1B);
        add(s_dynamic_2B, other.s_dynamic_2B);
        add(s_dynamic_3B, other.s_dynamic_3B);
        add(s_dynamic_4B, other.s_dynamic_4B);
    }
};

// shader bus obj_ lanes of the current constant table, written per draw from the drawn object
class CBackend;

class ECORE_API R_bus_object
{
    CBackend& cmd_list;
    R_constant* c[ShaderBus::max_object_lanes];
    ShaderBus::lane* lanes[ShaderBus::max_object_lanes];
    u32 count;
    bool object_applied;
    IRenderable* drawn;

    void write_object(IRenderable* O);
    void write_defaults();

public:
    // Set while redrawing particles into a mask target.
    bool redraw;

    explicit R_bus_object(CBackend& cmd_list_in) : cmd_list(cmd_list_in), drawn(nullptr), redraw(false)
    {
        unmap();
    }
    void unmap()
    {
        count = 0;
        object_applied = false;
    }
    // writes the lane's value and keeps the constant for the draws of this table
    void map(R_constant* C, ShaderBus::lane* l);
    ICF void apply(IRenderable* O)
    {
        drawn = O;
        if (count)
            write_object(O);
    }
    // the object of the draw in flight, for draws that read its values themselves
    IRenderable* object() const
    {
        return drawn;
    }
    ICF void apply_static()
    {
        if (count)
            write_defaults();
    }
};

#pragma warning(push)
#pragma warning(disable : 4324)
class ECORE_API CBackend
{
public:
#if defined(USE_DX10) || defined(USE_DX11)
    enum MaxTextures
    {
        //	Actually these values are 128
        mtMaxPixelShaderTextures = 128,
        mtMaxVertexShaderTextures = 4,
        mtMaxGeometryShaderTextures = 16,
#ifdef USE_DX11
        mtMaxHullShaderTextures = 16,
        mtMaxDomainShaderTextures = 16,
        mtMaxComputeShaderTextures = 128,
#endif
    };

    enum
    {
        MaxCBuffers = 14
    };
#else  //	USE_DX10
    enum MaxTextures
    {
        mtMaxPixelShaderTextures = 16,
        mtMaxVertexShaderTextures = 4,
    };
#endif //	USE_DX10

    R_xforms xforms;
    R_hemi hemi;
    R_bus_object bus_object;
    bool o_hotness_own = false;
    R_tree tree;
#if defined(USE_DX10) || defined(USE_DX11)
    u32 context_id = CHW::IMM_CTX_ID;
#endif
#ifdef USE_DX11
    bool early_static = false;
    ID3DUserDefinedAnnotation* pAnnotation = nullptr;
    R_LOD LOD;
#endif

#if defined(USE_DX10) || defined(USE_DX11)
    ref_cbuffer m_aVertexConstants[MaxCBuffers];
    ref_cbuffer m_aPixelConstants[MaxCBuffers];
    ref_cbuffer m_aGeometryConstants[MaxCBuffers];
#ifdef USE_DX11
    ref_cbuffer m_aHullConstants[MaxCBuffers];
    ref_cbuffer m_aDomainConstants[MaxCBuffers];
    ref_cbuffer m_aComputeConstants[MaxCBuffers];
#endif
    D3D_PRIMITIVE_TOPOLOGY m_PrimitiveTopology;
    ID3DInputLayout* m_pInputLayout;
    DWORD dummy0; //	Padding to avoid warning
    DWORD dummy1; //	Padding to avoid warning
    DWORD dummy2; //	Padding to avoid warning

    dx10StateManager StateManager;
    dx10ShaderResourceStateCache SRVSManager;
#endif
private:
    // Render-targets
    ID3DRenderTargetView* pRT[4];
    ID3DDepthStencilView* pZB;

    // Vertices/Indices/etc
#if defined(USE_DX10) || defined(USE_DX11)
    SDeclaration* decl;
#else  //	USE_DX10
    IDirect3DVertexDeclaration9* decl;
#endif //	USE_DX10
    ID3DVertexBuffer* vb;
    ID3DIndexBuffer* ib;
    u32 vb_stride;

    // Pixel/Vertex constants
    friend class R_constants; // reads the bound shaders for its log
    ALIGN(16)
    R_constants constants;
    R_constant_table* ctable;

    // Shaders/State
    ID3DState* state;
    ID3DPixelShader* ps;
    ID3DVertexShader* vs;
#if defined(USE_DX10) || defined(USE_DX11)
    ID3DGeometryShader* gs;
#ifdef USE_DX11
    ID3D11HullShader* hs;
    ID3D11DomainShader* ds;
    ID3D11ComputeShader* cs;
#endif
#endif //	USE_DX10

#if defined(DEBUG) || defined(USE_DX10) || defined(USE_DX11)
    LPCSTR vs_name = nullptr;
#endif
#ifdef DEBUG
    LPCSTR ps_name;
#if defined(USE_DX10) || defined(USE_DX11)
    LPCSTR gs_name;
#ifdef USE_DX11
    LPCSTR hs_name;
    LPCSTR ds_name;
    LPCSTR cs_name;
#endif
#endif //	USE_DX10
#endif
    u32 stencil_enable;
    u32 stencil_func;
    u32 stencil_ref;
    u32 stencil_mask;
    u32 stencil_writemask;
    u32 stencil_fail;
    u32 stencil_pass;
    u32 stencil_zfail;
    u32 colorwrite_mask;
    u32 fill_mode;
    u32 cull_mode;
    u32 z_enable;
    u32 z_func;
    u32 alpha_ref;

    // Lists
    STextureList* T;
    SMatrixList* M;
    SConstantList* C;

    // Lists-expanded
    CTexture* textures_ps[mtMaxPixelShaderTextures]; // stages
#ifdef USE_DX11
    int texture_slices_ps[mtMaxPixelShaderTextures]; // Last slice bound to each slot on this backend
#endif
    u32 textures_ps_used; // pixel stages from here up are empty
    //CTexture*						textures_vs	[5	];	// dmap + 4 vs
    CTexture* textures_vs[mtMaxVertexShaderTextures]; // 4 vs
#if defined(USE_DX10) || defined(USE_DX11)
    CTexture* textures_gs[mtMaxGeometryShaderTextures]; // 4 vs
#ifdef USE_DX11
    CTexture* textures_hs[mtMaxHullShaderTextures];    // 4 vs
    CTexture* textures_ds[mtMaxDomainShaderTextures];  // 4 vs
    CTexture* textures_cs[mtMaxComputeShaderTextures]; // 4 vs
    u32 textures_cs_used;                              // compute stages from here up are empty
#endif
#endif //	USE_DX10
#ifdef _EDITOR
    CMatrix* matrices[8]; // matrices are supported only for FFP
#endif

public:
    void Invalidate();

    struct _stats
    {
        u32 polys;
        u32 verts;
        u32 calls;
        u32 vs;
        u32 ps;
#ifdef DEBUG
        u32 decl;
        u32 vb;
        u32 ib;
        u32 states;    // Number of times the shader-state changes
        u32 textures;  // Number of times the shader-tex changes
        u32 matrices;  // Number of times the shader-xform changes
        u32 constants; // Number of times the shader-consts changes
#endif
        u32 xforms;
        u32 target_rt;
        u32 target_zb;

        // Shadow maps can be reused across frames. Classify each draw by its
        // pass, since both scene and shadow work can use the immediate context.
        R_statistics scene;
        R_statistics shadow;

        R_statistics& geometry(bool shadow_pass)
        {
            return shadow_pass ? shadow : scene;
        }

#ifdef USE_DX11
        // Detail recording time is local to this backend until submission.
        u64 detail_render_ticks;
        u32 detail_render_count;
#endif

        void merge(const _stats& other)
        {
            calls += other.calls;
            verts += other.verts;
            polys += other.polys;
            vs += other.vs;
            ps += other.ps;
            xforms += other.xforms;
            target_rt += other.target_rt;
            target_zb += other.target_zb;
#ifdef USE_DX11
            detail_render_ticks += other.detail_render_ticks;
            detail_render_count += other.detail_render_count;
#endif
#ifdef DEBUG
            decl += other.decl;
            vb += other.vb;
            ib += other.ib;
            states += other.states;
            textures += other.textures;
            matrices += other.matrices;
            constants += other.constants;
#endif
            scene.merge(other.scene);
            shadow.merge(other.shadow);
        }
    } stat;

public:
    IC CTexture* get_ActiveTexture(u32 stage)
    {
        CTexture* T = NULL;
        if (stage < CTexture::rstVertex)
            T = textures_ps[stage];
        else if (stage < CTexture::rstGeometry)
            T = textures_vs[stage - CTexture::rstVertex];
#ifdef USE_DX10
        else
            T = textures_gs[stage - CTexture::rstGeometry];
#elif USE_DX11
        else if (stage < CTexture::rstHull)
            T = textures_gs[stage - CTexture::rstGeometry];
        else if (stage < CTexture::rstDomain)
            T = textures_hs[stage - CTexture::rstHull];
        else if (stage < CTexture::rstCompute)
            T = textures_ds[stage - CTexture::rstDomain];
        else if (stage < CTexture::rstInvalid)
            T = textures_cs[stage - CTexture::rstCompute];
        else
        {
            VERIFY(!"Invalid texture stage");
        }
#endif
        while (T && !T->flags.bLoaded)
        {
            SwitchToThread();
        }
        return T;
    }

    float o_hemi;
    float o_hemi_cube[6];
    float o_sun;

    void apply_lmaterial();
    void gpu_mark_begin(LPCWSTR name);
    void gpu_mark_end();

#if defined(USE_DX10) || defined(USE_DX11)
    IC void get_ConstantDirect(shared_str& n, u32 DataSize, void** pVData, void** pGData, void** pPData);
#else  //USE_DX10
    IC R_constant_array& get_ConstantCache_Vertex()
    {
        return constants.a_vertex;
    }
    IC R_constant_array& get_ConstantCache_Pixel()
    {
        return constants.a_pixel;
    }
#endif //	USE_DX10

    // API
    IC void set_xform(u32 ID, const Fmatrix& M);
    IC void set_xform_world(const Fmatrix& M);
    IC void set_xform_view(const Fmatrix& M);
    IC void set_xform_project(const Fmatrix& M);

    IC void set_xform_world_prev(const Fmatrix& M);
    IC void set_xform_view_prev(const Fmatrix& M);
    IC void set_xform_project_prev(const Fmatrix& M);

    IC const Fmatrix& get_xform_world();
    IC const Fmatrix& get_xform_view();
    IC const Fmatrix& get_xform_project();

    u32 curr_rt_width{};
    u32 curr_rt_height{};

    IC void set_pass_targets(const ref_rt& mrt0, const ref_rt& mrt1, const ref_rt& mrt2, const ref_rt& zb);

    IC void set_RT(ID3DRenderTargetView* RT, u32 ID = 0);
    IC void set_ZB(ID3DDepthStencilView* ZB);
    IC ID3DRenderTargetView* get_RT(u32 ID = 0);
    IC ID3DDepthStencilView* get_ZB();
    IC void ClearRT(ID3DRenderTargetView* rt, const Fcolor& color);
    IC void ClearRT(ID3DRenderTargetView* rt, const FLOAT color[4]);
    IC void ClearZB(ID3DDepthStencilView* zb, float depth);
    IC void ClearZB(ID3DDepthStencilView* zb, float depth, u8 stencil);

    IC void set_Constants(R_constant_table* C);
    IC void set_Constants(ref_ctable& C)
    {
        set_Constants(&*C);
    }

    void set_Textures(STextureList* T);
    IC void set_Textures(ref_texture_list& T)
    {
        set_Textures(&*T);
    }
#if defined(USE_DX10) || defined(USE_DX11)
    // drops a texture from every stage it is bound to before a copy writes it
    void unbind_texture(CTexture* t);
#endif
#ifdef USE_DX11
    // unbinds every compute shader view through the cache
    void clear_cs_resources();
#endif

#ifdef _EDITOR
    IC void set_Matrices(SMatrixList* M);
    IC void set_Matrices(ref_matrix_list& M)
    {
        set_Matrices(&*M);
    }
#endif

    IC void set_Element(ShaderElement* S, u32 pass = 0);
    IC void set_Element(ref_selement& S, u32 pass = 0)
    {
        set_Element(&*S, pass);
    }

    IC void set_Shader(Shader* S, u32 pass = 0);
    IC void set_Shader(ref_shader& S, u32 pass = 0)
    {
        set_Shader(&*S, pass);
    }

    ICF void set_States(ID3DState* _state);
    ICF void set_States(ref_state& _state)
    {
        set_States(_state->state);
    }

#if defined(USE_DX10) || defined(USE_DX11)
    ICF void set_Format(SDeclaration* _decl);
#else  //	USE_DX10
    ICF void set_Format(IDirect3DVertexDeclaration9* _decl);
#endif //	USE_DX10

    ICF void set_PS(ID3DPixelShader* _ps, LPCSTR _n = 0);
    ICF void set_PS(ref_ps& _ps)
    {
        set_PS(_ps->ps, _ps->cName.c_str());
    }

#if defined(USE_DX10) || defined(USE_DX11)
    ICF void set_GS(ID3DGeometryShader* _gs, LPCSTR _n = 0);
    ICF void set_GS(ref_gs& _gs)
    {
        set_GS(_gs->gs, _gs->cName.c_str());
    }

#ifdef USE_DX11
    ICF void set_HS(ID3D11HullShader* _hs, LPCSTR _n = 0);
    ICF void set_HS(ref_hs& _hs)
    {
        set_HS(_hs->sh, _hs->cName.c_str());
    }

    ICF void set_DS(ID3D11DomainShader* _ds, LPCSTR _n = 0);
    ICF void set_DS(ref_ds& _ds)
    {
        set_DS(_ds->sh, _ds->cName.c_str());
    }

    ICF void set_CS(ID3D11ComputeShader* _cs, LPCSTR _n = 0);
    ICF void set_CS(ref_cs& _cs)
    {
        set_CS(_cs->sh, _cs->cName.c_str());
    }
#endif

#endif //	USE_DX10

#ifdef USE_DX11
    ICF bool is_TessEnabled();
#else
    ICF bool is_TessEnabled()
    {
        return false;
    }
#endif

    ICF void set_VS(ref_vs& _vs);
#if defined(USE_DX10) || defined(USE_DX11)
    ICF void set_VS(SVS* _vs);

protected: //	In DX10 we need input shader signature which is stored in ref_vs
#endif     //	USE_DX10
    ICF void set_VS(ID3DVertexShader* _vs, LPCSTR _n = 0);
#if defined(USE_DX10) || defined(USE_DX11)
public:
#endif //	USE_DX10

    ICF void set_Vertices(ID3DVertexBuffer* _vb, u32 _vb_stride);
    ICF void set_Indices(ID3DIndexBuffer* _ib);
    ICF void set_Geometry(SGeometry* _geom);
    ICF void set_Geometry(ref_geom& _geom)
    {
        set_Geometry(&*_geom);
    }
    IC void set_Stencil(u32 _enable, u32 _func = D3DCMP_ALWAYS, u32 _ref = 0x00, u32 _mask = 0x00,
                        u32 _writemask = 0x00, u32 _fail = D3DSTENCILOP_KEEP, u32 _pass = D3DSTENCILOP_KEEP,
                        u32 _zfail = D3DSTENCILOP_KEEP);
    IC void set_Z(u32 _enable);
    IC void set_ZFunc(u32 _func);
    IC void set_AlphaRef(u32 _value);
    IC void set_ColorWriteEnable(
        u32 _mask = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE |
                    D3DCOLORWRITEENABLE_ALPHA);
    IC void set_FillMode(u32 _mode);
    IC void set_CullMode(u32 _mode);
    IC u32 get_CullMode()
    {
        return cull_mode;
    }
    void set_ClipPlanes(u32 _enable, Fplane* _planes = NULL, u32 count = 0);
    void set_ClipPlanes(u32 _enable, Fmatrix* _xform = NULL, u32 fmask = 0xff);
    IC void set_Scissor(Irect* rect = NULL);
    IC void SetViewport(const D3D_VIEWPORT& viewport) const;

    // constants
    ICF R_constant* get_c(LPCSTR n)
    {
        if (ctable)
            return ctable->get(n);
        else
            return nullptr;
    }

    ICF R_constant* get_c(shared_str& n)
    {
        if (ctable)
            return ctable->get(n);
        else
            return nullptr;
    }

    // constants - direct (fast)
    ICF void set_c(R_constant* C, const Fmatrix& A)
    {
        if (C)
            constants.set(C, A);
    }
    ICF void set_c(R_constant* C, const Fvector4& A)
    {
        if (C)
            constants.set(C, A);
    }
    ICF void set_c(R_constant* C, float x, float y, float z, float w)
    {
        if (C)
            constants.set(C, x, y, z, w);
    }
    ICF void set_ca(R_constant* C, u32 e, const Fmatrix& A)
    {
        if (C)
            constants.seta(C, e, A);
    }
    ICF void set_ca(R_constant* C, u32 e, const Fvector4& A)
    {
        if (C)
            constants.seta(C, e, A);
    }
    ICF void set_ca(R_constant* C, u32 e, float x, float y, float z, float w)
    {
        if (C)
            constants.seta(C, e, x, y, z, w);
    }
#if defined(USE_DX10) || defined(USE_DX11)
    ICF void set_c(R_constant* C, float A)
    {
        if (C)
            constants.set(C, A);
    }
    ICF void set_c(R_constant* C, int A)
    {
        if (C)
            constants.set(C, A);
    }
    ICF void set_c_bytes(R_constant* C, const void* data, u32 bytes)
    {
        if (C)
            constants.set_bytes(C, data, bytes);
    }
#endif //	USE_DX10

    // constants - LPCSTR (slow)
    ICF void set_c(LPCSTR n, const Fmatrix& A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
    ICF void set_c(LPCSTR n, const Fvector4& A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
    ICF void set_c(LPCSTR n, float x, float y, float z, float w)
    {
        if (ctable)
            set_c(ctable->get(n), x, y, z, w);
    }
    ICF void set_ca(LPCSTR n, u32 e, const Fmatrix& A)
    {
        if (ctable)
            set_ca(ctable->get(n), e, A);
    }
    ICF void set_ca(LPCSTR n, u32 e, const Fvector4& A)
    {
        if (ctable)
            set_ca(ctable->get(n), e, A);
    }
    ICF void set_ca(LPCSTR n, u32 e, float x, float y, float z, float w)
    {
        if (ctable)
            set_ca(ctable->get(n), e, x, y, z, w);
    }
#if defined(USE_DX10) || defined(USE_DX11)
    ICF void set_c(LPCSTR n, float A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
    ICF void set_c(LPCSTR n, int A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
#endif //	USE_DX10

    // constants - shared_str (average)
    ICF void set_c(shared_str& n, const Fmatrix& A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
    ICF void set_c(shared_str& n, const Fvector4& A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
    ICF void set_c(shared_str& n, float x, float y, float z, float w)
    {
        if (ctable)
            set_c(ctable->get(n), x, y, z, w);
    }

    ICF void set_ca(shared_str& n, u32 e, const Fmatrix& A)
    {
        if (ctable)
            set_ca(ctable->get(n), e, A);
    }
    ICF void set_ca(shared_str& n, u32 e, const Fvector4& A)
    {
        if (ctable)
            set_ca(ctable->get(n), e, A);
    }
    ICF void set_ca(shared_str& n, u32 e, float x, float y, float z, float w)
    {
        if (ctable)
            set_ca(ctable->get(n), e, x, y, z, w);
    }
#if defined(USE_DX10) || defined(USE_DX11)
    ICF void set_c(shared_str& n, float A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
    ICF void set_c(shared_str& n, int A)
    {
        if (ctable)
            set_c(ctable->get(n), A);
    }
#endif //	USE_DX10

    ICF void Render(D3DPRIMITIVETYPE T, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC);
    ICF void Render(D3DPRIMITIVETYPE T, u32 startV, u32 PC);

#ifdef USE_DX11
    ICF void RenderInstancedIndexed(D3DPRIMITIVETYPE T, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC, u32 instanceCount, u32 startInstanceLocation);
    ICF void Compute(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ);
    // A finished list owns its recording independently of the deferred context.
    // Only the render thread executes it and merges its counters.
    class CommandList
    {
        friend class CBackend;
        ID3D11CommandList* commands = nullptr;
        _stats counters;

    public:
        CommandList() = default;
        CommandList(const CommandList&) = delete;
        CommandList& operator=(const CommandList&) = delete;
        ~CommandList()
        {
            _RELEASE(commands);
        }

        u32 execute();
    };

    void finish(CommandList& list);
    void submit();
    void discard();
    ICF void ComputeIndirect(ID3D11Buffer* args, UINT offset);
    // DrawIndexedInstancedIndirect of a triangle list
    ICF void RenderIndirect(ID3D11Buffer* args, UINT offset);
#endif

    // Device create / destroy / frame signaling
    void OnFrameBegin();
    void OnFrameEnd();
    void OnDeviceCreate();
    void OnDeviceDestroy();
    void SetupStates();

    // Debug render
    void dbg_DP(D3DPRIMITIVETYPE pt, ref_geom geom, u32 vBase, u32 pc);
    void dbg_DIP(D3DPRIMITIVETYPE pt, ref_geom geom, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC);
#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO: DX10: Implement this.
    IC void dbg_SetRS(D3DRENDERSTATETYPE p1, u32 p2)
    {
        VERIFY(!"Not implemented");
    }

    IC void dbg_SetSS(u32 sampler, D3DSAMPLERSTATETYPE type, u32 value)
    {
        VERIFY(!"Not implemented");
    }
#else  //	USE_DX10
    IC void dbg_SetRS(D3DRENDERSTATETYPE p1, u32 p2)
    {
        CHK_DX(HW.pDevice->SetRenderState(p1, p2));
    }

    IC void dbg_SetSS(u32 sampler, D3DSAMPLERSTATETYPE type, u32 value)
    {
        CHK_DX(HW.pDevice->SetSamplerState(sampler, type, value));
    }
#endif //	USE_DX10

    void dbg_Draw(D3DPRIMITIVETYPE T, FVF::L* pVerts, int vcnt, u16* pIdx, int pcnt);
    void dbg_Draw(D3DPRIMITIVETYPE T, FVF::L* pVerts, int pcnt);
    IC void dbg_DrawAABB(Fvector& T, float sx, float sy, float sz, u32 C)
    {
        Fvector half_dim;
        half_dim.set(sx, sy, sz);
        Fmatrix TM;
        TM.translate(T);
        dbg_DrawOBB(TM, half_dim, C);
    }
    void dbg_DrawOBB(Fmatrix& T, Fvector& half_dim, u32 C);
    IC void dbg_DrawTRI(Fmatrix& T, Fvector* p, u32 C)
    {
        dbg_DrawTRI(T, p[0], p[1], p[2], C);
    }
    void dbg_DrawTRI(Fmatrix& T, Fvector& p1, Fvector& p2, Fvector& p3, u32 C);
    void dbg_DrawLINE(Fmatrix& T, Fvector& p1, Fvector& p2, u32 C);
    void dbg_DrawEllipse(Fmatrix& T, u32 C);

    CBackend()
        : xforms(*this), hemi(*this), bus_object(*this), tree(*this)
#ifdef USE_DX11
          ,
          LOD(*this)
#endif
#if defined(USE_DX10) || defined(USE_DX11)
          ,
          StateManager(*this), constants(*this)
#endif
    {
        Invalidate();
    };

private:
    // Debug Draw
    void InitDebugDraw();
    void DestroyDebugDraw();

    // DX9 doesn't need this
#if defined(USE_DX10) || defined(USE_DX11)
    ref_geom vs_L;
    ref_geom vs_TL;
#endif

#if defined(USE_DX10) || defined(USE_DX11)
private:
    //	DirectX 10 internal functionality
    //void CreateConstantBuffers();
    //void DestroyConstantBuffers();
    bool ApplyVertexLayout();
    void ApplyRTandZB();
    void ApplyPrimitieTopology(D3D_PRIMITIVE_TOPOLOGY Topology);
    bool CBuffersNeedUpdate(ref_cbuffer buf1[MaxCBuffers], ref_cbuffer buf2[MaxCBuffers], u32& uiMin, u32& uiMax);

private:
    ID3DBlob* m_pInputSignature;

    bool m_bChangedRTorZB;
#endif //	USE_DX10
};
#pragma warning(pop)

ECORE_API CBackend& GetRCache();
#define RCache GetRCache()

#ifndef _EDITOR
#include "D3DUtils.h"
#endif

#endif
