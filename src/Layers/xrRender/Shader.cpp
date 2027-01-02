// Shader.cpp: implementation of the CShader class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#include "Shader.h"
#include "ResourceManager.h"

#include "dxRenderDeviceRender.h"

//
STextureList::~STextureList()
{
    DEV->_DeleteTextureList(this);
}

SMatrixList::~SMatrixList()
{
    DEV->_DeleteMatrixList(this);
}

SConstantList::~SConstantList()
{
    DEV->_DeleteConstantList(this);
}

SPass::~SPass()
{
    DEV->_DeletePass(this);
}

ShaderElement::~ShaderElement()
{
    DEV->_DeleteElement(this);
}

SGeometry::~SGeometry()
{
    DEV->DeleteGeom(this);
}

Shader::~Shader()
{
    DEV->Delete(this);
}

// demonized: Possible race condition with spawn antifreeze, add guard
#ifdef SPAWN_ANTIFREEZE
xrCriticalSection shaderCreate_cs;
#endif
//////////////////////////////////////////////////////////////////////////
void resptrcode_shader::create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
#ifdef SPAWN_ANTIFREEZE
    xrCriticalSectionGuard g(shaderCreate_cs);
#endif
    _set(DEV->Create(s_shader, s_textures, s_constants, s_matrices));
}

void resptrcode_shader::create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
#ifdef SPAWN_ANTIFREEZE
    xrCriticalSectionGuard g(shaderCreate_cs);
#endif
    _set(DEV->Create(B, s_shader, s_textures, s_constants, s_matrices));
}

//////////////////////////////////////////////////////////////////////////
void resptrcode_geom::create(u32 FVF, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib)
{
    _set(DEV->CreateGeom(FVF, vb, ib));
}

