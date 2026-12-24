#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/ResourceManager.h"

void fix_texture_name(LPSTR fn);

#ifndef _EDITOR
#include "../../xrEngine/render.h"
#endif

#include "../../xrEngine/tntQAVI.h"
#include "../../xrEngine/xrTheora_Surface.h"
#include "../xrRender/gifPlayer.h"

#include "../xrRender/dxRenderDeviceRender.h"

#include "StateManager/dx10ShaderResourceStateCache.h"

#ifdef USE_DX11
#include "../xrRender/TextureResidency.h"
#endif

#define		PRIORITY_HIGH	12
#define		PRIORITY_NORMAL	8
#define		PRIORITY_LOW	4

// CResourceManager::_CreateTexture queues brand-new textures' initial Load() through
// texture_load_queue() (ResourceManager.cpp) whenever the device is ready. apply_load()
// below reuses the same queue for evicted textures instead of calling Load() inline.

void resptrcode_texture::create(LPCSTR _name)
{
	PROF_EVENT("resptrcode_texture::create", PROF_CAT(Streaming));
	_set(DEV->_CreateTexture(_name));
}


//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CTexture::CTexture()
{
	pSurface = NULL;
	m_pSRView = NULL;
	pAVI = NULL;
	pTheora = NULL;
    gifPlayer = nullptr;
	desc_cache = 0;
	ZeroMemory(&desc, sizeof(desc));
	seqMSPF = 0;
	flags.load_state.store(lsUnloaded, std::memory_order_relaxed);
	flags.MemoryUsage.store(0, std::memory_order_relaxed);
	flags.bUser.store(false, std::memory_order_relaxed);
	flags.seqCycles.store(false, std::memory_order_relaxed);
	flags.bLoadedAsStaging.store(false, std::memory_order_relaxed);
	m_material = 1.0f;
	bind = xr_make_delegate(this, &CTexture::apply_load);
}

CTexture::~CTexture()
{
	// Leave the queue, or wait for the runner that already took this texture. Then let
	// an unload on another thread finish.
	texture_load_forget(this);
	while (is_loading())
		SwitchToThread();
	Unload();
#ifdef USE_DX11
	// Nothing is left of a swap, but its runner may still be on its way out
	texture_swap_cancel(this);
#endif

	// release external reference
	DEV->_DeleteTexture(this);
}

void CTexture::surface_set(ID3DBaseTexture* surf)
{
	wait_for_loading();
#ifdef USE_DX11
	// The surface no longer comes from the file, so a swap must not replace it
	{
		xrCriticalSectionGuard guard(texture_swap_lock);
		res_plain_2d.store(false, std::memory_order_relaxed);
	}
	texture_swap_cancel(this);
	xrCriticalSectionGuard guard(texture_swap_lock);
	// The new surface belongs to the caller
	res_bytes_track(this, 0);
#endif
	set_surface(surf);
}

void CTexture::set_surface(ID3DBaseTexture* surf)
{
	if (cName.size() && strstr(cName.c_str(), "$user$"))
		flags.bUser.store(true, std::memory_order_relaxed);
	if (surf) surf->AddRef();
	// The staging copy being replaced is not converted any more
	flags.bLoadedAsStaging.store(false, std::memory_order_relaxed);
	_RELEASE(pSurface);
	_RELEASE(m_pSRView);

	pSurface = surf;

	if (pSurface)
	{
		read_desc();

		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		if (D3D_RESOURCE_DIMENSION_TEXTURE2D == type)
		{
			D3D_SHADER_RESOURCE_VIEW_DESC ViewDesc;

			if (desc.MiscFlags & D3D_RESOURCE_MISC_TEXTURECUBE)
			{
				ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURECUBE;
				ViewDesc.TextureCube.MostDetailedMip = 0;
				ViewDesc.TextureCube.MipLevels = desc.MipLevels;
			}
			else
			{
				if (desc.SampleDesc.Count <= 1)
				{
					ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURE2D;
					ViewDesc.Texture2D.MostDetailedMip = 0;
					ViewDesc.Texture2D.MipLevels = desc.MipLevels;
				}
				else
				{
					ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURE2DMS;
					ViewDesc.Texture2D.MostDetailedMip = 0;
					ViewDesc.Texture2D.MipLevels = desc.MipLevels;
				}
			}

			ViewDesc.Format = DXGI_FORMAT_UNKNOWN;

			switch (desc.Format)
			{
			case DXGI_FORMAT_R24G8_TYPELESS:
				ViewDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				break;
			case DXGI_FORMAT_R32_TYPELESS:
				ViewDesc.Format = DXGI_FORMAT_R32_FLOAT;
				break;
			}

			// this would be supported by DX10.1 but is not needed for stalker
			// if( ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS )
			if ((desc.SampleDesc.Count <= 1) || (ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS))
				CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, &ViewDesc, &m_pSRView));
			else
				m_pSRView = 0;
		}
		else
			CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, NULL, &m_pSRView));
	}
}

