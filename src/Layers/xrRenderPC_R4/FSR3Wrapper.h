#pragma once

#include <FidelityFX\host\ffx_fsr3.h>
#include <FidelityFX\host\ffx_types.h>
#include <FidelityFX\host\ffx_error.h>
#include <FidelityFX\host\backends\dx11\ffx_dx11.h>

class FSR3Wrapper
{
public:
    void InitFSR3();
    void DispatchUpscale();
    void Destroy();

    ~FSR3Wrapper();

    int FSR3publicid = 0;
    bool IsAvailable() { return m_bFsrInit; }

private:
    inline static std::string ResultToString(FfxErrorCode result)
    {
        switch (result)
        {
        case FFX_OK:
            return "The operation completed successfully.";
        case FFX_ERROR_INVALID_POINTER:
            return "The operation failed due to an invalid pointer.";
        case FFX_ERROR_INVALID_ALIGNMENT:
            return "The operation failed due to an invalid alignment.";
        case FFX_ERROR_INVALID_SIZE:
            return "The operation failed due to an invalid size.";
        case FFX_EOF:
            return "The end of the file was encountered.";
        case FFX_ERROR_INVALID_PATH:
            return "The operation failed because the specified path was invalid.";
        case FFX_ERROR_EOF:
            return "The operation failed because end of file was reached.";
        case FFX_ERROR_MALFORMED_DATA:
            return "The operation failed because of some malformed data.";
        case FFX_ERROR_OUT_OF_MEMORY:
            return "The operation failed because it ran out memory.";
        case FFX_ERROR_INCOMPLETE_INTERFACE:
            return "The operation failed because the interface was not fully configured.";
        case FFX_ERROR_INVALID_ENUM:
            return "The operation failed because of an invalid enumeration value.";
        case FFX_ERROR_INVALID_ARGUMENT:
            return "The operation failed because an argument was invalid.";
        case FFX_ERROR_OUT_OF_RANGE:
            return "The operation failed because a value was out of range.";
        case FFX_ERROR_NULL_DEVICE:
            return "The operation failed because a device was null.";
        case FFX_ERROR_BACKEND_API_ERROR:
            return "The operation failed because the backend API returned an error code.";
        case FFX_ERROR_INSUFFICIENT_MEMORY:
            return "The operation failed because there was not enough memory.";
        default:
            return "Unknown";
        }
    }

    private:

        FfxFsr3Context m_context = {};
        FfxFsr3ContextDescription m_contextDesc = {};
        void* m_scratchBuffer = nullptr;

        bool m_bFsrInit = false;
        bool tryagain_done = false;

        inline static void FfxLogCallback(FfxMsgType type, const wchar_t* message)
        {
            std::wstring string(message);
            Msg("FSR Runtime: {%s}", string.c_str());
        }

        FfxResource ffxGetResource(ID3D11Resource* dx11Resource, wchar_t const* ffxResName,
            FfxResourceStates state = FFX_RESOURCE_STATE_COMPUTE_READ)
        {
            FfxResource resource = {};
            resource.resource = reinterpret_cast<void*>(const_cast<ID3D11Resource*>(dx11Resource));
            resource.state = state;
            resource.description = GetFfxResourceDescriptionDX11(dx11Resource);

            return resource;
        }
};

extern FSR3Wrapper g_FSR3Wrapper;
