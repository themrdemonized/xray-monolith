#pragma once

#include "../state.h"

template <typename _Object>
class CStateGroupEat : public CState<_Object>
{
protected:
    typedef CState<_Object> inherited;
    typedef CState<_Object>* state_ptr;

    const CEntityAlive* corpse;

    u32 m_time_last_eat;
    u32 m_time_in_reach; // when the corpse was last in reach, or picked

public:
    CStateGroupEat(_Object* obj);
    virtual ~CStateGroupEat();

    virtual void reinit();
    virtual void initialize();
    virtual void finalize();
    virtual void critical_finalize();
    virtual void remove_links(CObject* object);

    virtual void reselect_state();
    virtual void setup_substates();
    virtual void check_force_state();
    virtual bool check_completion();
    virtual bool check_start_conditions();

private:
    bool hungry();
    bool corpse_in_reach();
    void pick_corpse();
};

#include "group_state_eat_inline.h"
