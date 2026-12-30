#include "stdafx.h"
#include "shader_bus.h"
#include "../xrcdb/ispatial.h"
#include "irenderable.h"
#include "ICollidable.h"
#include "../Include/xrRender/RenderVisual.h"
#include "../Include/xrRender/Kinematics.h"

IRenderable::IRenderable()
{
    ISpatialOwner::spatial_create(g_SpatialSpace, this, STYPE_RENDERABLE);

    renderable.xform.identity();
    renderable.visual = nullptr;
    renderable.pROS = nullptr;
    renderable.pROS_Allowed = TRUE;
}

extern ENGINE_API xr_atomic_bool g_bRendering;

IRenderable::~IRenderable()
{
    VERIFY(!g_bRendering);
    Render->model_Delete(renderable.visual);
    if (renderable.pROS)
        Render->ros_destroy(renderable.pROS);
    renderable.visual = NULL;
    renderable.pROS = NULL;
    ShaderBus::object_forget(this);
}

IRender_ObjectSpecific* IRenderable::renderable_ROS()
{
    if (0 == renderable.pROS && renderable.pROS_Allowed)
        renderable.pROS = Render->ros_create(this);
    return renderable.pROS;
}

void IRenderable::renderable_Render_safed(IDSGraphManager* DM)
{
    xrCriticalSectionGuard guard(&renderable_lock);

    if (renderable.visual)
    {
        if (IKinematics* kinematics = renderable.visual->dcast_PKinematics())
            kinematics->CalculateBones(TRUE);
    }

    renderable_Render(DM);
}
