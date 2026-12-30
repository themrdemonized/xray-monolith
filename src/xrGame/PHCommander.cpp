#include "stdafx.h"
#include "PHCommander.h"

#include "phsimplecalls.h"
#ifdef DEBUG
//#include "phworld.h"
//extern CPHWorld	*ph_world;
#include "../xrphysics/IPHWorld.h"
#endif

CPHCall::CPHCall(CPHCondition* condition, CPHAction* action)
{
    m_action = action;
    m_condition = condition;
    m_removed = false;
}

CPHCall::~CPHCall()
{
    xr_delete(m_action);
    xr_delete(m_condition);
}

bool CPHCall::obsolete()
{
    return !m_action || m_action->obsolete() || !m_condition || m_condition->obsolete();
}

void CPHCall::check()
{
    if (!m_condition)
        return;
    if (!m_condition->is_true())
        return;
    if (m_removed)
        return; // the condition removed its own call
    if (!m_action)
        return;
    m_action->run();
}

bool CPHCall::equal(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action)
{
    return m_action && m_condition && m_action->compare(cmp_action) && m_condition->compare(cmp_condition);
}

bool CPHCall::is_any(CPHReqComparerV* v)
{
    return (m_action && m_action->compare(v)) || (m_condition && m_condition->compare(v));
}

void delete_call(CPHCall*& call)
{
    try
    {
        xr_delete(call);
    }
    catch (...)
    {
        call = NULL;
    }
}

/////////////////////////////////////////////////////////////////////////////////
CPHCommander::CPHCommander()
{
    m_updating = 0;
}

CPHCommander::~CPHCommander()
{
    clear();
}

void CPHCommander::clear()
{
    xrCriticalSectionGuard guard(&lock);
    clear(m_calls);
    clear(m_calls_as_add_buffer);
    clear(m_calls_as_remove_buffer);
}

void CPHCommander::clear(PHCALL_STORAGE& cs)
{
    if (is_updating(cs))
    {
        for (CPHCall* call : cs)
            call->mark_removed();
        return;
    }
    while (cs.size())
    {
        remove_call(cs.end() - 1, cs);
    }
}

void CPHCommander::update()
{
    xrCriticalSectionGuard guard(&lock);
    PROF_EVENT("CPHCommander::update", PROF_CAT(Physics));
    // A call may remove calls, itself included, and add new ones, so until the loop ends
    // calls are only marked as removed and the list can only grow.
    ++m_updating;
    for (u32 i = 0; i < m_calls.size(); i++)
    {
        CPHCall* call = m_calls[i];
        if (call->removed())
            continue;

        try
        {
            call->check();
        }
        catch (...)
        {
            Msg("! [PHCommander level.add_call] fatal error in callback, removing");
            call->mark_removed();
            continue;
        }

        if (!call->removed() && call->obsolete())
            call->mark_removed();
    }
    --m_updating;

    if (m_updating)
        return;

    m_calls.erase(
        std::remove_if(
            m_calls.begin(),
            m_calls.end(),
            [](CPHCall* call)
            {
                if (!call->removed())
                    return false;
                delete_call(call);
                return true;
            }),
        m_calls.end());
}

void CPHCommander::add_call(CPHCondition* condition, CPHAction* action, PHCALL_STORAGE& cs)
{
    xrCriticalSectionGuard guard(&lock);
    cs.push_back(xr_new<CPHCall>(condition, action));
}

void CPHCommander::add_call(CPHCondition* condition, CPHAction* action)
{
    add_call(condition, action, m_calls);
}

void CPHCommander::remove_call(PHCALL_I i, PHCALL_STORAGE& cs)
{
    xrCriticalSectionGuard guard(&lock);
#ifdef DEBUG
    const CPHCallOnStepCondition* esc = smart_cast<const CPHCallOnStepCondition*>((*i)->condition());
    const CPHConstForceAction* cfa = smart_cast<const CPHConstForceAction*>((*i)->action());
    if (esc && cfa)
    {
        Fvector f = cfa->force();
        float m = f.magnitude();
        if (m > EPS_S)
            f.mul(1.f / m);
        //Msg(" const force removed: force: %f,  remove step: %d  world step: %d ,dir(%f,%f,%f) ", m, esc->step(), (u32)physics_world()->StepsNum(), f.x, f.y , f.z );
    }
#endif
    if (is_updating(cs))
    {
        (*i)->mark_removed();
        return;
    }
    delete_call(*i);
    cs.erase(i);
}

void CPHCommander::remove_call(PHCALL_I i)
{
    remove_call(i, m_calls);
}

struct SFEqualPred
{
    CPHReqComparerV *cmp_condition, *cmp_action;

