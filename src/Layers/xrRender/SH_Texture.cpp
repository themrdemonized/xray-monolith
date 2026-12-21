#include "stdafx.h"
#pragma hdrstop

#include "ResourceManager.h"

void fix_texture_name(LPSTR fn);

#ifndef _EDITOR
#include "../../xrEngine/render.h"
#endif

#include "../../xrEngine/tntQAVI.h"
#include "../../xrEngine/xrTheora_Surface.h"
#include "gifPlayer.h"

#include "dxRenderDeviceRender.h"

#define		PRIORITY_HIGH	12
#define		PRIORITY_NORMAL	8
#define		PRIORITY_LOW	4

extern xr_task_group textures_load_tasks;

void resptrcode_texture::create(LPCSTR _name)
{
	_set(DEV->_CreateTexture(_name)._get());
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CTexture::CTexture()
{
	pSurface = NULL;
	pAVI = NULL;
	pTheora = NULL;
    gifPlayer = nullptr;
	desc_cache = 0;
	ZeroMemory(&desc, sizeof(desc));
	seqMSPF = 0;
	flags.MemoryUsage = 0;
	flags.bUser = false;
	flags.seqCycles = FALSE;
	m_material = 1.0f;
	bind = xr_make_delegate(this, &CTexture::apply_load);
}

CTexture::~CTexture()
{
	Unload();

	// release external reference
	DEV->_DeleteTexture(this);
}

void CTexture::surface_set(ID3DBaseTexture* surf)
{
    load_state.publish([this, surf]()
    {
        surface_set_impl(surf);
        PostLoad();
    });
}

// The caller owns a load-state operation or holds its guard.
void CTexture::surface_set_impl(ID3DBaseTexture* surf)
{
	if (cName.size() && strstr(cName.c_str(), "$user$"))
		flags.bUser = true;
	if (surf) surf->AddRef();

	_RELEASE(pSurface);

	pSurface = surf;
}

ID3DBaseTexture* CTexture::surface_get()
{
	wait_for_loading();
	if (pSurface) pSurface->AddRef();
	return pSurface;
}

bool CTexture::surface_get_if_loaded(ID3DBaseTexture*& surface)
{
    surface = nullptr;
    return load_state.with_loaded([this, &surface]()
    {
        surface = pSurface;
        if (surface) surface->AddRef();
    });
}

bool CTexture::surface_set_if_loaded(ID3DBaseTexture* surface)
{
    return load_state.with_loaded([this, surface]() { surface_set_impl(surface); });
}

bool CTexture::surface_copy_if_loaded(CTexture* source)
{
    QueueLoad();
    ID3DBaseTexture* surface = nullptr;
    if (source && !source->surface_get_if_loaded(surface))
    {
        source->QueueLoad();
        return false;
    }
    const bool copied = surface_set_if_loaded(surface);
    _RELEASE(surface);
    return copied;
}

bool CTexture::surface_copy_pair_if_loaded(CTexture* target0, CTexture* target1, CTexture* source0, CTexture* source1)
{
    if (!target0 || !target1 || target0 == target1) return false;
    target0->QueueLoad();
    target1->QueueLoad();
    ID3DBaseTexture* surface0 = nullptr;
    ID3DBaseTexture* surface1 = nullptr;
    const bool ready0 = !source0 || source0->surface_get_if_loaded(surface0);
    const bool ready1 = !source1 || source1->surface_get_if_loaded(surface1);
    if (!ready0) source0->QueueLoad();
    if (!ready1) source1->QueueLoad();
    bool copied = false;
    if (ready0 && ready1)
        copied = target0->load_state.with_loaded_pair(target1->load_state, [&]()
        {
            target0->surface_set_impl(surface0);
            target1->surface_set_impl(surface1);
        });
    _RELEASE(surface0);
    _RELEASE(surface1);
    return copied;
}

void CTexture::PostLoad()
{
	if (pTheora) bind = xr_make_delegate(this, &CTexture::apply_theora);
	else if (pAVI) bind = xr_make_delegate(this, &CTexture::apply_avi);
	else if (!seqDATA.empty()) bind = xr_make_delegate(this, &CTexture::apply_seq);
	else if (gifPlayer) bind = xr_make_delegate(this, &CTexture::apply_gif);
	else bind = xr_make_delegate(this, &CTexture::apply_normal);
}

void CTexture::apply_load(u32 dwStage)
{
    if (!IsLoaded()) Load();
    else PostLoad();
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

void CTexture::apply_theora(u32 dwStage)
{
	wait_for_loading();
	if (pTheora->Update(m_play_time != 0xFFFFFFFF ? m_play_time : RDEVICE.dwTimeContinual))
	{
		R_ASSERT(D3DRTYPE_TEXTURE == pSurface->GetType());
		ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
		D3DLOCKED_RECT R;
		RECT rect;
		rect.left = 0;
		rect.top = 0;
		rect.right = pTheora->Width(true);
		rect.bottom = pTheora->Height(true);

		u32 _w = pTheora->Width(false);

		R_CHK(T2D->LockRect(0,&R,&rect,0));
		R_ASSERT(R.Pitch == int(pTheora->Width(false)*4));
		int _pos = 0;
		pTheora->DecompressFrame((u32*)R.pBits, _w - rect.right, _pos);
		VERIFY(u32(_pos) == rect.bottom*_w);
		R_CHK(T2D->UnlockRect(0));
	}
	CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::apply_avi(u32 dwStage)
{
	wait_for_loading();
	if (pAVI->NeedUpdate())
	{
		R_ASSERT(D3DRTYPE_TEXTURE == pSurface->GetType());
		ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;

		// AVI
		D3DLOCKED_RECT R;
		R_CHK(T2D->LockRect(0,&R,NULL,0));
		R_ASSERT(R.Pitch == int(pAVI->m_dwWidth*4));
		//		R_ASSERT(pAVI->DecompressFrame((u32*)(R.pBits)));
		BYTE* ptr;
		pAVI->GetFrame(&ptr);
		CopyMemory(R.pBits, ptr, pAVI->m_dwWidth*pAVI->m_dwHeight*4);
		//		R_ASSERT(pAVI->GetFrame((BYTE*)(&R.pBits)));

		R_CHK(T2D->UnlockRect(0));
	}
	CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::apply_seq(u32 dwStage)
{
	wait_for_loading();
	// SEQ
	u32 frame = RDEVICE.dwTimeContinual / seqMSPF; //RDEVICE.dwTimeGlobal
	u32 frame_data = seqDATA.size();
	if (flags.seqCycles)
	{
		u32 frame_id = frame % (frame_data * 2);
		if (frame_id >= frame_data) frame_id = (frame_data - 1) - (frame_id % frame_data);
		pSurface = seqDATA[frame_id];
	}
	else
	{
		u32 frame_id = frame % frame_data;
		pSurface = seqDATA[frame_id];
	}
	CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::apply_gif(u32 dwStage)
{
    wait_for_loading();
    if (gifPlayer->UpdateFrame())
    {
        const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
        R_ASSERT(gifFrame);

        pSurface = gifFrame->surface;
    }
    CHK_DX(HW.pDevice->SetTexture(dwStage, pSurface));
}

void CTexture::apply_normal(u32 dwStage)
{
	wait_for_loading();
	dwLastUsedFrame = Device.dwFrame;
	CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::Preload()
{
	// Store only on change so a Load() on a worker never writes it while bump_get() reads it
	shared_str bump = DEV->m_textures_description.GetBumpName(cName);
	if (!m_bumpmap.equal(bump)) m_bumpmap = bump;
	m_material = DEV->m_textures_description.GetMaterial(cName);
}

void CTexture::QueueLoad()
{
    load_state.queue(ref_texture(this), [](const auto& request)
    {
        const DWORD caller_thread = GetCurrentThreadId();
        textures_load_tasks.run([request, caller_thread]()
        {
            if (caller_thread != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
            request->load([&request]() { request->owner->LoadImpl(); });
        });
    });
}

void CTexture::Load()
{
    load_state.load([this]() { LoadImpl(); });
}

void CTexture::LoadImpl()
{
	PROF_EVENT("CTexture::Load", PROF_CAT(Streaming));

	desc_cache = 0;
	if (pSurface)
	{
		return;
	}

	flags.bUser = false;
	flags.MemoryUsage = 0;
	if (0==_stricmp(*cName,"$null"))
	{
		return;
	}
	if (0!=strstr(*cName,"$user$"))	
	{
		flags.bUser	= true;
		return;
	}

	Preload();
	//#ifndef		DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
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
				flags.MemoryUsage = pTheora->Width(true) * pTheora->Height(true) * 4;
				BOOL bstop_at_end = (0 != strstr(cName.c_str(), "intro\\")) || (0 != strstr(cName.c_str(), "outro\\"));
				pTheora->Play(!bstop_at_end, RDEVICE.dwTimeContinual);

				// Now create texture
				ID3DTexture2D* pTexture = 0;
				u32 _w = pTheora->Width(false);
				u32 _h = pTheora->Height(false);

				HRESULT hrr = HW.pDevice->CreateTexture(
					_w, _h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pTexture, NULL);

				pSurface = pTexture;
				if (FAILED(hrr))
				{
					FATAL("Invalid video stream");
					R_CHK(hrr);
					xr_delete(pTheora);
					pSurface = 0;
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
				flags.MemoryUsage = pAVI->m_dwWidth * pAVI->m_dwHeight * 4;

				// Now create texture
				ID3DTexture2D* pTexture = 0;
				HRESULT hrr = HW.pDevice->CreateTexture(
					pAVI->m_dwWidth, pAVI->m_dwHeight, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
					&pTexture,NULL
				);
				pSurface = pTexture;
				if (FAILED(hrr))
				{
					FATAL("Invalid video stream");
					R_CHK(hrr);
					xr_delete(pAVI);
					pSurface = 0;
				}
			}
		}
		else if (FS.exist(fn, "$game_textures$", *cName, ".seq"))
		{
			// Sequence
			string256 buffer;
			IReader* _fs = FS.r_open(fn);

			flags.seqCycles = FALSE;
			_fs->r_string(buffer, sizeof(buffer));
			if (0 == stricmp(buffer, "cycled"))
			{
				flags.seqCycles = TRUE;
				_fs->r_string(buffer, sizeof(buffer));
			}
			u32 fps = atoi(buffer);
			seqMSPF = 1000 / fps;

			// Resolved name of each seqDATA entry. A frame file that repeats is loaded
			// once: later entries share its surface, each holding its own reference, so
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
						seqDATA.push_back(seqDATA[it - seq_names.begin()]);
						seqDATA.back()->AddRef();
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
						flags.MemoryUsage += mem;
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
            }
            else
            {
                flags.MemoryUsage = gifPlayer->GetUsedMemory();

                gifPlayer->Play();

                const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
                pSurface = gifFrame->surface;
            }
        }
		else
		{
			// Normal texture
			u32 mem = 0;
			pSurface = ::RImplementation.texture_load(*cName, mem);

			// Calc memory usage and preload into vid-mem
			if (pSurface)
			{
				// pSurface->SetPriority	(PRIORITY_NORMAL);
				flags.MemoryUsage = mem;
			}
		}
		//#endif
	}
	PostLoad();
}

void CTexture::Unload()
{
    load_state.unload([this]() { UnloadImpl(); });
}

bool CTexture::TryUnload()
{
    return load_state.try_unload([this]() { UnloadImpl(); });
}

void CTexture::UnloadImpl()
{
#ifdef DEBUG
	string_path				msg_buff;
	xr_sprintf				(msg_buff,sizeof(msg_buff),"* Unloading texture [%s] pSurface RefCount=",cName.c_str());
#endif // DEBUG

	if (!seqDATA.empty())
	{
		for (u32 I = 0; I < seqDATA.size(); I++)
		{
			_RELEASE(seqDATA[I]);
		}
		seqDATA.clear();
		pSurface = 0;
	}
	flags.MemoryUsage = 0;

    if (gifPlayer)
    {
        xr_delete(gifPlayer);
        pSurface = nullptr;
    }

#ifdef DEBUG
	_SHOW_REF		(msg_buff, pSurface);
#endif // DEBUG

	_RELEASE(pSurface);

	xr_delete(pAVI);
	xr_delete(pTheora);

	bind = xr_make_delegate(this, &CTexture::apply_load);
}

void CTexture::desc_update()
{
    wait_for_loading();
    desc_update_impl();
}

void CTexture::desc_update_impl()
{
	desc_cache = pSurface;
	if (pSurface && (D3DRTYPE_TEXTURE == pSurface->GetType()))
	{
		ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
		R_CHK(T->GetLevelDesc(0,&desc));
	}
}

void CTexture::video_Play(BOOL looped, u32 _time)
{
	wait_for_loading();
	if (pTheora) pTheora->Play(looped, (_time != 0xFFFFFFFF) ? (m_play_time = _time) : RDEVICE.dwTimeContinual);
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
