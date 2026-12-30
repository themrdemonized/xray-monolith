#pragma once

#include "UILanimController.h"
#include "../uistaticitem.h"
#include "../../xrServerEntities/script_export_space.h"
#include "uilines.h"

class CUIFrameWindow;
class CLAItem;
class CUIXml;

struct lanim_cont
{
    CLAItem* m_lanim;
    float m_lanim_start_time;
    float m_lanim_delay_time;
    Flags8 m_lanimFlags;
    void set_defaults();
};

struct lanim_cont_xf : public lanim_cont
{
    Fvector2 m_origSize;
    void set_defaults();
};

class CUIStatic : public CUIWindow, public ITextureOwner, public CUILightAnimColorConrollerImpl
{
    friend class CUIXmlInit;

private:
    typedef CUIWindow inherited;
    lanim_cont_xf m_lanim_xform;
    void EnableHeading_int(bool b)
    {
        m_bHeading = b;
    }

public:
    CUIStatic();
    virtual ~CUIStatic();

    virtual void Draw();
    virtual void Update();
    virtual void OnFocusLost();

    virtual void CreateShader(LPCSTR tex, LPCSTR sh = "hud\\default");
    ui_shader& GetShader()
    {
        return m_UIStaticItem.GetShader();
    };

    virtual void SetTextureColor(u32 color)
    {
        m_UIStaticItem.SetTextureColor(color);
    }
    virtual u32 GetTextureColor() const
    {
        return m_UIStaticItem.GetTextureColor();
    }
    virtual void SetTextureRect(const Frect& r)
    {
        m_UIStaticItem.SetTextureRect(r);
    }
    virtual const Frect& GetTextureRect() const
    {
        return m_UIStaticItem.GetTextureRect();
    }

    virtual void InitTexture(LPCSTR tex_name);
    virtual void InitTextureEx(LPCSTR tex_name, LPCSTR sh_name = "hud\\default");
    CUIStaticItem* GetStaticItem()
    {
        return &m_UIStaticItem;
    }
    void SetTextureRect_script(Frect* pr)
    {
        m_UIStaticItem.SetTextureRect(*pr);
    }
    const Frect* GetTextureRect_script()
    {
        return &m_UIStaticItem.GetTextureRect();
    }

    void SetHeadingPivot(const Fvector2& p, const Fvector2& offset, bool fixedLT)
    {
        m_UIStaticItem.SetHeadingPivot(p, offset, fixedLT);
    }

    void SetOnlyHeadingPivot(const Fvector2& p)
    {
        m_UIStaticItem.vHeadingPivot = p;
    }

    void SetOnlyHeadingOffset(const Fvector2& offset)
    {
        m_UIStaticItem.vHeadingOffset = offset;
    }

    Fvector2 GetOnlyHeadingPivot() const
    {
        return m_UIStaticItem.vHeadingPivot;
    }
    Fvector2 GetOnlyHeadingOffset() const
    {
        return m_UIStaticItem.vHeadingOffset;
    }

    void ResetHeadingPivot()
    {
        m_UIStaticItem.ResetHeadingPivot();
    }

    float SetLineTo(float x1, float y1, float x2, float y2, float thickness);

    virtual void SetTextureOffset(float x, float y)
    {
        m_TextureOffset.set(x, y);
    }
    Fvector2 GetTextureOffeset() const
    {
        return m_TextureOffset;
    }
    void TextureOn()
    {
        m_bTextureEnable = true;
    }
    void TextureOff()
    {
        m_bTextureEnable = false;
    }

    // own
    void SetXformLightAnim(LPCSTR lanim, bool bCyclic);
    void ResetXformAnimation();

    virtual void DrawTexture();
    virtual void DrawText();

    void AdjustHeightToText();
    void AdjustWidthToText();

    void SetShader(const ui_shader& sh);
    CUIStaticItem& GetUIStaticItem()
    {
        return m_UIStaticItem;
    }

    enum ETextureMode
    {
        tmNative = 0,
        tmStretch,
        tmCover
    };

    void SetTextureMode(ETextureMode m)
    {
        m_eTextureMode = m;
        m_UIStaticItem.SetTextureFit(m == tmCover ? CUIStaticItem::tfCover : CUIStaticItem::tfFill);
    }
    ETextureMode GetTextureMode() const
    {
        return m_eTextureMode;
    }

    void SetStretchTexture(bool b)
    {
        if (b)
            SetTextureMode(tmStretch);
        else if (m_eTextureMode == tmStretch)
            SetTextureMode(tmNative);
    }
    bool GetStretchTexture()
    {
        return m_eTextureMode == tmStretch;
    }

