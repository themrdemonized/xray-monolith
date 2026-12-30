#include "pch_script.h"
#include "map_manager.h"
#include "alife_registry_wrappers.h"
#include "inventoryowner.h"
#include "level.h"
#include "actor.h"
#include "relation_registry.h"
#include "GameObject.h"
#include "map_location.h"
#include "GameTaskManager.h"
#include "xrServer.h"
#include "game_object_space.h"
#include "script_callback_ex.h"
#include "ai_space.h"
#include "script_engine.h"

struct FindLocationBySpotID
{
    shared_str spot_id;
    xr_object_id object_id;

    FindLocationBySpotID(const shared_str& s, xr_object_id id) : spot_id(s), object_id(id)
    {
    }

    bool operator()(const SLocationKey& key)
    {
        return (spot_id == key.spot_type) && (object_id == key.object_id);
    }
};

struct FindLocationByID
{
    xr_object_id object_id;

    FindLocationByID(xr_object_id id) : object_id(id)
    {
    }

    bool operator()(const SLocationKey& key)
    {
        return (object_id == key.object_id);
    }
};

struct FindLocation
{
    CMapLocation* ml;

    FindLocation(CMapLocation* m) : ml(m)
    {
    }

    bool operator()(const SLocationKey& key)
    {
        return (ml == key.location);
    }
};

void SLocationKey::save(IWriter& stream)
{
    stream.w(&object_id, sizeof(object_id));

    stream.w_stringZ(spot_type);
    stream.w_u8(0);
    location->save(stream);
}

void SLocationKey::load(IReader& stream)
{
    stream.r(&object_id, sizeof(object_id));

    stream.r_stringZ(spot_type);
    stream.r_u8();

    location = xr_new<CMapLocation>(*spot_type, object_id);

    location->load(stream);
}

void SLocationKey::destroy()
{
    delete_data(location);
}

void CMapLocationRegistry::save(IWriter& stream)
{
    stream.w_u32((u32)objects().size());
    iterator I = m_objects.begin();
    iterator E = m_objects.end();
    for (; I != E; ++I)
    {
        u32 size = 0;
        Locations::iterator i = (*I).second.begin();
        Locations::iterator e = (*I).second.end();
        for (; i != e; ++i)
        {
            VERIFY((*i).location);
            if ((*i).location->Serializable())
                ++size;
        }
        stream.w(&(*I).first, sizeof((*I).first));
        stream.w_u32(size);
        i = (*I).second.begin();
        for (; i != e; ++i)
            if ((*i).location->Serializable())
                (*i).save(stream);
    }
}

CMapManager::CMapManager()
{
    m_locations_wrapper = xr_new<CMapLocationWrapper>();
    m_locations_wrapper->registry().init(1);
    m_locations = NULL;
}

CMapManager::~CMapManager()
{
    delete_data(m_deffered_destroy_queue); //from prev frame
    delete_data(m_locations_wrapper);
}

CMapLocation* CMapManager::AddMapLocation(const shared_str& spot_type, xr_object_id id)
{
    CMapLocation* l = xr_new<CMapLocation>(spot_type.c_str(), id);
    Locations().push_back(SLocationKey(spot_type, id));
    Locations().back().location = l;
    if (IsGameTypeSingle() && g_actor)
    {
        Actor()->callback(GameObject::eMapLocationAdded)(spot_type.c_str(), id);

        ::luabind::functor<void> on_added;
        if (ai().script_engine().functor("_G.COnMapLocationAdded", on_added))
            on_added(spot_type.c_str(), id);
    }

    return l;
}

CMapLocation* CMapManager::AddRelationLocation(CInventoryOwner* pInvOwner)
{
    if (!Level().CurrentViewEntity())
        return NULL;

    ALife::ERelationType relation = ALife::eRelationTypeFriend;
    CInventoryOwner* pActor = smart_cast<CInventoryOwner*>(Level().CurrentViewEntity());
    relation = RELATION_REGISTRY().GetRelationType(pInvOwner, pActor);
    shared_str sname = RELATION_REGISTRY().GetSpotName(relation);

    CEntityAlive* pEntAlive = smart_cast<CEntityAlive*>(pInvOwner);
    if (!pEntAlive->g_Alive())
        sname = "deadbody_location";

    // a script may have added this spot already
    if (CMapLocation* existing = GetMapLocation(sname, pInvOwner->object_id()))
        return existing;

    CMapLocation* l = xr_new<CRelationMapLocation>(sname, pInvOwner->object_id(), pActor->object_id());
    Locations().push_back(SLocationKey(sname, pInvOwner->object_id()));
    Locations().back().location = l;
    if (IsGameTypeSingle() && g_actor)
    {
        Actor()->callback(GameObject::eMapLocationAdded)(sname.c_str(), pInvOwner->object_id());

        ::luabind::functor<void> on_added;
        if (ai().script_engine().functor("_G.COnMapLocationAdded", on_added))
            on_added(sname.c_str(), pInvOwner->object_id());
    }

    return l;
}

