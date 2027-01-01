#ifndef dx10SamplerStateCache_included
#define dx10SamplerStateCache_included
#pragma once

class dx10State;

class dx10SamplerStateCache
{
public:
    enum
    {
        hInvalidHandle = 0xFFFFFFFF
    };

    //	State handle
    typedef u32 SHandle;
    typedef xr_vector<SHandle> HArray;

public:
    dx10SamplerStateCache();
    ~dx10SamplerStateCache();

    void ClearStateArray();

    SHandle GetState(D3D_SAMPLER_DESC& desc);

    void ApplySamplers(u32 context_id, const dx10State& state);
#ifdef USE_DX11
    void SetAnisotropyEnabled(u32 context_id, bool enabled)
    {
        VERIFY(context_id < CHW::D3DContextCount);
        m_contexts[context_id].anisotropyEnabled = enabled;
    }
#endif
    void SetMaxAnisotropy(u32 uiMaxAniso);
    void SetMipLODBias(float uiMipLODBias);
    float GetMipLODBias() const
    {
        return m_uiMipLODBias;
    }

private:
    typedef ID3DSamplerState IDeviceState;
    typedef D3D_SAMPLER_DESC StateDecs;

    struct StateRecord
    {
        u32 m_crc;
        IDeviceState* m_pState = nullptr;
#ifdef USE_DX11
        IDeviceState* m_pAniso1x = nullptr;
#endif
    };

    void CreateStates(StateRecord& rec, const StateDecs& desc);
    SHandle FindState(const StateDecs& desc, u32 StateCRC);

    xr_vector<StateRecord> m_StateArray;
#ifdef USE_DX11
    // Each recording owner uses its own cache line. Shadows default to 1x.
    struct alignas(64) ContextState
    {
        xrSRWLock lock;
        bool anisotropyEnabled = false;
    };
    ContextState m_contexts[CHW::D3DContextCount];
    struct WriteGuard;
#endif
    u32 m_uiMaxAnisotropy;
    float m_uiMipLODBias;
};

extern dx10SamplerStateCache SSManager;

#endif //	dx10SamplerStateCache_included