    void SetCoverTexture(bool b)
    {
        if (b)
            SetTextureMode(tmCover);
        else if (m_eTextureMode == tmCover)
            SetTextureMode(tmNative);
    }
    bool GetCoverTexture()
    {
        return m_eTextureMode == tmCover;
    }

    void SetHeading(float f)
    {
        m_fHeading = f;
    };
    float GetHeading()
    {
        return m_fHeading;
    }
    bool Heading()
    {
        return m_bHeading;
    }
    void EnableHeading(bool b)
    {
        m_bHeading = b;
    }

    void SetConstHeading(bool b)
    {
        m_bConstHeading = b;
    };
    bool GetConstHeading()
    {
        return m_bConstHeading;
    }

    virtual void ColorAnimationSetTextureColor(u32 color, bool only_alpha);
    virtual void ColorAnimationSetTextColor(u32 color, bool only_alpha);

    virtual CUIWindow* ui_cast_window()
    {
        return this;
    }
    virtual CUIStatic* ui_cast_static()
    {
        return this;
    }
    virtual ITextureOwner* ui_cast_texture_owner()
    {
        return this;
    }
    virtual CUILightAnimColorConroller* ui_cast_light_anim_color_controller()
    {
        return this;
    }
    void SetNoShaderCache(bool v)
    {
        m_UIStaticItem.SetNoShaderCache(v);
    }

protected:
    CUILines* m_pTextControl;

    ETextureMode m_eTextureMode;
    bool m_bTextureEnable;
    CUIStaticItem m_UIStaticItem;

    bool m_bHeading;
    bool m_bConstHeading;
    float m_fHeading;

    Fvector2 m_TextureOffset;

public:
    xr_string m_TextureName;
    CUILines* TextItemControl();
    shared_str m_stat_hint_text;

    DECLARE_SCRIPT_REGISTER_FUNCTION
};

class CUITextWnd : public CUIWindow, public CUILightAnimColorConrollerImpl
{
    typedef CUIWindow inherited;
    CUILines m_lines;

public:
    CUITextWnd();

    virtual ~CUITextWnd() {
    };
    virtual void Draw();
    virtual void Update();

    void AdjustHeightToText();
    void AdjustWidthToText();

    void SetText(LPCSTR txt)
    {
        TextItemControl().SetText(txt);
    }
    void SetTextST(LPCSTR txt)
    {
        TextItemControl().SetTextST(txt);
    }
    LPCSTR GetText()
    {
        return TextItemControl().GetText();
    }
    void SetFont(CGameFont* F)
    {
        TextItemControl().SetFont(F);
    }
    CGameFont* GetFont()
    {
        return TextItemControl().GetFont();
    }
    void SetTextColor(u32 color)
    {
        TextItemControl().SetTextColor(color);
    }
    u32 GetTextColor()
    {
        return TextItemControl().GetTextColor();
    }
    void SetTextComplexMode(bool mode = true)
    {
        TextItemControl().SetTextComplexMode(mode);
    }
    void SetTextAlignment(ETextAlignment al)
    {
        TextItemControl().SetTextAlignment(al);
    }
    void SetVTextAlignment(EVTextAlignment al)
    {
        TextItemControl().SetVTextAlignment(al);
    }
    void SetEllipsis(bool mode)
    {
        TextItemControl().SetEllipsis(mode);
    }
    void SetCutWordsMode(bool mode)
    {
        TextItemControl().SetCutWordsMode(mode);
    }

    void SetTextOffset(float x, float y)
    {
        TextItemControl().m_TextOffset.x = x;
        TextItemControl().m_TextOffset.y = y;
    }

    virtual void ColorAnimationSetTextColor(u32 color, bool only_alpha);

    // antglobes
    float GetTextWidth(bool per_line = false)
    {
        return TextItemControl().GetTextWidth(per_line);
    }
    float GetTextHeight(bool per_line = false)
    {
        return TextItemControl().GetTextHeight(per_line);
    }
    Fvector2 GetTextSize(bool per_line_width = false, bool per_line_height = false)
    {
        return TextItemControl().GetTextSize(per_line_width, per_line_height);
    };

    virtual CUIWindow* ui_cast_window()
    {
        return this;
    }
    virtual CUILightAnimColorConroller* ui_cast_light_anim_color_controller()
    {
        return this;
    }

    CUILines& TextItemControl()
    {
        return m_lines;
    }
};
