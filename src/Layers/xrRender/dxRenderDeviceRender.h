#ifndef dxRenderDeviceRender_included
#define dxRenderDeviceRender_included
#pragma once

#ifndef _EDITOR
#if defined(USE_VK)
//	R5's device render implements IRenderDeviceRender directly rather than
//	deriving from dxRenderDeviceRender (whose method bodies are D3D and not in
//	the R5 build), so the Instance() cast below would read a member offset that
//	does not exist. The accessor returns the one CResourceManager R5 owns
//	(r5_resources(), defined with CRenderDeviceRenderR5).
class CResourceManager;
CResourceManager* r5_resources();
#define DEV r5_resources()
#else
#define DEV dxRenderDeviceRender::Instance().Resources
#endif
#else
	#define DEV EDevice.Resources
#endif

#ifndef _EDITOR

#include "..\..\Include\xrRender\RenderDeviceRender.h"
#include "xr_effgamma.h"

class CResourceManager;

class dxRenderDeviceRender : public IRenderDeviceRender
{
public:
	static dxRenderDeviceRender& Instance() { return *((dxRenderDeviceRender*)(&*Device.m_pRender)); }

	dxRenderDeviceRender();

	virtual void Copy(IRenderDeviceRender& _in);

	//	Gamma correction functions
	virtual void setGamma(float fGamma);
	virtual void setBrightness(float fGamma);
	virtual void setContrast(float fGamma);
	virtual void updateGamma();

	//void	gammaGenLUT(D3DGAMMARAMP &G) {m_Gamma.GenLUT(G);}

	//	Destroy
	virtual void OnDeviceDestroy(BOOL bKeepTextures);
	virtual void ValidateHW();
	virtual void DestroyHW();
	virtual void Reset(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2);
	//	Init
	virtual void SetupStates();
	virtual void OnDeviceCreate(LPCSTR shName);
	virtual void Create(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2, bool);
	virtual void SetupGPU(BOOL bForceGPU_SW, BOOL bForceGPU_NonPure, BOOL bForceGPU_REF);
	//	Overdraw
	virtual void overdrawBegin();
	virtual void overdrawEnd();

	//	Resources control
	virtual void DeferredLoad(BOOL E);
	virtual void ResourcesDeferredUpload();
	virtual void ResourcesDeferredUnload();
	virtual void ResourcesGetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps);
	virtual void ResourcesDestroyNecessaryTextures();
	virtual void ResourcesStoreNecessaryTextures();
	virtual void ResourcesDumpMemoryUsage();
	virtual void ResourcesPrefetchCreateTexture(LPCSTR name);

	//	HWSupport
	virtual bool HWSupportsShaderYUV2RGB();

	//	Device state
	virtual DeviceState GetDeviceState();
	virtual BOOL GetForceGPU_REF();
	virtual u32 GetCacheStatPolys();
	virtual void Begin();
	virtual void Clear();
	virtual void End();
	virtual void ClearTarget();
	virtual void SetCacheXform(Fmatrix& mView, Fmatrix& mProject);
	virtual void SetCacheXform_prev(Fmatrix& mView, Fmatrix& mProject);
	virtual void OnAssetsChanged();
	virtual bool SwitchOutputMonitor(HMONITOR hTargetMon, HWND hWnd, u32 g_screenmode, u32& vidModeW, u32& vidModeH);
	virtual void BindDebugSelectionShader();

public:
	CResourceManager* Resources;
	ref_shader m_WireShader;
	ref_shader m_SelectionShader;

private:

	CGammaControl m_Gamma;
};

#endif //ifndef _EDITOR


#endif	//	RenderDeviceRender_included
