#pragma once

#include "../../xrEngine/Fmesh.h"
#include "../xrRender/FSkinned.h"

namespace R_dsgraph
{
inline bool can_record_static_mesh(u32 type)
{
	return type == MT_NORMAL || type == MT_PROGRESSIVE || type == MT_TREE_ST || type == MT_TREE_PM;
}

// Software skinning and particles stream vertices through the shared device buffer.
// Only known mesh types can be recorded alongside other draws.
inline bool can_record_dynamic_mesh(const dxRender_Visual* visual)
{
	switch (visual->Type)
	{
	case MT_SKELETON_GEOMDEF_ST:
		return !static_cast<const CSkeletonX_ST*>(visual)->uses_software_skinning();
	case MT_SKELETON_GEOMDEF_PM:
		return !static_cast<const CSkeletonX_PM*>(visual)->uses_software_skinning();
	default:
		return can_record_static_mesh(visual->Type);
	}
}
}
