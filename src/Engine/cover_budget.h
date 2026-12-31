#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace FlowPerformance {
struct CoverSize { int width{},height{}; };
inline constexpr std::uint64_t CoverMemoryBudget=100000000;
inline constexpr std::uint64_t CoverTemporaryReserve=16000000;
inline constexpr int CoverDesktopCapacity=24;

// Reserve capacity for every desktop supported by the verified adapter.
// This prevents an old high-quality cache from exceeding budget when new
// desktops are created. The estimate includes two resident pixel copies.
inline std::optional<CoverSize> PlanCoverSize(int width,int height,int desktops) {
    if(width<=0||height<=0||desktops<1||desktops>CoverDesktopCapacity)return std::nullopt;
    const double pixels=static_cast<double>(CoverMemoryBudget-CoverTemporaryReserve)/
        (8.*CoverDesktopCapacity);
    const double scale=std::min({1.,960./width,480./height,
        std::sqrt(pixels/(static_cast<double>(width)*height))});
    return CoverSize{std::max(1,static_cast<int>(width*scale)),
        std::max(1,static_cast<int>(height*scale))};
}
inline std::uint64_t EstimatedCoverBytes(CoverSize size) {
    return static_cast<std::uint64_t>(size.width)*size.height*8;
}
}

