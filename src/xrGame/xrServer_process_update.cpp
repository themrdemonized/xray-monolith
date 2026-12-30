#include "stdafx.h"
#include "xrServer.h"
#include "xrServer_Objects.h"

int g_Dump_Update_Read = 0;

void xrServer::Process_update(NET_Packet& P, ClientID sender)
{
    xrClientData* CL = ID_to_client(sender);
    R_ASSERT2(CL, "Process_update client not found");

#ifndef MASTER_GOLD
    if (g_Dump_Update_Read)
        Msg("---- UPDATE_Read --- ");
#endif // #ifndef MASTER_GOLD

    R_ASSERT(CL->flags.bLocal);
    // while has information
    while (!P.r_eof())
    {
        // find entity
        xr_object_id ID;
        u8 size;

        P.r_object_id(ID);
        P.r_u8(size);
        u32 _pos = P.r_tell();
        CSE_Abstract* E = ID_to_entity(ID);

        if (E)
        {
            //Msg				("sv_import: %d '%s'",E->ID,E->name_replace());
            E->net_Ready = TRUE;
            E->UPDATE_Read(P);

            if (g_Dump_Update_Read)
                Msg("* %s : %d - %d", E->name(), size, P.r_tell() - _pos);

            if ((P.r_tell() - _pos) != size)
            {
                string16 tmp;
                CLSID2TEXT(E->m_tClassID, tmp);
                Debug.fatal(DEBUG_INFO,
                            "Beer from the creator of '%s'; initiator: 0x%08x, r_tell() = %d, pos = %d, objectID = %d, size = %d",
                            tmp,
                            CL->ID.value(),
                            P.r_tell(),
                            _pos,
                            E->ID,
                            size);
            }
        }
        else
            P.r_advance(size);
    }
#ifndef MASTER_GOLD
    if (g_Dump_Update_Read)
        Msg("-------------------- ");
#endif // #ifndef MASTER_GOLD
}

void xrServer::Process_save(NET_Packet& P, ClientID sender)
{
    xrClientData* CL = ID_to_client(sender);
    R_ASSERT2(CL, "Process_save client not found");
    CL->net_Ready = TRUE;

    R_ASSERT(CL->flags.bLocal);
    // while has information
    while (!P.r_eof())
    {
        // find entity
        xr_object_id ID;
        u16 size;

        P.r_object_id(ID);
        P.r_u16(size);
        s32 _pos_start = P.r_tell();
        CSE_Abstract* E = ID_to_entity(ID);

        if (E)
        {
            E->net_Ready = TRUE;
            // Match the fixed client-save payload format, including fields
            // consumed here after client_data (for example the actor holder).
            NET_Packet::ObjectIDFormatScope save_format(P, false);
            E->load(P);
        }
        else
            P.r_advance(size);
        s32 _pos_end = P.r_tell();
        s32 _size = size;
        if (_size != (_pos_end - _pos_start))
        {
            Msg("! load/save mismatch, object: '%s'", E ? E->name_replace() : "unknown");
            s32 _rollback = _pos_start + _size;
            P.r_seek(_rollback);
        }
    }
}
