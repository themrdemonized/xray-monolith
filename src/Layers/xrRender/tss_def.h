#ifndef TSS_DEF_H
#define TSS_DEF_H

#pragma once

class SimulatorStates
{
private:
	struct State
	{
		u32 type; // 0=RS, 1=TSS
		u32 v1, v2, v3;

		IC void set_RS(u32 a, u32 b)
		{
			type = 0;
			v1 = a;
			v2 = b;
			v3 = 0;
		}

		IC void set_TSS(u32 a, u32 b, u32 c)
		{
			type = 1;
			v1 = a;
			v2 = b;
			v3 = c;
		}

		IC void set_SAMP(u32 a, u32 b, u32 c)
		{
			type = 2;
			v1 = a;
			v2 = b;
			v3 = c;
		}
	};

private:
	xr_vector<State> States;
public:
	void set_RS(u32 a, u32 b);
	void set_TSS(u32 a, u32 b, u32 c);
	void set_SAMP(u32 a, u32 b, u32 c);
	// recorded value of a render state, or fallback when none was recorded
	u32 get_RS(u32 a, u32 fallback) const;
	BOOL equal(SimulatorStates& S);
	void clear();
	IDirect3DStateBlock9* record();
#if defined(USE_VK)
	//	One pass instead of D3D11's four: nothing here builds an API object, so
	//	there is no reason to split the walk by which state object it feeds.
	void UpdateVK(class vkState& state) const;
	void UpdateDesc(struct VK_SamplerDesc descArray[16], bool SamplerUsed[16],
	                int iBaseSamplerIndex) const;
#endif	//	USE_VK
#if defined(USE_DX10) || defined(USE_DX11)
	void UpdateState(dx10State& state) const;
	void UpdateDesc(D3D_RASTERIZER_DESC& desc) const;
	void UpdateDesc(D3D_DEPTH_STENCIL_DESC& desc) const;
	void UpdateDesc(D3D_BLEND_DESC& desc) const;
	void UpdateDesc(D3D_SAMPLER_DESC descArray[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT],
	                bool SamplerUsed[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT], int iBaseSamplerIndex) const;
#endif	//	USE_DX10
};
#endif
