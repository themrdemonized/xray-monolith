#pragma once
#include "../xrEngine/LightAnimLibrary.h"
#include "../xrEngine/IGame_Persistent.h"

class CLAItem;

class ScriptGlow
{
private:
    ref_glow m_glow;
    CLAItem* m_light_anim;

    float fRange;
    float fBrightness;
    LPCSTR texture;
    Fcolor color;

public:
    ScriptGlow()
    {
        m_glow = ::Render->glow_create();

        SetRange(10.f);
        SetColor(Fcolor().set(1, 1, 1, 1));
        Enable(true);

        m_light_anim = nullptr;
        texture = nullptr;
        g_pGamePersistent->ScriptGlows.push_back(this);
    }

    virtual ~ScriptGlow()
    {
        auto it = g_pGamePersistent->ScriptGlows.begin();
        auto it_e = g_pGamePersistent->ScriptGlows.end();
        for (; it != it_e; ++it)
        {
            if (*it == this)
            {
                g_pGamePersistent->ScriptGlows.erase(it);
                break;
            }
        }

        m_glow.destroy();
    }
    IC void Enable(bool state)
    {
        m_glow->set_active(state);
    }
    IC const bool IsEnabled() const
    {
        return m_glow->get_active();
    }
    IC const float GetRange() const
    {
        return fRange;
    }
    IC void SetPosition(Fvector pos)
    {
        m_glow->set_position(pos);
    }
    IC void SetPosition(float x, float y, float z)
    {
        m_glow->set_position(Fvector{x, y, z});
    }
    IC void SetDirection(Fvector dir)
    {
        m_glow->set_direction(dir);
    }
    IC void SetDirection(float x, float y, float z)
    {
        m_glow->set_direction(Fvector{x, y, z});
    }
    IC const Fcolor GetColor() const
    {
        return color;
    }
    IC const LPCSTR GetTexture() const
    {
        return texture;
    }
    IC void SetBrightness(float val)
    {
        fBrightness = val;
    }
    IC const float GetBrightness() const
    {
        return fBrightness;
    }
    IC void SetLanim(LPCSTR name)
    {
        m_light_anim = LALib.FindItem(name);
    }
    IC LPCSTR GetLanim() const
    {
        return m_light_anim != nullptr ? *m_light_anim->cName : nullptr;
    }

    IC void SetRange(float range)
    {
        m_glow->set_radius(range);
        fRange = range;
    }

    IC void SetTexture(LPCSTR name)
    {
        m_glow->set_texture(name);
        texture = name;
    }

    IC void SetColor(Fcolor col)
    {
        m_light_anim = nullptr;
        m_glow->set_color(col);
        color = col;
    }

    IC void Update()
    {
        if (m_light_anim)
        {
            int frame;

            u32 clr = m_light_anim->CalculateBGR(Device.fTimeGlobal, frame);

            Fcolor fclr;
            fclr.set((float)color_get_B(clr), (float)color_get_G(clr), (float)color_get_R(clr), 1.f);
            fclr.mul_rgb(fBrightness);
            m_glow->set_color(fclr);
        }
    }
};

class ScriptLight
{
protected:
    ref_light m_light;
    CLAItem* m_light_anim;

    bool bShadow;
    bool bHudMode;
    float fBrightness;
    float fRange = 0.f;
    Fcolor color;
    LPCSTR texture;
    int iType;

    // Volumetric light
    bool bVolEnable;
    float fVolDistance;
    float fVolQuality;
    float fVolIntensity;

public:
    ScriptLight()
    {
        m_light = ::Render->light_create();

        SetType(IRender_Light::POINT);
        SetShadow(false);
        SetRange(10.f);
        SetColor(Fcolor().set(1, 1, 1, 1));
        SetHudMode(false);
        Enable(true);

        SetVolumetric(false);
        SetVolumetricDistance(.5f);
        SetVolumetricIntensity(.5f);
        SetVolumetricQuality(.5f);

        m_light_anim = nullptr;
        fBrightness = 1.f;
        texture = nullptr;

        g_pGamePersistent->ScriptLights.push_back(this);
    }

    virtual ~ScriptLight()
    {
        auto it = g_pGamePersistent->ScriptLights.begin();
        auto it_e = g_pGamePersistent->ScriptLights.end();
        for (; it != it_e; ++it)
        {
            if (*it == this)
            {
                g_pGamePersistent->ScriptLights.erase(it);
                break;
            }
        }

        m_light.destroy();
    }

