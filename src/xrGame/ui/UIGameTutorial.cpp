#include "pch_script.h"
#include "UIGameTutorial.h"
#include "UIWindow.h"
#include "UIStatic.h"
#include "UIXmlInit.h"
#include "object_broker.h"
#include "../../xrEngine/xr_input.h"
#include "../xr_level_controller.h"
#include "../../xrServerEntities/script_engine.h"
#include "../ai_space.h"
#include "../../xrEngine/xr_ioconsole.h"
#include "../UIGameCustom.h"
#include "UIActorMenu.h"
#include "UIPdaWnd.h"

extern ENGINE_API BOOL bShowPauseString;

void CallFunction(shared_str const& func)
{
    ::luabind::functor<void> functor_to_call;
    bool functor_exists = ai().script_engine().functor(func.c_str(), functor_to_call);
    THROW3(functor_exists, "Cannot find script function described in tutorial item ", func.c_str());
    if (functor_to_call.is_valid())
        functor_to_call();
}

void CallFunctions(xr_vector<shared_str>& v)
{
    xr_vector<shared_str>::const_iterator it = v.begin();
    for (; it != v.end(); ++it)
        CallFunction(*it);
}

void CUISequenceItem::Load(CUIXml* xml, int idx)
{
    XML_NODE* _stored_root = xml->GetLocalRoot();
    xml->SetLocalRoot(xml->NavigateToNode("item", idx));
    int disabled_cnt = xml->GetNodesNum(xml->GetLocalRoot(), "disabled_key");

    for (int i = 0; i < disabled_cnt; ++i)
    {
        LPCSTR str = xml->Read("disabled_key", i, NULL);
        m_disabled_actions.push_back(action_name_to_id(str));
    }

    int j;
    int f_num = xml->GetNodesNum(xml->GetLocalRoot(), "function_on_start");
    m_start_lua_functions.resize(f_num);
    for (j = 0; j < f_num; ++j)
        m_start_lua_functions[j] = xml->Read(xml->GetLocalRoot(), "function_on_start", j, NULL);

    f_num = xml->GetNodesNum(xml->GetLocalRoot(), "function_on_stop");
    m_stop_lua_functions.resize(f_num);
    for (j = 0; j < f_num; ++j)
        m_stop_lua_functions[j] = xml->Read(xml->GetLocalRoot(), "function_on_stop", j, NULL);

    m_check_lua_function = xml->Read(xml->GetLocalRoot(), "function_check_start", 0, NULL);
    m_onframe_lua_function = xml->Read(xml->GetLocalRoot(), "function_on_frame", 0, NULL);

    xml->SetLocalRoot(_stored_root);
}

bool CUISequenceItem::AllowKey(int dik)
{
    xr_vector<int>::iterator it = std::find(m_disabled_actions.begin(), m_disabled_actions.end(),
                                            get_binded_action(dik));
    if (it == m_disabled_actions.end())
        return true;
    else
        return false;
}

void CUISequenceItem::Update()
{
    if (m_onframe_functor.is_valid())
        m_onframe_functor(current_factor());
}

void CUISequenceItem::Start()
{
    CallFunctions(m_start_lua_functions);
    if (m_onframe_lua_function.size())
    {
        bool functor_exists = ai().script_engine().functor(m_onframe_lua_function.c_str(), m_onframe_functor);
        THROW3(functor_exists, "Cannot find script function described in tutorial item ",
               m_onframe_lua_function.c_str());
    }
}

bool CUISequenceItem::Stop(bool bForce)
{
    CallFunctions(m_stop_lua_functions);
    return true;
}

CUISequencer::CUISequencer()
{
    m_flags.zero();
    m_name = "invalid";
    m_replay_id = 0;
}

