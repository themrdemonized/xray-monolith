#include "stdafx.h"

#include "NGXWrapper.h"

SLWrapper g_SLWrapper;

#define SL_APP_ID 231313132
#define SL_Features {  sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS }
#define SL_RenderAPI sl::RenderAPI::eD3D11;
#define SL_Console false;

static sl::ViewportHandle m_viewport{ 0 };

// Render and output size DLSS holds resources for, empty when it holds none
static sl::Extent m_dlssRender{}, m_dlssOutput{};
// Preset last handed to DLSS
static sl::DLSSPreset m_dlssPreset = sl::DLSSPreset::eDefault;

// Streamline only empties its own release queue in a Present hook our swapchain never calls
static void SL_ReleaseResource(sl::Resource* resource, void*)
{
    static_cast<IUnknown*>(resource->native)->Release();
}

void SLWrapper::SL_DLSS_Free()
{
    if (!m_dlssOutput)
        return;

    // Streamline wants pending evaluations flushed first
    HW.pContext->Flush();
    if (SL_FAILED(result, slFreeResources(sl::kFeatureDLSS, m_viewport)))
    {
        static bool logged = false;
        if (!logged)
            Msg("! NV Streamline : Failed to free DLSS resources [ %s ]", sl::getResultAsStr(result));
        logged = true;
    }
    m_dlssRender = m_dlssOutput = {};
}

void SLWrapper::SL_Init()
{
    sl::Preferences pref{};
    pref.showConsole = SL_Console;
    pref.logLevel = sl::LogLevel::eOff;
    pref.applicationId = SL_APP_ID;
    pref.renderAPI = SL_RenderAPI;

    sl::Feature myFeatures[] = SL_Features;
    pref.featuresToLoad = myFeatures;
    pref.numFeaturesToLoad = _countof(myFeatures);
    pref.flags = sl::PreferenceFlags::eUseFrameBasedResourceTagging;
    pref.releaseCallback = SL_ReleaseResource;

    if (SL_SUCCEEDED(res, slInit(pref)))
    {
        Msg("- NV Streamline : SDK %s Initialized", sl::Version(SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH).toStr());
    }
    else
        Msg("! NV Streamline : Initialization failed [ %s ]", sl::getResultAsStr(res));

    if (SL_FAILED(res, slSetD3DDevice(HW.pDevice)))
        Msg("! NV Streamline : Failed to set D3DDevice [ %s ]", sl::getResultAsStr(res));
    else
        m_SLInit = true;
}

void SLWrapper::SL_Reflex_Init()
{
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(HW.m_pAdapter->GetDesc(&desc)))
    {
        sl::AdapterInfo adapterInfo{};
        adapterInfo.deviceLUID = (uint8_t*)&desc.AdapterLuid;
        adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);
        if (SL_FAILED(res, slIsFeatureSupported(sl::kFeatureReflex, adapterInfo)))
        {
            Msg("! NV Streamline : Reflex is not supported [ %s ]", sl::getResultAsStr(res));
        }
        else
        {
            sl::ReflexState state{};
            if (SL_FAILED(res, slReflexGetState(state)))
            {
                Msg("! NV Streamline : Reflex can't get the current state [ %s ]", sl::getResultAsStr(res));
            }

            if (state.lowLatencyAvailable)
            {
                m_bReflexInit = true;
                Msg("- NV Streamline : Reflex low Latency available.");

                sl::ReflexOptions reflexOptions = {};

                switch (ps_ssfx_reflex)
                {
                case 0:
                    reflexOptions.mode = sl::eOff;
                    break;
                case 1:
                    reflexOptions.mode = sl::eLowLatency;
                    break;
                case 2:
                    reflexOptions.mode = sl::eLowLatencyWithBoost;
                    break;
                }

                reflexOptions.frameLimitUs = 0; // This is in microseconds. (1000.0f / 60.0f) - 0 disable
                reflexOptions.useMarkersToOptimize = true;
                if (SL_FAILED(res, slReflexSetOptions(reflexOptions)))
                {
                    Msg("- NV Streamline : Failed to set Reflex option [ %s ]", sl::getResultAsStr(res));
                }
            }
            else
                m_bReflexInit = false;
        }
    }
}


