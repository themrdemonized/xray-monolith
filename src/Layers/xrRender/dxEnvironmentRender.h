#ifndef dxEnvironmentRender_included
#define dxEnvironmentRender_included
#pragma once

#include "..\..\Include\xrRender\EnvironmentRender.h"

#include "blenders\blender.h"
#if defined(USE_DX11)
#include "TextureResidency.h"
#endif

class CBlender_skybox : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: combiner"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		switch (C.iElement)
		{
		case 0:
			C.r_Pass("sky2", "sky2", FALSE, TRUE, FALSE);
#if defined(USE_DX10) || defined(USE_DX11)
			//C.r_Sampler_clf		("s_sky0",		"$null"			);
			//C.r_Sampler_clf		("s_sky1",		"$null"			);
			C.r_dx10Texture("s_sky0", "$null");
			C.r_dx10Texture("s_sky1", "$null");
			C.r_dx10Sampler("smp_rtlinear");
			//C.r_Sampler_rtf		("s_tonemap",	"$user$tonemap"	);	//. hack
			C.r_dx10Texture("s_tonemap", "$user$tonemap"); //. hack
			C.PassSET_ZB(FALSE, FALSE);
#else	//	USE_DX10
			C.r_Sampler_clf("s_sky0", "$null");
			C.r_Sampler_clf("s_sky1", "$null");
			C.r_Sampler_rtf("s_tonemap", "$user$tonemap"); //. hack
#endif	//	USE_DX10
			C.r_End();
			break;

		case 1:
#if defined(USE_DX10) || defined(USE_DX11)
			C.r_Pass("ssfx_sky_mv", "ssfx_sky_mv", FALSE, TRUE, FALSE);
			C.PassSET_ZB(FALSE, FALSE);
			C.r_End();
#endif
			break;
		}
	}
};

class dxEnvDescriptorRender : public IEnvDescriptorRender
{
	friend class dxEnvDescriptorMixerRender;
public:
	virtual void OnDeviceCreate(CEnvDescriptor& owner);
	virtual void OnDeviceDestroy();

	virtual void Copy(IEnvDescriptorRender& _in);
	// The sky, sky env and clouds textures that exist
	void get_textures(xr_vector<CTexture*>& textures) const;
private:
	ref_texture sky_texture;
	ref_texture sky_texture_env;
	ref_texture clouds_texture;
};

class dxEnvDescriptorMixerRender : public IEnvDescriptorMixerRender
{
public:
	virtual void Copy(IEnvDescriptorMixerRender& _in);

	virtual void Destroy();
	virtual void Clear();
	virtual void lerp(IEnvDescriptorRender* inA, IEnvDescriptorRender* inB);
	//private:
public:
	STextureList sky_r_textures;
	STextureList sky_r_textures_env;
	STextureList clouds_r_textures;
};

class dxEnvironmentRender : public IEnvironmentRender
{
public:
	dxEnvironmentRender();
	virtual void Copy(IEnvironmentRender& _in);

	virtual void OnFrame(CEnvironment& env);
	virtual void OnKeyframes(IEnvDescriptorRender* cur0, IEnvDescriptorRender* cur1,
		IEnvDescriptorRender* const* next, u32 next_count, bool cycle_change);
	virtual void OnWeatherPrefetch(IEnvDescriptorRender* desc);
	virtual void OnLoad();
	virtual void OnUnload();
	virtual void RenderSky(CEnvironment& env, bool OnlyMV = false);
	virtual void RenderClouds(CEnvironment& env);
	virtual void OnDeviceCreate();
	virtual void OnDeviceDestroy();
	virtual particles_systems::library_interface const& particles_systems_library();

private:
	CBlender_skybox m_b_skybox;

	ref_shader sh_2sky;
	ref_geom sh_2geom;

	ref_shader sh_2sky_mv;

	ref_shader clouds_sh;
	ref_geom clouds_geom;

	ref_texture tonemap;
	ref_texture tsky0, tsky1;

#if defined(USE_DX11)
	// Weather residency (r__tex_res_weather). The textures of the current keyframes and of
	// those that can follow are pinned, once each however many descriptors share them.
	res_pin_set m_res_pins;
	// The textures that can follow and how soon each is needed
	xr_vector<std::pair<ref_texture, texture_load_priority>> m_res_next;
	// The next keyframe of an announced cycle, held until the cycle changes
	res_pin_set m_res_hint;
	// OnKeyframes() has run since the last res_release()
	bool m_res_synced = false;
	// m_res_next was queued since the last OnKeyframes()
	bool m_res_next_queued = false;

	void res_queue_successors();
	void res_release();
#endif
};

#endif	//	EnvironmentRender_included
