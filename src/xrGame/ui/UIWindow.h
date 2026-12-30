#pragma once
#include "../xr_level_controller.h"

class UIHint;
class CScriptXmlInit;
class CUIWindow;

class CUIStatic;
class CUICellItem;
class CUIListBoxItem;
class CUIListItem;
class CUIListWnd;
class ITextureOwner;
class CUILightAnimColorConroller;
class CUITreeViewItem;
class CUIScrollView;
class CUIFixedScrollBar;
class CUISelectable;
class CUIListItemServer;

struct _12b
{
    DWORD _[3];
};

extern poolSS<_12b, 128> ui_allocator;

template <class T>
class uialloc
{
public:
    typedef size_t size_type;
    typedef ptrdiff_t difference_type;
    typedef T* pointer;
    typedef const T* const_pointer;
    typedef T& reference;
    typedef const T& const_reference;
    typedef T value_type;

public:
    template <class _Other>
    struct rebind
    {
        typedef uialloc<_Other> other;
    };

public:
    pointer address(reference _Val) const
    {
        return (&_Val);
    }
    const_pointer address(const_reference _Val) const
    {
        return (&_Val);
    }

    uialloc()
    {
    }

    uialloc(const uialloc<T>&)
    {
    }

    template <class _Other>
    uialloc(const uialloc<_Other>&)
    {
    }

    template <class _Other>
    uialloc<T>& operator=(const uialloc<_Other>&)
    {
        return (*this);
    }

    pointer allocate(size_type n, const void* p = 0) const
    {
        VERIFY(1 == n);
        return (pointer)ui_allocator.create();
    };

    char* __charalloc(size_type n)
    {
        VERIFY(1 == n);
        return (char*)ui_allocator.create();
    };

    void deallocate(pointer p, size_type n) const
    {
        VERIFY(1 == n);
        _12b* p_ = (_12b*)p;
        ui_allocator.destroy(p_);
    }

    void deallocate(void* p, size_type n) const
    {
        VERIFY(1 == n);
        _12b* p_ = (_12b*)p;
        ui_allocator.destroy(p_);
    }

    void construct(pointer p, const T& _Val)
    {
        std::_Construct(p, _Val);
    }
    void destroy(pointer p)
    {
        std::_Destroy(p);
    }

    size_type max_size() const
    {
        size_type _Count = (size_type)(-1) / sizeof(T);
        return (0 < _Count ? _Count : 1);
    }
};

template <class _Ty, class _Other>
inline bool operator==(const uialloc<_Ty>&, const uialloc<_Other>&)
{
    return (true);
}

template <class _Ty, class _Other>
inline bool operator!=(const uialloc<_Ty>&, const uialloc<_Other>&)
{
    return (false);
}

//. template<typename T>
//. class	ui_list 		: public std::list<T,uialloc<T> >{ public: u32 size() const {return (u32)__super::size(); } };

#define ui_list xr_vector

#define DEF_UILIST(N, T)  \
    typedef ui_list<T> N; \
    typedef N::iterator N##_it;

//////////////////////////////////////////////////////////////////////////

#include "UIMessages.h"
#include "../../xrServerEntities/script_export_space.h"
#include "uiabstract.h"

class CUIWindow : public CUISimpleWindow
{
public:
    CUIWindow();
    virtual ~CUIWindow();

    virtual CUIWindow* ui_cast_window()
    {
        return this;
    }
    virtual CUIStatic* ui_cast_static()
    {
        return nullptr;
    }
    virtual CUICellItem* ui_cast_cell_item()
    {
        return nullptr;
    }
    virtual CUIListBoxItem* ui_cast_list_box_item()
    {
        return nullptr;
    }
    virtual CUIListItem* ui_cast_list_item()
    {
        return nullptr;
    }
    virtual CUIListWnd* ui_cast_list()
    {
        return nullptr;
    }
    virtual ITextureOwner* ui_cast_texture_owner()
    {
        return nullptr;
    }
    virtual CUILightAnimColorConroller* ui_cast_light_anim_color_controller()
    {
        return nullptr;
    }
    virtual CUITreeViewItem* ui_cast_tree_view_item()
    {
        return nullptr;
    }
    virtual CUIScrollView* ui_cast_scroll_view()
    {
        return nullptr;
    }
    virtual CUIFixedScrollBar* ui_cast_fixed_scroll_bar()
    {
        return nullptr;
    }
    virtual CUISelectable* ui_cast_selectable()
    {
        return nullptr;
    }
    virtual CUIListItemServer* ui_cast_list_item_server()
    {
        return nullptr;
    }

    ////////////////////////////////////
    //работа с дочерними и родительскими окнами
    virtual void AttachChild(CUIWindow* pChild);
    virtual void DetachChild(CUIWindow* pChild);
    virtual bool IsChild(CUIWindow* pChild) const;
    virtual void DetachAll();
    int GetChildNum()
    {
        xrCriticalSectionGuard guard(csUi);
        return m_ChildWndList.size();
    }

    void SetParent(CUIWindow* pNewParent);
    CUIWindow* GetParent() const
    {
        return m_pParentWnd;
    }

