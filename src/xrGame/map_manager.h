#pragma once
#include "object_interfaces.h"
#include "map_location_defs.h"
#include "script_export_space.h"

class CMapLocationWrapper;
class CInventoryOwner;
class CMapLocation;

class CMapManager
{
    struct SRemovedSpot
    {
        shared_str spot_type;
        xr_object_id object_id;
    };

    CMapLocationWrapper* m_locations_wrapper;
    Locations* m_locations;
    xr_vector<CMapLocation*> m_deffered_destroy_queue;

    xr_vector<SRemovedSpot> m_removed_spots;
    void QueueRemovedNotify(const shared_str& spot_type, xr_object_id id);

public:
    // called from the main thread only
    void FlushRemovedNotify();
    bool HasPendingObjectID(xr_object_id id) const;

    CMapManager();
    ~CMapManager();
    void __stdcall Update();
    /*ICF */
    Locations& Locations(); //{return *m_locations;}
    CMapLocation* AddMapLocation(const shared_str& spot_type, xr_object_id id);
    CMapLocation* AddRelationLocation(CInventoryOwner* pInvOwner);
    void RemoveRelationLocation(CInventoryOwner* pInvOwner);
    void RemoveMapLocation(const shared_str& spot_type, xr_object_id id);

    // demonized: remove all map object spots by id
    void RemoveAllMapLocationsById(xr_object_id id);

    bool HasMapLocation(const shared_str& spot_type, xr_object_id id);
    void RemoveMapLocationByObjectID(xr_object_id id); //call on destroy object
    void RemoveMapLocation(CMapLocation* ml);
    CMapLocation* GetMapLocation(const shared_str& spot_type, xr_object_id id);
    void GetMapLocations(const shared_str& spot_type, xr_object_id id, xr_vector<CMapLocation*>& res);
    void GetMapLocations(xr_object_id id, xr_vector<CMapLocation*>& res);
    void DisableAllPointers();
    void ReloadSpots();
    bool GetMapLocationsForObject(xr_object_id id, xr_vector<CMapLocation*>& res);
    void OnObjectDestroyNotify(xr_object_id id);
    void ResetStorage()
    {
        m_locations = NULL;
        m_removed_spots.clear_not_free();
    };
#ifdef DEBUG
    void Dump();
#endif
    void Destroy(CMapLocation*);

    DECLARE_SCRIPT_REGISTER_FUNCTION
};
