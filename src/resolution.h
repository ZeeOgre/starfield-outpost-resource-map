#pragma once
#include <cmath>

namespace rs
{
    struct ResolutionPreset { const char* name; unsigned width, height; };
    // Selection presets, not claims of tested output modes. Half-size depth is preferred.
    inline constexpr ResolutionPreset kResolutionPresets[] = {
        { "FHD / 1080p", 1920, 1080 },
        { "UW-FHD", 2560, 1080 },
        { "QHD / WQHD / 1440p", 2560, 1440 },
        { "UW-QHD", 3440, 1440 },
        { "UW-QHD+", 3840, 1440 },
        { "Dual QHD / DQHD", 5120, 1440 },
        { "4K UHD", 3840, 2160 },
        { "5K2K / WUHD", 5120, 2160 },
        { "5K", 5120, 2880 },
        { "6K", 6016, 3384 },
        { "6K (6144)", 6144, 3456 },
        { "8K UHD", 7680, 4320 },
    };
    // Squared relative size error of (w,h) against a target size (tw,th): the distance used to rank resolutions and depth textures.
    inline double RelErr2(double w, double h, double tw, double th)
    {
        const double dx = (w - tw) / tw, dy = (h - th) / th;
        return dx * dx + dy * dy;
    }
    inline const ResolutionPreset& NearestResolution(float width, float height)
    {
        const ResolutionPreset* best = &kResolutionPresets[0];
        double score = 1e100;
        for (const auto& preset : kResolutionPresets) {
            const double distance = RelErr2(width, height, preset.width, preset.height);
            if (distance < score) { score = distance; best = &preset; }
        }
        return *best;
    }
}