    IC void SetLanim(LPCSTR name)
    {
        m_light_anim = LALib.FindItem(name);
    }
    IC LPCSTR GetLanim() const
    {
        return m_light_anim != nullptr ? *m_light_anim->cName : nullptr;
    }
    IC void SetPosition(Fvector pos)
    {
        m_light->set_position(pos);
    }
    IC void SetPosition(float x, float y, float z)
    {
        m_light->set_position(Fvector{x, y, z});
    }
    IC Fvector GetPosition()
    {
        return m_light->get_position();
    }
    IC void SetDirection(Fvector dir)
    {
        m_light->set_rotation(dir, Fvector().set(1, 0, 0));
    }
    IC void SetDirection(float x, float y, float z)
    {
        m_light->set_rotation(Fvector{x, y, z}, Fvector().set(1, 0, 0));
    }
    IC void SetDirection(Fvector dir, Fvector right)
    {
        m_light->set_rotation(dir, right);
    }
    IC Fvector GetDirection()
    {
        return m_light->get_rotation();
    }
    IC Fvector GetRight()
    {
        return m_light->get_right();
    }
    IC void SetCone(float angle)
    {
        m_light->set_cone(angle);
    }
    IC float GetCone()
    {
        return m_light->get_cone();
    }
    IC void Enable(bool state)
    {
        m_light->set_active(state);
    }
    IC const bool IsEnabled() const
    {
        return m_light->get_active();
    }
    IC void SetHudMode(bool b)
    {
        m_light->set_hud_mode(b);
    }
    IC const bool GetHudMode() const
    {
        return m_light->get_hud_mode();
    }
    IC void SetOrtho(bool b)
    {
        m_light->set_ortho(b);
    }
    IC const bool GetOrtho() const
    {
        return m_light->get_ortho();
    }
    IC void SetPlayerLight(bool b)
    {
        m_light->set_is_playerlight(b);
    }
    IC const bool GetPlayerLight() const
    {
        return m_light->get_is_playerlight();
    }

    IC void SetBrightness(float br)
    {
        fBrightness = br;
    }
    IC const float GetBrightness() const
    {
        return fBrightness;
    }
    IC const bool GetVolumetric() const
    {
        return bVolEnable;
    }
    IC const float GetVolumetricDistance() const
    {
        return fVolDistance;
    }
    IC const float GetVolumetricIntensity() const
    {
        return fVolIntensity;
    }
    IC const float GetVolumetricQuality() const
    {
        return fVolQuality;
    }
    IC const bool GetShadow() const
    {
        return bShadow;
    }
    IC const float GetRange() const
    {
        return fRange;
    }
    IC const Fcolor GetColor() const
    {
        return color;
    }
    IC const LPCSTR GetTexture() const
    {
        return texture;
    }
    IC const int GetType() const
    {
        return iType;
    }

    IC void SetShadow(bool state)
    {
        m_light->set_shadow(state);
        bShadow = state;
    }

    IC void SetRange(float range)
    {
        if (fsimilar(fRange, range, EPS))
            return;

        // the light ignores a range change smaller than ten percent, so step past that band first
        m_light->set_range(range * 2.f + 1.f);
        m_light->set_range(range);
        fRange = range;
    }

    IC void SetType(int type)
    {
        m_light->set_type((IRender_Light::LT)type);
        iType = type;
    }

    IC void SetTexture(LPCSTR name)
    {
        m_light->set_texture(name);
        texture = name;
    }

    IC void SetVolumetric(bool state)
    {
        m_light->set_volumetric(state);
        bVolEnable = state;

        if (state)
            SetShadow(true);
    }

    IC void SetVolumetricDistance(float val)
    {
        m_light->set_volumetric_distance(val);
        fVolDistance = val;
    }

    IC void SetVolumetricIntensity(float val)
    {
        m_light->set_volumetric_intensity(val);
        fVolIntensity = val;
    }

    IC void SetVolumetricQuality(float val)
    {
        m_light->set_volumetric_quality(val);
        fVolQuality = val;
    }

    IC void SetColor(Fcolor col)
    {
        m_light_anim = nullptr;
        m_light->set_color(col);
        color = col;
    }

    IC void DummyUpdate() {};

    IC void Update()
    {
        if (m_light_anim)
        {
            int frame;

            u32 clr = m_light_anim->CalculateBGR(Device.fTimeGlobal, frame);

            Fcolor fclr;
            fclr.set((float)color_get_B(clr), (float)color_get_G(clr), (float)color_get_R(clr), 1.f);
            fclr.mul_rgb(fBrightness);
            m_light->set_color(fclr);
        }
    }

    DECLARE_SCRIPT_REGISTER_FUNCTION
};

// Modified script light class used for script attachments

class AttachmentScriptLight : public ScriptLight
{
private:
    Fmatrix m_offset;

public:
    AttachmentScriptLight()
    {
        m_offset = Fidentity;
    }

    virtual ~AttachmentScriptLight()
    {
    }

    IC void SetPosition(Fvector pos)
    {
        m_offset.translate_over(pos);
    }
    IC void SetPosition(float x, float y, float z)
    {
        m_offset.translate_over(x, y, z);
    }
    IC Fvector GetPosition()
    {
        return m_offset.c;
    }
    IC void SetDirection(Fvector dir)
    {
        Fvector pos = m_offset.c;
        m_offset.setHPB(dir.x, dir.y, dir.z);
        m_offset.c = pos;
    }
    IC void SetDirection(float x, float y, float z)
    {
        Fvector pos = m_offset.c;
        m_offset.setHPB(x, y, z);
        m_offset.c = pos;
    }
    IC void SetDirection(Fvector dir, Fvector right)
    {
        SetDirection(dir);
    }
    IC Fvector GetDirection()
    {
        Fvector hpb;
        m_offset.getHPB(hpb);
        return hpb;
    }
    IC void SetXFORM(Fmatrix& mat)
    {
        mat.mulB_43(m_offset);
        m_light->set_position(mat.c);
        m_light->set_rotation(mat.k, mat.i);
    }
};