// binds a resource through a view made for it, for buffers the default view cannot describe
void CTexture::view_set(ID3DBaseTexture* surf, ID3DShaderResourceView* view)
{
	surface_set(nullptr);
	if (!surf || !view)
		return;
	surf->AddRef();
	view->AddRef();
	pSurface = surf;
	m_pSRView = view;
	desc_update();
}

ID3DBaseTexture* CTexture::surface_get()
{
	wait_for_loading();
#ifdef USE_DX11
	// A surface that is copied is never applied, so this is its use
	dwLastUsedFrame = RDEVICE.dwFrame;
	stamp_bound();
	xrCriticalSectionGuard guard(texture_swap_lock);
#endif
	if (flags.bLoadedAsStaging.load(std::memory_order_acquire))
		ProcessStaging();

	if (pSurface) pSurface->AddRef();
	return pSurface;
}

void CTexture::PostLoad()
{
	if (pTheora) bind = xr_make_delegate(this, &CTexture::apply_theora);
	else if (pAVI) bind = xr_make_delegate(this, &CTexture::apply_avi);
	else if (!seqDATA.empty()) bind = xr_make_delegate(this, &CTexture::apply_seq);
	else if (gifPlayer) bind = xr_make_delegate(this, &CTexture::apply_gif);
	else bind = xr_make_delegate(this, &CTexture::apply_normal);
}

bool CTexture::apply_unloaded(u32 dwStage)
{
    if (is_loaded())
        return false;
    // Never loaded, or just dropped by EvictStalledTextures(). Load() ends up in
    // D3DX11CreateTextureFromMemory, which races the resource thread if run inline
    // here (this can run on the render thread mid-gameplay just as easily as on a
    // loading-screen thread during level load - neither is safe in the MT build).
    // Queue the (re)load the same way _CreateTexture() does for new textures instead.
    // texture_load_queue() only queues on Unloaded -> Queued: already queued or
    // loading, it does nothing; while Unloading it fails and a later frame retries.
#ifdef USE_DX11
    // A texture in a class is needed now that it is drawn, ahead of everything created
    // during play. So is a particle texture that waited for its first draw.
    const bool now = (ps_r__tex_res_budget && res_effective_class(this) != trc_legacy) || ::res_lazy_particle(this);
    const bool queued = texture_load_queue(this, now ? tlp_now : tlp_soon);
#else
    const bool queued = texture_load_queue(this);
#endif
    if (queued)
    {
#ifdef DEBUG
        Msg("* [TexReload] queued: %s", cName.c_str());
#endif // DEBUG
    }
    // Bind nothing for this draw (black for a frame) instead of stalling the render
    // thread. Once the queued Load() completes, PostLoad() re-points `bind` at the
    // real apply_* handler and subsequent calls stop landing here.
    bind_srv(dwStage, nullptr);
    return true;
}

void CTexture::apply_load(u32 dwStage)
{
    if (apply_unloaded(dwStage))
        return;

    PostLoad();
    if (bind == xr_make_delegate(this, &CTexture::apply_load))
    {
        // This should not happen - if bind is still apply_load, fall back to apply_normal
        // which will just apply the (potentially unloaded) surface
        apply_normal(dwStage);
    }
    else
    {
        bind(dwStage);
    }
};

