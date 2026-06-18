#include "stdafx.h"
#pragma hdrstop

CBackend RCache;

// Device dependance
void CBackend::OnDeviceCreate()
{
	InitDebugDraw();

	// invalidate caching
	Invalidate();
}

void CBackend::OnDeviceDestroy()
{
	DestroyDebugDraw();

#if defined(USE_DX10) || defined(USE_DX11)
	// Destroy state managers
	StateManager.Reset();
	RSManager.ClearStateArray();
	DSSManager.ClearStateArray();
	BSManager.ClearStateArray();
	SSManager.ClearStateArray();
#endif
}
