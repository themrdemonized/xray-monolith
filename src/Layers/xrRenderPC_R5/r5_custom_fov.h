#pragma once

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"

// Draws one entry in its own field of view (val_fCustomFOV, set by script attachments): swaps in a
// projection built from `fov` degrees for the entry's draw and restores the scene's on destruction.
// A fov of 0 leaves everything alone. adjust_depth also takes the near depth range for the draw
// (queue draws; a draw already inside a rmNear() bracket must pass false).
// Include after stdafx.h: it reads RCache, Device and RImplementation.
class CCustomFOVInitializer
{
	bool enabled;
	bool near_depth;
	Fmatrix saved_project;
	Fmatrix saved_full;

public:
	explicit CCustomFOVInitializer(float fov, bool adjust_depth = false)
		: enabled(fov != 0.f), near_depth(adjust_depth)
	{
		if (!enabled) return;
		saved_project = RCache.get_xform_project();
		saved_full = Device.mFullTransform;
		Fmatrix project;
		project.build_projection(deg2rad(fov), Device.fASPECT, R_VIEWPORT_NEAR,
			g_pGamePersistent->Environment().CurrentEnv->far_plane);
		if (near_depth) RImplementation.rmNear();
		Device.mFullTransform.mul(project, Device.mView);
		RCache.set_xform_project(project);
	}

	~CCustomFOVInitializer()
	{
		if (!enabled) return;
		if (near_depth) RImplementation.rmNormal();
		Device.mFullTransform = saved_full;
		RCache.set_xform_project(saved_project);
	}

	CCustomFOVInitializer(const CCustomFOVInitializer&) = delete;
	CCustomFOVInitializer& operator=(const CCustomFOVInitializer&) = delete;
};