void CTexture::ProcessStaging()
{
#ifdef USE_DX11
	xrCriticalSectionGuard guard(texture_swap_lock);
#endif
	VERIFY(pSurface);
	// Claim the conversion: of two threads that both saw bLoadedAsStaging, only the
	// one that clears it converts
	if (!flags.bLoadedAsStaging.exchange(false, std::memory_order_acq_rel))
		return;

	ID3DBaseTexture* pTargetSurface = 0;

	D3D_RESOURCE_DIMENSION type;
	pSurface->GetType(&type);

	switch (type)
	{
	case D3D_RESOURCE_DIMENSION_TEXTURE2D:
		{
			ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
			D3D_TEXTURE2D_DESC TexDesc;
			T->GetDesc(&TexDesc);
			TexDesc.Usage = D3D_USAGE_DEFAULT;
			TexDesc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			TexDesc.CPUAccessFlags = 0;

			T = 0;

			CHK_DX(HW.pDevice->CreateTexture2D( &TexDesc, // Texture desc
				NULL, // Initial data
				&T )); // [out] Texture

			pTargetSurface = T;
		}
		break;
	case D3D_RESOURCE_DIMENSION_TEXTURE3D:
		{
			ID3DTexture3D* T = (ID3DTexture3D*)pSurface;
			D3D_TEXTURE3D_DESC TexDesc;
			T->GetDesc(&TexDesc);
			TexDesc.Usage = D3D_USAGE_DEFAULT;
			TexDesc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			TexDesc.CPUAccessFlags = 0;

			T = 0;

			CHK_DX(HW.pDevice->CreateTexture3D( &TexDesc, // Texture desc
				NULL, // Initial data
				&T )); // [out] Texture

			pTargetSurface = T;
		}
		break;
	default:
		VERIFY(!"CTexture::ProcessStaging unsupported dimensions.");
	}

	HW.pContext->CopyResource(pTargetSurface, pSurface);
	/*
	for( int i=0; i<iNumSubresources; ++i)
	{
		HW.pDevice->CopySubresourceRegion(
			pTargetSurface,
			i,
			0,
			0,
			0,
			pSurface,
			i,
			0
			);
	}
	*/

	//	Check if texture was not copied _before_ it was converted.
	ULONG RefCnt = pSurface->Release();
	pSurface = 0;

	VERIFY(!RefCnt);

	set_surface(pTargetSurface);
#ifdef USE_DX11
	res_bytes_track(this, pTargetSurface ? flags.MemoryUsage.load(std::memory_order_relaxed) : 0);
#endif

	_RELEASE(pTargetSurface);
}

void CTexture::Apply(u32 dwStage)
{
	if (apply_unloaded(dwStage))
		return;
	dwLastUsedFrame = RDEVICE.dwFrame;
#ifdef USE_DX11
	stamp_bound();
	// Below the resolution the quality settings ask for and drawn, so ask for the rest. This
	// draw uses what is there.
	const u8 normal_lod = res_normal_lod.load(std::memory_order_relaxed);
	if (res_loaded_lod.load(std::memory_order_relaxed) > normal_lod &&
		res_pending_state.load(std::memory_order_relaxed) == tps_none)
	{
		// The stream pass orders and limits what a level texture gets once its demand is
		// known. One created low for having none waits for the next pass.
		const bool streamed = res_effective_class(this) == trc_level &&
			(res_stream_wanted.load(std::memory_order_relaxed) != 0xFF || res_created_low.load(std::memory_order_relaxed));
		if (!streamed)
			texture_swap_queue(this, normal_lod, tlp_now);
	}
#endif

	if (flags.bLoadedAsStaging.load(std::memory_order_acquire))
		ProcessStaging();

	bind_srv(dwStage, m_pSRView);
}

void CTexture::bind_srv(u32 dwStage, ID3DShaderResourceView* view)
{
	//if( !RImplementation.o.dx10_msaa )
	//   VERIFY( !((!pSurface)^(!m_pSRView)) );	//	Both present or both missing
	//else
	//{
	//if( ((!pSurface)^(!m_pSRView)) )
	//   return;
	//}

	if (dwStage < rstVertex) //	Pixel shader stage resources
	{
		//HW.pDevice->PSSetShaderResources(dwStage, 1, &m_pSRView);
		SRVSManager.SetPSResource(dwStage, view);
	}
	else if (dwStage < rstGeometry) //	Vertex shader stage resources
	{
		//HW.pDevice->VSSetShaderResources(dwStage-rstVertex, 1, &m_pSRView);
		SRVSManager.SetVSResource(dwStage - rstVertex, view);
	}
	else if (dwStage < rstHull) //	Geometry shader stage resources
	{
		//HW.pDevice->GSSetShaderResources(dwStage-rstGeometry, 1, &m_pSRView);
		SRVSManager.SetGSResource(dwStage - rstGeometry, view);
	}
#ifdef USE_DX11
	else if (dwStage < rstDomain) //	Geometry shader stage resources
	{
		SRVSManager.SetHSResource(dwStage - rstHull, view);
	}
	else if (dwStage < rstCompute) //	Geometry shader stage resources
	{
		SRVSManager.SetDSResource(dwStage - rstDomain, view);
	}
	else if (dwStage < rstInvalid) //	Geometry shader stage resources
	{
		SRVSManager.SetCSResource(dwStage - rstCompute, view);
	}
#endif
	else
		VERIFY("Invalid stage");
}

