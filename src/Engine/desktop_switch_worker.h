#pragma once

#include "desktop_adapter.h"
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

class DesktopSwitchWorker {
public:
    struct Request {
        GUID origin, destination;
    };
    struct Result {
        GUID actual{};
        HRESULT status=E_FAIL;
        double elapsedMs=0.;
    };

    static constexpr UINT CompletionMessage=WM_APP+122;

    DesktopSwitchWorker() : state(std::make_shared<State>()) {}
    ~DesktopSwitchWorker() { Stop(); }
    void Stop() {
        if(!started)return;
        {
            std::lock_guard lock(state->mutex);
            state->stopping=true;
            state->notify=nullptr;
            state->request.reset();
        }
        state->wake.notify_one();
    }

    void Start(HWND notify) {
        if(started)return;
        state->notify=notify;
        std::thread(Run,state).detach();
        started=true;
    }
    bool Started() const { return started; }
    void Submit(Request request) {
        std::lock_guard lock(state->mutex);
        state->request=request;
        state->wake.notify_one();
    }
    void CancelQueued() {
        std::lock_guard lock(state->mutex);
        if(!state->request)return;
        state->request.reset();
        state->result=Result{GUID_NULL,E_ABORT,0.};
    }
    std::optional<Result> TakeResult() {
        std::lock_guard lock(state->mutex);
        return std::exchange(state->result,std::nullopt);
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::optional<Request> request;
        std::optional<Result> result;
        HWND notify=nullptr;
        bool stopping=false;
    };
    using Clock=std::chrono::steady_clock;
    std::shared_ptr<State> state;
    bool started=false;

    static GUID CurrentId(DesktopAdapter& desktops) {
        DesktopAdapter::Desktop current;
        GUID id{};
        if(FAILED(desktops.manager->GetCurrent(&current))||!current||FAILED(current->GetId(&id)))return GUID_NULL;
        return id;
    }
    static Result Switch(DesktopAdapter& desktops,const Request& request) {
        Result result;
        result.actual=CurrentId(desktops);
        if(!IsEqualGUID(result.actual,request.origin)){
            result.status=E_ABORT;
            return result;
        }
        auto findDestination=[&]{
            return std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& id){
                return IsEqualGUID(id,request.destination)!=FALSE;
            });
        };
        auto destination=findDestination();
        if(destination==desktops.ids.end()){
            desktops.Refresh();
            destination=findDestination();
            if(destination==desktops.ids.end()){
                result.status=E_INVALIDARG;
                return result;
            }
            result.actual=CurrentId(desktops);
            if(!IsEqualGUID(result.actual,request.origin)){
                result.status=E_ABORT;
                return result;
            }
        }
        result.status=desktops.Select(static_cast<int>(destination-desktops.ids.begin()));
        const auto deadline=Clock::now()+std::chrono::milliseconds(280);
        do {
            result.actual=CurrentId(desktops);
            if(FAILED(result.status)||IsEqualGUID(result.actual,request.destination)||
               !IsEqualGUID(result.actual,request.origin))return result;
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }while(Clock::now()<deadline);
        result.status=HRESULT_FROM_WIN32(WAIT_TIMEOUT);
        return result;
    }
    static void Run(const std::shared_ptr<State>& state) {
        const HRESULT initialized=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        {
            DesktopAdapter desktops;
            HRESULT setup=initialized;
            if(SUCCEEDED(setup)){
                try {desktops.Initialize();} catch(...) {setup=E_FAIL;}
            }
            for(;;){
                std::unique_lock lock(state->mutex);
                state->wake.wait(lock,[&]{return state->stopping||state->request.has_value();});
                if(state->stopping)break;
                const Request request=*state->request;
                state->request.reset();
                lock.unlock();
                const auto started=Clock::now();
                Result result{GUID_NULL,setup,0.};
                if(SUCCEEDED(setup)){
                    try { result=Switch(desktops,request); } catch(...) { result.status=E_FAIL; }
                }
                result.elapsedMs=std::chrono::duration<double,std::milli>(Clock::now()-started).count();
                lock.lock();
                if(!state->stopping){
                    state->result=result;
                    if(state->notify)PostMessageW(state->notify,CompletionMessage,0,0);
                }
            }
        }
        if(SUCCEEDED(initialized))CoUninitialize();
    }
};