extern BOOL g_bootComplete;
void CUISequencer::Start(LPCSTR tutor_name)
{
    VERIFY(m_sequencer_items.size() == 0);
    Device.seqFrame.Add(this, REG_PRIORITY_LOW - 10000);

    m_UIWindow = xr_new<CUIWindow>();

    m_name = tutor_name;

    static CUIXml uiXml;
    static bool uiXmlLoaded;
    if (uiXmlLoaded && g_bootComplete)
    {
        uiXml.SetLocalRoot(uiXml.GetRoot());
    }
    else
    {
        uiXmlLoaded = true;
        uiXml.ClearInternal();
        uiXml.Load(CONFIG_PATH, UI_PATH, "game_tutorials.xml");
        uiXml.SetLocalRoot(uiXml.GetRoot());
    }

    int items_count = uiXml.GetNodesNum(tutor_name, 0, "item");
    VERIFY(items_count > 0);
    uiXml.SetLocalRoot(uiXml.NavigateToNode(tutor_name, 0));

    m_flags.set(etsPlayEachItem, !!uiXml.ReadInt("play_each_item", 0, 0));
    m_flags.set(etsPersistent, !!uiXml.Read("persistent", 0, 0));
    m_flags.set(etsOverMainMenu, !!uiXml.Read("over_main_menu", 0, 0));
    int render_prio = uiXml.ReadInt("render_prio", 0, -2);

    CUIXmlInit xml_init;
    if (UI().is_widescreen() && uiXml.NavigateToNode("global_wnd_16", 0))
    {
        xml_init.AssignColor("tut_gray", color_rgba(255, 255, 255, 255));
        xml_init.InitWindow(uiXml, "global_wnd_16", 0, m_UIWindow);
    }
    else
    {
        xml_init.AssignColor("tut_gray", color_rgba(100, 100, 100, 255));
        xml_init.InitWindow(uiXml, "global_wnd", 0, m_UIWindow);
    }

    XML_NODE* bk = uiXml.GetLocalRoot();
    uiXml.SetLocalRoot(uiXml.NavigateToNode("global_wnd", 0));
    {
        LPCSTR str = uiXml.Read("pause_state", 0, "ignore");
        m_flags.set(etsNeedPauseOn, 0 == _stricmp(str, "on"));
        m_flags.set(etsNeedPauseOff, 0 == _stricmp(str, "off"));
    }

    LPCSTR snd_name = uiXml.Read("sound", 0, "");
    if (snd_name && snd_name[0])
    {
        m_global_sound.create(snd_name, st_Effect, sg_Undefined);
        VERIFY(m_global_sound._handle() || Core.ParamsData.test(ECoreParams::nosound));
    }
    m_start_lua_function = uiXml.Read("function_on_start", 0, "");
    m_stop_lua_function = uiXml.Read("function_on_stop", 0, "");

    uiXml.SetLocalRoot(bk);

    for (int i = 0; i < items_count; ++i)
    {
        LPCSTR _tp = uiXml.ReadAttrib("item", i, "type", "");
        bool bVideo = 0 == _stricmp(_tp, "video");
        CUISequenceItem* pItem = 0;
        if (bVideo)
            pItem = xr_new<CUISequenceVideoItem>(this);
        else
            pItem = xr_new<CUISequenceSimpleItem>(this);
        m_sequencer_items.push_back(pItem);
        pItem->Load(&uiXml, i);
    }

    Device.seqRender.Add(this, render_prio /*-2*/);

    CUISequenceItem* pCurrItem = GetNextItem();
    R_ASSERT3(pCurrItem, "no item(s) to start", tutor_name);
    pCurrItem->Start();
    IR_Capture();

    m_flags.set(etsActive, TRUE);
    m_flags.set(etsStoredPauseState, Device.Paused());

    if (m_flags.test(etsNeedPauseOn) && !m_flags.test(etsStoredPauseState))
    {
        Device.Pause(TRUE, TRUE, TRUE, "tutorial_start");
        bShowPauseString = FALSE;
    }

    if (m_flags.test(etsNeedPauseOff) && m_flags.test(etsStoredPauseState))
        Device.Pause(FALSE, TRUE, FALSE, "tutorial_start");

    if (m_global_sound._handle())
        m_global_sound.play(NULL, sm_2D);

    if (m_start_lua_function.size())
        CallFunction(m_start_lua_function);

    m_flags.set(etsStarted, TRUE);
}