void CTexture::apply_theora(u32 dwStage)
{
	if (apply_unloaded(dwStage))
		return;
	if (pTheora->Update(m_play_time != 0xFFFFFFFF ? m_play_time : Device.dwTimeContinual))
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		R_ASSERT(D3D_RESOURCE_DIMENSION_TEXTURE2D == type);
		ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
		D3D_MAPPED_TEXTURE2D mapData;
		RECT rect;
		rect.left = 0;
		rect.top = 0;
		rect.right = pTheora->Width(true);
		rect.bottom = pTheora->Height(true);

		u32 _w = pTheora->Width(false);

		//R_CHK				(T2D->LockRect(0,&R,&rect,0));
#ifdef USE_DX11
		R_CHK(HW.pContext->Map(T2D, 0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#else
		R_CHK(T2D->Map(0,D3D_MAP_WRITE_DISCARD,0,&mapData));
#endif
		//R_ASSERT			(R.Pitch == int(pTheora->Width(false)*4));
		R_ASSERT(mapData.RowPitch == int(pTheora->Width(false)*4));
		int _pos = 0;
		pTheora->DecompressFrame((u32*)mapData.pData, _w - rect.right, _pos);
		VERIFY(u32(_pos) == rect.bottom*_w);
		//R_CHK				(T2D->UnlockRect(0));
#ifdef USE_DX11
		HW.pContext->Unmap(T2D, 0);
#else
		T2D->Unmap(0);
#endif
	}
	Apply(dwStage);
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::apply_avi(u32 dwStage)
{
	if (apply_unloaded(dwStage))
		return;
	if (pAVI->NeedUpdate())
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		R_ASSERT(D3D_RESOURCE_DIMENSION_TEXTURE2D == type);
		ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
		D3D_MAPPED_TEXTURE2D mapData;

		// AVI
		//R_CHK	(T2D->LockRect(0,&R,NULL,0));
#ifdef USE_DX11
		R_CHK(HW.pContext->Map(T2D, 0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#else
		R_CHK(T2D->Map(0,D3D_MAP_WRITE_DISCARD,0,&mapData));
#endif
		R_ASSERT(mapData.RowPitch == int(pAVI->m_dwWidth*4));
		BYTE* ptr;
		pAVI->GetFrame(&ptr);
		CopyMemory(mapData.pData, ptr, pAVI->m_dwWidth*pAVI->m_dwHeight*4);
		//R_CHK	(T2D->UnlockRect(0));
#ifdef USE_DX11
		HW.pContext->Unmap(T2D, 0);
#else
		T2D->Unmap(0);
#endif
	}
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
	Apply(dwStage);
};

void CTexture::apply_seq(u32 dwStage)
{
	if (apply_unloaded(dwStage))
		return;
	// SEQ
	u32 frame = Device.dwTimeContinual / seqMSPF; //Device.dwTimeGlobal
	u32 frame_data = seqDATA.size();
	if (flags.seqCycles.load(std::memory_order_relaxed))
	{
		u32 frame_id = frame % (frame_data * 2);
		if (frame_id >= frame_data) frame_id = (frame_data - 1) - (frame_id % frame_data);
		pSurface = seqDATA[frame_id];
		m_pSRView = m_seqSRView[frame_id];
	}
	else
	{
		u32 frame_id = frame % frame_data;
		pSurface = seqDATA[frame_id];
		m_pSRView = m_seqSRView[frame_id];
	}
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
	Apply(dwStage);
};

void CTexture::apply_gif(u32 dwStage)
{
	if (apply_unloaded(dwStage))
		return;
	if (gifPlayer->UpdateFrame())
	{
        const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
        R_ASSERT(gifFrame);

        pSurface = gifFrame->surface;
        m_pSRView = gifFrame->srv;
	}
	Apply(dwStage);
}

void CTexture::apply_normal(u32 dwStage)
{
	if (apply_unloaded(dwStage))
		return;
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
	Apply(dwStage);
};

void CTexture::Preload()
{
	if (!Core.ParamsData.test(ECoreParams::r4_dev))
	{
	// Store only on change so a Load() on a worker never writes it while bump_get() reads it
	shared_str bump = DEV->m_textures_description.GetBumpName(cName);
	if (!m_bumpmap.equal(bump)) m_bumpmap = bump;
	}
	m_material = DEV->m_textures_description.GetMaterial(cName);
}

bool CTexture::Load()
{
	PROF_EVENT("CTexture::Load", PROF_CAT(Streaming));

	// Claim: (Unloaded or Queued) -> Loading. Anything else means another Load() owns
	// or finished this texture, so return without touching it.
	u8 state = flags.load_state.load(std::memory_order_acquire);
	if (state != lsUnloaded && state != lsQueued)
		return false;
	if (!flags.load_state.compare_exchange_strong(state, lsLoading, std::memory_order_acq_rel))
		return false;
#ifdef USE_DX11
	res_level_deferred.store(false, std::memory_order_relaxed);
#endif

	desc_cache = 0;
	if (pSurface)
	{
		flags.load_state.store(lsLoaded, std::memory_order_release);
		return true;
	}

	flags.bUser.store(false, std::memory_order_relaxed);
	flags.MemoryUsage.store(0, std::memory_order_relaxed);
	if (0 == stricmp(*cName, "$null"))
	{
		flags.load_state.store(lsLoaded, std::memory_order_release);
		return true;
	}
	if (0 != strstr(*cName, "$user$"))
	{
		flags.bUser.store(true, std::memory_order_relaxed);
		flags.load_state.store(lsLoaded, std::memory_order_release);
		return true;
	}

	Preload();

	bool bCreateView = true;

	// Check for OGM
	string_path fn;
	if (FS.exist(fn, "$game_textures$", *cName, ".ogm"))
	{
		// AVI
		pTheora = xr_new<CTheoraSurface>();
		m_play_time = 0xFFFFFFFF;

		if (!pTheora->Load(fn))
		{
			xr_delete(pTheora);
			FATAL("Can't open video stream");
		}
		else
		{
			flags.MemoryUsage.store(pTheora->Width(true) * pTheora->Height(true) * 4, std::memory_order_relaxed);
			pTheora->Play(TRUE, Device.dwTimeContinual);

			// Now create texture
			ID3DTexture2D* pTexture = 0;
			u32 _w = pTheora->Width(false);
			u32 _h = pTheora->Height(false);

			//			HRESULT hrr = HW.pDevice->CreateTexture(
			//				_w, _h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pTexture, NULL );
			D3D_TEXTURE2D_DESC desc;
			desc.Width = _w;
			desc.Height = _h;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.SampleDesc.Quality = 0;
			desc.Usage = D3D_USAGE_DYNAMIC;
			desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
			desc.MiscFlags = 0;
			HRESULT hrr = HW.pDevice->CreateTexture2D(&desc, 0, &pTexture);

			pSurface = pTexture;
			if (FAILED(hrr))
			{
				FATAL("Invalid video stream");
				R_CHK(hrr);
				xr_delete(pTheora);
				pSurface = 0;
				m_pSRView = 0;
			}
			else
			{
				CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, 0, &m_pSRView));
			}
		}
	}
	else if (FS.exist(fn, "$game_textures$", *cName, ".avi"))
	{
		// AVI
		pAVI = xr_new<CAviPlayerCustom>();

		if (!pAVI->Load(fn))
		{
			xr_delete(pAVI);
			FATAL("Can't open video stream");
		}
		else
		{
			flags.MemoryUsage.store(pAVI->m_dwWidth * pAVI->m_dwHeight * 4, std::memory_order_relaxed);

			// Now create texture
			ID3DTexture2D* pTexture = 0;
			//HRESULT hrr = HW.pDevice->CreateTexture(
			//pAVI->m_dwWidth,pAVI->m_dwHeight,1,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,
			//	&pTexture,NULL
			//	);
			D3D_TEXTURE2D_DESC desc;
			desc.Width = pAVI->m_dwWidth;
			desc.Height = pAVI->m_dwHeight;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.SampleDesc.Quality = 0;
			desc.Usage = D3D_USAGE_DYNAMIC;
			desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
			desc.MiscFlags = 0;
			HRESULT hrr = HW.pDevice->CreateTexture2D(&desc, 0, &pTexture);

			pSurface = pTexture;
			if (FAILED(hrr))
			{
				FATAL("Invalid video stream");
				R_CHK(hrr);
				xr_delete(pAVI);
				pSurface = 0;
				m_pSRView = 0;
			}
			else
			{
				CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, 0, &m_pSRView));
			}
		}
	}
	else if (FS.exist(fn, "$game_textures$", *cName, ".seq"))
	{
		// Sequence
		string256 buffer;
		IReader* _fs = FS.r_open(fn);

		flags.seqCycles.store(false, std::memory_order_relaxed);
		_fs->r_string(buffer, sizeof(buffer));
		if (0 == stricmp(buffer, "cycled"))
		{
			flags.seqCycles.store(true, std::memory_order_relaxed);
			_fs->r_string(buffer, sizeof(buffer));
		}
		u32 fps = atoi(buffer);
		seqMSPF = 1000 / fps;

		// Resolved name of each seqDATA entry. A frame file that repeats is loaded once:
		// later entries share its surface and view, each holding its own reference, so
		// Unload() still releases every entry once. MemoryUsage counts it once.
		xr_vector<shared_str> seq_names;
		while (!_fs->eof())
		{
			_fs->r_string(buffer, sizeof(buffer));
			_Trim(buffer);
			if (buffer[0])
			{
				string_path resolved;
				xr_strcpy(resolved, buffer);
				fix_texture_name(resolved);
				xr_strlwr(resolved);
				const shared_str name = resolved;

				const auto it = std::find(seq_names.begin(), seq_names.end(), name);
				if (it != seq_names.end())
				{
					const size_t first = it - seq_names.begin();
					seqDATA.push_back(seqDATA[first]);
					seqDATA.back()->AddRef();
					m_seqSRView.push_back(m_seqSRView[first]);
					if (m_seqSRView.back())
						m_seqSRView.back()->AddRef();
					seq_names.push_back(name);
					continue;
				}

				// Load another texture
				u32 mem = 0;
				pSurface = ::RImplementation.texture_load(buffer, mem);
				if (pSurface)
				{
					// pSurface->SetPriority	(PRIORITY_LOW);
					seqDATA.push_back(pSurface);
					m_seqSRView.push_back(0);
					HW.pDevice->CreateShaderResourceView(seqDATA.back(), NULL, &m_seqSRView.back());
					flags.MemoryUsage.fetch_add(mem, std::memory_order_relaxed);
					seq_names.push_back(name);
				}
			}
		}
		pSurface = 0;
		FS.r_close(_fs);
	}
    else if (FS.exist(fn, "$game_textures$", *cName, ".gif"))
    {
        gifPlayer = xr_new<CGIFAnimationPlayer>();
        if (!gifPlayer->Load(fn))
        {
            xr_delete(gifPlayer);
            pSurface = nullptr;
            m_pSRView = nullptr;
        }
        else
        {
            flags.MemoryUsage.store(gifPlayer->GetUsedMemory(), std::memory_order_relaxed);

            gifPlayer->Play();

            const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
            pSurface = gifFrame->surface;
            m_pSRView = gifFrame->srv;
        }
    }
	else
	{
		// Normal texture
		u32 mem = 0;
		//pSurface = ::RImplementation.texture_load	(*cName,mem);
#ifdef USE_DX11
		int lod_floor = res_floor_lod(this);
		const u8 create_lod = res_create_lod.exchange(0xFF, std::memory_order_relaxed);
		if (create_lod != 0xFF && res_effective_class(this) == trc_level)
			lod_floor = create_lod;
		texture_load_info info;
		pSurface = ::RImplementation.texture_load(*cName, mem, true, -1, &info, lod_floor);
		mips_full = u8(_min(info.mips_full, 255u));
		max_lod = u8(_min(info.max_lod, 255u));
		res_loaded_lod.store(u8(info.lod), std::memory_order_relaxed);
		// What a plain load gives, which can be less than the settings ask for
		res_created_low.store(info.lod > info.normal_lod, std::memory_order_relaxed);
		res_normal_lod.store(u8(_min(info.normal_lod, _max(info.max_lod, info.lod))), std::memory_order_relaxed);
		res_promote_futile.store(0xFF, std::memory_order_relaxed);
		res_plain_2d.store(pSurface && !info.cube && info.depth == 1 && info.array_size == 1,
			std::memory_order_relaxed);
#else
		pSurface = ::RImplementation.texture_load(*cName, mem, true);
#endif

		const bool staging = GetUsage() == D3D_USAGE_STAGING;
		if (staging)
			bCreateView = false;

		// Calc memory usage and preload into vid-mem
		if (pSurface)
		{
			// pSurface->SetPriority	(PRIORITY_NORMAL);
			flags.MemoryUsage.store(mem, std::memory_order_relaxed);
		}
		if (staging)
			flags.bLoadedAsStaging.store(true, std::memory_order_release);
		
		if (pSurface && bCreateView)
			CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, NULL, &m_pSRView));
	}
	PostLoad();
