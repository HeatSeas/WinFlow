#pragma once
#include <windows.h>
#include <shobjidl.h>
#include <servprov.h>
#include <wrl/client.h>
#include <vector>
#include <stdexcept>
#include <inspectable.h>

// Interface identities and ordering checked against Ciantic/VirtualDesktopAccessor
// rust/src/interfaces.rs, 3 November 2026. Only the verified prefix is declared.
MIDL_INTERFACE("3F07F4BE-B107-441A-AF0F-39D82529072C") MotionDesktop : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE IsViewVisible(IUnknown*,UINT*)=0;
    virtual HRESULT STDMETHODCALLTYPE GetId(GUID*)=0;
    virtual HRESULT STDMETHODCALLTYPE GetName(HSTRING*)=0;
    virtual HRESULT STDMETHODCALLTYPE GetWallpaper(HSTRING*)=0;
};
MIDL_INTERFACE("53F5CA0B-158F-4124-900C-057158060B27") MotionDesktopManager : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetCount(UINT*)=0;
    virtual HRESULT STDMETHODCALLTYPE MoveView(IUnknown*,MotionDesktop*)=0;
    virtual HRESULT STDMETHODCALLTYPE CanMove(IUnknown*,BOOL*)=0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrent(MotionDesktop**)=0;
    virtual HRESULT STDMETHODCALLTYPE GetDesktops(IObjectArray**)=0;
    virtual HRESULT STDMETHODCALLTYPE Adjacent(MotionDesktop*,UINT,MotionDesktop**)=0;
    virtual HRESULT STDMETHODCALLTYPE Switch(MotionDesktop*)=0;
    virtual HRESULT STDMETHODCALLTYPE SwitchAndMoveForegroundView(MotionDesktop*)=0;
    virtual HRESULT STDMETHODCALLTYPE CreateDesktopW(MotionDesktop**)=0;
    virtual HRESULT STDMETHODCALLTYPE MoveDesktop(MotionDesktop*,UINT)=0;
    virtual HRESULT STDMETHODCALLTYPE RemoveDesktop(MotionDesktop*,MotionDesktop*)=0;
    virtual HRESULT STDMETHODCALLTYPE FindDesktop(REFGUID,MotionDesktop**)=0;
    virtual HRESULT STDMETHODCALLTYPE GetDesktopSwitchIncludeExcludeViews(MotionDesktop*,IObjectArray**,IObjectArray**)=0;
    virtual HRESULT STDMETHODCALLTYPE SetDesktopName(MotionDesktop*,HSTRING)=0;
};
MIDL_INTERFACE("372E1D3B-38D3-42E4-A15B-8AB2B178F513") MotionAppView : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE SetFocus()=0;
    virtual HRESULT STDMETHODCALLTYPE SwitchTo()=0;
    virtual HRESULT STDMETHODCALLTYPE TryInvokeBack(IUnknown*)=0;
    virtual HRESULT STDMETHODCALLTYPE ThumbnailWindow(HWND*)=0;
    virtual HRESULT STDMETHODCALLTYPE Monitor(IUnknown**)=0;
    virtual HRESULT STDMETHODCALLTYPE Visibility(int*)=0;
    virtual HRESULT STDMETHODCALLTYPE SetCloak(int,int)=0;
    virtual HRESULT STDMETHODCALLTYPE GetPosition(REFIID,void*)=0;
    virtual HRESULT STDMETHODCALLTYPE SetPosition(IUnknown*)=0;
    virtual HRESULT STDMETHODCALLTYPE InsertAfter(HWND)=0;
    virtual HRESULT STDMETHODCALLTYPE ExtendedFramePosition(RECT*)=0;
    virtual HRESULT STDMETHODCALLTYPE GetAppId(PWSTR*)=0;
};
MIDL_INTERFACE("1841C6D7-4F9D-42C0-AF41-8747538F10E5") MotionViewCollection : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetViews(IObjectArray**)=0;
    virtual HRESULT STDMETHODCALLTYPE GetViewsByZOrder(IObjectArray**)=0;
    virtual HRESULT STDMETHODCALLTYPE GetViewsByAppId(PCWSTR,IObjectArray**)=0;
    virtual HRESULT STDMETHODCALLTYPE GetViewForHwnd(HWND,MotionAppView**)=0;
};
MIDL_INTERFACE("4CE81583-1E4C-4632-A621-07A53543148F") MotionPinnedApps : IUnknown {
    // The matching local PDB explicitly identifies int*, not C++ bool*.
    virtual HRESULT STDMETHODCALLTYPE IsAppPinned(PCWSTR,BOOL*)=0;
    virtual HRESULT STDMETHODCALLTYPE PinApp(PCWSTR)=0;
    virtual HRESULT STDMETHODCALLTYPE UnpinApp(PCWSTR)=0;
    virtual HRESULT STDMETHODCALLTYPE IsViewPinned(MotionAppView*,BOOL*)=0;
};
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(MotionDesktop,0x3F07F4BE,0xB107,0x441A,0xAF,0x0F,0x39,0xD8,0x25,0x29,0x07,0x2C)
__CRT_UUID_DECL(MotionDesktopManager,0x53F5CA0B,0x158F,0x4124,0x90,0x0C,0x05,0x71,0x58,0x06,0x0B,0x27)
__CRT_UUID_DECL(MotionAppView,0x372E1D3B,0x38D3,0x42E4,0xA1,0x5B,0x8A,0xB2,0xB1,0x78,0xF5,0x13)
__CRT_UUID_DECL(MotionViewCollection,0x1841C6D7,0x4F9D,0x42C0,0xAF,0x41,0x87,0x47,0x53,0x8F,0x10,0xE5)
__CRT_UUID_DECL(MotionPinnedApps,0x4CE81583,0x1E4C,0x4632,0xA6,0x21,0x07,0xA5,0x35,0x43,0x14,0x8F)
#endif
class DesktopAdapter {
public:
    using Desktop=Microsoft::WRL::ComPtr<MotionDesktop>;
    Microsoft::WRL::ComPtr<MotionDesktopManager> manager;
    Microsoft::WRL::ComPtr<MotionViewCollection> views;
    Microsoft::WRL::ComPtr<MotionPinnedApps> pinned;
    std::vector<Desktop> desktops;
    std::vector<GUID> ids;
    void Initialize() {
        const GUID immersive={0xC2F03A33,0x21F5,0x47FA,{0xB4,0xBB,0x15,0x63,0x62,0xA2,0xF2,0x39}};
        const GUID service={0xC5E0CDCA,0x7B6E,0x41B2,{0x9F,0xC4,0xD9,0x39,0x75,0xCC,0x46,0x7B}};
        Microsoft::WRL::ComPtr<IServiceProvider> provider;
        HRESULT hr=CoCreateInstance(immersive,nullptr,CLSCTX_LOCAL_SERVER,IID_PPV_ARGS(&provider));
        if(SUCCEEDED(hr)) hr=provider->QueryService(service,IID_PPV_ARGS(&manager));
        if(FAILED(hr)) throw std::runtime_error("desktop interface unavailable");
        const GUID pinnedService={0xB5A399E7,0x1C87,0x46B8,{0x88,0xE9,0xFC,0x57,0x47,0xB1,0x71,0xBD}};
        if(FAILED(provider->QueryService(__uuidof(MotionViewCollection),IID_PPV_ARGS(&views)))||
           FAILED(provider->QueryService(pinnedService,IID_PPV_ARGS(&pinned))))throw std::runtime_error("pinned-window classification services unavailable");
        Refresh();
    }
    void Refresh() {
        UINT count=0, actual=0;
        Microsoft::WRL::ComPtr<IObjectArray> list;
        if(FAILED(manager->GetCount(&count)) || count<1 || count>24 ||
           FAILED(manager->GetDesktops(&list)) || FAILED(list->GetCount(&actual)) || actual!=count)
            throw std::runtime_error("desktop enumeration validation failed");
        std::vector<Desktop> next; std::vector<GUID> nextIds;
        for(UINT i=0;i<count;i++) {
            Desktop d; GUID id{};
            if(FAILED(list->GetAt(i,IID_PPV_ARGS(&d))) || FAILED(d->GetId(&id)) || IsEqualGUID(id,GUID_NULL))
                throw std::runtime_error("desktop identity validation failed");
            for(const auto& previous:nextIds) if(IsEqualGUID(previous,id)) throw std::runtime_error("duplicate desktop identity");
            next.push_back(d); nextIds.push_back(id);
        }
        desktops=std::move(next); ids=std::move(nextIds);
        if(Current()<0) throw std::runtime_error("current desktop not in desktop collection");
    }
    int Current() const {
        Desktop current; GUID id{};
        if(FAILED(manager->GetCurrent(&current)) || FAILED(current->GetId(&id))) return -1;
        for(size_t i=0;i<ids.size();i++) if(IsEqualGUID(ids[i],id)) return static_cast<int>(i);
        return -1;
    }
    HRESULT Select(int index) {
        if(index<0 || index>=static_cast<int>(desktops.size())) return E_INVALIDARG;
        return manager->Switch(desktops[index].Get());
    }
    bool IsPinned(HWND window) const {
        Microsoft::WRL::ComPtr<MotionAppView> view;
        if(FAILED(views->GetViewForHwnd(window,&view)))return false;
        BOOL answer=FALSE;if(SUCCEEDED(pinned->IsViewPinned(view.Get(),&answer))&&answer)return true;
        PWSTR appId=nullptr;bool result=false;
        if(SUCCEEDED(view->GetAppId(&appId))&&appId){answer=FALSE;result=SUCCEEDED(pinned->IsAppPinned(appId,&answer))&&answer;}
        CoTaskMemFree(appId);return result;
    }
};
