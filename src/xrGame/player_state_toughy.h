#pragma once

#include "player_state_param.h"
#include "accumulative_states.h"

namespace award_system
{
    class player_state_toughy : public player_state_param
    {
        typedef player_state_param inherited;

    public:
        player_state_toughy(game_state_accumulator* owner);

        virtual ~player_state_toughy() {
        };

        virtual void update() {
        };
        virtual u32 const get_u32_param();
        virtual float const get_float_param()
        {
            return 0.0f;
        };
        virtual void reset_game();

        virtual void OnPlayerKilled(xr_object_id killer_id, xr_object_id target_id, xr_object_id weapon_id,
                                    std::pair<KILL_TYPE, SPECIAL_KILL_TYPE> kill_type);
        virtual void OnPlayerSpawned(game_PlayerState const* ps);

    protected:
        u32 m_kills_count;
    }; //class player_state_toughy

}