#ifdef USE_DX11
	store_size();
	// More than one surface, or a player: only the frame clock handles these
	if (pTheora || pAVI || gifPlayer || !seqDATA.empty())
		res_class.store(trc_legacy, std::memory_order_relaxed);
	// A staging copy is in system memory. ProcessStaging() counts it once it is on the GPU.
	res_bytes_track(this, flags.bLoadedAsStaging.load(std::memory_order_relaxed)
		? 0 : flags.MemoryUsage.load(std::memory_order_relaxed));
	loaded_once.store(true, std::memory_order_relaxed);
	if (res_stamp_arrival.exchange(false, std::memory_order_relaxed))
		bound_frame.store(Device.dwFrame, std::memory_order_relaxed);
#endif
	// Publishes pSurface, m_pSRView and the rest to every acquire load of the state
	flags.load_state.store(lsLoaded, std::memory_order_release);
	return true;
}

void CTexture::Unload()
{
	// Claim the teardown: Loaded -> Unloading. Fails if not loaded, if a load is queued
	// or running, or if another Unload() won: nothing to do (eviction retries on a
	// later pass). While Unloading, try_queue() fails and waiters spin, so nothing
	// reads or rewrites the resources released below.
	u8 loaded = lsLoaded;
	if (!flags.load_state.compare_exchange_strong(loaded, lsUnloading, std::memory_order_acq_rel))
		return;
#ifdef USE_DX11
	texture_swap_cancel(this);
	xrCriticalSectionGuard guard(texture_swap_lock);
	// Under the lock: ProcessStaging() on another thread may just have counted it
	res_bytes_track(this, 0);
	res_plain_2d.store(false, std::memory_order_relaxed);
	res_loaded_lod.store(0, std::memory_order_relaxed);
	res_normal_lod.store(0, std::memory_order_relaxed);
#endif
#ifdef DEBUG
	string_path				msg_buff;
	xr_sprintf				(msg_buff,sizeof(msg_buff),"* Unloading texture [%s] pSurface RefCount=",cName.c_str());
#endif // DEBUG

	//.	if (flags.bLoaded)		Msg		("* Unloaded: %s",cName.c_str());

	flags.bLoadedAsStaging.store(false, std::memory_order_relaxed);
	if (!seqDATA.empty())
	{
		for (u32 I = 0; I < seqDATA.size(); I++)
		{
			_RELEASE(seqDATA[I]);
			_RELEASE(m_seqSRView[I]);
		}
		seqDATA.clear();
		m_seqSRView.clear();
		pSurface = 0;
		m_pSRView = 0;
	}

    if (gifPlayer)
    {
        xr_delete(gifPlayer);
        pSurface = nullptr;
        m_pSRView = nullptr;
    }

#ifdef DEBUG
	_SHOW_REF		(msg_buff, pSurface);
#endif // DEBUG
	_RELEASE(pSurface);
	_RELEASE(m_pSRView);

	xr_delete(pAVI);
	xr_delete(pTheora);

	bind = xr_make_delegate(this, &CTexture::apply_load);
	// Publishes the released state; a reload can be queued from here on
	flags.load_state.store(lsUnloaded, std::memory_order_release);
}

