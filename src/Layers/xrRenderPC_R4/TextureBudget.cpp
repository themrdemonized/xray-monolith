#include "stdafx.h"
#include "TextureBudget.h"
#include "../xrRender/HW.h"
#include <dxgi1_4.h>
#include <atomic>
#include <mutex>

namespace TextureBudget
{
    namespace
    {
        xr_atomic_u32 reduced{0};

        // Wine normally maps the host filesystem to Z:. Treat missing mounts as unavailable.
        bool ReadDrm(unsigned card, const char* counter, u64& value)
        {
            char path[128];
            sprintf_s(path, "Z:/sys/class/drm/card%u/device/%s", card, counter);
            FILE* f = nullptr;
            if (fopen_s(&f, path, "rb") != 0)
                return false;
            s64 parsed = 0;
            const bool ok = fscanf_s(f, "%lli", &parsed) == 1 && parsed >= 0;
            value = u64(parsed);
            fclose(f);
            return ok;
        }

        int FindCard(const DXGI_ADAPTER_DESC& desc)
        {
            if (desc.VendorId != 0x1002)
                return -1;

            int match = -1;
            for (int i = 0; i < 16; ++i)
            {
                u64 vendor, device;
                if (ReadDrm(i, "vendor", vendor) && vendor == desc.VendorId &&
                    ReadDrm(i, "device", device) && device == desc.DeviceId)
                {
                    if (match >= 0) // Two identical GPUs. Prefer the active adapter's DXGI budget.
                        return -1;
                    match = i;
                }
            }
            return match;
        }

        bool ReadAvailableRam(u64& bytes)
        {
            FILE* f = nullptr;
            if (fopen_s(&f, "Z:/proc/meminfo", "rb") != 0)
                return false;
            char line[160];
            u64 kb;
            bool found = false;
            while (fgets(line, sizeof(line), f))
            {
                if (sscanf_s(line, "MemAvailable: %llu kB", &kb) == 1 && kb < (1ull << 40))
                {
                    bytes = kb << 10;
                    found = true;
                    break;
                }
            }
            fclose(f);
            return found;
        }

        Sample Query()
        {
            Sample s;
            static const bool wine = GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version") != nullptr;
            if (!wine || !ReadAvailableRam(s.availableRam))
            {
                MEMORYSTATUSEX status{};
                status.dwLength = sizeof(status);
                if (GlobalMemoryStatusEx(&status))
                    s.availableRam = status.ullAvailPhys;
            }

            if (!HW.m_pAdapter)
                return s;
            if (wine)
            {
                // Query runs under the sample lock. Resolve the card again after an adapter switch.
                static LUID last{};
                static int card = -1;
                static bool resolved = false;
                DXGI_ADAPTER_DESC desc{};
                if (FAILED(HW.m_pAdapter->GetDesc(&desc)))
                    return s;
                if (!resolved || last.HighPart != desc.AdapterLuid.HighPart || last.LowPart != desc.AdapterLuid.LowPart)
                {
                    card = FindCard(desc);
                    last = desc.AdapterLuid;
                    resolved = true;
                }
                u64 total, used;
                if (card >= 0 && ReadDrm(card, "mem_info_gtt_total", total) && total &&
                    ReadDrm(card, "mem_info_gtt_used", used))
                {
                    s.gtt = true;
                    s.used = used;
                    s.budget = total;
                    return s;
                }
            }

            // DXGI reports process usage, unlike the device-wide amdgpu counters.
            IDXGIAdapter3* adapter = nullptr;
            if (SUCCEEDED(HW.m_pAdapter->QueryInterface(IID_PPV_ARGS(&adapter))))
            {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
                {
                    s.used = info.CurrentUsage;
                    s.budget = info.Budget;
                }
                adapter->Release();
            }
            return s;
        }
    }

    Sample Read(bool refresh)
    {
        // Share one sample across parallel DDS loads, including loading screens.
        static std::mutex lock;
        static ULONGLONG next = 0;
        static Sample sample;
        std::lock_guard<std::mutex> guard(lock);
        const auto now = GetTickCount64();
        if (refresh || now >= next)
        {
            sample = Query();
            next = now + 100;
        }
        return sample;
    }

    bool IsMaterial(const char* name)
    {
        if (!name || strchr(name, '$') || strchr(name, '#'))
            return false;
        string_path path;
        xr_strcpy(path, name);
        _strlwr_s(path);
        for (char* p = path; *p; ++p)
            if (*p == '/')
                *p = '\\';
        if (strncmp(path, "act\\", 4) && strncmp(path, "wpn\\", 4) &&
            strncmp(path, "item\\", 5) && strncmp(path, "items\\", 6) &&
            strncmp(path, "usable_items\\", 13) && strncmp(path, "detail\\", 7))
            return false;
        for (const char* token : {"optic", "reticl", "scope", "crosshair", "sight", "lens",
                                  "collimat", "\\ui", "_ui", "red_dot", "hud", "marka", "grid", "pso1", "skeetir",
                                  "thermal", "mask", "visor"})
            if (strstr(path, token))
                return false;
        return true;
    }

    bool FastScan()
    {
        const Sample s = Read();
        static bool fast = false;
        if (s.MaxEdge())
            fast = true;
        else if ((!s.budget || double(s.used) / s.budget < 0.62) && s.availableRam >= (1280ull << 20))
            fast = false;
        return fast;
    }

    void CountReduced()
    {
        ++reduced;
    }

    void LogStats(u32 deferred)
    {
        const Sample s = Read(true);
        Msg("* [TextureBudget] %s=%llu/%llu MiB available RAM=%lld MiB deferred=%u reduced=%u",
            s.gtt ? "GTT" : (s.budget ? "DXGI" : "unavailable"), s.used >> 20, s.budget >> 20,
            s.availableRam == ~0ull ? -1ll : s64(s.availableRam >> 20), deferred, reduced.exchange(0));
    }
}
