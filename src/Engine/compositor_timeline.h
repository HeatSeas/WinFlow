#pragma once
#include "native_curve.h"
#include <vector>
#include <utility>

// A replacement animation contains the OLD trajectory up to a future splice.
// The compositor can apply the new command before the splice without changing
// the visible trajectory. This avoids sampling QPC and restarting at that stale
// position when the command reaches the compositor one or more frames later.
class CompositorTimeline {
public:
    struct Segment { double begin; NativeCurve curve; };
    struct State { double x, v; };
    explicit CompositorTimeline(double begin, double x = 0)
        : segments_{{begin,{x,0,x,.52}}} {}
    State At(double time) const {
        const Segment* segment=&segments_.front();
        for(const auto& s:segments_) {
            if(s.begin>time) break;
            segment=&s;
        }
        double elapsed=time-segment->begin;
        return {segment->curve.Value(elapsed),segment->curve.Velocity(elapsed)};
    }
    bool Retarget(double now, double splice, double target, double duration,double endVelocity=0) {
        if(!std::isfinite(now)||!std::isfinite(splice)||!std::isfinite(target)||
           !std::isfinite(duration)||!std::isfinite(endVelocity)||duration<.08||splice<=now||now<lastNow_) return false;
        auto state=At(splice);
        NativeCurve next{state.x,state.v,target,duration,endVelocity};
        // Preserve all old segments until splice, including pending motion.
        // Replace only the future trajectory. Never change the velocity sign.
        while(!segments_.empty() && segments_.back().begin>=splice) segments_.pop_back();
        if(!segments_.empty()) {
            auto last=segments_.back();
            double end=last.begin+last.curve.seconds;
            if(end<splice) segments_.push_back({end,{last.curve.end,0,last.curve.end,.52}});
        }
        segments_.push_back({splice,next});
        // A short history lets commands arriving before a prior splice reproduce
        // that trajectory too. There is no growing lifetime history.
        while(segments_.size()>2 && segments_[1].begin<now-.1) segments_.erase(segments_.begin());
        lastNow_=now;
        return true;
    }
    // A cubic stays inside the hull of its four Bezier control points.
    // Include both sides of a splice and a small presentation look-behind.
    std::pair<double,double> PositionBounds(double since) const {
        double low=At(since).x,high=low;
        for(size_t i=0;i<segments_.size();++i){
            const auto& segment=segments_[i];
            const auto& curve=segment.curve;
            const double begin=std::max(since,segment.begin)-segment.begin;
            const double end=i+1<segments_.size()?
                std::min(curve.seconds,segments_[i+1].begin-segment.begin):curve.seconds;
            if(begin>end)continue;
            const double x0=curve.Value(begin),x1=curve.Value(end),span=(end-begin)/3.;
            const double c0=x0+curve.Velocity(begin)*span,c1=x1-curve.Velocity(end)*span;
            low=std::min({low,x0,c0,c1,x1});
            high=std::max({high,x0,c0,c1,x1});
        }
        return {low,high};
    }
    const std::vector<Segment>& Segments() const { return segments_; }
private:
    std::vector<Segment> segments_;
    double lastNow_=-1e300;
};
