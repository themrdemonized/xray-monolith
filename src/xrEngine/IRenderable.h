#ifndef IRENDERABLE_H_INCLUDED
#define IRENDERABLE_H_INCLUDED

#include "render.h"

namespace ShaderBus
{
	struct object_values;
}

//////////////////////////////////////////////////////////////////////////
// definition ("Renderable")
class ENGINE_API IRenderable
{
public:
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
		// drawn into the rain occlusion map, so what is under it stays dry (vehicles: their interiors)
		BOOL rain_occluder = FALSE;
		// m it is drawn above itself in that map (see r_dsgraph_insert_dynamic)
		float rain_lift = 0.15f;
	} renderable;
	static_assert(sizeof(renderable) == 96, "renderable grew");

public:
	IRenderable();
	virtual ~IRenderable();
	IRender_ObjectSpecific* renderable_ROS();
	// marks it as a rain occluder; the rain map draws dynamic objects only while at least one exists, so a game
	// without any (no Vehicle Handling Overhaul) renders rain exactly as before
	void set_rain_occluder(bool on);
	static int rain_occluders; // live renderables with renderable.rain_occluder set
	BENCH_SEC_SCRAMBLEVTBL2
	virtual void renderable_Render() = 0;
	virtual BOOL renderable_ShadowGenerate() { return FALSE; };
	virtual BOOL renderable_ShadowReceive() { return FALSE; };
	// the renderable whose draw carries this one, null when it draws alone
	virtual IRenderable* renderable_Root() { return nullptr; }
	// the game object id a draw of this renderable belongs to, u16(-1) for none
	virtual u16 renderable_ObjectID() { return u16(-1); }

	virtual float GetHotness() { return 0.0; }			//--DSR-- HeatVision
	virtual float GetTransparency() { return 0.0; }		//--DSR-- HeatVision
	virtual float GetGlowing() { return 0.0; }			//--DSR-- SilencerOverheat

};

#endif // IRENDERABLE_H_INCLUDED
