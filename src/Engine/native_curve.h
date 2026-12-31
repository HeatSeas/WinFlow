#pragma once
#include <algorithm>
#include <cmath>
struct NativeCurve {
    double x = 0, v = 0, end = 0, seconds = .52;
    double endVelocity = 0;
    double Quadratic() const { return (3*(end-x)-(2*v+endVelocity)*seconds)/(seconds*seconds); }
    double Cubic() const { return (2*(x-end)+(v+endVelocity)*seconds)/(seconds*seconds*seconds); }
    double Value(double t) const {
        t = std::clamp(t, 0.0, seconds);
        const double a = Quadratic(), b = Cubic();
        return x+v*t+a*t*t+b*t*t*t;
    }
    double Velocity(double t) const {
        if (t > seconds+1e-9) return 0;
        t = std::clamp(t, 0.0, seconds);
        const double a = Quadratic(), b = Cubic();
        return v+2*a*t+3*b*t*t;
    }
    bool BoundOvershoot(double margin) {
        if (!std::isfinite(x) || !std::isfinite(v) || !std::isfinite(end) ||
            !std::isfinite(seconds) || seconds < .08) return false;
        for (;;) {
            // Cubic extrema are the roots of its quadratic derivative.
            const double a = (3*(end-x)-2*v*seconds)/(seconds*seconds);
            const double b = (2*(x-end)+v*seconds)/(seconds*seconds*seconds);
            bool good = true;
            auto check = [&](double t) {
                if (t > 0 && t < seconds) {
                    const double value = Value(t);
                    good = good && value >= std::min(x,end)-margin && value <= std::max(x,end)+margin;
                }
            };
            if (std::abs(b) < 1e-12) {
                if (std::abs(a) > 1e-12) check(-v/(2*a));
            } else {
                const double discriminant = 4*a*a-12*b*v;
                if (discriminant >= 0) {
                    check((-2*a+std::sqrt(discriminant))/(6*b));
                    check((-2*a-std::sqrt(discriminant))/(6*b));
                }
            }
            if (good) return true;
            if (seconds <= .080001) return false;
            seconds = std::max(.08, seconds*.75);
        }
    }
};
