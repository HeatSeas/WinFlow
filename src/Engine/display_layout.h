#pragma once

#include <windows.h>
#include <vector>

struct FlowDisplay {
    HMONITOR monitor{};
    RECT bounds{}, work{};
    DWORD refresh{};
    bool primary{};
};

inline int FullscreenBottomInset(const FlowDisplay& display) {
    const auto& bounds = display.bounds;
    const auto& work = display.work;
    if (work.left != bounds.left || work.right != bounds.right ||
        work.bottom >= bounds.bottom) return 0;
    return bounds.bottom - work.bottom;
}

inline bool CoversDisplay(const RECT& window, const RECT& display) {
    constexpr LONG tolerance = 2;
    return window.left <= display.left + tolerance && window.top <= display.top + tolerance &&
        window.right >= display.right - tolerance && window.bottom >= display.bottom - tolerance;
}

inline std::vector<FlowDisplay> ReadFlowDisplays() {
    std::vector<FlowDisplay> displays;
    // A typical topology uses at most a handful of outputs. Allocate before
    // entering the system callback so it never needs to propagate exceptions.
    displays.reserve(32);
    if (!EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM context) -> BOOL {
        auto& result = *reinterpret_cast<std::vector<FlowDisplay>*>(context);
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (result.size() == result.capacity() || !GetMonitorInfoW(monitor, &info)) return FALSE;
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        const DWORD refresh = EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode)
            ? mode.dmDisplayFrequency : 0;
        result.push_back({monitor, info.rcMonitor, info.rcWork, refresh,
                          (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&displays))) displays.clear();
    return displays;
}

inline bool SameFlowDisplay(const FlowDisplay& a, const FlowDisplay& b) {
    return a.monitor == b.monitor && EqualRect(&a.bounds, &b.bounds) &&
        EqualRect(&a.work, &b.work) && a.refresh == b.refresh && a.primary == b.primary;
}
