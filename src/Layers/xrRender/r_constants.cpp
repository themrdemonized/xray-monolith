#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(default:4995)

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
}

void R_constant_table::_copy(const R_constant_table& Other)
{
	table = Other.table;
#if defined(USE_DX10) || defined(USE_DX11)
	m_CBTable = Other.m_CBTable;
#elif defined(USE_VK)
	m_VKBlocks = Other.m_VKBlocks;
	vk_uid.renew();
#endif
}


// predicates
IC bool p_sort_constants(const ref_constant& C1, const ref_constant& C2) noexcept
{
	return C1->name < C2->name;
}

R_constant* R_constant_table::get(LPCSTR S)
{
    // demonized: make shared_str and use override, str most likely already exists, faster
    shared_str s(S);
    return get(s);
}

R_constant* R_constant_table::get(shared_str& S)
{
	// demonized: use lower_bound for shared_str search, sorted by pointer
    static auto sortFunc = [](const ref_constant& C, const shared_str& S) noexcept { return C->name < S; };
    auto it = std::lower_bound(table.begin(), table.end(), S, sortFunc);
    if (it != table.end() && (*it)->name.equal(S))
        return &**it;
	return nullptr;
}

#if !defined(USE_DX10) && !defined(USE_DX11) && !defined(USE_VK)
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
		if (D3DXRS_BOOL == it->RegisterSet) type = RC_bool;
		if (D3DXRS_INT4 == it->RegisterSet) type = RC_int;

		// Rindex,Rcount
		u16 r_index = it->RegisterIndex;
		u16 r_type = u16(-1);

		// TypeInfo + class
		D3DXSHADER_TYPEINFO* T = (D3DXSHADER_TYPEINFO*)(ptr + it->TypeInfo);
		BOOL bSkip = FALSE;
		switch (T->Class)
		{
		case D3DXPC_SCALAR: r_type = RC_1x1;
			break;
		case D3DXPC_VECTOR: r_type = RC_1x4;
			break;
		case D3DXPC_MATRIX_ROWS:
			{
				switch (T->Columns)
				{
				case 4:
					switch (T->Rows)
					{
					case 3:
						switch (it->RegisterCount)
						{
						case 2: r_type = RC_2x4;
							break;
						case 3: r_type = RC_3x4;
							break;
						default:
							Msg("Invalid matrix dimension:%dx%d in constant %s", it->RegisterCount, T->Columns, name);
							fatal("MATRIX_ROWS: unsupported number of RegisterCount", name);
							break;
						}
						break;
					case 4: r_type = RC_4x4;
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
		case D3DXPC_OBJECT:
			{
				switch (T->Type)
				{
				case D3DXPT_SAMPLER:
				case D3DXPT_SAMPLER1D:
				case D3DXPT_SAMPLER2D:
				case D3DXPT_SAMPLER3D:
				case D3DXPT_SAMPLERCUBE:
					{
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
		if (bSkip) continue;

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
#endif	//	USE_DX10

#include <iterator>
/// !!!!!!!!FIX THIS FOR DX11!!!!!!!!!
void R_constant_table::merge(R_constant_table* T)
{
	if (0 == T) return;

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
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
			C->gs = src->gs;
#	if defined(USE_DX11) || defined(USE_VK)
			C->hs = src->hs;
			C->ds = src->ds;
			C->cs = src->cs;
#	endif
#endif
			C->samp = src->samp;
			C->dimension = src->dimension;
			C->return_type = src->return_type;
			C->components = src->components;
			C->used = src->used;
#if defined(USE_VK)
			C->vk_dim = src->vk_dim;
#endif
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
			VERIFY2(!(C->destination&src->destination&RC_dest_sampler),
			        "Can't have samplers or textures with the same name for PS, VS and GS.");
			C->destination |= src->destination;
			C->used |= src->used;
			VERIFY(C->type == src->type);
			R_constant_load& sL = src->get_load(src->destination);
			R_constant_load& dL = C->get_load(src->destination);
			dL.index = sL.index;
			dL.cls = sL.cls;
			dL.size = sL.size;
#if defined(USE_VK)
			//	A slot declared in more than one stage keeps the dimension a
			//	stage actually declared: the 2D default is what a stage that
			//	never mentioned the slot contributes, and it must not win.
			if (R_constant::VK_DIM_2D != src->vk_dim)
				C->vk_dim = src->vk_dim;
#endif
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
	m_CBTable.reserve(m_CBTable.size() + T->m_CBTable.size());
	for (u32 i = 0; i < T->m_CBTable.size(); ++i)
		m_CBTable.push_back(T->m_CBTable[i]);
#elif defined(USE_VK)
	//	Same append, deduped by key: each record carries its own persistent
	//	shadow (Reserve()'d in vkConstantTable.cpp), so merging one in also
	//	transfers the storage CBackend::set_Constants will later point at -
	//	nothing downstream re-sizes or re-shares it.
	for (const vk_block_record& b : T->m_VKBlocks)
	{
		bool seen = false;
		for (const vk_block_record& mine : m_VKBlocks)
			if (mine.key == b.key)
			{
				seen = true;
				break;
			}
		if (!seen)
		{
			m_VKBlocks.push_back(b);
			vk_uid.renew();
		}
	}
#endif	//	USE_DX10
}

void R_constant_table::clear()
{
	//.
	for (u32 it = 0; it < table.size(); it++)
		table[it] = 0; //.g_constant_allocator.destroy(table[it]);
	table.clear();
#if defined(USE_DX10) || defined(USE_DX11)
	m_CBTable.clear();
#elif defined(USE_VK)
	m_VKBlocks.clear();
	vk_uid.renew();
#endif	//	
}

BOOL R_constant_table::equal(R_constant_table& C)
{
	if (table.size() != C.table.size()) return FALSE;
	u32 size = table.size();
	for (u32 it = 0; it < size; it++)
	{
		if (!table[it]->equal(&*C.table[it])) return FALSE;
	}

	return TRUE;
}
