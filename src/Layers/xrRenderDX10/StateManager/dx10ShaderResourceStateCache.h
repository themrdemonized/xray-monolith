#ifndef dx10ShaderResourceStateCache_included
#define dx10ShaderResourceStateCache_included
#pragma once

class dx10ShaderResourceStateCache
{
public:
    enum MaxResources
    {
        mtMaxPixelShaderResources = 16,
        mtMaxVertexShaderResources = 4,
        mtMaxGeometryShaderResources = 16,
#ifdef USE_DX11
        mtMaxHullShaderResources = 16,
        mtMaxDomainShaderResources = 16,
        mtMaxComputeShaderResources = 128, // CBackend::mtMaxComputeShaderTextures
#endif
    };

    dx10ShaderResourceStateCache();

    void ResetDeviceState();

    void Apply(u32 context_id);

    void SetPSResource(u32 uiSlot, ID3DShaderResourceView* pRes);
    void SetGSResource(u32 uiSlot, ID3DShaderResourceView* pRes);
    void SetVSResource(u32 uiSlot, ID3DShaderResourceView* pRes);
#ifdef USE_DX11
    void SetDSResource(u32 uiSlot, ID3DShaderResourceView* pRes);
    void SetHSResource(u32 uiSlot, ID3DShaderResourceView* pRes);
    void SetCSResource(u32 uiSlot, ID3DShaderResourceView* pRes);
#endif

private:
    ID3DShaderResourceView* m_PSViews[mtMaxPixelShaderResources];
    ID3DShaderResourceView* m_GSViews[mtMaxGeometryShaderResources];
    ID3DShaderResourceView* m_VSViews[mtMaxVertexShaderResources];
#ifdef USE_DX11
    ID3DShaderResourceView* m_HSViews[mtMaxHullShaderResources];
    ID3DShaderResourceView* m_DSViews[mtMaxDomainShaderResources];
    ID3DShaderResourceView* m_CSViews[mtMaxComputeShaderResources];
#endif

    u32 m_uiMinPSView;
    u32 m_uiMaxPSView;

    u32 m_uiMinGSView;
    u32 m_uiMaxGSView;

    u32 m_uiMinVSView;
    u32 m_uiMaxVSView;

#ifdef USE_DX11
    u32 m_uiMinHSView;
    u32 m_uiMaxHSView;

    u32 m_uiMinDSView;
    u32 m_uiMaxDSView;

    u32 m_uiMinCSView;
    u32 m_uiMaxCSView;
#endif

    bool m_bUpdatePSViews;
    bool m_bUpdateGSViews;
    bool m_bUpdateVSViews;
#ifdef USE_DX11
    bool m_bUpdateHSViews;
    bool m_bUpdateDSViews;
    bool m_bUpdateCSViews;
#endif
};

#endif //	dx10ShaderResourceStateCache_included
