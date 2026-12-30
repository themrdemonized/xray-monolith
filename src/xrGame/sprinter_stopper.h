#pragma once

#include "player_state_param.h"
#include "accumulative_states.h"

namespace award_system
{
    class spritnter_stopper : public player_state_param
    {
        typedef player_state_param inherited;

    public:
        spritnter_stopper(game_state_accumulator* owner);

        virtual ~spritnter_stopper() {
        };

        virtual void update() {
        };
        virtual u32 const get_u32_param()
        {
            return 0;
        };
        virtual float const get_float_param();
        virtual void reset_game();
        virtual void OnPlayerKilled(xr_object_id killer_id, xr_object_id target_id, xr_object_id weapon_id,
                                    std::pair<KILL_TYPE, SPECIAL_KILL_TYPE> kill_type);

    protected:
        float m_sprinter_victim_velocity;
    }; //class spritnter_stopper

}
