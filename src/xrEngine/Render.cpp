#include "stdafx.h"
#include "render.h"

IRender_interface::~IRender_interface()
{
};

namespace
{
	thread_local bool t_hud_loading = false;
}

bool IRender_interface::HudLoadingGet()
{
	return t_hud_loading;
}

void IRender_interface::HudLoadingSet(bool value)
{
	t_hud_loading = value;
}

//ENGINE_API IRender_interface* Render = NULL;

// resources
IRender_Light::~IRender_Light()
{
	::Render->light_destroy(this);
}

IRender_Glow::~IRender_Glow()
{
	::Render->glow_destroy(this);
}