#ifdef USE_DX11
void CTexture::store_size()
{
	if (!pSurface)
		return;
	D3D_RESOURCE_DIMENSION type;
	pSurface->GetType(&type);
	if (type != D3D_RESOURCE_DIMENSION_TEXTURE2D)
		return;
	D3D_TEXTURE2D_DESC top;
	static_cast<ID3DTexture2D*>(pSurface)->GetDesc(&top);
	res_width.store(top.Width, std::memory_order_relaxed);
	res_height.store(top.Height, std::memory_order_relaxed);
	res_mips.store(top.MipLevels, std::memory_order_relaxed);
	res_format.store(u32(top.Format), std::memory_order_relaxed);
	res_size_valid.store(true, std::memory_order_release);
}

bool CTexture::res_load_pending(u8 lod)
{
	u32 mem = 0;
	texture_load_info info;
	ID3DBaseTexture* surface = ::RImplementation.texture_load(*cName, mem, false, int(lod), &info);
	if (!surface)
		return false;
	ID3DShaderResourceView* view = nullptr;
	if (info.cube || info.depth != 1 || info.array_size != 1 ||
		FAILED(HW.pDevice->CreateShaderResourceView(surface, NULL, &view)))
	{
		_RELEASE(surface);
		return false;
	}
	res_pending_surface = surface;
	res_pending_srv = view;
	res_pending_lod = u8(info.lod);
	res_pending_mem = mem;
	return true;
}

