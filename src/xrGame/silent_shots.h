#pragma once

#include "player_state_param.h"
#include "accumulative_states.h"

namespace award_system
{
    class silent_shots : public player_state_param
    {
        typedef player_state_param inherited;

    public:
        silent_shots(game_state_accumulator* owner);

        virtual ~silent_shots() {
        };

        virtual void update() {
        };
        virtual u32 const get_u32_param()
        {
            return m_thunder_count;
        };
        virtual float const get_float_param()
        {
            return 0.0f;
        };
        virtual void reset_game();

        virtual void OnWeapon_Fire(xr_object_id sender, xr_object_id sender_weapon_id);

    protected:
        u32 m_thunder_count;
        xr_object_id m_last_shoot_weapon;
    }; //class silent_shots

}
