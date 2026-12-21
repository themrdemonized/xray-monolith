// Pure math of the sun cascade fit, shared by CRender::render_sun_cascade
// (R_sun.cpp, R2-R4) and CRender::build_sun_xform (r5_smap.cpp). The two
// callers differ in where their inputs come from (light object vs environment,
// D3DX vs Fmatrix inverses, dsgraph cascade vs R5 state) and in nothing else
// about the fit itself.
#pragma once

#include "r_sun_ray.h"

namespace sun
{
	// D3D clip-cube corners (Z in [0..1]) and the corner indices of its six
	// faces: four sides, then near and far.
	inline const Fvector3 clip_corners[8] = {
		{-1, -1, 0}, {-1, -1, +1},
		{-1, +1, +1}, {-1, +1, 0},
		{+1, +1, +1}, {+1, +1, 0},
		{+1, -1, +1}, {+1, -1, 0}
	};
	inline const int clip_facetable[6][4] = {
		{6, 7, 5, 4}, {1, 0, 7, 6},
		{1, 2, 3, 0}, {3, 2, 4, 5},
		// near and far planes
		{0, 3, 5, 7}, {1, 6, 4, 2},
	};

	// Homogeneous transform with perspective divide.
	inline Fvector3 wform(const Fmatrix& m, const Fvector3& v)
	{
		Fvector4 r;
		r.x = v.x * m._11 + v.y * m._21 + v.z * m._31 + m._41;
		r.y = v.x * m._12 + v.y * m._22 + v.z * m._32 + m._42;
		r.z = v.x * m._13 + v.y * m._23 + v.z * m._33 + m._43;
		r.w = v.x * m._14 + v.y * m._24 + v.z * m._34 + m._44;
		// VERIFY		(r.w>0.f);
		float invW = 1.0f / r.w;
		Fvector3 r3 = { r.x * invW, r.y * invW, r.z * invW };
		return r3;
	}

	// Appends the four edges of the camera's view frustum as rays: start on the
	// near plane, unit direction toward the far plane. `fullxform_inv` is the
	// inverse of projection * view.
	inline void append_view_frustum_rays(const Fmatrix& fullxform_inv, xr_vector<ray>& out)
	{
		Fvector3 near_p, edge_vec;
		for (int p = 0; p < 4; p++)
		{
			near_p = wform(fullxform_inv, clip_corners[clip_facetable[4][p]]);

			edge_vec = wform(fullxform_inv, clip_corners[clip_facetable[5][p]]);
			edge_vec.sub(near_p);
			edge_vec.normalize();

			out.push_back(ray(near_p, edge_vec));
		}
	}

	// The light-space cuboid (world-space corners and its four side polygons)
	// that FixedConvexVolume::compute_caster_model_fixed aligns to the view
	// frustum. `cull_xform_inv` is the inverse of the light's ortho * view.
	template <class Cuboid>
	inline void load_light_cuboid(Cuboid& cuboid, const Fmatrix& cull_xform_inv)
	{
		for (int p = 0; p < 8; p++)
			cuboid.light_cuboid_points[p] = wform(cull_xform_inv, clip_corners[p]);

		// only side planes
		for (int plane = 0; plane < 4; plane++)
		{
			for (int pt = 0; pt < 4; pt++)
				cuboid.light_cuboid_polys[plane].points[pt] = clip_facetable[plane][pt];
		}
	}

	// 'Up' axis of the light's view basis. Starts from world X (world Z when
	// the light runs nearly along X). `L_dir` must already be unit length.
	inline Fvector3 light_up_vector(const Fvector3& L_dir)
	{
		Fvector3 L_right, L_up;
		L_right.set(1, 0, 0);
		if (_abs(L_right.dotproduct(L_dir)) > .99f) L_right.set(0, 0, 1);
		L_up.crossproduct(L_dir, L_right).normalize();
		return L_up;
	}

	// Maps NDC to a `view_dim` x `view_dim` shadow map in pixels (Y flipped).
	inline Fmatrix shadow_viewport(float view_dim)
	{
		Fmatrix m_viewport = {
			view_dim / 2.f, 0.0f, 0.0f, 0.0f,
			0.0f, -view_dim / 2.f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
			view_dim / 2.f, view_dim / 2.f, 0.0f, 1.0f
		};
		return m_viewport;
	}

	// Moves the cascade by a sub-texel amount so the shadow map's texel grid
	// stays fixed relative to a 4 m world grid around the camera: the map
	// steps instead of crawling when the camera moves.
	// `cull_xform_inv` is the inverse of `cull_xform` before this call.
	inline void snap_cull_xform(Fmatrix& cull_xform, const Fmatrix& cull_xform_inv, const Fmatrix& m_viewport,
	                            const Fmatrix& m_viewport_inv, const Fvector3& camera_position,
	                            const Fvector3& lightXZshift)
	{
		Fvector cam_proj = camera_position;
		const float align_aim_step_coef = 4.f;
		cam_proj.set(floorf(cam_proj.x / align_aim_step_coef) + align_aim_step_coef / 2,
		             floorf(cam_proj.y / align_aim_step_coef) + align_aim_step_coef / 2,
		             floorf(cam_proj.z / align_aim_step_coef) + align_aim_step_coef / 2);
		cam_proj.mul(align_aim_step_coef);
		Fvector cam_pixel = wform(cull_xform, cam_proj);
		cam_pixel = wform(m_viewport, cam_pixel);
		Fvector shift_proj = lightXZshift;
		cull_xform.transform_dir(shift_proj);
		m_viewport.transform_dir(shift_proj);

		const float align_granularity = 4.f;
		shift_proj.x = shift_proj.x > 0 ? align_granularity : -align_granularity;
		shift_proj.y = shift_proj.y > 0 ? align_granularity : -align_granularity;
		shift_proj.z = 0;

		cam_pixel.x = cam_pixel.x / align_granularity - floorf(cam_pixel.x / align_granularity);
		cam_pixel.y = cam_pixel.y / align_granularity - floorf(cam_pixel.y / align_granularity);
		cam_pixel.x *= align_granularity;
		cam_pixel.y *= align_granularity;
		cam_pixel.z = 0;

		cam_pixel.sub(shift_proj);

		m_viewport_inv.transform_dir(cam_pixel);
		cull_xform_inv.transform_dir(cam_pixel);
		Fvector diff = cam_pixel;
		const float sign_test = -1.f;
		diff.mul(sign_test);
		Fmatrix adjust;
		adjust.translate(diff);
		cull_xform.mulB_44(adjust);
	}
}
