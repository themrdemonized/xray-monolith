// ResourceManagerFactories.h : the API-neutral half of CResourceManager's
// resource factories (matrices, constants, the texture/matrix/constant lists,
// texture lookup and removal).
//
// CResourceManager's registries are private, and each renderer family compiles
// its own copy of the factory file (xrRender/ResourceManager_Resources.cpp for
// R1/R2, xrRenderDX10/dx10ResourceManager_Resources.cpp for R3/R4,
// xrRenderVK/vkResourceManager_Resources.cpp for R5), so the shared logic is
// header-only: the members pass their own registries and creationGuard in. What
// differs per backend stays in the callers: the log sink (a Log policy with
// NotFound(kind) / NotFound(kind, name)), the texture-registry generation bump
// on removal, and VK's eager HUD admission after a texture list is registered.
#ifndef ResourceManagerFactoriesH
#define ResourceManagerFactoriesH
#pragma once

#include "ResourceManager.h"

void fix_texture_name(LPSTR fn);

namespace resource_factory
{
//	Log sink of the D3D renderers: the engine log with the "! ERROR" marker.
struct MsgLog
{
	static void NotFound(const char* kind) { Msg("! ERROR: Failed to find %s", kind); }
	static void NotFound(const char* kind, const char* name) { Msg("! ERROR: Failed to find %s '%s'", kind, name); }
};

struct NoOp
{
	void operator()() const {}
};

template <class T>
BOOL reclaim(xr_vector<T*>& vec, const T* ptr)
{
	auto it = vec.begin();
	auto end = vec.end();
	for (; it != end; it++)
		if (*it == ptr)
		{
			vec.erase(it);
			return TRUE;
		}
	return FALSE;
}

//	Name -> resource registries (matrices, constants). A new entry is born
//	registered with one reference held by the registry.
template <class Item, class Registry>
Item* CreateRegistered(Registry& registry, xrCriticalSection& creationGuard, LPCSTR Name)
{
	R_ASSERT(Name && Name[0]);
	if (0 == stricmp(Name, "$null")) return NULL;

	xrCriticalSectionGuard guard(creationGuard);
	auto I = registry.find(Name);
	if (I != registry.end()) return I->second;
	else
	{
		Item* item = xr_new<Item>();
		item->dwFlags |= xr_resource_flagged::RF_REGISTERED;
		item->dwReference.store(1, std::memory_order_relaxed);
		registry.insert(mk_pair(item->set_name(Name), item));
		return item;
	}
}

//	on_erased runs under creationGuard right after the entry leaves the registry.
template <class Log, class Registry, class Item, class OnErased = NoOp>
void DeleteRegistered(Registry& registry, xrCriticalSection& creationGuard, const Item* item, const char* kind,
	OnErased on_erased = OnErased())
{
	if (0 == (item->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	auto I = registry.find(*item->cName);
	if (I != registry.end())
	{
		registry.erase(I);
		on_erased();
		return;
	}
	Log::NotFound(kind, *item->cName);
}

//	Lookup only: never registers or loads. The name is normalised as
//	_CreateTexture normalises its key. The result is borrowed, unreferenced.
template <class Registry>
CTexture* FindTexture(Registry& textures, xrCriticalSection& creationGuard, LPCSTR _Name)
{
	if (!_Name || !_Name[0]) return nullptr;
	if (0 == xr_strcmp(_Name, "null")) return nullptr;

	string_path Name;
	xr_strcpy(Name, _Name);
	fix_texture_name(Name);

	xrCriticalSectionGuard guard(creationGuard);
	auto I = textures.find(Name);
	return I != textures.end() ? I->second : nullptr;
}

template <class Textures>
void VerifyTextures(Textures& textures)
{
	for (auto I = textures.begin(); I != textures.end(); I++)
	{
		R_ASSERT(I->first);
		R_ASSERT(I->second);
		R_ASSERT(I->second->cName);
		R_ASSERT(0 == xr_strcmp(I->first, *I->second->cName));
	}
}

//	Shared lists. The caller holds creationGuard around FindOrRegisterList.
template <class List>
List* FindOrRegisterList(xr_vector<List*>& lists, List& L)
{
	for (u32 it = 0; it < lists.size(); it++)
	{
		List* base = lists[it];
		if (L.equal(*base)) return base;
	}
	List* lst = xr_new<List>(L);
	lst->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	lists.push_back(lst);
	return lst;
}

//	Matrix and constant lists: a list with no entry is not registered at all.
template <class List>
List* CreateNonEmptyList(xr_vector<List*>& lists, xrCriticalSection& creationGuard, List& L)
{
	BOOL bEmpty = TRUE;
	for (u32 i = 0; i < L.size(); i++)
		if (L[i])
		{
			bEmpty = FALSE;
			break;
		}
	if (bEmpty) return NULL;

	xrCriticalSectionGuard guard(creationGuard);
	return FindOrRegisterList(lists, L);
}

//	Texture lists compare in slot order, so L is sorted first.
template <class TextureList>
TextureList* RegisterTextureList(xr_vector<TextureList*>& lists, xrCriticalSection& creationGuard, TextureList& L)
{
	xrCriticalSectionGuard guard(creationGuard);
	std::sort(L.begin(), L.end(),
		[](const auto& _1, const auto& _2) { return _1.first < _2.first; });
	return FindOrRegisterList(lists, L);
}

template <class Log, class List>
void DeleteList(xr_vector<List*>& lists, xrCriticalSection& creationGuard, const List* L, const char* kind)
{
	if (0 == (L->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	if (reclaim(lists, L)) return;
	Log::NotFound(kind);
}
} // namespace resource_factory

#endif