void resptrcode_geom::create(D3DVERTEXELEMENT9* decl, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib)
{
    _set(DEV->CreateGeom(decl, vb, ib));
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
namespace
{
    void combine(size_t& h, size_t value)
    {
        h ^= value + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    }

    template <class T>
    void combine(size_t& h, const T* value)
    {
        combine(h, reinterpret_cast<size_t>(value));
    }
}

size_t STextureList::content_hash() const
{
    size_t h = size();
    for (const auto& binding : *this)
    {
        combine(h, binding.first);
        combine(h, binding.second._get());
    }
    return h;
}

void STextureList::set_texture(u32 stage, LPCSTR name)
{
    DEV->_SetTexture(*this, stage, name);
}

size_t SPass::content_hash() const
{
    size_t h = 0;
    combine(h, state._get());
    combine(h, ps._get());
    combine(h, vs._get());
#if defined(USE_DX10) || defined(USE_DX11)
    combine(h, gs._get());
#ifdef USE_DX11
    combine(h, hs._get());
    combine(h, ds._get());
    combine(h, cs._get());
#endif
#endif
    combine(h, constants._get());
    combine(h, T._get());
    combine(h, C._get());
#ifdef _EDITOR
    combine(h, M._get());
#endif
    return h;
}

BOOL SPass::equal(const SPass& other)
{
    if (state != other.state)
        return FALSE;
    if (ps != other.ps)
        return FALSE;
    if (vs != other.vs)
        return FALSE;
#if defined(USE_DX10) || defined(USE_DX11)
    if (gs != other.gs)
        return FALSE;
#ifdef USE_DX11
    if (hs != other.hs)
        return FALSE;
    if (ds != other.ds)
        return FALSE;
    if (cs != other.cs)
        return FALSE;
#endif
#endif //	USE_DX10
    if (constants != other.constants)
        return FALSE; // is this nessesary??? (ps+vs already combines)

    if (T != other.T)
        return FALSE;
    if (C != other.C)
        return FALSE;
#ifdef _EDITOR
    if (M != other.M)
        return FALSE;
#endif
    return TRUE;
}

//
ShaderElement::ShaderElement()
{
    flags.iPriority = 1;
    flags.bStrictB2F = FALSE;
    flags.bEmissive = FALSE;
    flags.bDistort = FALSE;
    flags.bWmark = FALSE;
    flags.bLandscape = FALSE;

    // SSS Custom rendering
    flags.isLandscape = FALSE;
    flags.isWater = FALSE;
    flags.afterUpscaling = 0;

    flags.iScopeLense = 0; //  Redotix99: for 3D Shader Based Scopes
                           //	0 = eNoLense,
                           //  1 = eBackLense,
                           //  2 = eZwriteLense,
                           //	3 = eReticleLense
}

size_t ShaderElement::content_hash() const
{
    // Match equal() exactly. Other flags and padding aren't part of the key.
    size_t h = flags.iPriority | (flags.bStrictB2F << 2) | (flags.bEmissive << 3) |
               (flags.bDistort << 4) | (flags.bWmark << 5) | (flags.bLandscape << 6) | (flags.iScopeLense << 7);
    for (u32 p = 0; p < passes.size(); ++p)
        combine(h, passes[p]._get());
    return h;
}

BOOL ShaderElement::equal(ShaderElement& S)
{
    if (flags.iPriority != S.flags.iPriority)
        return FALSE;
    if (flags.bStrictB2F != S.flags.bStrictB2F)
        return FALSE;
    if (flags.bEmissive != S.flags.bEmissive)
        return FALSE;

    if (flags.iScopeLense != S.flags.iScopeLense)
        return FALSE; //  Redotix99: for 3D Shader Based Scopes

    if (flags.bLandscape != S.flags.bLandscape)
        return FALSE;
    if (flags.bWmark != S.flags.bWmark)
        return FALSE;
    if (flags.bDistort != S.flags.bDistort)
        return FALSE;
    if (passes.size() != S.passes.size())
        return FALSE;
    for (u32 p = 0; p < passes.size(); p++)
        if (passes[p] != S.passes[p])
            return FALSE;
    return TRUE;
}

BOOL ShaderElement::equal(ShaderElement* S)
{
    if (0 == S && 0 == this)
        return TRUE;
    if (0 == S || 0 == this)
        return FALSE;
    return equal(*S);
}

//
// Shader equality historically considers the first five elements, by value.
static constexpr u32 comparedElements = 5;

size_t Shader::content_hash() const
{
    size_t h = 0;
    for (u32 i = 0; i < comparedElements; ++i)
        combine(h, E[i] ? E[i]->content_hash() : size_t(0));
    return h;
}

BOOL Shader::equal(Shader& S)
{
    for (u32 i = 0; i < comparedElements; ++i)
        if (E[i] != S.E[i] && (!E[i] || !S.E[i] || !E[i]->equal(*S.E[i])))
            return FALSE;
    return TRUE;
}

BOOL Shader::equal(Shader* S)
{
    return equal(*S);
}

void STextureList::clear()
{
    iterator it = begin();
    iterator it_e = end();
    for (; it != it_e; ++it)
        (*it).second.destroy();

    erase(begin(), end());
}

void STextureList::clear_not_free()
{
    iterator it = begin();
    iterator it_e = end();
    for (; it != it_e; ++it)
        (*it).second.destroy();

    erase(begin(), end());
}

u32 STextureList::find_texture_stage(const shared_str& TexName) const
{
    u32 dwTextureStage = 0;

    STextureList::const_iterator _it = this->begin();
    STextureList::const_iterator _end = this->end();
    for (; _it != _end; _it++)
    {
        const std::pair<u32, ref_texture>& loader = *_it;

        //	Shadowmap texture always uses 0 texture unit
        if (loader.second->cName == TexName)
        {
            //	Assign correct texture
            dwTextureStage = loader.first;
            break;
        }
    }

    VERIFY(_it != _end);

    return dwTextureStage;
}

//STextureList::STextureList()
//{
//}

void STextureList::_copy(const STextureList& Other)
{
    assign(Other.begin(), Other.end());
}

//Shader::Shader()
//{
//}

void Shader::_copy(Shader& Other)
{
    for (size_t i = 0; i < SHADER_ELEMENTS_MAX; i++)
    {
        E[i] = Other.E[i];
    }
}

//SConstantList::SConstantList()
//{
//}

void SConstantList::_copy(const SConstantList& Other)
{
    clear();
    for (size_t i = 0; i < Other.size(); i++)
    {
        push_back(Other[i]);
    }
}

void SMatrixList::_copy(const SMatrixList& Other)
{
    clear();
    for (size_t i = 0; i < Other.size(); i++)
    {
        push_back(Other[i]);
    }
}

//SMatrixList::SMatrixList()
//{
//}

void ShaderElement::_copy(const ShaderElement& Other)
{
    flags = Other.flags;

    passes.clear();
    for (size_t i = 0; i < Other.passes.size(); i++)
    {
        passes.push_back(Other.passes[i]);
    }
}
