#pragma once
#include "UIButton.h"
#include "UI_IB_Static.h"

class CUI3tButton : public CUIButton
{
    typedef CUIButton inherited;
    friend class CUIXmlInit;
    //.	using CUIButton::SetTextColor;
public:
    CUI3tButton();
    virtual ~CUI3tButton();
    // appearance

    virtual void InitButton(Fvector2 pos, Fvector2 size);
    virtual void InitTexture(LPCSTR tex_name);
    virtual void InitTexture(LPCSTR tex_enabled, LPCSTR tex_disabled, LPCSTR tex_touched, LPCSTR tex_highlighted);

    //.			void 	SetTextColor				(u32 color);
    virtual void SetTextureOffset(float x, float y);
    virtual void SetWidth(float width);
    virtual void SetHeight(float height);
    void InitSoundH(LPCSTR sound_file);
    void InitSoundT(LPCSTR sound_file);

    virtual void OnClick();
    virtual void OnFocusReceive();
    virtual void OnFocusLost();

    virtual void DrawTexture();
    virtual void Update();
    virtual void Draw();

    virtual bool OnMouseDown(int mouse_btn);

    void SetStateTextColor(u32 color, IBState state)
    {
        m_dwTextColor[state] = color;
        m_bUseTextColor[state] = true;
    }

    IBState CurrentIBState() const
    {
        if (!m_bIsEnabled)
            return S_Disabled;
        if (BUTTON_PUSHED == GetButtonState())
            return S_Touched;
        if (m_bCursorOverWindow)
            return S_Highlighted;
        return S_Enabled;
    }

    u32 StateTextColor(IBState state) const
    {
        return (state != S_Enabled && m_bUseTextColor[state]) ? m_dwTextColor[state] : m_dwTextColor[S_Enabled];
    }

    u32 m_dwTextColor[4];
    bool m_bUseTextColor[4]; // note: 0 index will be ignored

    virtual CUIWindow* ui_cast_window()
    {
        return this;
    }

    enum EFrameMode
    {
        Framemode_None,
        Framemode_Line,
        Framemode_Window
    };
    EFrameMode m_frameline_mode;
    bool vertical;
    CUI_IB_Static* m_background;
    CUI_IB_FrameLineWnd* m_back_frameline;
    CUI_IB_FrameWindow* m_back_framewindow;

private:
    void PlaySoundH();
    void PlaySoundT();

    ref_sound m_sound_h;
    ref_sound m_sound_t;
}; // class CUI3tButton
