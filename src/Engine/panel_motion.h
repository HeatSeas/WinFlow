#pragma once
#include <algorithm>
#include <cmath>

// Exact critically damped response. The clock, rather than the number of
// callbacks, determines the pose. Retargeting changes only the destination.
// The unprojected residual preserves momentum when a presentation boundary is
// reached during a reversal, without letting the rendered progress escape 0..1.
namespace PanelMotion {
inline void Advance(double& position, double& velocity, double& residual,
                    double goal, double seconds, double omega) {
    if (!std::isfinite(seconds) || seconds <= 0. || !std::isfinite(goal) ||
        !std::isfinite(omega) || omega <= 0.) return;
    const double initial = position + residual;
    const double offset = initial - goal;
    const double term = velocity + omega * offset;
    const double decay = std::exp(-omega * seconds);
    const double raw = goal + (offset + term * seconds) * decay;
    velocity = (velocity - omega * term * seconds) * decay;
    position = std::clamp(raw, 0., 1.);
    residual = raw - position;
    if (std::abs(raw - goal) < .00035 && std::abs(velocity) < .012) {
        position = goal;
        velocity = residual = 0.;
    }
}
inline bool Settled(double position, double velocity, double residual, double goal) {
    return position == goal && velocity == 0. && residual == 0.;
}
}