CUISequenceItem* CUISequencer::GetNextItem()
{
    CUISequenceItem* result = NULL;

    while (m_sequencer_items.size())
    {
        ::luabind::functor<bool> functor_to_call;
        result = m_sequencer_items.front();
        shared_str const f = result->m_check_lua_function;
        if (f.size() == 0)
            break;

        bool functor_exists = ai().script_engine().functor(f.c_str(), functor_to_call);
        THROW3(functor_exists, "Cannot find script function described in tutorial item ", f.c_str());

        bool call_result = true;
        if (functor_to_call.is_valid())
            call_result = functor_to_call();

        if (!call_result)
        {
            m_sequencer_items.pop_front();
            result = NULL;
        }
        else
        {
            break;
        }
    }

    return result;
}

extern CUISequencer* g_tutorial;
extern CUISequencer* g_tutorial2;

void CUISequencer::Destroy()
{
    if (m_stop_lua_function.size())
        CallFunction(m_stop_lua_function);

    m_global_sound.stop();
    Device.seqFrame.Remove(this);
    Device.seqRender.Remove(this);
    delete_data(m_sequencer_items);
    delete_data(m_UIWindow);
    IR_Release();
    m_flags.set(etsActive, FALSE);

    if (!m_on_destroy_event.empty())
        m_on_destroy_event();

    if (g_tutorial == this)
    {
        g_tutorial = NULL;
    }
    if (g_tutorial2 == this)
    {
        g_tutorial2 = NULL;
    }
}

void CUISequencer::Stop()
{
    if (m_sequencer_items.size())
    {
        if (m_flags.test(etsPlayEachItem))
        {
            Next();
            return;
        }
        else
        {
            CUISequenceItem* pCurrItem = m_sequencer_items.front();
            pCurrItem->Stop(true);
        }
    }
    {
        if (m_flags.test(etsNeedPauseOn) && !m_flags.test(etsStoredPauseState))
            Device.Pause(FALSE, TRUE, TRUE, "tutorial_stop");

        if (m_flags.test(etsNeedPauseOff) && m_flags.test(etsStoredPauseState))
            Device.Pause(TRUE, TRUE, FALSE, "tutorial_stop");
    }
    Destroy();
}

void CUISequencer::OnFrame()
{
    if (!Device.b_is_Active)
        return;
    if (!IsActive())
        return;

    if (!m_sequencer_items.size())
    {
        Stop();
        return;
    }
    else
    {
        CUISequenceItem* pCurrItem = m_sequencer_items.front();
        if (!pCurrItem->IsPlaying())
            Next();
    }

    if (!m_sequencer_items.size())
    {
        Stop();
        return;
    }

    VERIFY(m_sequencer_items.front());
    m_sequencer_items.front()->Update();
    m_UIWindow->Update();
}

void CUISequencer::OnRender()
{
    RENDER_SCOPE(ui_tutorial);
    if (m_UIWindow->IsShown())
        m_UIWindow->Draw();

    VERIFY(m_sequencer_items.size());
    m_sequencer_items.front()->OnRender();
}

void CUISequencer::Next()
{
    CUISequenceItem* pCurrItem = m_sequencer_items.front();
    bool can_stop = pCurrItem->Stop();
    if (!can_stop)
        return;

    m_sequencer_items.pop_front();
    delete_data(pCurrItem);

    if (m_sequencer_items.size())
    {
        pCurrItem = GetNextItem();
        if (pCurrItem)
            pCurrItem->Start();
    }
}

bool CUISequencer::GrabInput()
{
    if (m_sequencer_items.size())
        return m_sequencer_items.front()->GrabInput();
    else
        return false;
}

// Returns where input the sequencer does not grab should go: the receiver directly below it in the
// input stack, looked up on every call. Caching it at Start() left a dangling pointer whenever that
// receiver was freed while the sequencer was still active (e.g. demo_record stopped from the console).
IInputReceiver* CUISequencer::ForwardTarget()
{
    if (GrabInput())
        return nullptr;

    IInputReceiver* ir = pInput->ReceiverBelow(this);

    // start_tutorial() keeps the tutorial it replaced in g_tutorial2 until the next frame: skip it,
    // but only once Start() has returned, as start_tutorial() always did. Until then (capture replay,
    // focus changes from the start script), input still goes through it.
    if (m_flags.test(etsStarted) && g_tutorial2 && ir == g_tutorial2)
        ir = pInput->ReceiverBelow(ir);

    return ir;
}

