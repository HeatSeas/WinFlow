#pragma once
#include <algorithm>
#include <cmath>
#include <optional>

// Pure planning helper. No shell calls, rendering or automatic deployment.
namespace FlowPerformance {
inline constexpr double MaximumCatchUpSeconds = 1.0;
inline constexpr double MinimumCurveSeconds = .08;

struct CatchUpPlan {
    double splice{};
    double duration{};
    double deadline{};
    bool deadlineMissed{};
};

// lastAcceptedInput uses the same monotonic clock as now.
// The target is an absolute page chosen by the gesture owner; distance does not
// change the number of accepted steps. Integration preserves the existing
// position/velocity retarget and replaces no running trajectory with a jump.
inline std::optional<CatchUpPlan> PlanCatchUp(
    double now, double lastAcceptedInput, double distancePages,
    double normalDuration, double leadSeconds = .016) {
    if (!std::isfinite(now) || !std::isfinite(lastAcceptedInput) ||
        !std::isfinite(distancePages) || !std::isfinite(normalDuration) ||
        !std::isfinite(leadSeconds) || lastAcceptedInput > now ||
        normalDuration < MinimumCurveSeconds || leadSeconds < .001 ||
        leadSeconds > .1)
        return std::nullopt;

    const double splice = now + leadSeconds;
    const double deadline = lastAcceptedInput + MaximumCatchUpSeconds;
    const double remaining = deadline - splice;
    const double pressure = std::sqrt(std::max(1., std::abs(distancePages)));
    const double preferred = std::max(MinimumCurveSeconds, normalDuration / pressure);
    const bool missed = remaining < MinimumCurveSeconds;
    return CatchUpPlan{
        splice,
        missed ? MinimumCurveSeconds : std::min(preferred, remaining),
        deadline,
        missed
    };
}
} // namespace FlowPerformance