void SLWrapper::SL_DLSS_Init()
{
    if (m_bDlssInit)
        return;
    

    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(HW.m_pAdapter->GetDesc(&desc)))
    {
        sl::AdapterInfo adapterInfo{};
        adapterInfo.deviceLUID = (uint8_t*)&desc.AdapterLuid;
        adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);
        if (SL_FAILED(res, slIsFeatureSupported(sl::kFeatureDLSS, adapterInfo)))
        {
            Msg("! NV Streamline : DLSS is not supported [ %s ]", sl::getResultAsStr(res));
            return;
        }
        else
        {
            if (SL_FAILED(res, Update_DLSSOptions()))
            {
                Msg("! NV Streamline : Failed to set DLSS options [ %s ]", sl::getResultAsStr(res));
            }
            else
            {
                Msg("- NV Streamline : DLSS is available.");
                m_bDlssInit = true;
            }
        }
    }
}

sl::Result SLWrapper::Update_DLSSOptions()
{
    // Read once because a console command on another thread can change it
    const sl::DLSSPreset preset = (sl::DLSSPreset)ps_r_dlsspreset_token;

    // A new size or preset rebuilds the feature and the old one stays in memory unless freed first
    if (m_dlssRender != sl::Extent{ 0, 0, Device.Real_Width, Device.Real_Height } ||
        m_dlssOutput != sl::Extent{ 0, 0, Device.Target_Width, Device.Target_Height } ||
        m_dlssPreset != preset)
        SL_DLSS_Free();
    m_dlssPreset = preset;

    sl::DLSSOptions dlssOptions = {};

    // Set preferred Render Presets per Perf Quality Mode. These are typically set one time
    // and established while evaluating DLSS SR Image Quality for your Application.
    // It will be set to DSSPreset::eDefault if unspecified.
    // Please Refer to section 3.12 of the DLSS Programming Guide for details.
    dlssOptions.dlaaPreset = preset;
    dlssOptions.ultraQualityPreset = preset;
    dlssOptions.qualityPreset = preset;
    dlssOptions.balancedPreset = preset;
    dlssOptions.performancePreset = preset;
    dlssOptions.ultraPerformancePreset = preset;

    sl::DLSSMode Mode;

    extern u32 ps_r_upscaler_qual_token;

    switch (ps_r_upscaler_qual_token)
    {
    /*case 1:
        Mode = sl::DLSSMode::eUltraQuality;
        break;*/
    case 2:
        Mode = sl::DLSSMode::eMaxQuality;
        break;
    case 3:
        Mode = sl::DLSSMode::eBalanced;
        break;
    case 4:
        Mode = sl::DLSSMode::eMaxPerformance;
        break;
    case 5:
        Mode = sl::DLSSMode::eUltraPerformance;
        break;
    default:
        Mode = sl::DLSSMode::eDLAA;
    }
    
    dlssOptions.mode = Mode;
    dlssOptions.outputWidth = Device.Target_Width;
    dlssOptions.outputHeight = Device.Target_Height;
    dlssOptions.sharpness = 0; // SR_DEPRECATED_SHARPENING
    dlssOptions.colorBuffersHDR = RImplementation.o.dx11_hdr10 ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    dlssOptions.useAutoExposure = sl::Boolean::eTrue;
    dlssOptions.alphaUpscalingEnabled = sl::Boolean::eFalse; // experimental alpha upscaling, enable to upscale alpha channel of color texture
    
    return slDLSSSetOptions(m_viewport, dlssOptions);
}

