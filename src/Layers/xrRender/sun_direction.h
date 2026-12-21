// Direction the adapted sun light uses for shadows, shared by CLight_DB::Update
// (Light_DB.cpp) and R5's CRender::GetSunDirection, which has no light database.
#pragma once

// `sun_dir` biased toward straight down, so a sun near the horizon still gives
// a usable shadow transform. Unit length.
inline Fvector sun_adapted_direction(const Fvector& sun_dir)
{
	Fvector AD;
	AD.set(0, -.75f, 0).add(sun_dir);

	// for some reason E.sun_dir can point-up
	int counter = 0;
	while (AD.magnitude() < 0.001 && counter < 10)
	{
		AD.add(sun_dir);
		counter++;
	}
	AD.normalize();
	return AD;
}