    SFEqualPred(CPHReqComparerV* cmp_c, CPHReqComparerV* cmp_a)
    {
        cmp_condition = cmp_c;
        cmp_action = cmp_a;
    }

    bool operator()(CPHCall* call)
    {
        return !call->removed() && call->equal(cmp_condition, cmp_action);
    }
};

struct SFRemovePred2
{
    CPHReqComparerV *cmp_condition, *cmp_action;
    bool only_mark;

    SFRemovePred2(CPHReqComparerV* cmp_c, CPHReqComparerV* cmp_a, bool mark)
    {
        cmp_condition = cmp_c;
        cmp_action = cmp_a;
        only_mark = mark;
    }

    bool operator()(CPHCall* call)
    {
        if (!call->removed() && call->equal(cmp_condition, cmp_action))
        {
            if (only_mark)
            {
                call->mark_removed();
                return false;
            }
            delete_call(call);
            return true;
        }
        return false;
    }
};

PHCALL_I CPHCommander::find_call(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action, PHCALL_STORAGE& cs)
{
    xrCriticalSectionGuard guard(&lock);
    return std::find_if(cs.begin(), cs.end(), SFEqualPred(cmp_condition, cmp_action));
}

PHCALL_I CPHCommander::find_call(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action)
{
    return find_call(cmp_condition, cmp_action, m_calls);
}

bool CPHCommander::has_call(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action)
{
    return find_call(cmp_condition, cmp_action) != m_calls.end();
}

void CPHCommander::remove_call(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action, PHCALL_STORAGE& cs)
{
    xrCriticalSectionGuard guard(&lock);
    cs.erase(
        std::remove_if(
            cs.begin(),
            cs.end(),
            SFRemovePred2(
                cmp_condition,
                cmp_action,
                is_updating(cs))),
        cs.end());
}

void CPHCommander::remove_call(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action)
{
    remove_call(cmp_condition, cmp_action, m_calls);
}

bool CPHCommander::add_call_unique(CPHCondition* condition, CPHReqComparerV* cmp_condition, CPHAction* action,
                                   CPHReqComparerV* cmp_action, PHCALL_STORAGE& cs)
{
    if (cs.end() == find_call(cmp_condition, cmp_action, cs))
    {
        add_call(condition, action, cs);
        return true;
    }
    return false;
}

bool CPHCommander::add_call_unique(CPHCondition* condition, CPHReqComparerV* cmp_condition, CPHAction* action,
                                   CPHReqComparerV* cmp_action)
{
    return add_call_unique(condition, cmp_condition, action, cmp_action, m_calls);
}

struct SRemoveRped
{
    CPHReqComparerV* cmp_object;
    bool only_mark;

    SRemoveRped(CPHReqComparerV* cmp_o, bool mark)
    {
        cmp_object = cmp_o;
        only_mark = mark;
    }

    bool operator()(CPHCall* call)
    {
        if (!call->removed() && call->is_any(cmp_object))
        {
            if (only_mark)
            {
                call->mark_removed();
                return false;
            }
            delete_call(call);
            return true;
        }
        else
            return false;
    }
};

void CPHCommander::remove_calls(CPHReqComparerV* cmp_object, PHCALL_STORAGE& cs)
{
    xrCriticalSectionGuard guard(&lock);
    cs.erase(
        std::remove_if(
            cs.begin(),
            cs.end(),
            SRemoveRped(cmp_object, is_updating(cs))),
        cs.end());
}

void CPHCommander::remove_calls(CPHReqComparerV* cmp_object)
{
    remove_calls(cmp_object, m_calls);
}

void CPHCommander::add_call_unique_as(CPHCondition* condition, CPHReqComparerV* cmp_condition, CPHAction* action,
                                      CPHReqComparerV* cmp_action)
{
    add_call_unique(condition, cmp_condition, action, cmp_action, m_calls_as_add_buffer);
}

void CPHCommander::add_call_as(CPHCondition* condition, CPHAction* action)
{
    add_call(condition, action, m_calls_as_add_buffer);
}

PHCALL_I CPHCommander::find_call_as(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action)
{
    return find_call(cmp_condition, cmp_action, m_calls);
}

void CPHCommander::remove_call_as(CPHReqComparerV* cmp_condition, CPHReqComparerV* cmp_action)
{
    remove_call(cmp_condition, cmp_action, m_calls_as_add_buffer);
}

void CPHCommander::remove_calls_as(CPHReqComparerV* cmp_object)
{
}

void CPHCommander::update_as()
{
}

void CPHCommander::phys_shell_relcase(CPhysicsShell* sh)
{
    CPHReqComparerHasShell c(sh);
    remove_calls(&c);
}