void CMapManager::RemoveRelationLocation(CInventoryOwner* pInvOwner)
{
    for (int t = ALife::eRelationTypeFriend; t < ALife::eRelationTypeLast; ++t)
    {
        ALife::ERelationType tt = (ALife::ERelationType)t;
        Level().MapManager().RemoveMapLocation(RELATION_REGISTRY().GetSpotName(tt), pInvOwner->object_id());
    }
    Level().MapManager().RemoveMapLocation("deadbody_location", pInvOwner->object_id());
}

void CMapManager::Destroy(CMapLocation* ml)
{
    m_deffered_destroy_queue.push_back(ml);
}

void CMapManager::RemoveMapLocation(const shared_str& spot_type, xr_object_id id)
{
    FindLocationBySpotID key(spot_type, id);
    Locations_it it = std::find_if(Locations().begin(), Locations().end(), key);
    if (it != Locations().end())
    {
        if (IsGameTypeSingle())
            Level().GameTaskManager().MapLocationRelcase((*it).location);

        QueueRemovedNotify((*it).spot_type, (*it).object_id);
        Destroy((*it).location);
        Locations().erase(it);
    }
}

// demonized: remove all map object spots by id
void CMapManager::RemoveAllMapLocationsById(xr_object_id id)
{
    for (Locations_it it = Locations().begin(); it != Locations().end();)
    {
        if (it->object_id == id)
        {
            if (IsGameTypeSingle())
                Level().GameTaskManager().MapLocationRelcase((*it).location);
            QueueRemovedNotify((*it).spot_type, (*it).object_id);
            Destroy((*it).location);
            it = Locations().erase(it);
        }
        else
        {
            it++;
        }
    }
}

void CMapManager::RemoveMapLocationByObjectID(xr_object_id id) //call on destroy object
{
    FindLocationByID key(id);
    Locations_it it = std::find_if(Locations().begin(), Locations().end(), key);
    while (it != Locations().end())
    {
        if (IsGameTypeSingle())
            Level().GameTaskManager().MapLocationRelcase((*it).location);

        QueueRemovedNotify((*it).spot_type, (*it).object_id);
        Destroy((*it).location);
        Locations().erase(it);

        it = std::find_if(Locations().begin(), Locations().end(), key);
    }
}

void CMapManager::RemoveMapLocation(CMapLocation* ml)
{
    FindLocation key(ml);

    Locations_it it = std::find_if(Locations().begin(), Locations().end(), key);
    if (it != Locations().end())
    {
        if (IsGameTypeSingle())
            Level().GameTaskManager().MapLocationRelcase((*it).location);

        QueueRemovedNotify((*it).spot_type, (*it).object_id);
        Destroy((*it).location);
        Locations().erase(it);
    }
}

bool CMapManager::GetMapLocationsForObject(xr_object_id id, xr_vector<CMapLocation*>& res)
{
    res.clear_not_free();
    Locations_it it = Locations().begin();
    Locations_it it_e = Locations().end();
    for (; it != it_e; ++it)
    {
        if ((*it).actual && (*it).object_id == id)
            res.push_back((*it).location);
    }
    return (res.size() != 0);
}

bool CMapManager::HasMapLocation(const shared_str& spot_type, xr_object_id id)
{
    CMapLocation* l = GetMapLocation(spot_type, id);

    return (l != NULL);
}

CMapLocation* CMapManager::GetMapLocation(const shared_str& spot_type, xr_object_id id)
{
    FindLocationBySpotID key(spot_type, id);
    Locations_it it = std::find_if(Locations().begin(), Locations().end(), key);
    if (it != Locations().end())
        return (*it).location;

    return 0;
}

