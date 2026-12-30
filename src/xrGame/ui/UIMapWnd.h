#pragma once

#include "UIWindow.h"
#include "UIWndCallback.h"

class CUICustomMap;
class CUIGlobalMap;
class CUIFrameWindow;
class CUIFixedScrollBar;
class CUIFrameLineWnd;
class CMapActionPlanner;
class CUITabControl;
class CUIStatic;
class CUI3tButton;
class CUILevelMap;
class CUIMapLocationHint;
class CMapLocation;
class CMapSpot;
class CGameTask;
class CUIXml;
class UIHint;
class CUIPropertiesBox;
class CUIListBoxItem;

DEFINE_MAP(shared_str, CUICustomMap*, GameMaps, GameMapsPairIt);

class CUIMapWnd : public CUIWindow, public CUIWndCallback
{
    typedef CUIWindow inherited;

private:
    bool m_view_actor;
    Fvector2 m_prev_actor_pos;

private:
    float m_map_move_step;

    float m_currentZoom;
    CUIGlobalMap* m_GlobalMap;
    GameMaps m_GameMaps;

    CUIFrameWindow* m_UIMainFrame;
    bool m_scroll_mode;
    CUIFixedScrollBar* m_UIMainScrollV;
    CUIFixedScrollBar* m_UIMainScrollH;
    CUIWindow* m_UILevelFrame;
    CMapActionPlanner* m_ActionPlanner;
    //	CUIFrameLineWnd*			UIMainMapHeader;
    CUIMapLocationHint* m_map_location_hint;

#ifdef DEBUG
    //	CUIStatic*					m_dbg_text_hint;
    //	CUIStatic*					m_dbg_info;
#endif // DEBUG

    enum EBtnPos
    {
        btn_legend = 0,
        btn_up = 1,
        btn_zoom_more = 2,
        btn_left = 3,
        btn_actor = 4,
        btn_right = 5,
        btn_zoom_less = 6,
        btn_down = 7,
        btn_zoom_reset = 8,
        max_btn_nav = 9
    };

    CUI3tButton* m_btn_nav[max_btn_nav];
    CUIStatic* m_btn_nav_parent;
    u32 m_nav_timing;

    void UpdateNav();

    void xr_stdcall OnBtnLegend_Push(CUIWindow*, void*);
    void xr_stdcall OnBtnUp_Push(CUIWindow*, void*);
    void xr_stdcall OnBtnZoomMore_Push(CUIWindow*, void*);

    void xr_stdcall OnBtnLeft_Push(CUIWindow*, void*);
    void xr_stdcall OnBtnActor_Push(CUIWindow*, void*);
    void xr_stdcall OnBtnRight_Push(CUIWindow*, void*);

    void xr_stdcall OnBtnZoomLess_Push(CUIWindow*, void*);
    void xr_stdcall OnBtnDown_Push(CUIWindow*, void*);
    void xr_stdcall OnBtnZoomReset_Push(CUIWindow*, void*);

private:
    void xr_stdcall OnScrollV(CUIWindow*, void*);
    void xr_stdcall OnScrollH(CUIWindow*, void*);

    void OnToolNextMapClicked(CUIWindow*, void*);
    void OnToolPrevMapClicked(CUIWindow*, void*);

    void ResetActionPlanner();

public:
    void ViewGlobalMap();
    void ViewActor();
    void ViewZoomIn();
    void ViewZoomOut();

    void MoveScrollV(float dy);
    void MoveScrollH(float dx);
    void ActivatePropertiesBox(CUIWindow* w);
    void ActivatePropertiesBox(const xr_vector<CMapSpot*>& spots);

private:
    void GatherSpotsUnderCursor(CMapSpot* clicked, xr_vector<CMapSpot*>& out);
    void AddSpotProperties(CUIPropertiesBox* box, xr_object_id id, const shared_str& level, LPCSTR hint);
    xr_object_id AddRightClickMapProperties(CMapSpot* top, shared_str& out_level);

    struct SPropertyOwner
    {
        CUIListBoxItem* item;
        xr_object_id id;
        shared_str level;
        shared_str hint;
    };
    xr_vector<SPropertyOwner> m_property_owners;
    void TagSubmenuOwners(CUIPropertiesBox* box, CUIListBoxItem* owner_item, xr_object_id id, const shared_str& level, const shared_str& hint);

    // DIRTY HACK
    // Never shown; absorbs the items mods re-add when the add-properties callback is
    // replayed at click time to rebuild their per-spot dispatch state (see SendMessage).
    CUIPropertiesBox* m_UIScratchBox;

    virtual CUIWindow* ui_cast_window()
    {
        return this;
    }

public:
    CUICustomMap* m_tgtMap;
    Fvector2 m_tgtCenter;
    UIHint* hint_wnd;

protected:
    void init_xml_nav(CUIXml& xml);
    void ShowHint();
    void Activated();
    CUIPropertiesBox* m_UIPropertiesBox;

public:
    CUIMapWnd();
    virtual ~CUIMapWnd();

    virtual void Init(LPCSTR xml_name, LPCSTR start_from);
    virtual void Show(bool status);
    virtual void Draw();
    virtual void Reset();
    virtual void Update();
    void DrawHint();

    void MoveMap(Fvector2 const& pos_delta);
    float GetZoom()
    {
        return m_currentZoom;
    }
    void SetZoom(float value);

    // demonized: zoom towards mouse cursor
    bool UpdateZoom(bool b_zoom_in, bool b_scroll_wheel = false);
    void ShowHintStr(CUIWindow* parent, LPCSTR text);
    void ShowHintSpot(CMapSpot* spot);
    void ShowHintTask(CGameTask* task, CUIWindow* owner);

    void SpotSelected(CUIWindow* spot);

    void HideHint(CUIWindow* parent);
    void HideCurHint();
    void Hint(const shared_str& text);
    virtual bool OnMouseAction(float x, float y, EUIMessages mouse_action);
    virtual bool OnKeyboardAction(int dik, EUIMessages keyboard_action);
    virtual bool OnKeyboardHold(int dik);

    virtual void SendMessage(CUIWindow* pWnd, s16 msg, void* pData = NULL);

    Fvector2 GetGlobalMapCoordsForMouse();

    void SetTargetMap(CUICustomMap* m, bool bZoomIn = false);
    void SetTargetMap(CUICustomMap* m, const Fvector2& pos, bool bZoomIn = false);
    void SetTargetMap(const shared_str& name, const Fvector2& pos, bool bZoomIn = false);
    void SetTargetMap(const shared_str& name, bool bZoomIn = false);

    void MapLocationRelcase(CMapLocation* ml);

    Frect ActiveMapRect()
    {
        Frect r;
        m_UILevelFrame->GetAbsoluteRect(r);
        return r;
    };
    void AddMapToRender(CUICustomMap*);
    void RemoveMapToRender(CUICustomMap*);
    CUIGlobalMap* GlobalMap()
    {
        return m_GlobalMap;
    };
    const GameMaps& GameMaps()
    {
        return m_GameMaps;
    };
    CUICustomMap* GetMapByIdx(u16 idx);
    u16 GetIdxByName(const shared_str& map_name);
    void UpdateScroll();
    shared_str cName() const
    {
        return "ui_map_wnd";
    };
};