void CTexture::res_release_pending()
{
	_RELEASE(res_pending_surface);
	_RELEASE(res_pending_srv);
	texture_swap_state(this, tps_none);
}

void CTexture::res_swap_pending()
{
	const u8 live_lod = res_loaded_lod.load(std::memory_order_relaxed);
	// Being unloaded, or its surface was replaced: nothing to swap into
	if (!is_loaded() || !res_plain_2d.load(std::memory_order_relaxed))
	{
		res_release_pending();
		return;
	}
	if (res_pending_lod == live_lod)
	{
		if (res_pending_target < live_lod)
			res_promote_futile.store(live_lod, std::memory_order_relaxed);
		res_release_pending();
		return;
	}
	// A staging copy that was never drawn is replaced, not converted
	flags.bLoadedAsStaging.store(false, std::memory_order_relaxed);
	std::swap(pSurface, res_pending_surface);
	std::swap(m_pSRView, res_pending_srv);
	flags.MemoryUsage.store(res_pending_mem, std::memory_order_relaxed);
	res_bytes_track(this, res_pending_mem);
	res_loaded_lod.store(res_pending_lod, std::memory_order_relaxed);
	if (res_pending_lod > live_lod || res_pending_lod <= res_normal_lod.load(std::memory_order_relaxed))
		res_created_low.store(false, std::memory_order_relaxed);
	res_promote_futile.store(0xFF, std::memory_order_relaxed);
	if (res_pending_lod < live_lod)
		res_promote_frame.store(RDEVICE.dwFrame, std::memory_order_relaxed);
	read_desc();
	store_size();
	// The old pair. The context keeps its own reference to a bound view.
	res_release_pending();
}
#endif

