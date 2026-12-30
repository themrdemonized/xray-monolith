////////////////////////////////////////////////////////////////////////////
//	Module 		: object_handler_planner_impl.h
//	Created 	: 11.03.2004
//  Modified 	: 01.12.2004
//	Author		: Dmitriy Iassenev
//	Description : Object handler action planner inline functions implementation
////////////////////////////////////////////////////////////////////////////

#pragma once

IC bool CObjectHandlerPlanner::object_action(u32 action_id, CObject* object)
{
    return action_object_id(action_id) == object->ID();
}

IC xr_object_id CObjectHandlerPlanner::current_action_object_id() const
{
    return (action_object_id(current_action_id()));
}

IC xr_object_id CObjectHandlerPlanner::action_object_id(_condition_type action_id) const
{
    return m_object_ids.object(u16(action_id >> 16));
}

IC void CObjectHandlerPlanner::add_condition(CActionBase<CAI_Stalker>* action, xr_object_id id,
                                             ObjectHandlerSpace::EWorldProperties property, _value_type value)
{
    action->add_condition(CWorldProperty(uid(id, property), value));
}

IC void CObjectHandlerPlanner::add_effect(CActionBase<CAI_Stalker>* action, xr_object_id id,
                                          ObjectHandlerSpace::EWorldProperties property, _value_type value)
{
    action->add_effect(CWorldProperty(uid(id, property), value));
}