    //получить окно самого верхнего уровня
    CUIWindow* GetTop()
    {
        if (m_pParentWnd == NULL)
            return this;
        else
            return m_pParentWnd->GetTop();
    }

    CUIWindow* GetCurrentMouseHandler();
    CUIWindow* GetChildMouseHandler();

    virtual bool OnKeyboardAction(int dik, EUIMessages keyboard_action);
    virtual bool OnKeyboardHold(int dik);

    virtual bool OnMouseAction(float x, float y, EUIMessages mouse_action);
    virtual void OnMouseMove();
    virtual void OnMouseScroll(float iDirection);
    virtual bool OnDbClick();
    virtual bool OnMouseDown(int mouse_btn);
    virtual void OnMouseUp(int mouse_btn);

    virtual void OnFocusReceive();
    virtual void OnFocusLost();

    //Alundaio
    /*
    void			DisableHint			();
    void			EnableHint			();
    void			SetHintDelay		(u32 val);
    u32				GetHintDelay		();
    void			DrawHintWnd			();
    void			RemoveHint			();
    void			SetHintText			(LPCSTR text);
    LPCSTR			GetHintText			();
    void			SetHintWnd			(UIHint* hintWnd) { m_pHint = hintWnd; };
    UIHint*			GetHintWnd			() { return m_pHint; };
    */
    //-Alundaio

    //захватить/освободить мышь окном
    //сообщение посылается дочерним окном родительскому
    // Capture is global, not per-window: one stack of windows that have taken the mouse, topmost
    // wins, and releasing restores the one underneath (a popup keeps its capture across a scrollbar
    // drag inside it). A capturer need not be a child of the receiver, or attached at all --
    // CUIDragItem has no parent.
    void SetCapture(CUIWindow* pChildWindow, bool capture_status);
    static CUIWindow* MouseCapturer();
    bool IsMouseCapturer()
    {
        return MouseCapturer() == this;
    }
    void ReleaseMouseCapture();

    void SetMouseCapture(bool status);
    void FeedCursorDelta(const Fvector2& cursor);
    virtual void OnMouseMoveRelative(float dx, float dy)
    {
    }

    //окошко, которому пересылаются сообщения,
    //если NULL, то шлем на GetParent()
    void SetMessageTarget(CUIWindow* pWindow)
    {
        m_pMessageTarget = pWindow;
    }
    CUIWindow* GetMessageTarget();

    void SetKeyboardCapture(CUIWindow* pChildWindow, bool capture_status);

    //обработка сообщений не предусмотреных стандартными обработчиками
    //ф-ция должна переопределяться
    //pWnd - указатель на окно, которое послало сообщение
    //pData - указатель на дополнительные данные, которые могут понадобиться
    virtual void SendMessage(CUIWindow* pWnd, s16 msg, void* pData = NULL);

    virtual void Enable(bool status)
    {
        m_bIsEnabled = status;
    }
    bool IsEnabled()
    {
        return m_bIsEnabled;
    }

    //убрать/показать окно и его дочерние окна
    virtual void Show(bool status)
    {
        if (m_bHideLock && status)
            return;

        SetVisible(status);
        Enable(status);
    }

    void SetHideLock(bool lock)
    {
        m_bHideLock = lock;
        if (lock)
            Show(false);
    }
    IC bool GetHideLock() const
    {
        return m_bHideLock;
    }

    IC bool IsShown()
    {
        return GetVisible();
    }
    void ShowChildren(bool show);

    //абсолютные координаты
    IC void GetAbsoluteRect(Frect& r);
    IC void GetAbsolutePos(Fvector2& p)
    {
        Frect abs;
        GetAbsoluteRect(abs);
        p.set(abs.x1, abs.y1);
    }

    void SetWndRect_script(Frect rect)
    {
        CUISimpleWindow::SetWndRect(rect);
    }
    void SetWndPos_script(Fvector2 pos)
    {
        CUISimpleWindow::SetWndPos(pos);
    }
    void SetWndSize_script(Fvector2 size)
    {
        CUISimpleWindow::SetWndSize(size);
    }

    //прорисовка окна
    virtual void Draw();
    virtual void Draw(float x, float y);
    //обновление окна передпрорисовкой
    virtual void Update();

    void SetPPMode();
    void ResetPPMode();
    IC bool GetPPMode()
    {
        return m_bPP;
    };
    //для перевода окна и потомков в исходное состояние
    virtual void Reset();
    void ResetAll();

    virtual bool NeedCursor() const
    {
        return true;
    }

    DEF_UILIST(WINDOW_LIST, CUIWindow*);
    WINDOW_LIST& GetChildWndList()
    {
        return m_ChildWndList;
    }

    IC bool IsAutoDelete()
    {
        return m_bAutoDelete;
    }
    IC void SetAutoDelete(bool auto_delete)
    {
        m_bAutoDelete = auto_delete;
    }

