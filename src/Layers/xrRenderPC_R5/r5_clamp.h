// r5_clamp.h : NaN-safe range clamp for scale and quality inputs read from float cvars.
#pragma once

// Clamps v to [lo, hi]. A NaN v yields lo: std::min(std::max(NaN, lo), hi) propagates
// the NaN into scale divides and LUT indices, where float-to-int conversion is undefined.
inline float r5_clamp_finite(float v, float lo, float hi)
{
	return v > lo ? (v < hi ? v : hi) : lo;
}
