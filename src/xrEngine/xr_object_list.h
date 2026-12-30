#ifndef __XR_OBJECT_LIST_H__
#define __XR_OBJECT_LIST_H__

// refs
class ENGINE_API CObject;
class NET_Packet;

class ENGINE_API CObjectList
{
private:
    // data
    //. xr_map<u32,CObject*> map_NETID;
    CObject* map_NETID[0xffff];
    xr_hash_map<xr_object_id, CObject*> m_extended_net_ids;
    // net_Unregister can precede relcase callbacks and the object's destructor.
    // Keep this separate index until deletion has actually completed.
    xr_hash_map<xr_object_id, CObject*> m_net_id_lifetimes;

private:
    typedef xr_vector<CObject*> Objects;

private:
    Objects force_destroy_queue;
    Objects destroy_queue;
    bool m_destroy_in_event_order = false;
    Objects objects_active;
    Objects objects_sleeping;
    Objects m_crows[2];
    u32 m_owner_thread_id;

public:
    typedef xr_delegate<void(CObject*)> RELCASE_CALLBACK;

    struct SRelcasePair
    {
        int* m_ID;
        RELCASE_CALLBACK m_Callback;

        SRelcasePair(int* id, RELCASE_CALLBACK cb) : m_ID(id), m_Callback(cb)
        {
        }

        bool operator==(RELCASE_CALLBACK cb)
        {
            return m_Callback == cb;
        }
    };

    typedef xr_vector<SRelcasePair> RELCASE_CALLBACK_VEC;
    RELCASE_CALLBACK_VEC m_relcase_callbacks;

    void relcase_register(RELCASE_CALLBACK, int*);
    void relcase_unregister(int*);

    RELCASE_CALLBACK_VEC m_relcase_visual_callbacks;
    void relcase_visual_register(RELCASE_CALLBACK, int*);
    void relcase_visual_unregister(int*);
    void relcase_visual_invoke(CObject* obj);

public:
    // methods
    CObjectList();
    ~CObjectList();

    CObject* FindObjectByName(shared_str name);
    CObject* FindObjectByName(LPCSTR name);
    CObject* FindObjectByCLS_ID(CLASS_ID cls);

    void Load();
    void Unload();

    CObject* Create(LPCSTR name);
    void Destroy(CObject* O);

    void SingleUpdate(CObject* O);
    void Update(bool bForce);
    void SetDestroyInEventOrder(bool enabled);
    void ProcessDestroyQueue();
    void ProcessDestroyQueueImpl(Objects& queue, bool in_event_order = false);
    void ClearProcessDestroyQueueFromDevice();

    void net_Register(CObject* O);
    void net_Unregister(CObject* O);
    bool net_HasLifetime(xr_object_id id) const
    {
        return m_net_id_lifetimes.find(id) != m_net_id_lifetimes.end();
    }
    bool net_IDLifetimesEmpty() const
    {
        return m_net_id_lifetimes.empty();
    }

    u32 net_Export(NET_Packet* P, u32 _start, u32 _count); // return next start
    void net_Import(NET_Packet* P);

    ICF CObject* net_Find(xr_object_id ID) const
    {
        if (ID == u16(-1))
            return (0);

        if (ID < INVALID_OBJECT_ID)
            return map_NETID[ID];
        const auto found = m_extended_net_ids.find(ID);
        return found == m_extended_net_ids.end() ? nullptr : found->second;
    }

    void o_crow(CObject* O);
    void o_remove(Objects& v, CObject* O);
    void o_activate(CObject* O);
    void o_sleep(CObject* O);
    IC u32 o_count()
    {
        return objects_active.size() + objects_sleeping.size();
    };
    IC CObject* o_get_by_iterator(u32 _it)
    {
        if (_it < objects_active.size())
            return objects_active[_it];
        else
            return objects_sleeping[_it - objects_active.size()];
    }

    bool dump_all_objects();

public:
    void register_object_to_destroy(CObject* object_to_destroy);
#ifdef DEBUG
    bool registered_object_to_destroy(const CObject* object_to_destroy) const;
#endif // #ifdef DEBUG

private:
    IC Objects& get_crows()
    {
        if (GetCurrentThreadId() == m_owner_thread_id)
            return (m_crows[0]);

        return (m_crows[1]);
    }

    static void clear_crow_vec(Objects& o);
    static void dump_list(Objects& v, LPCSTR reason);
};

#endif //__XR_OBJECT_LIST_H__