void CMapManager::GetMapLocations(const shared_str& spot_type, xr_object_id id, xr_vector<CMapLocation*>& res)
{
    FindLocationBySpotID key(spot_type, id);
    Locations_it it = std::find_if(Locations().begin(), Locations().end(), key);

    while (it != Locations().end())
    {
        res.push_back((*it).location);
        it = std::find_if(++it, Locations().end(), key);
    }
}

// demonized: get all map locations by id
void CMapManager::GetMapLocations(xr_object_id id, xr_vector<CMapLocation*>& res)
{
    FindLocationByID key(id);
    Locations_it it = std::find_if(Locations().begin(), Locations().end(), key);
    while (it != Locations().end())
    {
        res.push_back((*it).location);
        it = std::find_if(++it, Locations().end(), key);
    }
}

void CMapManager::Update()
{
    PROF_EVENT("Map: Update", PROF_CAT(UI));
    delete_data(m_deffered_destroy_queue); //from prev frame

    Locations_it it = Locations().begin();
    Locations_it it_e = Locations().end();

    for (u32 idx = 0; it != it_e; ++it, ++idx)
    {
        bool bForce = Device.dwFrame % 3 == idx % 3;
        (*it).actual = (*it).location->Update();

        if ((*it).actual && bForce)
            (*it).location->CalcPosition();
    }
    std::sort(Locations().begin(), Locations().end());

    while ((!Locations().empty()) && (!Locations().back().actual))
    {
        if (IsGameTypeSingle())
            Level().GameTaskManager().MapLocationRelcase(Locations().back().location);

        QueueRemovedNotify(Locations().back().spot_type, Locations().back().object_id);
        Destroy(Locations().back().location);
        Locations().pop_back();
    }
}

void CMapManager::DisableAllPointers()
{
    Locations_it it = Locations().begin();
    Locations_it it_e = Locations().end();

    for (; it != it_e; ++it)
        (*it).location->DisablePointer();
}

void CMapManager::ReloadSpots()
{
    Locations_it it = Locations().begin();
    Locations_it it_e = Locations().end();

    for (; it != it_e; ++it)
        (*it).location->LoadSpot((*it).location->spot_type, false);
}

Locations& CMapManager::Locations()
{
    if (!m_locations)
    {
        m_locations = &m_locations_wrapper->registry().objects();
#ifdef DEBUG
        Msg("m_locations size=%d", m_locations->size());
#endif // #ifdef DEBUG
    }
    return *m_locations;
}

void CMapManager::OnObjectDestroyNotify(xr_object_id id)
{
    RemoveMapLocationByObjectID(id);
}

void CMapManager::QueueRemovedNotify(const shared_str& spot_type, xr_object_id id)
{
    if (!IsGameTypeSingle())
        return;

    SRemovedSpot spot;
    spot.spot_type = spot_type;
    spot.object_id = id;
    m_removed_spots.push_back(spot);
}

bool CMapManager::HasPendingObjectID(xr_object_id id) const
{
    return std::any_of(m_removed_spots.begin(), m_removed_spots.end(), [id](const SRemovedSpot& spot)
                       {
                           return spot.object_id == id;
                       });
}

void CMapManager::FlushRemovedNotify()
{
    if (m_removed_spots.empty())
        return;

    if (!g_actor)
    {
        m_removed_spots.clear_not_free();
        return;
    }

    ::luabind::functor<void> on_removed;
    if (!ai().script_engine().functor("_G.COnMapLocationRemoved", on_removed))
    {
        m_removed_spots.clear_not_free();
        return;
    }

    // script may add spots from the callback, so walk a fixed count by index
    u32 count = m_removed_spots.size();
    for (u32 i = 0; i < count; ++i)
    {
        shared_str spot_type = m_removed_spots[i].spot_type;
        xr_object_id id = m_removed_spots[i].object_id;
        on_removed(spot_type.c_str(), id);
    }

    m_removed_spots.erase(m_removed_spots.begin(), m_removed_spots.begin() + count);
}

#ifdef DEBUG
void CMapManager::Dump()
{
    Msg("begin of map_locations dump");
    Locations_it it = Locations().begin();
    Locations_it it_e = Locations().end();
    for (; it != it_e; ++it)
    {
        Msg("spot_type=[%s] object_id=[%d]", *((*it).spot_type), (*it).object_id);
        (*it).location->Dump();
    }

    Msg("end of map_locations dump");
}
#endif
