#pragma once

#include "../xrRender/ColorMapManager.h"

class CRenderTarget : public IRender_Target
{
public:
    ref_rt rt_secondVP; //--#SM+#-- +SecondVP+
    ref_rt rt_ui_pda;
    ref_shader s_ui_icons[6];                    // SKIN_NONE, SKIN_0 ... SKIN_4
    IDirect3DSurface9* ui_icons_depth = nullptr; // Reused; never clear scene depth for icons.

private:
    BOOL bAvailable;
    u32 rtWidth;
    u32 rtHeight;

    u32 curWidth;
    u32 curHeight;

    ref_rt RT;
    ref_rt RT_color_map;
    ref_rt RT_distort;
    IDirect3DSurface9* ZB;

    //	Can't implement in a single pass of a shader since
    //	should be compiled only for the hardware that supports it.
    ref_shader s_postprocess[2];   //	Igor: 0 - plain, 1 - colormapped
    ref_shader s_postprocess_D[2]; //	Igor: 0 - plain, 1 - colormapped
    ref_geom g_postprocess;

    float im_noise_time;
    u32 im_noise_shift_w;
    u32 im_noise_shift_h;

    float param_blur;
    float param_gray;
    float param_duality_h;
    float param_duality_v;
    float param_noise;
    float param_noise_scale;
    float param_noise_fps;

    //	Color mapping
    float param_color_map_influence;
    float param_color_map_interpolate;
    ColorMapManager color_map_manager;

    u32 param_color_base;
    u32 param_color_gray;
    Fvector param_color_add;

    u32 frame_distort;

public:
    IDirect3DSurface9* pTempZB;

    //	Igor: for async screenshots
    IDirect3DSurface9* pFB; //32bit		(r,g,b,a) is situated in the system memory

private:
    BOOL Create();
    bool NeedColorMapping();
    BOOL NeedPostProcess();
    BOOL Available()
    {
        return bAvailable;
    }

    void calc_tc_noise(Fvector2& p0, Fvector2& p1);
    void calc_tc_duality_ss(Fvector2& r0, Fvector2& r1, Fvector2& l0, Fvector2& l1);

public:
    CRenderTarget();
    ~CRenderTarget();

    void Begin();
    void End();
    BOOL Perform();
    void phase_distortion();
    void phase_combine(BOOL bDistort, BOOL bCMap);

    void DoAsyncScreenshot();

    virtual void set_blur(float f)
    {
        param_blur = f;
    }
    virtual void set_gray(float f)
    {
        param_gray = f;
    }
    virtual void set_duality_h(float f)
    {
        param_duality_h = _abs(f);
    }
    virtual void set_duality_v(float f)
    {
        param_duality_v = _abs(f);
    }
    virtual void set_noise(float f)
    {
        param_noise = f;
    }
    virtual void set_noise_scale(float f)
    {
        param_noise_scale = f;
    }
    virtual void set_noise_fps(float f)
    {
        param_noise_fps = _abs(f) + EPS_S;
    }

    virtual void set_color_base(u32 f)
    {
        param_color_base = f;
    }
    virtual void set_color_gray(u32 f)
    {
        param_color_gray = f;
    }
    virtual void set_color_add(const Fvector& f)
    {
        param_color_add = f;
    }

    virtual void set_cm_imfluence(float f)
    {
        param_color_map_influence = f;
    }
    virtual void set_cm_interpolate(float f)
    {
        param_color_map_interpolate = f;
    }

    virtual void set_cm_textures(const shared_str& tex0, const shared_str& tex1)
    {
        if (!color_map_manager.SetTextures(tex0, tex1))
            param_color_map_influence = 0.f;
    }

    virtual u32 get_width(CBackend& cmd_list)
    {
        return curWidth;
    }
    virtual u32 get_height(CBackend& cmd_list)
    {
        return curHeight;
    }

    u32 get_rtwidth()
    {
        return rtWidth;
    }
    u32 get_rtheight()
    {
        return rtHeight;
    }
};
