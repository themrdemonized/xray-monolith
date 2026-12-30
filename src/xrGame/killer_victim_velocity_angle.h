#pragma once

#include "player_state_param.h"
#include "accumulative_states.h"

namespace award_system
{
    class killer_victim_angle : public player_state_param
    {
        typedef player_state_param inherited;

    public:
        killer_victim_angle(game_state_accumulator* owner);

        virtual ~killer_victim_angle() {
        };

        virtual void update() {
        };
        virtual u32 const get_u32_param();
        virtual float const get_float_param()
        {
            return m_killer_victim_angle_cos;
        };
        virtual void reset_game();
        virtual void OnPlayerKilled(xr_object_id killer_id, xr_object_id target_id, xr_object_id weapon_id,
                                    std::pair<KILL_TYPE, SPECIAL_KILL_TYPE> kill_type);

    protected:
        float m_killer_victim_angle_cos;
    }; //class killer_victim_angle

}
