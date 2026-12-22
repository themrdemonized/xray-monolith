#include "stdafx.h"

#include "FSR3Wrapper.h"

FSR3Wrapper g_FSR3Wrapper;

//extern Fvector4 ps_dev_param_6;

void FSR3Wrapper::InitFSR3()
{
    if (m_bFsrInit)
        return;

    // A device reset calls this too
    if (!RImplementation.o.ssfx_core || RImplementation.o.dx10_msaa)
        return;

    if (HW.FeatureLevel < D3D_FEATURE_LEVEL_11_1)
    {
        Msg("! FSR : Failed to initialize. DirectX 11.1 is not supported.");
        return;
    }

    const size_t scratchBufferSize = ffxGetScratchMemorySizeDX11(FFX_FSR3_CONTEXT_COUNT);
    void* scratchBuffer = calloc(scratchBufferSize, 1);
    if (!scratchBuffer)
    {
        Msg("! FSR : Failed to allocate the FSR3 scratch buffer!");
        return;
    }
    memset(scratchBuffer, 0, scratchBufferSize);

    FfxInterface fsrInterface;

    FfxErrorCode errorCode = ffxGetInterfaceDX11(&fsrInterface, ffxGetDeviceDX11(HW.pDevice), 
        scratchBuffer, scratchBufferSize, FFX_FSR3_CONTEXT_COUNT);

    if (errorCode != FFX_OK)
    {
        Msg("! FSR :  Failed to initialize the FSR3 interface!");
        free(scratchBuffer);
        return;
    }

    m_contextDesc.maxRenderSize = { Device.Real_Width, Device.Real_Height };
    m_contextDesc.maxUpscaleSize = { Device.Target_Width, Device.Target_Height };

    m_contextDesc.backendInterfaceUpscaling = fsrInterface;
    m_contextDesc.fpMessage = FfxLogCallback;

    m_contextDesc.flags = 0;
    m_contextDesc.flags |= FFX_FSR3_ENABLE_UPSCALING_ONLY;
    m_contextDesc.flags |= FFX_FSR3_ENABLE_AUTO_EXPOSURE;

    FfxErrorCode ret = ffxFsr3ContextCreate(&m_context, &m_contextDesc);
    
    if (ret != FFX_OK)
    {
        Msg("! FSR : Failed to initialize the FSR3 context! : { %s }", ResultToString(ret).c_str());
        free(scratchBuffer);
        return;
    }

    m_scratchBuffer = scratchBuffer;
    m_bFsrInit = true;

    FSR3publicid = Random.randI(99999);

    Msg("- FSR : Initialized successfully [ %i ].", FSR3publicid);

}




void FSR3Wrapper::DispatchUpscale()
{
    if (!m_bFsrInit)
    {
        Msg("! FSR : Cannot be loaded due an incorrect initialization. [ %i ]", FSR3publicid);
        //InitFSR3();
        return;
    }
   
    FfxFsr3DispatchUpscaleDescription dispatchParameters = {};

    dispatchParameters.commandList = HW.pContext;
    dispatchParameters.color = ffxGetResource(RImplementation.Target->rt_Generic_0->pSurface, L"FSR3_Input_OutputColor");
    dispatchParameters.depth = ffxGetResource(RImplementation.Target->rt_tempzb->pSurface, L"FSR3_InputDepth");
    dispatchParameters.motionVectors = ffxGetResource(RImplementation.Target->rt_ssfx_motion_vectors->pSurface, L"FSR3_InputMotionVectors");
    //dispatchParameters.exposure = ffxGetResourceDX11(nullptr, L"FSR2_InputExposure");
    //dispatchParameters.reactive = ffxGetResourceDX11(nullptr, L"FSR2_InputReactiveMap");
    //dispatchParameters.transparencyAndComposition = ffxGetResourceDX11(nullptr, L"FSR2_TransparencyAndCompositionMap");
    dispatchParameters.upscaleOutput = ffxGetResource(RImplementation.Target->rt_sceneAA->pSurface, L"FSR3_Output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    
    const Fvector2 jitter = UpscalerJitter();
    dispatchParameters.jitterOffset.x = jitter.x;
    dispatchParameters.jitterOffset.y = jitter.y;

    dispatchParameters.motionVectorScale.x = -(float)Device.Real_Width;
    dispatchParameters.motionVectorScale.y = -(float)Device.Real_Height;
    
    dispatchParameters.reset = false;
    
    dispatchParameters.enableSharpening = false;
    dispatchParameters.sharpness = 0.0f;
    
    dispatchParameters.frameTimeDelta = float(Device.dwTimeDelta);
    dispatchParameters.preExposure = 1.0f;
    dispatchParameters.renderSize.width = Device.Real_Width;
    dispatchParameters.renderSize.height = Device.Real_Height;
    
    dispatchParameters.cameraFar = g_pGamePersistent->Environment().CurrentEnv->far_plane;
    dispatchParameters.cameraNear = VIEWPORT_NEAR;
    dispatchParameters.cameraFovAngleVertical = deg2rad(Device.fFOV);

    //dispatchParameters.flags = ps_dev_param_6.w > 0 ? FFX_FSR3UPSCALER_DISPATCH_DRAW_DEBUG_VIEW : 0;

    FfxErrorCode errorCode = ffxFsr3ContextDispatchUpscale(&m_context, &dispatchParameters);

    if (errorCode != FFX_OK)
    {
        Msg("! FSR : Failed to dispatch the FSR3 upscale! : { %s }", ResultToString(errorCode).c_str());
        return;
    }
}

void FSR3Wrapper::Destroy()
{
    if (m_bFsrInit)
    {
        ffxFsr3ContextDestroy(&m_context);
        m_bFsrInit = false;
    }
    free(m_scratchBuffer);
    m_scratchBuffer = nullptr;
}

FSR3Wrapper::~FSR3Wrapper()
{
    Destroy();
}
