#include "stdafx.h"

#include "CHudInitializer.h"

void CHudInitializer::set(int setup)
{
    b_auto_setup = setup;

    mView_saved = cmd_list.get_xform_view();
    mProject_saved = cmd_list.get_xform_project();
    mFullTransform_saved.mul(mProject_saved, mView_saved);
    mFullTransform_current = mFullTransform_saved;
}

CHudInitializer::CHudInitializer(CBackend& cmd_list_in, bool setup)
    : cmd_list(cmd_list_in)
{
    set(setup);
    if (!b_auto_setup)
        return;

    SetHudMode();
}

CHudInitializer::CHudInitializer(CBackend& cmd_list_in, int setup)
    : cmd_list(cmd_list_in)
{
    set(setup);
    if (!b_auto_setup)
        return;

    switch (b_auto_setup)
    {
    case 1:
        SetHudMode();
        break;
    case 2:
        SetCamMode();
        break;
    }
}

CHudInitializer::~CHudInitializer()
{
    if (!b_auto_setup)
        return;

    SetDefaultMode();
}

void CHudInitializer::SetHudMode()
{
    mFullTransform_current.set(Device.mFullTransformHud);

    cmd_list.set_xform_view(Device.mViewHud);
    cmd_list.set_xform_project(Device.mProjectHud);
    cmd_list.set_xform_view_prev(Device.mViewHud_prev);
    cmd_list.set_xform_project_prev(Device.mProjectHud_prev);
}

void CHudInitializer::SetCamMode()
{
    mFullTransform_current.set(Device.mFullTransformCam);

    cmd_list.set_xform_view(Device.mViewCam);
    cmd_list.set_xform_project(Device.mProjectCam);
    cmd_list.set_xform_view_prev(Device.mViewCam_prev);
    cmd_list.set_xform_project_prev(Device.mProjectCam_prev);
}

void CHudInitializer::SetDefaultMode()
{
    mFullTransform_current.set(mFullTransform_saved);

    cmd_list.set_xform_view(mView_saved);
    cmd_list.set_xform_project(mProject_saved);
    cmd_list.set_xform_view_prev(Device.mView_prev);
    cmd_list.set_xform_project_prev(Device.mProject_prev);
}
