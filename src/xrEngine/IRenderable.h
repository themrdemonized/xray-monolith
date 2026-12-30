#ifndef IRENDERABLE_H_INCLUDED
#define IRENDERABLE_H_INCLUDED

#include "render.h"
#include "../xrCore/xrSyncronize.h"

namespace ShaderBus
{
    struct object_values;
}

//////////////////////////////////////////////////////////////////////////
// definition ("Renderable")
class ENGINE_API IRenderable : public ISpatialOwner
{
public:
    xrCriticalSection renderable_lock;

    struct
    {
        Fmatrix xform;
        IRenderVisual* visual;
        IRender_ObjectSpecific* pROS;
        BOOL pROS_Allowed;
        // shader bus object mask bits a mod set on this object
        u32 bus_mask = 0;
        // own values on shader bus obj_ lanes, null while it has none
        ShaderBus::object_values* bus_values = nullptr;
    } renderable;
    static_assert(sizeof(renderable) == 96, "renderable grew");

public:
    IRenderable();
    virtual ~IRenderable();
    IRender_ObjectSpecific* renderable_ROS();
    BENCH_SEC_SCRAMBLEVTBL2
    virtual void renderable_Render(IDSGraphManager* DM) = 0;
    void renderable_Render_safed(IDSGraphManager* DM);
    virtual void renderable_RenderUI()
    {
    }
    virtual BOOL renderable_ShadowGenerate()
    {
        return FALSE;
    };
    virtual BOOL renderable_ShadowReceive()
    {
        return FALSE;
    };
    // the renderable whose draw carries this one, null when it draws alone
    virtual IRenderable* renderable_Root()
    {
        return nullptr;
    }
    // the game object id a draw of this renderable belongs to, u16(-1) for none
    virtual u16 renderable_ObjectID()
    {
        return u16(-1);
    }

    virtual float GetHotness()
    {
        return 0.0;
    } //--DSR-- HeatVision
    virtual float GetTransparency()
    {
        return 0.0;
    } //--DSR-- HeatVision
    virtual float GetGlowing()
    {
        return 0.0;
    } //--DSR-- SilencerOverheat

    virtual IRenderable* dcast_Renderable() override
    {
        return this;
    }
};

#endif // IRENDERABLE_H_INCLUDED
