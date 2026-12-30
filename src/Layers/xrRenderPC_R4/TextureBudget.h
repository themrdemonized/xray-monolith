#pragma once

namespace TextureBudget
{
    struct Sample
    {
        u64 used = 0;
        u64 budget = 0;
        u64 availableRam = ~0ull;
        bool gtt = false;

        // GTT and available RAM can cover the same pages. Check them independently.
        u32 MaxEdge() const
        {
            if ((budget && double(used) / budget >= 0.82) || availableRam < (640ull << 20))
                return 512;
            if ((budget && double(used) / budget >= 0.72) || availableRam < (1024ull << 20))
                return 1024;
            return 0;
        }
    };

    inline bool Enabled()
    {
        return Core.ParamsData.test(ECoreParams::r4_texture_budget);
    }
    Sample Read(bool refresh = false);
    bool IsMaterial(const char* name);
    bool FastScan();
    void LogStats(u32 deferred);
    void CountReduced();
}
