#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable : 4995)
#include <d3dx9.h>
#pragma warning(default : 4995)

#include "ResourceManager.h"

#include "../../xrCore/xrPool.h"
#include "r_constants.h"

#include "../xrRender/dxRenderDeviceRender.h"
#include "../../xrEngine/shader_bus.h"

// pool
//.static	poolSS<R_constant,512>			g_constant_allocator;

//R_constant_table::~R_constant_table	()	{	dxRenderDeviceRender::Instance().Resources->_DeleteConstantTable(this);	}

R_constant_table::~R_constant_table()
{
    //dxRenderDeviceRender::Instance().Resources->_DeleteConstantTable(this);
    DEV->_DeleteConstantTable(this);
}

void R_constant_table::fatal(LPCSTR S, LPCSTR name)
{
    //Debug.fatal(DEBUG_INFO, "%s (constant '%s')", S, name);
    // shaders are created on several threads and repeat constants, so each line goes out once
    static xrCriticalSection lock;
    static xr_set<std::pair<xr_string, xr_string>> logged;

    xrCriticalSectionGuard guard(lock);
    if (logged.emplace(S, name).second)
        Msg("! %s (constant '%s')", S, name);
}

void R_constant_table::_copy(const R_constant_table& Other)
{
    table = Other.table;
#if defined(USE_DX10) || defined(USE_DX11)
#ifdef USE_DX11
    for (u32 context_id = 0; context_id < RenderContext::ContextCount; ++context_id)
        m_CBTable[context_id] = Other.m_CBTable[context_id];
#else
    m_CBTable = Other.m_CBTable;
#endif
#endif
}

// predicates
IC bool p_sort_constants(const ref_constant& C1, const ref_constant& C2) noexcept
{
    return C1->name < C2->name;
}

R_constant* R_constant_table::get(LPCSTR S) const
{
    // demonized: make shared_str and use override, str most likely already exists, faster
    shared_str s(S);
    return get(s);
}

R_constant* R_constant_table::get(const shared_str& S) const
{
    // demonized: use lower_bound for shared_str search, sorted by pointer
    static auto sortFunc = [](const ref_constant& C, const shared_str& S) noexcept
    {
        return C->name < S;
    };
    auto it = std::lower_bound(table.begin(), table.end(), S, sortFunc);
    if (it != table.end() && (*it)->name.equal(S))
        return &**it;
    return nullptr;
}

#if !defined(USE_DX10) && !defined(USE_DX11)
BOOL R_constant_table::parse(void* _desc, u32 destination)
{
    D3DXSHADER_CONSTANTTABLE* desc = (D3DXSHADER_CONSTANTTABLE*)_desc;
    D3DXSHADER_CONSTANTINFO* it = (D3DXSHADER_CONSTANTINFO*)(LPBYTE(desc) + desc->ConstantInfo);
    LPBYTE ptr = LPBYTE(desc);
    for (u32 dwCount = desc->Constants; dwCount; dwCount--, it++)
    {
        // Name
        LPCSTR name = LPCSTR(ptr + it->Name);

        // Type
        u16 type = RC_float;
        if (D3DXRS_BOOL == it->RegisterSet)
            type = RC_bool;
        if (D3DXRS_INT4 == it->RegisterSet)
            type = RC_int;

        // Rindex,Rcount
        u16 r_index = it->RegisterIndex;
        u16 r_type = u16(-1);

        // TypeInfo + class
        D3DXSHADER_TYPEINFO* T = (D3DXSHADER_TYPEINFO*)(ptr + it->TypeInfo);
        BOOL bSkip = FALSE;
        switch (T->Class)
        {
        case D3DXPC_SCALAR:
            r_type = RC_1x1;
            break;
        case D3DXPC_VECTOR:
            r_type = RC_1x4;
            break;
        case D3DXPC_MATRIX_ROWS: {
            switch (T->Columns)
            {
            case 4:
                switch (T->Rows)
                {
                case 2:
                    // the setter writes two registers, so one used row has no room
                    if (it->RegisterCount != 1)
                        r_type = RC_2x4;
                    else
                        fatal("MATRIX_ROWS: unsupported number of RegisterCount", name);
                    break;
                case 3:
                    switch (it->RegisterCount)
                    {
                    case 2:
                        r_type = RC_2x4;
                        break;
                    case 3:
                        r_type = RC_3x4;
                        break;
                    default:
                        fatal("MATRIX_ROWS: unsupported number of RegisterCount", name);
                        break;
                    }
                    break;
                case 4:
                    r_type = RC_4x4;
                    VERIFY(4 == it->RegisterCount);
                    break;
                default:
                    fatal("MATRIX_ROWS: unsupported number of Rows", name);
                    break;
                }
                break;
            default:
                fatal("MATRIX_ROWS: unsupported number of Columns", name);
                break;
            }
        }
        break;
        case D3DXPC_MATRIX_COLUMNS:
            fatal("Pclass MATRIX_COLUMNS unsupported", name);
            break;
        case D3DXPC_STRUCT:
            fatal("Pclass D3DXPC_STRUCT unsupported", name);
            break;
        case D3DXPC_OBJECT: {
            switch (T->Type)
            {
            case D3DXPT_SAMPLER:
            case D3DXPT_SAMPLER1D:
            case D3DXPT_SAMPLER2D:
            case D3DXPT_SAMPLER3D:
            case D3DXPT_SAMPLERCUBE: {
                // ***Register sampler***
                // We have determined all valuable info, search if constant already created
                ref_constant C = get(name);
                if (!C)
                {
                    C = xr_new<R_constant>(); //.g_constant_allocator.create();
                    C->name = name;
                    C->destination = RC_dest_sampler;
                    C->type = RC_sampler;
                    R_constant_load& L = C->samp;
                    L.index = u16(r_index + ((destination & 1) ? 0 : D3DVERTEXTEXTURESAMPLER0));
                    L.cls = RC_sampler;
                    table.push_back(C);
                }
                else
                {
                    R_ASSERT(C->destination == RC_dest_sampler);
                    R_ASSERT(C->type == RC_sampler);
                    R_constant_load& L = C->samp;
                    R_ASSERT(L.index == r_index);
                    R_ASSERT(L.cls == RC_sampler);
                }
            }
            break;
            default:
                fatal("Pclass D3DXPC_OBJECT - object isn't of 'sampler' type", name);
                break;
            }
        }
            bSkip = TRUE;
            break;
        default:
            bSkip = TRUE;
            break;
        }
        if (bSkip)
            continue;

        // We have determined all valuable info, search if constant already created
        ref_constant C = get(name);
        if (!C)
        {
            C = xr_new<R_constant>(); //.g_constant_allocator.create();
            C->name = name;
            C->destination = destination;
            C->type = type;
            R_constant_load& L = (destination & 1) ? C->ps : C->vs;
            L.index = r_index;
            L.cls = r_type;
            L.size = it->RegisterCount * 16;
            table.push_back(C);
        }
        else
        {
            C->destination |= destination;
            VERIFY(C->type == type);
            R_constant_load& L = (destination & 1) ? C->ps : C->vs;
            L.index = r_index;
            L.cls = r_type;
            L.size = it->RegisterCount * 16;
        }
    }
    std::sort(table.begin(), table.end(), p_sort_constants);
    return TRUE;
}
#endif //	USE_DX10