void CTexture::desc_update()
{
	wait_for_loading();
#ifdef USE_DX11
	xrCriticalSectionGuard guard(texture_swap_lock);
#endif
	read_desc();
}

void CTexture::read_desc()
{
	desc_cache = pSurface;
	if (pSurface)
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		if (D3D_RESOURCE_DIMENSION_TEXTURE2D == type)
		{
			ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
			T->GetDesc(&desc);
		}
	}
}

D3D_USAGE CTexture::GetUsage()
{
	D3D_USAGE res = D3D_USAGE_DEFAULT;

	if (pSurface)
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		switch (type)
		{
		case D3D_RESOURCE_DIMENSION_TEXTURE1D:
			{
				ID3DTexture1D* T = (ID3DTexture1D*)pSurface;
				D3D_TEXTURE1D_DESC descr;
				T->GetDesc(&descr);
				res = descr.Usage;
			}
			break;

		case D3D_RESOURCE_DIMENSION_TEXTURE2D:
			{
				ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
				D3D_TEXTURE2D_DESC descr;
				T->GetDesc(&descr);
				res = descr.Usage;
			}
			break;

		case D3D_RESOURCE_DIMENSION_TEXTURE3D:
			{
				ID3DTexture3D* T = (ID3DTexture3D*)pSurface;
				D3D_TEXTURE3D_DESC descr;
				T->GetDesc(&descr);
				res = descr.Usage;
			}
			break;

		default:
			VERIFY(!"Unknown texture format???");
		}
	}

	return res;
}

void CTexture::video_Play(BOOL looped, u32 _time)
{
	wait_for_loading();
	if (pTheora) pTheora->Play(looped, (_time != 0xFFFFFFFF) ? (m_play_time = _time) : Device.dwTimeContinual);
}

void CTexture::video_Pause(BOOL state)
{
	wait_for_loading();
	if (pTheora) pTheora->Pause(state);
}

void CTexture::video_Stop()
{
	wait_for_loading();
	if (pTheora) pTheora->Stop();
}

BOOL CTexture::video_IsPlaying()
{
	wait_for_loading();
	return (pTheora) ? pTheora->IsPlaying() : FALSE;
}
