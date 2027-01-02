#pragma once

#include "xrMessages.h"

// Offsets remain valid when another event grows the batch.
struct NET_Event
{
    u16 ID = 0;
    u16 type = 0;
    u16 destination = 0;
    size_t offset = 0;
    u32 size = 0;
};

class NET_Queue_Event
{
public:
    xr_vector<NET_Event> queue;
    std::vector<u8> bytes;

    void insert(NET_Packet& P)
    {
        NET_Event e;
        P.r_begin(e.ID);
        switch (e.ID)
        {
        case M_SPAWN:
            P.read_start(); // cl_Process_Spawn expects the message ID in the packet.
            break;
        case M_EVENT:
            P.r_u32(); // The queue is dispatched in arrival order, independent of timestamp.
            P.r_u16(e.type);
            P.r_u16(e.destination);
            break;
        case M_MOVE_PLAYERS:
        case M_STATISTIC_UPDATE:
        case M_FILE_TRANSFER:
        case M_GAMEMESSAGE:
            break;
        default:
            VERIFY(0);
            break;
        }

        e.offset = bytes.size();
        e.size = P.r_elapsed();
        if (e.size)
        {
            bytes.resize(e.offset + e.size);
            P.r(bytes.data() + e.offset, e.size);
        }
        queue.push_back(e);
    }

    void swap(NET_Queue_Event& other)
    {
        queue.swap(other.queue);
        bytes.swap(other.bytes);
    }

    void clear()
    {
        queue.clear_not_free();
        bytes.clear();
    }
};