void SLWrapper::SL_DLSS_Evaluate()
{
    if(!m_bDlssInit)
    {
        Msg("! NV Streamline : SL_DLSS_Evaluate() failed due an incorrect initialization.");
        return;
    }

    // The console only stores a new preset and this thread hands it to DLSS
    if (m_dlssPreset != (sl::DLSSPreset)ps_r_dlsspreset_token)
        Update_DLSSOptions();

    sl::Constants consts = {};

    consts.mvecScale = { -1, -1 }; // Values in eMotionVectors are in pixel space
    const Fvector2 jitter = UpscalerJitter();
    consts.jitterOffset = { jitter.x, -jitter.y };

    consts.cameraNear = VIEWPORT_NEAR;
    consts.cameraFar = g_pGamePersistent->Environment().CurrentEnv->far_plane;
    consts.cameraFOV = deg2rad(Device.fFOV);
    
    // consts.cameraViewToClip
    // consts.clipToCameraView
    // consts.clipToPrevClip
    // consts.prevClipToClip
    //consts.cameraPinholeOffset = { 0.f, 0.f };
    //consts.cameraPos = { Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z };
    //consts.cameraUp = { Device.vCameraTop.x, Device.vCameraTop.y, Device.vCameraTop.z };
    //consts.cameraRight = { Device.vCameraRight.x, Device.vCameraRight.y, Device.vCameraRight.z };
    //consts.cameraFwd = { Device.vCameraDirection.x, Device.vCameraDirection.y, Device.vCameraDirection.z };
    consts.cameraMotionIncluded = sl::Boolean::eTrue;
    
    consts.cameraAspectRatio = float(Device.Real_Width) / float(Device.Real_Height);
    consts.motionVectorsInvalidValue = FLT_MIN;
    consts.depthInverted = sl::Boolean::eFalse;
    consts.motionVectors3D = sl::Boolean::eFalse;
    consts.reset = sl::Boolean::eFalse;
    //consts.motionVectorsJittered = sl::Boolean::eTrue;
    //consts.motionVectorsDilated = sl::Boolean::eTrue;
    
    consts.minRelativeLinearDepthObjectSeparation = 40;

    if (SL_FAILED(result, slSetConstants(consts, *Device.PCL_currentFrame, m_viewport)))
    {
        // Handle error, check logs
    }

    CRenderTarget* pTarget = RImplementation.Target;

    sl::Resource colorIn = { sl::ResourceType::eTex2d, pTarget->rt_Generic_0->pSurface, 0 };
    sl::Resource colorOut = { sl::ResourceType::eTex2d, pTarget->rt_sceneAA->pSurface, 0 };
    sl::Resource depth = { sl::ResourceType::eTex2d, pTarget->rt_tempzb->pSurface, 0 };
    sl::Resource mvec = { sl::ResourceType::eTex2d, pTarget->rt_ssfx_motion_vectors->pSurface, 0 };
    //sl::Resource mask = { sl::ResourceType::eTex2d, pTarget->rt_upscaled_test->pSurface, 0 };
    

    sl::Extent renderExtent{ 0, 0, Device.Real_Width, Device.Real_Height };
    sl::Extent fullExtent{ 0, 0, Device.Target_Width, Device.Target_Height };

    sl::ResourceTag colorInTag = { &colorIn, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent };
    sl::ResourceTag colorOutTag = { &colorOut, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilPresent, &fullExtent };
    sl::ResourceTag depthTag = { &depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent };
    sl::ResourceTag mvecTag = { &mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eOnlyValidNow, &renderExtent };

    //sl::ResourceTag maskTag = { &mask, sl::kBufferTypeDisocclusionMask, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent };
    // kBufferTypeInvalidDepthMotionHint
    // kBufferTypeAnimatedTextureHint

    // Tag
    sl::ResourceTag inputs[] = { colorInTag, colorOutTag, depthTag, mvecTag }; // maskTag
    slSetTagForFrame(*Device.PCL_currentFrame, m_viewport, inputs, _countof(inputs), HW.pContext);
    
    // Recorded first so a failed evaluate still gets freed
    m_dlssRender = renderExtent;
    m_dlssOutput = fullExtent;

    // Inform SL that DLSS should be injected at this point for the specific viewport
    const sl::BaseStructure* dlssinputs[] = { &m_viewport };
    if (SL_FAILED(result, slEvaluateFeature(sl::kFeatureDLSS, *Device.PCL_currentFrame, dlssinputs, _countof(dlssinputs), HW.pContext)))
    {
        // A warning comes after a finished evaluation
        if (result == sl::Result::eWarnOutOfVRAM)
        {
            static bool logged = false;
            if (!logged)
                Msg("~ NV Streamline : DLSS evaluation finished with a warning [ %s ]", sl::getResultAsStr(result));
            logged = true;
            return;
        }

        Msg("! NV Streamline : Failed the DLSS evaluation [ %s ]", sl::getResultAsStr(result));
        return;
    }
}

void SLWrapper::SL_Shutdown()
{
    if (!m_SLInit)
        return;
 
    SL_DLSS_Free();

    if (SL_FAILED(result, slShutdown()))
    {
        Msg("! NV Streamline : Failed to shutdown [ %s ]", sl::getResultAsStr(result));
    }
    else
    {
        Msg("- NV Streamline : Successful shutdown");
    }

    m_SLInit = false;
}

SLWrapper::~SLWrapper()
{
    SL_Shutdown();
}