void CUISequencer::IR_OnMousePress(int btn)
{
    if (m_sequencer_items.size())
        m_sequencer_items.front()->OnMousePress(btn);

    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnMousePress(btn);
}

void CUISequencer::IR_OnMouseRelease(int btn)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnMouseRelease(btn);
}

void CUISequencer::IR_OnMouseHold(int btn)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnMouseHold(btn);
}

void CUISequencer::IR_OnMouseMove(int x, int y)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnMouseMove(x, y);
}

void CUISequencer::IR_OnMouseStop(int x, int y)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnMouseStop(x, y);
}

void CUISequencer::IR_OnKeyboardRelease(int dik)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnKeyboardRelease(dik);
}

void CUISequencer::IR_OnKeyboardHold(int dik)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnKeyboardHold(dik);
}

void CUISequencer::IR_OnMouseWheel(int direction)
{
    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnMouseWheel(direction);
}

void CUISequencer::IR_OnKeyboardPress(int dik)
{
    if (m_sequencer_items.size())
        m_sequencer_items.front()->OnKeyboardPress(dik);

    bool b = true;
    if (m_sequencer_items.size())
        b &= m_sequencer_items.front()->AllowKey(dik);

    bool binded = is_binded(kQUIT, dik);
    if (b && binded)
    {
        Stop();
        return;
    }

    if (binded && CurrentGameUI())
    {
        if (CurrentGameUI()->GetActorMenu().IsShown())
        {
            CurrentGameUI()->HideActorMenu();
            return;
        }
        if (CurrentGameUI()->TopInputReceiver() && CurrentGameUI()->TopInputReceiver()->IsShown())
        {
            CurrentGameUI()->TopInputReceiver()->OnKeyboardAction(dik, WINDOW_KEY_PRESSED);
            return;
        }
        Console->Execute("main_menu");
        return;
    }

    if (!b)
        return;

    if (IInputReceiver* ir = ForwardTarget())
        ir->IR_OnKeyboardPress(dik);
}

// Actions whose held keys are replayed as presses when input moves to another receiver
static bool IsReplayedHeldAction(EGameActions action)
{
    switch (action)
    {
    case kFWD:
    case kBACK:
    case kL_STRAFE:
    case kR_STRAFE:
    case kLEFT:
    case kRIGHT:
    case kUP:
    case kDOWN:
    case kCROUCH:
    case kACCEL:
    case kL_LOOKOUT:
    case kR_LOOKOUT:
    case kWPN_FIRE:
        return true;
    default:
        return false;
    }
}

// Checked before each replayed press: the scripts the previous press ran may have moved input away from
// the sequencer (IR_OnActivate replays the held keys when it gets the top back) or started a newer replay
// that already sent them (e.g. by showing then hiding the console).
bool CUISequencer::ReplayInterrupted(u32 replay_id)
{
    return pInput->CurrentIR() != this || m_replay_id != replay_id;
}

void CUISequencer::IR_OnActivate()
{
    if (!pInput)
        return;

    const u32 replay_id = ++m_replay_id;
    for (int i = 0; i < CInput::COUNT_KB_BUTTONS; i++)
    {
        if (!IR_GetKeyState(i) || !IsReplayedHeldAction(get_binded_action(i)))
            continue;

        if (ReplayInterrupted(replay_id))
            return;

        IR_OnKeyboardPress(i);
    }
}

// When the receiver input was forwarded to leaves the stack from under the sequencer, nothing activates
// the next one down while the sequencer stays on top: replay the held keys it never got the press of.
void CUISequencer::IR_OnReleasedBelow(IInputReceiver* p)
{
    if (m_flags.test(etsStarted) && p == g_tutorial2)
        return; // it was already skipped: the forward target does not change

    const u32 replay_id = ++m_replay_id;
    for (int i = 0; i < CInput::COUNT_KB_BUTTONS; i++)
    {
        if (!IR_GetKeyState(i) || !IsReplayedHeldAction(get_binded_action(i)))
            continue;

        if (m_sequencer_items.size() && !m_sequencer_items.front()->AllowKey(i))
            continue;

        if (ReplayInterrupted(replay_id))
            return;

        if (IInputReceiver* ir = ForwardTarget())
            ir->IR_OnKeyboardPress(i);
    }
}
