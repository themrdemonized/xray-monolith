#pragma once
#include "../BaseMonster/base_monster.h"
#include "../../../../xrServerEntities/script_export_space.h"

class CSnork : public CBaseMonster
{
    typedef CBaseMonster inherited;

    SVelocityParam m_fsVelocityJumpPrepare;
    SVelocityParam m_fsVelocityJumpGround;

public:
    CSnork();
    virtual ~CSnork();

    virtual void Load(LPCSTR section);
    virtual void reinit();
    virtual void UpdateCL();
    virtual void CheckSpecParams(u32 spec_params);
    virtual void jump(const Fvector& position, float factor);
    virtual bool ability_jump_over_physics()
    {
        return true;
    }
    virtual bool ability_distant_feel()
    {
        return true;
    }
    virtual void HitEntityInJump(const CEntity* pEntity);

    bool find_geometry(Fvector& dir);
    float trace(const Fvector& dir);

    bool trace_geometry(const Fvector& d, float& range);

    virtual bool check_start_conditions(ControlCom::EControlType type);
    virtual void on_activate_control(ControlCom::EControlType);
    virtual char* get_monster_class_name()
    {
        return "snork";
    }

    virtual bool run_home_point_when_enemy_inaccessible() const
    {
        return false;
    }

private:
#ifdef _DEBUG
    virtual void debug_on_key(int key);
#endif

public:
    u32 m_target_node;
    bool start_threaten;
    bool m_script_roar_enabled = false; // script-armed roar, consumed by the roar it allows; false = vanilla (GSC hardwires the roar off)
    void set_script_roar_enabled(bool v)
    {
        m_script_roar_enabled = v;
    }
    bool get_script_roar_enabled() const
    {
        return m_script_roar_enabled;
    }

    DECLARE_SCRIPT_REGISTER_FUNCTION
};
