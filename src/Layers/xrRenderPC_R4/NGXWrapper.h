#pragma once

class SLWrapper
{
    public:
        
        void SL_Init();
        void SL_Reflex_Init();
        
        void SL_DLSS_Init();
        void SL_DLSS_Evaluate();
        void SL_DLSS_Free();
        
        void SL_Shutdown();

        ~SLWrapper();

        int NGXpublicid = 0;
        bool SL_Available() { return m_SLInit; }
        bool SL_DLSS_Available() { return m_bDlssInit; }
        bool SL_Reflex_Available() { return m_bReflexInit; }
        
        sl::Result Update_DLSSOptions();

    private:

        

        /* Preset F (intended for Ultra Perf / DLAA modes) : The default preset for Ultra Performance mode.
           Preset G (Unused) : Do not use – reverts to default behavior
           Preset H (reserved) : Do not use – reverts to default behavior
           Preset I (reserved) : Do not use – reverts to default behavior
           Preset J : Similar to preset K.Preset J might exhibit slightly less ghosting at the cost of extra flickering.
           Preset K is generally recommended over preset J
           Preset K : Default preset for DLAA / Performance / Balanced / Quality modes that is transformer based. Best image quality preset.
        */
        
        typedef enum NVSDK_NGX_DLSS_Hint_Render_Preset
        {
            NVSDK_NGX_DLSS_Hint_Render_Preset_Default, // default behavior, weights may or may not be updated after OTA
            NVSDK_NGX_DLSS_Hint_Render_Preset_A, // Deprecated – please do not use 
            NVSDK_NGX_DLSS_Hint_Render_Preset_B, // Deprecated – please do not use 
            NVSDK_NGX_DLSS_Hint_Render_Preset_C, // Deprecated – please do not use 
            NVSDK_NGX_DLSS_Hint_Render_Preset_D, // Deprecated – please do not use 
            NVSDK_NGX_DLSS_Hint_Render_Preset_E, // Deprecated – please do not use 
            NVSDK_NGX_DLSS_Hint_Render_Preset_F,
            NVSDK_NGX_DLSS_Hint_Render_Preset_G, // Reserved – please do not use 
            NVSDK_NGX_DLSS_Hint_Render_Preset_H_Reserved,
            NVSDK_NGX_DLSS_Hint_Render_Preset_I_Reserved,
            NVSDK_NGX_DLSS_Hint_Render_Preset_J,
            NVSDK_NGX_DLSS_Hint_Render_Preset_K,
        } NVSDK_NGX_DLSS_Hint_Render_Preset;

        LPCSTR DLSS_Preset_Name[12]
        {
            "Default", "Preset A", "Preset B",
            "Preset C", "Preset D", "Preset E",
            "Preset F", "Preset G", "Preset H",
            "Preset I", "Preset J", "Preset K"
        };

        //NVSDK_NGX_Parameter* m_ngxParameters = nullptr;
        //NVSDK_NGX_Handle* m_dlssFeature = nullptr;
    
        bool m_SLInit = false;
        bool m_bDlssInit = false;
        bool m_bReflexInit = false;

};

extern SLWrapper g_SLWrapper;