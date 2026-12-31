#pragma once
#include <algorithm>
#include <cmath>
// Logical selection is based only on physical gesture input. An inherited
// rendering offset/velocity never becomes a synthetic navigation gesture.
inline int GestureSelection(int anchor,double delta,double speed,bool cancel,double width,int count){
    if(count<=0||width<=0||!std::isfinite(delta)||!std::isfinite(speed))return anchor;
    int step=0;
    if(!cancel){
        if(std::abs(delta)>=width*.12)step=delta>0?-1:1;
        else if(std::abs(delta)>=width*.025&&std::abs(speed)>=width*.4)step=speed>0?-1:1;
    }
    return std::clamp(anchor+step,0,count-1);
}

// Touchpad bursts can span multiple contact/release cycles.
inline constexpr double SwipeNativeBurstGap=.33;
inline double SwipeNativeDue(double lastRequest,double lastInput,double pendingSince){
    constexpr double minimumSpacing=.150, quiet=.100, maximumWait=.200;
    return std::max(lastRequest+minimumSpacing,std::min(lastInput+quiet,pendingSince+maximumWait));
}

inline constexpr double KeyboardNativeSpacing=.150;
inline constexpr double KeyboardIdleGap=.100;
inline double KeyboardNativeDue(double lastRequest,double lastKey,double pendingSince){
    constexpr double maxPending=.200;
    return std::max(lastRequest+KeyboardNativeSpacing,
        std::min(lastKey+KeyboardIdleGap,pendingSince+maxPending));
}