#include <iterator>
/// !!!!!!!!FIX THIS FOR DX11!!!!!!!!!
void R_constant_table::merge(R_constant_table* T)
{
    if (0 == T)
        return;

    // Real merge
    xr_vector<ref_constant> table_tmp;
    table_tmp.reserve(table.size());
    for (u32 it = 0; it < T->table.size(); it++)
    {
        ref_constant src = T->table[it];
        ref_constant C = get(*src->name);
        if (!C)
        {
            C = xr_new<R_constant>(); //.g_constant_allocator.create();
            C->name = src->name;
            C->destination = src->destination;
            C->type = src->type;
            C->ps = src->ps;
            C->vs = src->vs;
#if defined(USE_DX10) || defined(USE_DX11)
            C->gs = src->gs;
#ifdef USE_DX11
            C->hs = src->hs;
            C->ds = src->ds;
            C->cs = src->cs;
#endif
#endif
            C->samp = src->samp;
            C->dimension = src->dimension;
            C->return_type = src->return_type;
            C->components = src->components;
            C->used = src->used;
            table_tmp.push_back(C);
        }
        else
        {
            // a bus lane keeps the stage merged first and skips a stage that disagrees or reads it as a texture again
            if (0 == strncmp(C->name.c_str(), "bus_", 4))
            {
                if (C->destination & src->destination & RC_dest_sampler)
                {
                    ShaderBus::refuse(C->name.c_str(), "is read in more than one shader stage of a pass, only the first stage binds it");
                    continue;
                }
                if (C->type != src->type)
                {
                    ShaderBus::refuse(C->name.c_str(), "has a different type in another shader stage, stages that differ from the first one read are skipped");
                    continue;
                }
            }
            VERIFY2(!(C->destination & src->destination & RC_dest_sampler),
                    "Can't have samplers or textures with the same name for PS, VS and GS.");
            C->destination |= src->destination;
            C->used |= src->used;
            VERIFY(C->type == src->type);
            R_constant_load& sL = src->get_load(src->destination);
            R_constant_load& dL = C->get_load(src->destination);
            dL.index = sL.index;
            dL.cls = sL.cls;
            dL.size = sL.size;
        }
    }

    if (!table_tmp.empty())
    {
        // Append
        std::move(table_tmp.begin(), table_tmp.end(), std::back_inserter(table));

        // Sort
        std::sort(table.begin(), table.end(), p_sort_constants);
    }

#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO:	DX10:	Implement merge with validity check
#ifdef USE_DX11
    for (u32 context_id = 0; context_id < RenderContext::ContextCount; ++context_id)
    {
        m_CBTable[context_id].reserve(m_CBTable[context_id].size() + T->m_CBTable[context_id].size());
        for (u32 i = 0; i < T->m_CBTable[context_id].size(); ++i)
            m_CBTable[context_id].push_back(T->m_CBTable[context_id][i]);
    }
#else
    m_CBTable.reserve(m_CBTable.size() + T->m_CBTable.size());
    for (u32 i = 0; i < T->m_CBTable.size(); ++i)
        m_CBTable.push_back(T->m_CBTable[i]);
#endif
#endif //	USE_DX10
}

void R_constant_table::clear()
{
    //.
    for (u32 it = 0; it < table.size(); it++)
        table[it] = 0; //.g_constant_allocator.destroy(table[it]);
    table.clear();
#if defined(USE_DX10) || defined(USE_DX11)
#ifdef USE_DX11
    for (u32 context_id = 0; context_id < RenderContext::ContextCount; ++context_id)
        m_CBTable[context_id].clear();
#else
    m_CBTable.clear();
#endif
#endif //
}

BOOL R_constant_table::equal(R_constant_table& C)
{
    if (table.size() != C.table.size())
        return FALSE;
    u32 size = table.size();
    for (u32 it = 0; it < size; it++)
    {
        if (!table[it]->equal(&*C.table[it]))
            return FALSE;
    }

    return TRUE;
}
