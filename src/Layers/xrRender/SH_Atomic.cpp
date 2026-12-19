#include "stdafx.h"
#pragma hdrstop

#include "sh_atomic.h"
#include "ResourceManager.h"

#include "dxRenderDeviceRender.h"

#if defined(USE_VK)
//	Vulkan counterpart of _RELEASE for the six shader stages. All of these run at
//	resource-manager teardown, after the frame loop has stopped; the device idle
//	wait that makes that safe belongs to the shutdown path, not here.
//	Goes through VK_HW::DestroyShaderModule rather than vkDestroyShaderModule so
//	the module's identity record and every pipeline built from it are retired
//	with it: a later module handed the same recycled handle value must not find
//	either (see VK_HW::ModuleUid / VK_PipelineManager::PurgeModule).
IC void vk_release_shader(VkShaderModule& sh)
{
	//	The device check is not paranoia: static ref_shader caches (the UI
	//	shader map among them) die after DestroyHW, and destroying a module on
	//	a destroyed device is undefined. Their modules were already freed when
	//	the device went down; dropping the stale handle is all that is left.
	if (sh != VK_NULL_HANDLE && HWVK.device != VK_NULL_HANDLE)
		HWVK.DestroyShaderModule(sh);
	sh = VK_NULL_HANDLE;
}
#endif	//	USE_VK

// Atomic
//SVS::~SVS								()			{	_RELEASE(vs);		dxRenderDeviceRender::Instance().Resources->_DeleteVS			(this);	}
//SPS::~SPS								()			{	_RELEASE(ps);		dxRenderDeviceRender::Instance().Resources->_DeletePS			(this);	}
//SState::~SState							()			{	_RELEASE(state);	dxRenderDeviceRender::Instance().Resources->_DeleteState		(this);	}
//SDeclaration::~SDeclaration				()			{	_RELEASE(dcl);		dxRenderDeviceRender::Instance().Resources->_DeleteDecl		(this);	}

///////////////////////////////////////////////////////////////////////
//	SVS
SVS::SVS() :
	vs(0)
#if defined(USE_DX10) || defined(USE_DX11)
//	,signature(0)
#endif	//	USE_DX10
{
	;
}


SVS::~SVS()
{
#if defined(USE_VK)
	if (!unmanaged)
#endif	//	USE_VK
	DEV->_DeleteVS(this);
#if defined(USE_DX10) || defined(USE_DX11)
	//_RELEASE(signature);
	//	Now it is release automatically
#endif	//	USE_DX10
#if defined(USE_VK)
	vk_release_shader(vs);
#else
	_RELEASE(vs);
#endif	//	USE_VK
}


///////////////////////////////////////////////////////////////////////
//	SPS
SPS::~SPS()
{
#if defined(USE_VK)
	vk_release_shader(ps);
#else
	_RELEASE(ps);
#endif	//	USE_VK
	DEV->_DeletePS(this);
}

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
///////////////////////////////////////////////////////////////////////
//	SGS
SGS::~SGS()
{
#if defined(USE_VK)
	vk_release_shader(gs);
#else
	_RELEASE(gs);
#endif	//	USE_VK
	DEV->_DeleteGS(this);
}

#	if defined(USE_DX11) || defined(USE_VK)
SHS::~SHS()
{
#if defined(USE_VK)
	vk_release_shader(sh);
#else
	_RELEASE(sh);
#endif	//	USE_VK
	DEV->_DeleteHS(this);
}

SDS::~SDS()
{
#if defined(USE_VK)
	vk_release_shader(sh);
#else
	_RELEASE(sh);
#endif	//	USE_VK
	DEV->_DeleteDS(this);
}

SCS::~SCS()
{
#if defined(USE_VK)
	vk_release_shader(sh);
#else
	_RELEASE(sh);
#endif	//	USE_VK
	DEV->_DeleteCS(this);
}
#	endif

#if !defined(USE_VK)
///////////////////////////////////////////////////////////////////////
//	SInputSignature
SInputSignature::SInputSignature(ID3DBlob* pBlob)
{
	VERIFY(pBlob);
	signature = pBlob;
	signature->AddRef();
};

SInputSignature::~SInputSignature()
{
	_RELEASE(signature);
	DEV->_DeleteInputSignature(this);
}
#endif	//	!USE_VK
#endif	//	USE_DX10

///////////////////////////////////////////////////////////////////////
//	SState
SState::~SState()
{
	_RELEASE(state);
	DEV->_DeleteState(this);
}

///////////////////////////////////////////////////////////////////////
//	SDeclaration
SDeclaration::~SDeclaration()
{
	DEV->_DeleteDecl(this);
#if defined(USE_DX10) || defined(USE_DX11)
	xr_map<ID3DBlob*, ID3DInputLayout*>::iterator iLayout;
	iLayout = vs_to_layout.begin();
	for (; iLayout != vs_to_layout.end(); ++iLayout)
	{
		//	Release vertex layout
		_RELEASE(iLayout->second);
	}
#elif defined(USE_VK)
	//	No per-declaration object to release: the vertex input state is baked
	//	into the pipeline and freed with it. Pipelines are keyed on vk_uid, not
	//	this object's address, so none of them can match a later declaration
	//	that reuses the allocation.
#else	//	USE_DX10
	//	Release vertex layout
	_RELEASE(dcl);
#endif	//	USE_DX10
}
