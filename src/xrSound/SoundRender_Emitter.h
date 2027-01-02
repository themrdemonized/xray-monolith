#ifndef SoundRender_EmitterH
#define SoundRender_EmitterH
#pragma once

#include "soundrender.h"
#include "SoundRender_Core.h"
#include "soundrender_environment.h"

class CSoundRender_Emitter : public CSound_emitter
{
    float starting_delay;

public:
    enum State
    {
        stStopped = 0,

        stStartingDelayed,
        stStartingLoopedDelayed,

        stStarting,
        stStartingLooped,

        stPlaying,
        stPlayingLooped,

        stSimulating,
        stSimulatingLooped,

        stFORCEDWORD = u32(-1)
    };

private:
    bool need_preplay_update;

public:
#ifdef DEBUG
    u32 dbg_ID;
#endif

    CSoundRender_Target* target;
    IC CSoundRender_Source* source()
    {
        return (CSoundRender_Source*)owner_data->handle;
    };
    ref_sound_data_ptr owner_data;

    u32 get_bytes_total() const;
    float get_length_sec() const;

    float priority_scale;
    float smooth_volume;
    float occluder_volume; // USER
    float fade_volume;
    Fvector occluder[3];

    State m_current_state;
    u32 m_stream_cursor;
    u32 m_cur_handle_cursor;
    CSound_params p_source;

    int iPaused;
    BOOL bMoved;
    BOOL b2D;
    bool bIntro;
    BOOL bStopping;
    BOOL bRewind;
    // time of "Start". A double: a new speed moves it, and a float would round it to the step of the timer
    // (milliseconds after hours of play), which the position then has times the speed
    double fTimeStarted;
    float fTimeToStop; // time to "Stop"
    float fTimeToPropagade;
    // the speed, time factor included, that the position in the sound is counted with: (now - fTimeStarted) * fPositionSpeed
    float fPositionSpeed;

    u32 marker;
    void i_stop();

    void set_cursor(u32 p);
    u32 get_cursor(bool b_absolute) const;
    void move_cursor(int offset);

public:
    void Event_Propagade();
    void Event_ReleaseOwner();
    BOOL isPlaying(void)
    {
        return m_current_state != stStopped;
    }

    virtual BOOL is_2D()
    {
        return b2D;
    }
    virtual void switch_to_2D();
    virtual void switch_to_Intro() override;
    virtual void switch_to_3D();
    virtual void set_position(const Fvector& pos);

    // the speed that the target plays with, without the time factor
    float get_play_speed() const
    {
        float speed = p_source.freq;
        clamp(speed, EPS_L, 2.f);
        return speed;
    }

    // the time since the "Start". The difference is narrowed to a float, never fTimeStarted itself
    float get_time_since_start(float fTime) const
    {
        return float(fTime - fTimeStarted);
    }

    // Counts the position with the speed that the sound has now, from a new frequency or a new time factor.
    // The start is moved, so that the position stays the same, and the end time follows
    void apply_play_speed(float fTime)
    {
        const float speed = get_play_speed() * psSpeedOfSound;
        // rewind() takes the start from the running timer, which is later than fTime until the next update (longer while
        // paused). Nothing has been played then, and the start stays: moving it would multiply that gap by the speeds
        if (speed != fPositionSpeed && fTime > fTimeStarted)
            fTimeStarted = fTime - (fTime - fTimeStarted) * fPositionSpeed / speed;
        fPositionSpeed = speed;

        // A looped sound has no end: keep the 0xffffffff that the FSM set. A deadline that comes out as exactly 0 would
        // look like "not started" to set_frequency(), and the next change of speed would not move fTimeStarted
        if (m_current_state != stPlayingLooped && m_current_state != stSimulatingLooped)
            fTimeToStop = fTime + ((get_length_sec() - get_time_since_start(fTime) * speed) / speed);
    }

    virtual void set_frequency(float scale)
    {
        VERIFY(_valid(scale));
        p_source.freq = scale;

        // demonized: if the sound is short, apply pitch variation, so that stuff like music and most of speech won't be randomized
        if (get_length_sec() < 10)
            p_source.freq *= (1.f + p_source.pitch_variation);

        if (fTimeToStop != 0.f)
            apply_play_speed(SoundRender->fTimer_Value);
    }

    virtual void set_range(float min, float max)
    {
        VERIFY(_valid(min) && _valid(max));
        p_source.min_distance = min;
        p_source.max_distance = max;
    }

    virtual void set_volume(float vol)
    {
        if (!_valid(vol))
            vol = 0.0f;
        p_source.volume = vol;
    }

    virtual void set_priority(float p)
    {
        priority_scale = p;
    }
    virtual const CSound_params* get_params()
    {
        return &p_source;
    }

    void fill_block(void* ptr, u32 size);
    void fill_data(u8* ptr, u32 offset, u32 size);

    float priority();
    void start(ref_sound* _owner, BOOL _loop, float delay);
    void cancel(); // manager forces out of rendering
    void update(float dt);
    BOOL update_culling(float dt);
    void update_environment(float dt);
    void rewind();
    virtual void stop(BOOL bDeffered);
    void pause(BOOL bVal, int id);

    virtual u32 play_time();

    CSoundRender_Emitter();
    ~CSoundRender_Emitter();
};
#endif