    // Name of the window
    const shared_str WindowName() const
    {
        return m_windowName;
    }
    void SetWindowName(LPCSTR wn)
    {
        m_windowName = wn;
    }
    LPCSTR WindowName_script()
    {
        return m_windowName.c_str();
    }
    CUIWindow* FindChild(const LPCSTR name);

    IC bool CursorOverWindow() const
    {
        return m_bCursorOverWindow;
    }
    IC u32 FocusReceiveTime() const
    {
        return m_dwFocusReceiveTime;
    }

    // Optional convex hit polygon (absolute coords, any vertex count): the cursor must also be inside
    // it to hover or receive mouse actions.
    IC void SetHitClip(const Fvector2* pts, u32 count)
    {
        if (count >= 3)
        {
            Fvector2 lo = pts[0];
            Fvector2 hi = pts[0];
            for (u32 i = 1; i < count; ++i)
            {
                lo.x = _min(lo.x, pts[i].x);
                lo.y = _min(lo.y, pts[i].y);
                hi.x = _max(hi.x, pts[i].x);
                hi.y = _max(hi.y, pts[i].y);
            }
            if (hi.x - lo.x >= EPS_L || hi.y - lo.y >= EPS_L)
            {
                m_hit_clip_poly.assign(pts, pts + count);
                return;
            }
        }
        m_hit_clip_poly.clear();
    }
    IC bool HitClipPass(const Fvector2& abs_pos) const
    {
        const u32 n = m_hit_clip_poly.size();
        if (n < 3)
            return true;
        float sign = 0.0f;
        for (u32 i = 0; i < n; ++i)
        {
            const Fvector2& a = m_hit_clip_poly[i];
            const Fvector2& b = m_hit_clip_poly[(i + 1) % n];
            const float cr = (b.x - a.x) * (abs_pos.y - a.y) - (b.y - a.y) * (abs_pos.x - a.x);
            if (cr != 0.0f)
            {
                if (sign == 0.0f)
                    sign = cr;
                else if ((cr < 0.0f) != (sign < 0.0f))
                    return false;
            }
        }
        return true;
    }

    // frame lines and text are not clipped
    void EnableClip(bool enable);
    IC bool IsClipEnabled() const
    {
        return m_bClipEnabled;
    }
    void SetClipRect(Frect rect)
    {
        if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1)
        {
            Msg("!CUIWindow::SetClipRect called with an empty rect [%f,%f,%f,%f]", rect.x1, rect.y1, rect.x2,
                rect.y2);
            return;
        }

        m_clip_rect = rect;
        m_bClipRectSet = true;
    }
    void ResetClipRect()
    {
        m_bClipRectSet = false;
    }
    void GetClipRect(Frect& r)
    {
        if (m_bClipRectSet)
            r = m_clip_rect;
        else
            GetAbsoluteRect(r);
    }
    static bool AnyClipEnabled();

    IC bool GetCustomDraw() const
    {
        return m_bCustomDraw;
    }
    IC void SetCustomDraw(bool b)
    {
        m_bCustomDraw = b;
    }

    xrCriticalSection csUi;

protected:
    IC void SafeRemoveChild(CUIWindow* child)
    {
        xrCriticalSectionGuard guard(csUi);
        WINDOW_LIST_it it = std::find(m_ChildWndList.begin(), m_ChildWndList.end(), child);
        if (it != m_ChildWndList.end())
            m_ChildWndList.erase(it);
    };

    shared_str m_windowName;
    //список дочерних окон
    WINDOW_LIST m_ChildWndList;

    WINDOW_LIST m_ChildWndToDelete;
    void CollectGarbage();

    //указатель на родительское окно
    CUIWindow* m_pParentWnd;

    //дочернее окно которое, захватило ввод клавиатуры
    CUIWindow* m_pKeyboardCapturer;
    // Drops keyboard capture held through 'child' here and in every ancestor routing to us.
    void ReleaseKeyboardCaptureFrom(CUIWindow* child);

    //кому шлем сообщения
    CUIWindow* m_pMessageTarget;

    // Последняя позиция мышки
    Fvector2 cursor_pos;

    //время прошлого клика мышки
    //для определения DoubleClick
    u32 m_dwLastClickTime;
    u32 m_dwFocusReceiveTime;

    //флаг автоматического удаления во время вызова деструктора
    bool m_bAutoDelete;

    bool m_bPP;
    bool m_bIsEnabled;

    // Если курсор над окном
    bool m_bCursorOverWindow;
    bool m_bCustomDraw;
    bool m_bHideLock;
    bool m_bClipEnabled;
    bool m_bClipRectSet;
    bool m_bCursorDelta;

    Frect m_clip_rect;
    Fvector2 m_capture_cursor;

    xr_vector<Fvector2> m_hit_clip_poly;

#ifdef DEBUG
    int m_dbg_id;
#endif

public:
    DECLARE_SCRIPT_REGISTER_FUNCTION
};

bool fit_in_rect(CUIWindow* w, Frect const& vis_rect, float border = 0.0f, float dx16pos = 0.0f);
bool fit_in_rect2(CUIWindow* w, Frect const& vis_rect, float border = 0.0f, float dx16pos = 0.0f);
