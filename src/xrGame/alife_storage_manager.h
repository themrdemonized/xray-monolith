////////////////////////////////////////////////////////////////////////////
//	Module 		: alife_storage_manager.h
//	Created 	: 25.12.2002
//  Modified 	: 12.05.2004
//	Author		: Dmitriy Iassenev
//	Description : ALife Simulator storage manager
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "alife_simulator_base.h"

class NET_Packet;

class CALifeStorageManager : public virtual CALifeSimulatorBase
{
    friend class CALifeUpdatePredicate;

protected:
    typedef CALifeSimulatorBase inherited;

protected:
    string_path m_save_name;
    LPCSTR m_section;
    bool m_last_save_ok;

private:
    void prepare_objects_for_save();
    void load(void* buffer, const u32& buffer_size, LPCSTR file_name);

public:
    IC CALifeStorageManager(xrServer* server, LPCSTR section);
    virtual ~CALifeStorageManager();
    bool load(LPCSTR save_name = 0);
    void save(LPCSTR save_name = 0, bool update_name = true);
    void save(NET_Packet& net_packet);
    // Logs the reason when the files of this save cannot be written
    bool can_save(LPCSTR save_name) const;
    IC bool last_save_ok() const
    {
        return m_last_save_ok;
    }
    IC void reset_last_save_ok()
    {
        m_last_save_ok = false;
    }
};

#include "alife_storage_manager_inline.h"
