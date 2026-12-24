#ifndef RenderDeviceRender_included
#define RenderDeviceRender_included
#pragma once

class IRenderDeviceRender
{
public:
	enum DeviceState
	{
		dsOK = 0,
		dsLost,
		dsNeedReset
	};

public:
	virtual ~IRenderDeviceRender() { ; }
	virtual void Copy(IRenderDeviceRender& _in) = 0;

	//	Gamma correction functions
	virtual void setGamma(float fGamma) = 0;
	virtual void setBrightness(float fGamma) = 0;
	virtual void setContrast(float fGamma) = 0;
	virtual void updateGamma() = 0;

	//	Destroy
	virtual void OnDeviceDestroy(BOOL bKeepTextures) = 0;
	virtual void ValidateHW() = 0;
	virtual void DestroyHW() = 0;
	virtual void Reset(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2) = 0;
	//	Init
	virtual void SetupStates() = 0;
	virtual void OnDeviceCreate(LPCSTR shName) = 0;
	virtual void Create(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2, bool) = 0;
	virtual void SetupGPU(BOOL bForceGPU_SW, BOOL bForceGPU_NonPure, BOOL bForceGPU_REF) = 0;
	//	Overdraw
	virtual void overdrawBegin() = 0;
	virtual void overdrawEnd() = 0;

	//	Resources control
	virtual void DeferredLoad(BOOL E) = 0;
	virtual void ResourcesDeferredUpload() = 0;
	virtual void ResourcesDeferredUnload() = 0;
	virtual void ResourcesGetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps) = 0;
	virtual void ResourcesDestroyNecessaryTextures() = 0;
	virtual void ResourcesStoreNecessaryTextures() = 0;
	virtual void ResourcesDumpMemoryUsage() = 0;
	virtual void ResourcesPrefetchCreateTexture(LPCSTR name) = 0;
	// Creates the texture and asks for its load: 0 needed now, 1 soon, 2 in the background
	virtual void ResourcesPrefetchTexture(LPCSTR name, int priority) = 0;
	// Much video memory is about to be needed. No effect without the texture budget.
	virtual void ResourcesPressureHint(LPCSTR reason) = 0;
	virtual void ResourcesLevelLoadStart() = 0;
	// The loading screen waits for the first view's textures (DX11)
	virtual bool ResourcesSettleHold() = 0;
	// A script's wait for urgent texture loads, polled with ResourcesSettled()
	virtual void ResourcesSettleBegin(LPCSTR reason, u32 timeout_ms) = 0;
	virtual bool ResourcesSettled() = 0;

	//	HWSupport
	virtual bool HWSupportsShaderYUV2RGB() = 0;

	//	Device state
	virtual DeviceState GetDeviceState() = 0;
	virtual BOOL GetForceGPU_REF() = 0;
	virtual u32 GetCacheStatPolys() = 0;
	virtual void Begin() = 0;
	virtual void Clear() = 0;
	virtual void End() = 0;
	virtual void ClearTarget() = 0;
	virtual void SetCacheXform(Fmatrix& mView, Fmatrix& mProject) = 0;
	virtual void SetCacheXform_prev(Fmatrix& mView, Fmatrix& mProject) = 0;
	virtual void OnAssetsChanged() = 0;

	virtual bool SwitchOutputMonitor(HMONITOR hTargetMon, HWND hWnd, u32 g_screenmode, u32& vidModeW, u32& vidModeH) { return false; }
};

#endif	//	RenderDeviceRender_included
