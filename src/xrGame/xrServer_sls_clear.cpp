#include "stdafx.h"
#include "game_sv_single.h"
#include "alife_simulator.h"
#include "xrServer_Objects.h"
#include "xrServer.h"
#include "xrmessages.h"
#include "ai_space.h"

void xrServer::Perform_destroy(CSE_Abstract* object, u32 mode)
{
    R_ASSERT(object);
    if (object->ID_Parent != 0xffff)
    {
        // LPCSTR name = object->name();
        // if (name)
        // 	Msg("Attempt to destroy object %s with parent %d", name, object->ID_Parent);
        CSE_Abstract* parent = game->get_entity_from_eid(object->ID_Parent);
        if (parent)
            Perform_reject(object, parent, 2 * NET_Latency);
    }
    R_ASSERT(object->ID_Parent == 0xffff);

#ifdef DEBUG
#ifdef SLOW_VERIFY_ENTITIES
    verify_entities();
#endif
#endif

    while (!object->children.empty())
    {
        CSE_Abstract* child = game->get_entity_from_eid(object->children.back());
        R_ASSERT2(child, make_string("child registered but not found [%d]", object->children.back()));
        //		Msg					("SLS-CLEAR : REJECT  [%s][%s] FROM [%s][%s]",child->name(),child->name_replace(),object->name(),object->name_replace());
        Perform_reject(child, object, 2 * NET_Latency);
#ifdef DEBUG
#ifdef SLOW_VERIFY_ENTITIES
        verify_entities();
#endif
#endif
        Perform_destroy(child, mode);
    }

    //	Msg						("SLS-CLEAR : DESTROY [%s][%s]",object->name(),object->name_replace());
    xr_object_id object_id = object->ID;
    entity_Destroy(object);

#ifdef DEBUG
#ifdef SLOW_VERIFY_ENTITIES
    verify_entities();
#endif
#endif

    NET_Packet P;
    P.w_begin(M_EVENT);
    P.w_u32(Device.dwTimeGlobal - 2 * NET_Latency);
    P.w_u16(GE_DESTROY);
    P.w_object_id(object_id);
    SendBroadcast(BroadcastCID, P, mode);
}

void xrServer::SLS_Clear()
{
#if 0
    Msg									("SLS-CLEAR : %d objects");
    xrS_entities::const_iterator		I = entities.begin();
    xrS_entities::const_iterator		E = entities.end();
    for ( ; I != E; ++I)
        Msg								("entity to destroy : [%d][%s][%s]",(*I).second->ID,(*I).second->name(),(*I).second->name_replace());
#endif

    u32 mode = net_flags(TRUE, TRUE);
    while (!entities.empty())
    {
        bool found = false;
        const auto ids = get_entity_ids_in_spawn_order();
        // Reverse spawn order keeps the actor alive while other roots are removed.
        // Resolve IDs again because Perform_destroy also erases descendants.
        for (auto it = ids.rbegin(); it != ids.rend(); ++it)
        {
            CSE_Abstract* entity = ID_to_entity(*it);
            if (!entity || entity->ID_Parent != 0xffff)
                continue;
            found = true;
            Perform_destroy(entity, mode);
        }
        if (!found) //R_ASSERT(found);
        {
            for (auto I = entities.begin(); I != entities.end(); ++I)
            {
                if (I->second)
                    Msg("! ERROR: can't destroy object [%d][%s] with parent [%d]",
                        I->second->ID, I->second->s_name.size() ? I->second->s_name.c_str() : "unknown",
                        I->second->ID_Parent);
                else
                    Msg("! ERROR: can't destroy entity [%d][?] with parent[?]", I->first);
            }
            Msg("! ERROR: FATAL: can't delete all entities !");
            entities.clear();
        }
    }
}
