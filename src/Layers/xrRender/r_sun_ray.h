#pragma once

// The two-point ray the sun cascade fit works on (R_sun_support.h, R_sun_fit.h).
// Separate from r_sun_cascades.h so R5, which has no dsgraph cascade, can use it.
namespace sun
{
	struct ray
	{
		ray() = default;
		ray(Fvector3 const& _P, Fvector3 const& _D): P(_P), D(_D)
		{
		}
		~ray() = default;

		Fvector3 D;
		Fvector3 P;
	};
} //namespace sun
