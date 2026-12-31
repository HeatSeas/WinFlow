// Desktop Motion Flow renderer.
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <windows.h>
int attachPad(HWND,int);void detachPad();
#include <deque>
#include <mmsystem.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <dcomp.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <gdiplus.h>
#include <uiautomationclient.h>
#include <winstring.h>
#include <wrl/client.h>
#include <cstdio>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>
#include <vector>
#include <array>
#include <io.h>
#include "desktop_switch_worker.h"
#include "compositor_timeline.h"
#include "renderer_protocol.h"
#include "gesture_selection.h"
#include "panel_motion.h"
#include "catch_up_budget.h"
#include "cover_budget.h"
#include "display_layout.h"
#include "fullscreen_frame.h"
#include "gpu_swipe_headroom.h"
#include "game_budget.h"
using Microsoft::WRL::ComPtr;
namespace {
using SharedThumbnail=HRESULT(WINAPI*)(HWND,HWND,DWORD,DWM_THUMBNAIL_PROPERTIES*,void*,void**,HTHUMBNAIL*);
FILE* logFile=nullptr;
double frequency=1;
double Now(){ LARGE_INTEGER q;QueryPerformanceCounter(&q);return q.QuadPart/frequency; }
void Check(HRESULT hr,const char* name){ if(FAILED(hr)){std::fprintf(logFile,"ERROR %s hr=%08lx\n",name,(unsigned long)hr);std::fflush(logFile);throw std::runtime_error(name);} }
enum class ShellSupport { Unsupported, RendererOnly, RendererOnlyCurrent, Full };
ShellSupport InspectShell(){
    wchar_t path[MAX_PATH]; if(!GetSystemDirectoryW(path,MAX_PATH))return ShellSupport::Unsupported;
    std::wstring file=std::wstring(path)+L"\\twinui.pcshell.dll";
    HANDLE handle=CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,0,nullptr);
    if(handle==INVALID_HANDLE_VALUE)return ShellSupport::Unsupported;
    IMAGE_DOS_HEADER dos{}; IMAGE_NT_HEADERS64 nt{}; DWORD got=0;
    bool ok=ReadFile(handle,&dos,sizeof(dos),&got,nullptr)&&got==sizeof(dos)&&dos.e_magic==IMAGE_DOS_SIGNATURE;
    if(ok){SetFilePointer(handle,dos.e_lfanew,nullptr,FILE_BEGIN);ok=ReadFile(handle,&nt,sizeof(nt),&got,nullptr)&&got==sizeof(nt);}
    CloseHandle(handle);
    if(!ok||nt.Signature!=IMAGE_NT_SIGNATURE||nt.FileHeader.Machine!=IMAGE_FILE_MACHINE_AMD64)
        return ShellSupport::Unsupported;
    if(nt.FileHeader.TimeDateStamp==0xbc86bb4d&&nt.OptionalHeader.SizeOfImage==0x9a5000)
        return ShellSupport::Full;
    if(nt.FileHeader.TimeDateStamp==0x59290a19&&nt.OptionalHeader.SizeOfImage==0x9d3000)
        return ShellSupport::RendererOnly;
    // Serviced 26100 shell: PDB-verified bridge entry points have exact prologue
    // checks in Windhawk and preserve the 26100.9974 callback bodies/ABI.
    if((nt.FileHeader.TimeDateStamp==0x4630d73d||nt.FileHeader.TimeDateStamp==0xbd038b22)&&nt.OptionalHeader.SizeOfImage==0x9ea000)
        return ShellSupport::RendererOnlyCurrent;
    std::fprintf(logFile,"SHELL unsupported timestamp=%08lx image_size=%lx\n",
        static_cast<unsigned long>(nt.FileHeader.TimeDateStamp),static_cast<unsigned long>(nt.OptionalHeader.SizeOfImage));
    return ShellSupport::Unsupported;
}
bool WaitForShellDesktop(){
    const ULONGLONG started=GetTickCount64();
    do {
        const HWND shell=GetShellWindow();
        RECT bounds{};
        DWORD_PTR result{};
        if(shell&&GetWindowRect(shell,&bounds)&&!IsRectEmpty(&bounds)&&
           SendMessageTimeoutW(shell,WM_NULL,0,0,SMTO_ABORTIFHUNG|SMTO_BLOCK,150,&result))
            return true;
        Sleep(100);
    }while(GetTickCount64()-started<1500);
    return false;
}

struct Thumbnail {
    HTHUMBNAIL handle{}; ComPtr<IDCompositionVisual> visual;
    HWND source{};
    IDCompositionVisual* parent{};
    // A cached cover can outlive the desktop root after an Overview rebuild.
    ComPtr<IDCompositionVisual> parentOwner;
    std::optional<RECT> cachedBounds;
    Thumbnail()=default; Thumbnail(const Thumbnail&)=delete;Thumbnail& operator=(const Thumbnail&)=delete;
    Thumbnail(Thumbnail&& other)noexcept:handle(other.handle),visual(std::move(other.visual)),
        source(other.source),parent(other.parent),parentOwner(std::move(other.parentOwner)),cachedBounds(other.cachedBounds){other.handle=nullptr;}
    ~Thumbnail(){if(handle)DwmUnregisterThumbnail(handle);}
};
struct Source {
    HWND window; RECT bounds; int desktop; bool minimized=false; DWORD thread{},process{};
    RECT frameInsets{};
};
class Renderer {
public:
    HWND window{},stopWindow{}; DesktopAdapter desktops; ComPtr<IVirtualDesktopManager> publicManager;
    ComPtr<ID3D11Device> d3d; ComPtr<IDCompositionDesktopDevice> device;
    ComPtr<IDCompositionTarget> target; ComPtr<IDCompositionVisual2> root,sceneRoot;
    ComPtr<IDCompositionSurface> edgeBackdrop;
    std::vector<Thumbnail> thumbnails;
    std::vector<Source> overviewSources;
    struct DesktopVisit { ULONGLONG at; GUID desktop; };
    std::vector<DesktopVisit> launchDesktopHistory;
    enum class WordWindow { Splash, Main };
    struct WordLaunch {
        HWND window;
        DWORD process,thread;
        GUID origin;
        double expires,nextAttempt;
        WordWindow kind;
        bool shown=false,placed=false;
    };
    struct WordProcess { DWORD pid; ULONGLONG started; HWND splash{},main{}; };
    std::vector<WordLaunch> pendingWordLaunches;
    std::vector<WordProcess> seenWordLaunches;
    static constexpr UINT_PTR WordPlacementTimer=14;
    static constexpr UINT WordPlacementEvent=WM_APP+123;
    bool routingWordLaunches=false;
    std::vector<Thumbnail> overviewThumbnails,retiringOverviewThumbnails,retiredUpper;
    struct PreparedOverviewPreview {
        RECT bounds;
        DWORD thread,process;
        Thumbnail thumbnail;
    };
    std::unordered_map<HWND,PreparedOverviewPreview> preparedOverviewPreviews;
    size_t overviewPrepareCursor=0;
    int overviewPrepareDesktop=-1;
    static constexpr size_t CrowdedOverviewThreshold=32,OverviewPrepareLimit=32;
    ComPtr<IDCompositionVisual2> versionBadge,supportBadge;
    static constexpr wchar_t ProjectUrl[]=L"https://github.com/HeatSeas/WinFlow";
    bool SupportHit(POINT pt)const{
        constexpr RECT hit{158,8,270,28};
        return supportBadge && currentDisplay.primary && !companionView && PtInRect(&hit,pt);
    }
    void DrawSupport(){
        auto surface=DockLabel(112,L"Support me  \u2665",20);
        if(!surface)return;
        Check(supportBadge->SetContent(surface.Get()),"draw support button");
        RoundOverviewVisual(supportBadge.Get(),112.f,20.f,10.f);
    }
    bool BlockDragScroll() const {
        return pressedApp>=0 || appDragging || pressedDesktop>=0 || desktopDragging ||
            GetPropW(window,L"Flow.CardHeld")!=nullptr || (GetAsyncKeyState(VK_LBUTTON)&0x8000);
    }
    struct PreviewResolution {
        ComPtr<IDCompositionEffectGroup> nativeOpacity,compactOpacity;
        float nativeHidden=0.f,blend=-1.f;
    };
    struct OverviewCard {
        ComPtr<IDCompositionVisual2> visual;
        ComPtr<IDCompositionVisual2> page;
        ComPtr<IDCompositionVisual2> slot;
        ComPtr<IDCompositionVisual2> title;
        ComPtr<IDCompositionEffectGroup> titleOpacity,viewportOpacity;
        float viewportAlpha=1.f;
        ComPtr<IDCompositionEffectGroup> revealEffect;
        ComPtr<IDCompositionRectangleClip> cornerClip;
        float nativeRadius{}, lastRadius=-1.f;
        RECT frameInsets{};
        float lastFrameCrop=-1.f;
        RECT from{},to{};
        double reflowStarted=0.;
        float reflowX{},reflowY{},reflowWidth{};
        POINT revealTarget{};
        HWND source{};
        int desktop{},captionWidth{};
        bool pinned=false,minimized=false,cachedMinimized=false,retainedPreview=false,hasPreview=false;
        SIZE previewPixels{};
        PreviewResolution resolution;
        ComPtr<IDCompositionVisual> compactPending;
        bool scrollCulled=false;
    };
    std::vector<OverviewCard> overviewCards;
    int pressedApp=-1,appDropDesktop=-1;
    double appClickStarted=0.;
    bool appDragging=false;
    RECT appDropBounds{};
    bool appDropMinimized=false;
    HWND dockLandingSource{};
    bool dockLandingPreviewReady=false;
    double appDropStarted=0;
    double appReturnStarted=0;
    struct DragBounds {double x=0,y=0,scale=1.;};
    DragBounds appDropStart{};
    DragBounds appDragBounds{},appReturnFrom{};
    HWND closingApp{};
    DWORD closingAppProcess=0,closingAppThread=0;
    double closingAppUntil=0.,closingAppReturnEnd=0.;
    double appReflowUntil=0;
    bool closeRequestSent=false;
    ComPtr<IDCompositionVisual2> appCloseButton;
    ComPtr<IDCompositionEffectGroup> appCloseOpacity;
    NativeCurve appCloseFade{};
    double appCloseFadeStarted=0.;
    int hoveredApp=-1;
    RECT appCloseBounds{};
    POINT appPress{},appPointer{};
    double appDragX=0,appDragY=0,appDragFactor=1.;
    ComPtr<IDCompositionVisual2> selectionFrame;
    ComPtr<IDCompositionVisual2> overviewScene;
    ComPtr<IDCompositionEffectGroup> overviewScrim;
    ComPtr<IDCompositionVisual2> overviewStrip,desktopDock,overviewWallpaperHost,overviewSlideWallpaper;
    std::vector<Thumbnail> overviewSlideWallpaperThumbnails;
    std::vector<ComPtr<IDCompositionVisual2>> overviewPages;
    std::vector<ComPtr<IDCompositionRectangleClip>> overviewPageClips;
    std::vector<ComPtr<IDCompositionEffectGroup>> emptyPageLabels;
    static constexpr float CaptionLift=25.f;
    std::vector<double> gridScroll,gridScrollMax;
    std::vector<GUID> gridDesktopIds;
    double gridScrollGoal=0;
    double gridScrollSpeed=0;
    int compactPage=-1,compactSlot=-1;
    bool preserveDockScroll=false;
    ComPtr<IDCompositionVisual2> dockContent;
    ComPtr<IDCompositionVisual2> dockClose,newDesktopVisual;
    ComPtr<IDCompositionEffectGroup> dockCloseOpacity;
    NativeCurve dockCloseFade{};
    double dockCloseFadeAt=0.;
    ComPtr<IDCompositionVisual2> retiringDockTile;
    std::vector<Thumbnail> retiringDockThumbnails;
    int dockHover=-1;
    int pendingNewTile=-1;
    ComPtr<IDCompositionSurface> minimizedFill;
    double dockScroll=0,dockScrollGoal=0,dockScrollSpeed=0,dockScrollMax=0;
    LONG dockLeft=0,dockRight=0;
    POINT dragPointer{};
    double dragScrollOrigin=0;
    std::vector<double> dragSlotOffsets;
    ComPtr<IDCompositionVisual2> dockHighlight,dockDropMarker;
    ComPtr<IDCompositionEffectGroup> dockDropOpacity;
    int markedDock=-1;
    struct RenamePose {int width,height,y;BYTE alpha;};
    struct DockCaption {
        ComPtr<IDCompositionVisual2> visual;
        ComPtr<IDCompositionEffectGroup> opacity;
        ComPtr<IDCompositionVisual2> tileContent, closingPill;
        ComPtr<IDCompositionEffectGroup> pillOpacity;
        ComPtr<IDCompositionScaleTransform> pillScale;
        double closingAt=0.;
        bool labelAttached=true;
        RenamePose closeFrom{};
    };
    std::vector<DockCaption> dockCaptions;
    std::vector<unsigned> dockMinimizedCounts;
    GUID renameDesktopId{};
    RECT renameBounds{};
    double renameOpenedAt=0.;
    LARGE_INTEGER renameChromeSubmitted{};
    int renameTile=-1;
    RenamePose renameStart{};
    HFONT renameFont{};
    ULONG_PTR renameGraphicsToken{};
    static constexpr int RenameHeight=34, RenameTextInset=29;
    static constexpr COLORREF RenameFill=RGB(25,31,47);
    NativeCurve dockDropFade{},dockDropMotion{};
    double dockDropMotionAt=0.;
    double dockDropFadeStarted=0,dockDropConfirmAt=0.;

    std::vector<ComPtr<IDCompositionEffectGroup>> dockEdgeOpacity;
    ComPtr<IDCompositionSurface> dockRimSurface,dockOutlineSurface,dockActiveSurface,dockMarkerSurface;
    SIZE dockRimSize{},dockOutlineSize{};
    std::array<ComPtr<IDCompositionSurface>,2> dockFeatherSurfaces;
    int dockFeatherHeight=0;
    struct DockAppHit {
        HWND source;
        RECT pixels;
        int desktop;
        bool front;
        double readyAt;
    };
    std::vector<DockAppHit> dockAppHits;
    HWND dockPressedApp{};
    struct DockPreviewWork {
        HWND source;
        RECT bounds,pixels;
        ComPtr<IDCompositionVisual2> parent;
        DWORD thread,process;
        bool lastInTile;
        ComPtr<IDCompositionEffectGroup> tileOpacity,snapshotOpacity;
        int desktop;
    };
    std::vector<DockPreviewWork> dockPreviewWork;
    size_t dockPreviewNext=0;
    unsigned dockPreviewRegistered=0;
    struct FullscreenReturn {
        HWND window{};
        DWORD thread{},process{};
        GUID desktop{};
        double requestedAt{};
        bool departed=false;
        double landedAt{},lastAttempt{},presentedAt{};
        unsigned attempts{};
        bool focusRequested=false;
    };
    std::optional<FullscreenReturn> fullscreenReturn;
    std::optional<FullscreenReturn> pendingGame;
    bool reversingExclusive=false;
    void ReturnExclusive(){
        if(!pendingGame||!IsWindow(pendingGame->window)||!IsIconic(pendingGame->window)||
           selected<0||selected>=int(desktops.ids.size())||
           !IsEqualGUID(pendingGame->desktop,desktops.ids[selected]))return;
        auto saved=*pendingGame;DWORD pid=0;
        if(GetWindowThreadProcessId(saved.window,&pid)!=saved.thread||pid!=saved.process)return;
        pendingGame.reset();fullscreenReturn=saved;
        nextFullscreenCheck=Now()+.15;
        std::fputs("MODE deferred game until overlay hidden\n",logFile);
        std::fflush(logFile);
    }
    HWND revealFront=nullptr;
    DWORD revealFrontPid=0,revealFrontThread=0;
    std::vector<HWND> revealOrder;
    std::unordered_map<HWND,POINT> revealAnchors;
    bool orderAligned=false; double nextOrderCheck=0.; int orderPass=0;
    void CaptureRevealOrder(){
        revealOrder.clear();revealAnchors.clear();
        // Window enumeration performed for a cached scene can predate a focus change.
        int count=0;
        for(HWND h=GetTopWindow(nullptr);h&&count++<2048;h=GetWindow(h,GW_HWNDNEXT)){
            if(std::find(revealOrder.begin(),revealOrder.end(),h)!=revealOrder.end())break;
            if(std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& q){
                return q.window==h&&q.desktop==selected&&!q.minimized;}))revealOrder.push_back(h);
        }
    }
    void AlignRevealOrder(){
        if(orderAligned||!acceptInputs||revealRestoreExplicit||revealOrder.size()<2||Now()<nextOrderCheck)return;
        nextOrderCheck=Now()+.021;
        if(++orderPass>=5)orderAligned=true;
        HWND previous=nullptr;
        int adjusted=0;
        for(auto h:revealOrder){
            auto found=std::find_if(revealCommits.begin(),revealCommits.end(),[&](auto& r){return r.window==h;});
            if(found==revealCommits.end())continue;
            DWORD pid=0;
            if(GetWindowThreadProcessId(h,&pid)!=found->thread||pid!=found->process||
               !RestorePresented(h)||GetWindow(h,GW_OWNER)||(GetWindowLongPtrW(h,GWL_EXSTYLE)&WS_EX_TOPMOST))continue;
            if(previous){
                bool above=false;int count=0;
                for(HWND w=GetWindow(h,GW_HWNDPREV);w&&count++<512;w=GetWindow(w,GW_HWNDPREV))
                    if(w==previous){above=true;break;}
                if(!above&&IsWindow(previous))
                    adjusted+=!!SetWindowPos(h,previous,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_NOOWNERZORDER|SWP_ASYNCWINDOWPOS);
            }
            previous=h;
        }
        if(!adjusted&&orderPass>=3)orderAligned=true;
        if(adjusted||orderAligned)std::fprintf(logFile,"RESTORE order tracked=%zu adjusted=%d\n",revealOrder.size(),adjusted);
    }

    double nextFullscreenCheck=0.;
    double fullscreenSwipeScale=0.,fullscreenSwipeDelta=0.;
    GUID fullscreenSwipeOrigin{};
    bool fullscreenPreview=false;
    std::future<FlowFullscreen::Frame> fullscreenCapture;
    HWND fullscreenCaptureSource{};
    struct FullscreenSlide {
        GUID destination{};
        HWND source{};
        HMONITOR monitor{};
        int direction{};
        double committedAt{};
        bool confirmed=false;
    };
    std::optional<FullscreenSlide> fullscreenSlide;
    struct FullscreenDeparture {
        GUID origin{};
        GUID destination{};
        HWND source{};
        double deadline{};
    };
    std::optional<FullscreenDeparture> fullscreenDeparture;
    double fullscreenSlideUntil=0.;
    GUID fullscreenSlideDesktop{};
    ComPtr<IDCompositionVisual2> glassGlowHost,glassGlow;
    ComPtr<IDCompositionEffectGroup> glassGlowOpacity;
    ComPtr<IDCompositionSurface> glassGlowSurface;
    std::optional<POINT> glowPointer;
    double glowX=0.,glowY=0.,glowGoalX=0.,glowGoalY=0.,glowTime=0.;
    double glowFadeAt=0.;
    NativeCurve glowFade{};
    std::unique_ptr<CompositorTimeline> overviewTimeline;
    std::vector<RECT> desktopTiles;
    struct DockTileMotion { NativeCurve x{},y{}; double started{}; };
    std::vector<DockTileMotion> dockTileMotion;
    POINT desktopPressOffset{};
    bool overviewOverPendingDesktop=false;
    NativeCurve reorderOutline{};
    double reorderOutlineAt=0.;
    ComPtr<IDCompositionSurface> overviewScrimSurface;
    RECT newDesktopTile{};
    int pressedDesktop=-1;
    POINT desktopPress{};
    double overviewSlideEnd=0;
    std::array<ComPtr<IDCompositionVisual2>,4> selectionEdges;
    std::array<ComPtr<IDCompositionScaleTransform>,4> selectionScales;
    std::array<ComPtr<IDCompositionVisual2>,4> selectionCorners;
    std::array<ComPtr<IDCompositionScaleTransform>,4> cornerScales;
    std::array<ComPtr<IDCompositionSurface>,4> cornerSurfaces;
    static constexpr int SelectionRadius=13;
    int selectedCard=-1;
    RECT selectionFrom{},selectionTo{},selectionCurrent{};
    double selectionStart=0;
    bool selectionMorph=false;
    std::array<std::optional<CompositorTimeline>,4> selectionTracks;
    HWND openingWindow{},interruptedOpeningWindow{},pendingOpenWindow{},renameEdit{},renameHost{};
    unsigned long long overviewOpenId=0;
    struct OverviewOpenIdentity {
        HWND window{};
        DWORD thread{},process{};
        GUID desktop{};
    };
    OverviewOpenIdentity overviewOpenTarget{};
    double overviewOpenIntentUntil=0.;
    double overviewWindowReadyAt=0.;
    LARGE_INTEGER overviewReadyFrame{};
    ComPtr<IDCompositionSurface> dockPanelMaterial;
    SIZE dockPanelMaterialSize{};
    RECT overviewReadyBounds{};
    HWND restoringWindow{},restoreForeground{};
    DWORD restoringProcess=0,restoreInputTick=0;
    double restoreDeadline=0.;
    std::vector<ComPtr<IDCompositionVisual2>> dockTiles;
    bool desktopDragging=false;
    GUID overviewFocusDestination{};
    double overviewFocusUntil=0.,overviewTaskbarUntil=0.,overviewTaskbarHoverAt=0.;
    HWND overviewTaskbarInitialForeground{},overviewEntryForeground{},overviewTaskbarMinimizing{};
    bool overviewUnderTaskbar=false;
    double overviewTaskbarPreviewAt=0.;
    double overviewTaskbarBarClickUntil=0.;
    bool overviewTaskbarPreviewClick=false;
    HWND overviewTaskbarPressedPopup{};
    std::optional<POINT> overviewTaskbarGesturePointer;
    HHOOK overviewTaskbarMouseHook{};
    LONG desktopDragOffset=0,desktopDragY=0;
    int dragTarget=-1;
    double dragGoalX=0,dragGoalY=0,dragVisualX=0,dragVisualY=0,dragVelocityY=0;
    double overviewCacheUntil=0;
    int overviewCacheDesktop=-1;
    struct LabelCacheEntry {
        int width,height;
        bool plain;
        std::wstring text;
        ComPtr<IDCompositionSurface> surface;
    };
    std::vector<LabelCacheEntry> labelCache;
    std::unordered_map<int,ComPtr<IDCompositionRectangleClip>> overviewCaptionClips;
    std::unordered_map<DWORD,std::wstring> processNames;
    double dockSlideUntil=0;
    double overviewStarted=0,overviewProgress=0,overviewCloseFrom=1;
    double renderedOverviewProgress=-1.;
    unsigned long long overviewFrameCommits=0;
    bool overviewPilot=false,overviewClosing=false;
    bool standaloneOverview=false,sceneLayoutStale=false;
    bool overviewEnabled=false,overviewVisible=false,overviewDragging=false;
    bool overviewBrowsing=false;
    enum class DesktopReveal { None, Minimize, Restore };
    DesktopReveal desktopReveal=DesktopReveal::None;
    double renderedRevealProgress=-1.;
    bool revealCommitted=false;
    double revealCoverUntil=0.,handoffStarted=0.;
    double revealHandoff=0.,revealSettledAt=0.,revealDissolveEnd=0.;
    ComPtr<IDCompositionEffectGroup> revealDissolve;
    bool intensiveLogging=false;
    bool morphAnimations=true,revealMorphAnimations=true;
    unsigned long long revealId=0;
    double revealStarted=0.,lastRevealFrame=0.,largestRevealGap=0.;
    unsigned revealFrames=0;
    bool overviewExitAfterSlide=false;
    struct DeferredOverview {
        bool waiting=false,finished=false,cancelled=false,forceOverview=false;
        int initial=0;
        long long movement=0;
        bool button=false;
        bool keyboard=false;
    } deferredOverview;
    // Keep at most one current stroke across a Windows handoff. Its travel
    // remains live, so a held stroke can take over before fingers are lifted.
    struct LiveStroke {int travel=0;double at=0.;bool down=false,openOverview=false;};
    LiveStroke stroke{};
    void ResetVerticalQueue(){stroke={};}
    bool WaitingForView() const {
        return revealCommitted||deferredOverview.waiting||displaySuspended||NativeSwitchPending();
    }
    void VerticalBegin(int initial){
        const bool sameExit=overviewVisible&&!overviewDragging&&overviewGoal==0.&&
           ((desktopReveal==DesktopReveal::None&&initial>0)||
            (desktopReveal!=DesktopReveal::None&&initial<0));
        const bool twice=initial<0&&stroke.travel<=-840&&Now()-stroke.at<.22;
        const bool cancelPending=stroke.at&&stroke.travel*initial<0&&revealCommitted&&
           ((initial>0&&desktopReveal==DesktopReveal::Minimize)||
            (initial<0&&desktopReveal==DesktopReveal::Restore));
        stroke={};
        if(cancelPending)return;
        if(WaitingForView()||sameExit){
            stroke={initial,Now(),true,twice};
            if(revealDissolveEnd)revealDissolveEnd=Now();
            return;
        }
        BeginOverview(initial);
    }
    void VerticalMove(int delta){
        if(!stroke.down){MoveOverview(delta);return;}
        stroke.travel=std::clamp(stroke.travel+std::clamp(delta,-20000,20000),-30000,30000);
        stroke.at=Now();
    }
    void VerticalEnd(bool cancel){
        if(!stroke.down){EndOverview(cancel);return;}
        if(cancel||std::abs(stroke.travel)<840){stroke={};return;}
        stroke.down=false;stroke.at=Now();
    }
    void DrainVertical(){
        if(!stroke.at)return;
        const double age=Now()-stroke.at;
        if(age>(stroke.down?.55:.22)||failed||displaySuspended){stroke={};return;}
        if(!ready||active||dragging||WaitingForView()||overviewDragging||
           desktopReveal!=DesktopReveal::None||(overviewVisible&&overviewGoal==0.))return;
        const auto next=stroke;stroke={};
        std::fprintf(logFile,"VERTICAL takeover held=%d age_ms=%.1f dy=%d\\n",next.down,age*1000,next.travel);
        BeginOverview(next.travel,false,next.openOverview);
        if(!next.down)EndOverview(false);
    }
    bool overviewKeyboardMotion=false;
    double overviewGoal=0,overviewBase=0,overviewDelta=0,overviewInput=0;
    double verticalTravel=0.;
    double verticalVelocity=0.,verticalResidual=0.,verticalFrameAt=0.,verticalGestureAt=0.;
    double verticalGapLoggedAt=0.;
    SharedThumbnail createShared{}; HMODULE dwm{},dcomp{};
    RECT work{}; int width=0,height=0,selected=-1,anchor=-1;
    bool ready=false,active=false,dragging=false,dirty=true,failed=false,closing=false,acceptInputs=false;
    bool displaySuspended=false, workAreaUpdatePending=false;
    FlowDisplay currentDisplay{};
    std::vector<FlowDisplay> displayLayout,pendingLayout;
    HWND secondaryWindow{};
    ComPtr<IDCompositionTarget> secondaryTarget;
    ComPtr<IDCompositionVisual2> secondaryStrip,secondaryDesktopRoot,secondaryOverviewRoot;
    std::vector<Thumbnail> secondaryThumbnails;
    // One coordinator owns input and shell switches. Both screens use the same scene builder.
    std::unique_ptr<Renderer> upper;
    std::vector<std::wstring> pairedNames;
    bool companionView=false;
    bool upperRebuild=true;
    Renderer* coordinator=nullptr;
    Renderer* MainView(){return coordinator?coordinator:this;}
    Renderer* Peer(){return coordinator?coordinator:upper.get();}
    Renderer* AtPointer(POINT& pt){
        auto* other=Peer();
        if(!other)return this;
        POINT screen{pt.x+work.left,pt.y+work.top};
        if(!PtInRect(&other->work,screen))return this;
        pt={screen.x-other->work.left,screen.y-other->work.top};return other;
    }
    ComPtr<IDCompositionVisual2> continuation,continuationRoot;
    std::vector<Thumbnail> dragClones;
    Renderer* dropView=nullptr;
    double dockEntry=0;
    void ClearContinuation(){
        if(continuationRoot&&continuation)continuationRoot->RemoveVisual(continuation.Get());
        continuation.Reset();continuationRoot.Reset();dragClones.clear();
        if(dropView&&dropView!=this)dropView->ShowDockDrop(-1);
        dropView=nullptr;dockEntry=0;
    }
    void ContinueDrag(OverviewCard& card,DragBounds b){
        auto* peer=Peer();if(!peer||!peer->overviewScene)return;
        LONG w=card.from.right-card.from.left,h=card.from.bottom-card.from.top;
        float x=float(b.x+work.left-peer->work.left),y=float(b.y+work.top-peer->work.top);
        if(!continuation){
            if(x+w*b.scale< -100||y+h*b.scale< -100||x>peer->width+100||y>peer->height+100)return;
            ComPtr<IDCompositionVisual2> layer;
            Check(device->CreateVisual(&layer),"create continuous drag layer");
            RECT local{0,0,w,h};
            if(!peer->AddThumbnail(card.source,card.from,layer.Get(),dragClones,true,false,nullptr,nullptr,nullptr,nullptr,&local))return;
            layer->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
            RoundOverviewVisual(layer.Get(),float(w),float(h),card.nativeRadius);
            continuation=layer;continuationRoot=peer->overviewScene;
            Check(continuationRoot->AddVisual(layer.Get(),FALSE,nullptr),"extend drag across monitors");
        }
        float scale=float(b.scale);
        D2D_MATRIX_3X2_F pose{scale,0,0,scale,x,y};
        Check(continuation->SetTransform(pose),"position continuous drag");
    }
    int secondaryOverviewDesktop=-1;
    LONG secondaryWidth{};
    ComPtr<IDCompositionSurface> secondaryWallpaper;
    RECT secondaryWallpaperArea{};
    bool enableSecondary=false;
    bool pendingDisplayValid=false;
    bool timerRaised=false;
    double nextWarmAttempt=0.;
    std::vector<ComPtr<IDCompositionVisual2>> upperPages;
    int savedRenderPriority=THREAD_PRIORITY_ERROR_RETURN;
    ShellSupport shellSupport=ShellSupport::Unsupported;
    bool integratedInput=false; bool desktopBridgeConnected=false,overviewBridgeConnected=false;
    double nextBridgeCheck=0.;
    double nextDisplayCheck=0.,pausedAt=0.;
    unsigned displayEvents=0;
    bool modeResize=false;
    bool layoutBusy=false,layoutAgain=false;
    static bool SameBounds(const std::vector<FlowDisplay>& a,const std::vector<FlowDisplay>& b){
        return std::is_permutation(a.begin(),a.end(),b.begin(),b.end(),[](auto& x,auto& y){
            return x.primary==y.primary&&EqualRect(&x.bounds,&y.bounds);
        });
    }
    struct ModeState{
        HWND game=nullptr;DWORD pid=0,tid=0;
        double since=0,quiet=0,restoreAfter=0,actionAt=0,departAt=0;
        int axis=0,delta=0,action=0,follow=0;double followAt=0.;bool frozen=false;
        struct Saved{HWND h;DWORD pid,tid,dpi;RECT box;GUID desktop;RECT clamped{};};
        std::vector<Saved> saved;
        std::vector<FlowDisplay> home;
    } mode;
    static bool SameGeometry(const std::vector<FlowDisplay>& a,const std::vector<FlowDisplay>& b){
        return std::is_permutation(a.begin(),a.end(),b.begin(),b.end(),[](auto& x,auto& y){
            return x.primary==y.primary&&EqualRect(&x.bounds,&y.bounds)&&EqualRect(&x.work,&y.work);
        });
    }
    void CheckClampedWindows(){
        for(auto& s:mode.saved){
            RECT cur{};
            if(!GetWindowRect(s.h,&cur)||IsIconic(s.h)||IsZoomed(s.h)||EqualRect(&cur,&s.box))continue;
            for(auto& d:pendingLayout){
                RECT fit{};
                if(!IntersectRect(&fit,&d.work,&cur))continue;
                const LONG w=cur.right-cur.left,h=cur.bottom-cur.top;
                if((w<s.box.right-s.box.left||h<s.box.bottom-s.box.top)&&
                    (abs(w-(d.work.right-d.work.left))<22||abs(h-(d.work.bottom-d.work.top))<22))
                    s.clamped=cur;
            }
        }
    }
    bool GameIdentity()const{
        DWORD pid=0;
        return mode.game&&GetWindowThreadProcessId(mode.game,&pid)==mode.tid&&pid==mode.pid;
    }
    void RememberMode(const std::vector<FlowDisplay>& next){
        if(!acceptInputs||mode.frozen||next.empty()||next.size()!=displayLayout.size())return;
        if(std::is_permutation(next.begin(),next.end(),displayLayout.begin(),displayLayout.end(),[](auto& a,auto& b){
            return EqualRect(&a.bounds,&b.bounds)&&a.primary==b.primary;}))return;
        HWND game=GetForegroundWindow();
        if(!game||game==window||game==secondaryWindow||IsShellFocus(game)||IsIconic(game)||IsZoomed(game))return;
        RECT rect{};if(!GetWindowRect(game,&rect))return;
        bool temporary=false;
        for(auto& d:next){
            MONITORINFOEXW mi{};mi.cbSize=sizeof(mi);
            DEVMODEW reg{};reg.dmSize=sizeof(reg);
            if(!GetMonitorInfoW(d.monitor,&mi)||!EnumDisplaySettingsW(mi.szDevice,ENUM_REGISTRY_SETTINGS,&reg))continue;
            if(reg.dmPelsWidth==DWORD(d.bounds.right-d.bounds.left)&&reg.dmPelsHeight==DWORD(d.bounds.bottom-d.bounds.top))continue;
            RECT original{reg.dmPosition.x,reg.dmPosition.y,reg.dmPosition.x+LONG(reg.dmPelsWidth),reg.dmPosition.y+LONG(reg.dmPelsHeight)};
            auto was=std::find_if(displayLayout.begin(),displayLayout.end(),[&](auto& old){
                return old.primary==d.primary&&EqualRect(&old.bounds,&original);});
            if(was==displayLayout.end())continue;
            if(!CoversDisplay(rect,original)&&!CoversDisplay(rect,d.bounds)&&
               !(MonitorFromWindow(game,MONITOR_DEFAULTTONULL)==d.monitor&&
                rect.right-rect.left>=d.bounds.right-d.bounds.left-2&&rect.bottom-rect.top>=d.bounds.bottom-d.bounds.top-2))continue;
            temporary=true;break;
        }
        if(!temporary)return;
        mode={};mode.frozen=true;mode.since=Now();mode.home=displayLayout;mode.game=game;
        mode.tid=GetWindowThreadProcessId(game,&mode.pid);
        for(auto& q:overviewSources){
            if(q.desktop!=selected||q.minimized||q.window==game||IsZoomed(q.window)||IsIconic(q.window)||
               !q.thread||!q.process||!IsWindowVisible(q.window)||IsRectEmpty(&q.bounds))continue;
            if(selected<0||selected>=int(desktops.ids.size()))continue;
            mode.saved.push_back({q.window,q.process,q.thread,GetDpiForWindow(q.window),q.bounds,desktops.ids[selected]});
        }
        std::fprintf(logFile,"MODE hold normal=%zu\n",mode.saved.size());std::fflush(logFile);
    }
    void RecoverMode(){
        if(!mode.frozen||displaySuspended||Now()<mode.restoreAfter)return;
        auto past=std::move(mode);mode={};
        if(!SameGeometry(past.home,displayLayout))return;
        if(past.action&&IsIconic(past.game)){
            DWORD pid=0;GUID desk{};
            if(GetWindowThreadProcessId(past.game,&pid)==past.tid&&pid==past.pid&&
               SUCCEEDED(publicManager->GetWindowDesktopId(past.game,&desk))){
                if(past.action>0){
                    pendingGame=FullscreenReturn{past.game,past.tid,pid,desk,Now(),true};
                    gestureMinimized[past.game]={past.tid,pid,desk,Now()};
                }else if(Now()-past.actionAt<2.)
                    fullscreenReturn=FullscreenReturn{past.game,past.tid,pid,desk,Now(),true};
            }
        }
        int fixed=0;
        for(auto& item:past.saved){
            HWND h=item.h;DWORD pid=0;RECT current{};GUID desktop{};
            if(GetWindowThreadProcessId(h,&pid)!=item.tid||pid!=item.pid||!IsWindowVisible(h)||IsIconic(h)||IsZoomed(h)||
               GetDpiForWindow(h)!=item.dpi||!GetWindowRect(h,&current)||EqualRect(&current,&item.box)||
               movingWindow==h||IsHungAppWindow(h)||(GetAsyncKeyState(VK_LBUTTON)&0x8000)||
               FAILED(publicManager->GetWindowDesktopId(h,&desktop))||!IsEqualGUID(item.desktop,desktop))continue;
            // Only repair a displaced window that Windows left outside every usable display.
            RECT hit{};bool reachable=false;
            for(auto& d:displayLayout)if(IntersectRect(&hit,&current,&d.work)&&hit.right-hit.left>=64&&hit.top<=current.top+32)reachable=true;
            if(reachable&&(IsRectEmpty(&item.clamped)||!EqualRect(&current,&item.clamped)))continue;
            const auto& b=item.box;
            fixed+=!!SetWindowPos(h,nullptr,b.left,b.top,b.right-b.left,b.bottom-b.top,
                SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_NOACTIVATE|SWP_ASYNCWINDOWPOS);
        }
        std::fprintf(logFile,"MODE return repaired=%d action=%d\n",fixed,past.action);std::fflush(logFile);
        if(past.action>0&&past.follow<0&&abs(past.follow)==3300&&Now()-past.followAt<2.){
            ReturnExclusive();return;
        }
        if(past.follow&&Now()-past.followAt<2.&&abs(past.follow)==1&&!NativeSwitchPending()&&!active&&!overviewVisible){
            HandleDesktopKey(past.follow,GetTickCount());
            return;
        }
        if(past.action&&Now()-past.actionAt<2.&&!overviewVisible&&!active&&selected==desktops.Current()&&
           !displaySuspended&&!FullOnOutput(GetForegroundWindow())){
            // A shell query can pump a display message. Never publish a gesture into an obsolete layout.
            layoutBusy=true;layoutAgain=false;
            BeginOverview(past.action,false,past.action<0);
            reversingExclusive=past.action>0&&pendingGame&&overviewVisible&&desktopReveal==DesktopReveal::Minimize;
            EndOverview(false);
            if(past.follow==-past.action&&Now()-past.followAt<2.&&overviewVisible){
                if(desktopReveal!=DesktopReveal::None)
                    deferredOverview={true,true,false,false,past.follow,0,false,false};
                else {BeginOverview(past.follow);EndOverview(false);}
            }
            layoutBusy=false;
            if(layoutAgain){
                auto seen=ReadFlowDisplays();
                if(!SameGeometry(past.home,seen))NoteDisplayLayout(seen);
            }
        }
    }
    bool ModeInput(UINT msg,WPARAM w,LPARAM l){
        if(!displaySuspended||!mode.frozen)return false;
        using namespace MotionProtocol;
        int value=int(INT_PTR(w));
        if(msg==MotionProtocol::Begin||msg==OverviewBegin){
            mode.axis=msg==OverviewBegin?2:1;mode.delta=mode.axis==2?value:0;return true;
        }
        if(msg==MotionProtocol::Move||msg==OverviewMove){
            if(mode.axis)mode.delta=std::clamp(mode.delta+std::clamp(value,-20000,20000),-30000,30000);
            return true;
        }
        if(msg==Keyboard){mode.axis=1;mode.delta=-value*2400;}
        else if(msg!=MotionProtocol::Finish&&msg!=Cancel&&msg!=OverviewEnd)return false;
        int axis=std::exchange(mode.axis,0),delta=mode.delta;
        if(!axis||msg==Cancel||(msg==OverviewEnd&&w)||abs(delta)<(axis==1?450:840))return true;
        if(!GameIdentity()||GetForegroundWindow()!=mode.game||IsIconic(mode.game)||
           SameBounds(mode.home,pendingLayout)||mode.actionAt>0){
            if(mode.actionAt>0&&Now()-mode.actionAt<3.){
                mode.follow=axis==1?(delta>0?-1:1):(delta>0?3300:-3300);
                mode.followAt=Now();
            }
            return true;
        }
        mode.actionAt=Now();
        if(axis==1&&SwitchingEnabled()){
            int origin=desktops.Current(),to=origin+(delta>0?-1:1);
            if(origin>=0&&to>=0&&to<int(desktops.ids.size()))SwitchFromFullscreen(origin,to,false);
        }else if(axis==2&&((delta<0&&OverviewEnabled())||(delta>0&&RevealEnabled()))){
            auto h=mode.game;GUID id{};
            if(FAILED(publicManager->GetWindowDesktopId(h,&id)))return true;
            mode.action=delta>0?3300:-3300;
            if(!ShowWindowAsync(h,SW_MINIMIZE))mode.action=0;
            else if(delta>0)gestureMinimized[h]={mode.tid,mode.pid,id,Now()};
        }
        return true;
    }
    void NoteDisplayLayout(const std::vector<FlowDisplay>& next){
        RememberMode(next);
        mode.quiet=Now()+(mode.frozen&&SameBounds(mode.home,next)?.50:.17);
        if(mode.frozen&&SameBounds(mode.home,next))mode.departAt=Now();
        if(!next.empty()){
            std::fprintf(logFile,"DISPLAY event outputs=%zu",next.size());
            for(auto& d:next)std::fprintf(logFile," [%ld,%ld %ldx%ld work=%ld hz=%lu]",d.bounds.left,d.bounds.top,
                d.bounds.right-d.bounds.left,d.bounds.bottom-d.bounds.top,d.work.bottom-d.work.top,d.refresh);
            std::fputs("\n",logFile);
        }
        if(!displaySuspended)SuspendForDisplayChange();
        ++displayEvents;
        if(!next.empty()&&next.size()<=2){
            const bool different=!pendingDisplayValid||!std::is_permutation(next.begin(),next.end(),pendingLayout.begin(),pendingLayout.end(),SameFlowDisplay);
            if(different){
                pendingLayout=next;pendingDisplayValid=true;
                nextDisplayCheck=Now()+(fullscreenSlide?.025:.075);
            }
        }
    }
    bool invert=false,overlappingSwipe=false,previewMoved=false;
    int lastSwipeStep=0;
    double factor=1,dragDelta=0,gestureSpeed=0;
    DWORD gestureTimestamp=0; double lastInput=0,animationEnd=0,lastRefresh=0;
    unsigned swipeId=0, swipeSamples=0;
    double swipeStarted=0,lastTrace=0,peakSwipeSpeed=0,lastSwipeCommit=-10;
    struct Velocity {DWORD time;double x;}; std::vector<Velocity> velocity;
    std::unique_ptr<CompositorTimeline> timeline;
    HWINEVENTHOOK eventHook{},foregroundHook{},windowActivityHook{}; NOTIFYICONDATAW tray{};
    HWND movingWindow{},externalLandingWindow{};
    double lastGeometryChange=0,externalEventAt=0;
    double lastWindowSetChange=0.;
    struct PinIdentity {DWORD process,thread;bool pinned;double checked;};
    std::unordered_map<HWND,PinIdentity> pinCache;
    struct ScanSnapshot { HWND window; DWORD thread,process; RECT bounds; };
    struct IdleSourceScan {
        std::vector<HWND> windows;
        std::vector<Source> sources;
        size_t next=0;
        double started=0.,maxSlice=0.;
    } sourceScan;
    std::vector<ComPtr<IDCompositionVisual2>> desktopScenes;
    std::vector<ComPtr<IDCompositionVisual2>> desktopSceneContents;
    std::vector<Thumbnail> departureCover;
    ComPtr<IDCompositionEffectGroup> departureLiveOpacity;
    ComPtr<IDCompositionVisual2> departureLive;
    int departureDesktop=-1;
    int attachedSceneFirst=0,attachedSceneLast=-1;
    bool limitDesktopScenes=false, staticDesktopContent=false;
    std::vector<GUID> sceneDesktopIds;
    int externalScene=-1,externalSlot=-1;
    std::vector<int> externalSlots;
    HWND externalForeground{};
    int externalOrigin=-1,externalDestination=-1;
    double externalSwitchObservedAt=0.;
    static constexpr double ExternalStartBudget=.205;
    static constexpr double ExternalCoveredBudget=.320;
    static constexpr double ExternalRetargetBudget=.140;
    static constexpr UINT_PTR ExternalRetryTimer=12, KeyboardSwitchTimer=13, LandingTimer=15;
    unsigned swipePreviewSubmissions=0;
    DWORD swipeMaxDeliveryAge=0;
    bool priorityFailureLogged=false;
    DesktopSwitchWorker shellSwitch;
    GpuSwipeHeadroom gpuHeadroom;
    GameBudget::Monitor gameMonitor;
    int nativeRequest=-1,nativeConfirmed=-1;
    GUID nativeRequestId{};
    double nativeRequestedAt=0.;
    double desktopOverlayShownAt=0.;
    bool nativeDiscarded=false, coalesceSwipeSwitches=false;
    bool earlyLanding=false, animationFirst=false;
    int deferredNative=-1;
    GUID deferredNativeId{};
    std::vector<Thumbnail> landingCover;
    double acceptedIntentAt=0.,coverBlendUntil=0.,coverConfirmedAt=0.,coverBlendSeconds=0.;
    ComPtr<IDCompositionEffectGroup> landingCoverOpacity;
    ComPtr<IDCompositionVisual2> transitionCue;
    ComPtr<IDCompositionEffectGroup> transitionCueOpacity;
    std::unique_ptr<CompositorTimeline> transitionCueTrack;
    double queuedSwipeSince=-1., lastCadenceRelease=-1., lastNativeSubmitAt=-1.;
    double lastCadenceInput=-1.;
    struct KeyboardBurst {
        int target=-1,confirmed=-1;
        GUID destination{};
        double lastKey=-1.,lastNative=-1.,pendingSince=0.,confirmUntil=0.;
        unsigned keys=0,calls=0;
        bool callingShell=false,timerArmed=false;
    } keyboard;
    const char* externalBlocker=nullptr;
    unsigned long long externalPrestageId=0;
    bool externalCoverVisible=false;
    int externalPrestageDesktop=-1;
    unsigned long long externalSequence=0,externalPendingId=0,externalSlideId=0;
    struct RevealCommit { HWND window; DWORD thread, process; bool restoreTransitions; };
    std::vector<RevealCommit> revealCommits;
    struct GestureMinimize { DWORD thread, process; GUID desktop; double at; RECT original{}; };
    std::unordered_map<HWND,GestureMinimize> gestureMinimized;
    double revealEligibilityAt=0.;
    bool revealRestoreExplicit=false,revealFromGesture=false;
    RevealCommit overviewRestore{};
    double overviewRestoreUntil=0.;
    double overviewFocusStarted=0.,overviewFocusConfirmedAt=0.,overviewFocusRetryAt=0.;
    int revealBottom=0;
    int fullscreenBottom=0;
    HWND overviewFullscreen{};
    double fullscreenExitAt=0.;
    double trayProbeAt=0.;
    int trayChecks=0;
    void ScheduleTrayCheck(){
        trayChecks=4;trayProbeAt=Now()+.040;
    }
    void CheckOverviewTray(double now){
        if(!trayChecks||now<trayProbeAt||overviewProgress<.92||NativeSwitchPending()||
           desktopReveal!=DesktopReveal::None||OverviewIsClosing()||openingWindow)return;
        --trayChecks;trayProbeAt=now+.095;
        const int inset=FullscreenBottomInset(currentDisplay);
        if(!inset)return;
        const HWND hit=GetAncestor(WindowFromPoint({work.left+width/2,work.bottom+inset/2}),GA_ROOT);
        if(!hit||!CompositedShellOrBrowser(hit)||!IsFullscreenWindow(hit)||!PreviewDesktopMatches(hit,selected))return;
        overviewFullscreen=hit;
        RefreshOverviewTray(hit);
        if(intensiveLogging)std::fprintf(logFile,"TRAY repair desktop=%d checks=%d\n",selected,trayChecks);
    }
    std::vector<Thumbnail> traySlide;
    void ClearTraySlide(){
        for(auto& t:traySlide)if(t.parent)t.parent->RemoveVisual(t.visual.Get());
        traySlide.clear();trayStarted=0;
    }
    NativeCurve trayCurve{};
    double trayStarted=0;
    HWND TopFullscreen(int index,HWND preferred=nullptr) const {
        if(preferred&&IsWindowVisible(preferred)&&!IsIconic(preferred))
            return IsFullscreenWindow(preferred)?preferred:nullptr;
        // A foreground change can precede the next z-order scan. The settled
        // snapshot records the actual front window and is invalidated on focus.
        if(const auto* preview=LandingCoverFor(index);preview&&preview->wholeDesktop){
            const auto& image=preview->image;
            DWORD pid=0;
            if(image.window&&IsWindowVisible(image.window)&&!IsIconic(image.window)&&
               GetWindowThreadProcessId(image.window,&pid)==image.thread&&pid==image.process&&
               std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& s){
                   return s.window==image.window&&s.desktop==index;
               }))return IsFullscreenWindow(image.window)?image.window:nullptr;
        }
        // Sources are enumerated front to back. Stop at the first real app.
        for(const auto& s:overviewSources){
            if((s.desktop!=index&&s.desktop!=-2)||s.minimized||!IsWindowVisible(s.window)||IsIconic(s.window))continue;
            RECT overlap{};
            if(!IntersectRect(&overlap,&s.bounds,&work))continue;
            return CoversDisplay(s.bounds,currentDisplay.bounds)&&IsFullscreenWindow(s.window)?s.window:nullptr;
        }
        return nullptr;
    }
    void RefreshOverviewTray(HWND source){
        if(!source||!CompositedShellOrBrowser(source))return;
        ComPtr<ITaskbarList2> taskbar;
        HRESULT hr=CoCreateInstance(CLSID_TaskbarList,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(taskbar.GetAddressOf()));
        if(SUCCEEDED(hr))hr=taskbar->HrInit();
        if(SUCCEEDED(hr))hr=taskbar->MarkFullscreenWindow(source,FALSE);
        std::fprintf(logFile,"OVERVIEW browser tray refresh hr=%lx\n",hr);
    }
    HWND DisplayTray()const{
        if(currentDisplay.primary)return FindWindowW(L"Shell_TrayWnd",nullptr);
        HWND h=nullptr;
        while((h=FindWindowExW(nullptr,h,L"Shell_SecondaryTrayWnd",nullptr)))
            if(MonitorFromWindow(h,MONITOR_DEFAULTTONEAREST)==currentDisplay.monitor)return h;
        return nullptr;
    }
    bool AttachTray(IDCompositionVisual2* parent){
        if(!parent)return false;
        if(!traySlide.empty()&&traySlide.back().parent==parent)return true;
        ClearTraySlide();
        RECT r{};
        const HWND bar=DisplayTray();
        if(!bar||!GetWindowRect(bar,&r)||abs(r.top-work.bottom)>2||r.bottom<=work.bottom)return false;
        if(!AddThumbnail(bar,r,parent,traySlide,true))return false;
        traySlide.back().parentOwner=parent;
        return true;
    }
    void SlideTray(int index,double duration,HWND landing=nullptr){
        if(overviewVisible||!sceneRoot)return;
        if(secondaryWindow&&upper)upper->SlideTray(index,duration);
        const bool wasFull=fullscreenBottom!=0;
        const bool toFull=TopFullscreen(index,landing)!=nullptr;
        if(toFull&&!fullscreenBottom)SetBottomCover(FullscreenBottomInset(currentDisplay));
        if(wasFull||toFull)std::fprintf(logFile,"TRAY route target=%d fromFull=%d toFull=%d primary=%d\n",index,wasFull,toFull,currentDisplay.primary);
        // A reversal between two fullscreen pages must never inherit a rising tray.
        if(wasFull&&toFull&&trayStarted&&trayCurve.Value(Now()-trayStarted)>=height+fullscreenBottom-1){
            ClearTraySlide();
            return;
        }
        if(!fullscreenBottom||(!trayStarted&&wasFull==toFull))return;
        if(trayStarted&&trayCurve.end==height+(toFull?fullscreenBottom:0))return;
        const double now=Now();
        const double from=trayStarted?trayCurve.Value(now-trayStarted):double(height+(wasFull?fullscreenBottom:0));
        const double to=height+(toFull?fullscreenBottom:0);
        if(!AttachTray(sceneRoot.Get()))return;
        trayStarted=now;
        trayCurve={from,0,to,std::clamp(duration*.65,.12,.28)};
        auto slide=UiCurve(static_cast<float>(from),static_cast<float>(to),trayCurve.seconds);
        Check(traySlide.back().visual->SetOffsetY(slide.Get()),"slide taskbar across fullscreen boundary");
        std::fprintf(logFile,"TRAY slide index=%d start=%.1f end=%.1f\n",index,from,to);
    }
    struct RevealSnapshot {
        HWND window; DWORD thread,process;
        RECT bounds;
        int width,height;
        ComPtr<IDCompositionSurface> surface;
        RECT frameInsets{};
    };
    std::vector<RevealSnapshot> revealSnapshots;
    struct SwitchPreview {
        struct WindowIdentity {
            HWND window{};
            DWORD thread{},process{};
            RECT bounds{};
            bool presented=false;
        };
        RevealSnapshot image{};
        RECT crop{},workArea{};
        GUID desktop{};
        double captured{};
        bool wholeDesktop=false;
        bool invalidated=false;
        HWND captureHost{};
        bool verifiedCenter=false;
        std::vector<WindowIdentity> identities;
    };
    struct SwitchCapture {
        SwitchPreview preview;
        std::vector<DWORD> pixels;
        const char* reason="not-ready";
        unsigned long long session{};
        std::optional<DWORD> inputTick;
        double sampleMs{};
    };
    std::vector<SwitchPreview> switchPreviews;
    std::future<SwitchCapture> switchCapture;
    HWND captureForeground{};
    GUID captureVisitDesktop{};
    double captureForegroundSince=0.,nextSwitchCapture=0.;
    bool cacheSwitchPreviews=false, captureAttemptedForForeground=false;
    double upperRefreshUntil=0.; double captureUntil=0.;
    unsigned long long captureSession=0;
    GUID captureTarget{};
    double captureAfter=0.;
    unsigned long long landingGeneration=0;
    static constexpr DWORD CaptureIdleMs=230;
    static constexpr double DesktopCaptureSpacing=.85,VisitRefreshSpacing=1.2;
    void AllowPostMotionCapture(){if(acceptInputs&&secondaryWindow)upperRefreshUntil=Now()+1.6;
        if(!cacheSwitchPreviews||!acceptInputs)return;
        if(selected<0||selected>=static_cast<int>(desktops.ids.size()))return;
        const double now=Now();
        captureTarget=desktops.ids[selected];
        ++landingGeneration;
        ++captureSession;
        captureAfter=now+.42;
        captureUntil=now+1.8;
        captureAttemptedForForeground=false;
    }
    const char* lastCacheWait=nullptr;
    void CacheWait(const char* reason){
        if(lastCacheWait==reason)return;
        lastCacheWait=reason;
        std::fprintf(logFile,"SWITCH CACHE wait desktop=%d reason=%s\n",selected,reason);
        std::fflush(logFile);
    }
    static constexpr double SwitchPreviewLifetime=20.;
    float normalCornerRadius=8.f, smallCornerRadius=4.f;
    bool roundMaximized=false;
    struct TaskbarButton {std::wstring name;RECT bounds;};
    struct TaskbarSnapshot {
        POINT trayTarget{};
        RECT workArea{};
        std::vector<TaskbarButton> buttons;
        double scanMs=0.;
    };
    TaskbarSnapshot taskbarSnapshot,secondSnapshot;
    std::future<TaskbarSnapshot> taskbarScan,secondScan;
    double lastTaskbarScan=0.;
    ~Renderer(){if(companionView)return;
        StopOverviewTaskbarMouse();
        gpuHeadroom.Stop();
        RemoveDepartureCover();
        RemoveLandingCover();
        shellSwitch.Stop();
        UpdateRenderPriority(false);
        ResetSecondary();
        if(eventHook)UnhookWinEvent(eventHook);
        ReleaseWindowTransitions(overviewRestore);
        FinishRevealHandoff();
        if(foregroundHook)UnhookWinEvent(foregroundHook);
        if(windowActivityHook)UnhookWinEvent(windowActivityHook);
        if(tray.cbSize)Shell_NotifyIconW(NIM_DELETE,&tray);
        if(secondaryWindow){ShowWindow(secondaryWindow,SW_HIDE);if(upper)upper->ResetFullscreenBottom();}ClearContinuation();if(window){RemovePropW(window,MotionProtocol::ReadyProperty);ShowWindow(window,SW_HIDE);}
        if(target){target->SetRoot(nullptr);if(device){device->Commit();device->WaitForCommitCompletion();}}
        thumbnails.clear();root.Reset();sceneRoot.Reset();target.Reset();device.Reset();d3d.Reset();
        if(window)DestroyWindow(window);
        if(stopWindow)DestroyWindow(stopWindow);
        if(renameHost)DestroyWindow(renameHost);
        if(renameFont)DeleteObject(renameFont);
        if(renameGraphicsToken)Gdiplus::GdiplusShutdown(renameGraphicsToken);
        if(dwm)FreeLibrary(dwm);if(dcomp)FreeLibrary(dcomp);
    }
    void Ready(bool value){
        if(!value){CancelNativeSwitch();ResetKeyboardSwitch("not-ready");}
        ready=value;
        PublishOverview();
    }
    bool SwitchingEnabled() const {return (featureFlags&1u)!=0;}
    bool OverviewEnabled() const {return (featureFlags&2u)!=0;}
    bool RevealEnabled() const {return (featureFlags&4u)!=0;}
    unsigned featureFlags=7;
    std::wstring featureFlagsPath;
    double lastFeatureRead=-1.;
    void SetFeatureFlags(unsigned flags){
        if(flags==featureFlags)return;
        const unsigned disabledRoutes=featureFlags&~flags;
        featureFlags=flags;
        if(disabledRoutes&3u)CancelNativeSwitch();
        if(!OverviewEnabled()&&overviewVisible&&desktopReveal==DesktopReveal::None)
            RequestOverviewClose();
        if(!RevealEnabled()&&desktopReveal!=DesktopReveal::None&&!revealCommitted)
            CloseOverview();
        if(!SwitchingEnabled()&&externalForeground)FinishExternalAttempt("disabled");
        if(!SwitchingEnabled()&&keyboard.target>=0)
            RebaseKeyboardSwitch("disabled",NativeSwitchPending()?nativeConfirmed:desktops.Current());
        PublishOverview();
        std::fprintf(logFile,"FEATURES desktop_switching=%d overview=%d minimize_animations=%d\n",
            SwitchingEnabled(),OverviewEnabled(),RevealEnabled());
        std::fflush(logFile);
    }
    void ReadFeatureFlags(){
        if(featureFlagsPath.empty()||Now()-lastFeatureRead<.20)return;
        lastFeatureRead=Now();
        const auto readFlag=[](const std::wstring& path,char maximum){
            HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
            if(file==INVALID_HANDLE_VALUE)return GetLastError()==ERROR_FILE_NOT_FOUND?-1:-2;
            char value[2]{};DWORD length=0;
            const bool read=ReadFile(file,value,sizeof(value),&length,nullptr)!=FALSE;
            CloseHandle(file);
            return read&&length==1&&value[0]>='0'&&value[0]<=maximum?value[0]-'0':-2;
        };
        intensiveLogging=readFlag(featureFlagsPath+L".intensive",'1')==1;
        morphAnimations=readFlag(featureFlagsPath+L".morph",'1')!=0;
        const int saved=readFlag(featureFlagsPath+L".v2",'7');
        if(saved>=0)SetFeatureFlags(saved);
        else if(saved==-1){
            const int legacy=readFlag(featureFlagsPath,'3');
            if(legacy>=0)SetFeatureFlags(legacy|((legacy&2)?4:0));
            else if(legacy==-1)SetFeatureFlags(7);
        }
    }
    static bool BridgeSignalled(const wchar_t* name){
        HANDLE event=OpenEventW(SYNCHRONIZE,FALSE,name);
        if(!event)return false;
        const bool signalled=WaitForSingleObject(event,0)==WAIT_OBJECT_0;
        CloseHandle(event);
        return signalled;
    }
    void RefreshShellRoutes(double now){
        if(integratedInput)return;
        if((shellSupport!=ShellSupport::RendererOnly&&shellSupport!=ShellSupport::RendererOnlyCurrent)||now<nextBridgeCheck)return;
        nextBridgeCheck=now+.25;
        const bool currentShell=shellSupport==ShellSupport::RendererOnlyCurrent;
        const wchar_t* suffix=currentShell?L"4630d73d":L"59290a19";
        wchar_t switchingEvent[80]{},overviewEvent[80]{};
        swprintf_s(switchingEvent,ARRAYSIZE(switchingEvent),L"Local\\DesktopMotion.Switching.%ls",suffix);
        swprintf_s(overviewEvent,ARRAYSIZE(overviewEvent),L"Local\\DesktopMotion.Overview.%ls",suffix);
        const bool switching=BridgeSignalled(switchingEvent);
        const bool overview=BridgeSignalled(overviewEvent);
        if(switching==desktopBridgeConnected&&overview==overviewBridgeConnected)return;
        desktopBridgeConnected=switching;overviewBridgeConnected=overview;
        PublishOverview();
        std::fprintf(logFile,"SHELL routes desktop=%d overview=%d\n",switching,overview);
        std::fflush(logFile);
    }
    void PublishOverview(){
        if(ready&&desktopBridgeConnected&&SwitchingEnabled())SetPropW(window,MotionProtocol::ReadyProperty,reinterpret_cast<HANDLE>(MotionProtocol::Version));
        else RemovePropW(window,MotionProtocol::ReadyProperty);
        const bool keyboardAvailable=ready&&overviewBridgeConnected&&overviewEnabled;
        if(keyboardAvailable&&OverviewEnabled())
            SetPropW(window,MotionProtocol::OverviewKeyboardReady,reinterpret_cast<HANDLE>(1));
        else RemovePropW(window,MotionProtocol::OverviewKeyboardReady);
        const bool available=keyboardAvailable&&!dragging;
        // Older bridges also use this property for Win+Tab. While dragging,
        // advertise only Overview; a legacy swipe up is deferred by BeginOverview.
        if(keyboardAvailable&&OverviewEnabled())
            SetPropW(window,MotionProtocol::OverviewReady,reinterpret_cast<HANDLE>(available&&RevealEnabled()?3:2));
        else RemovePropW(window,MotionProtocol::OverviewReady);
        if(available&&RevealEnabled()){
            const bool restore=desktopReveal!=DesktopReveal::None||
                (!OverviewEnabled()&&!HasRevealWindows(false)&&HasRevealWindows(true));
            SetPropW(window,MotionProtocol::RevealReady,reinterpret_cast<HANDLE>(restore?3:1));
        }else RemovePropW(window,MotionProtocol::RevealReady);
        if(overviewVisible&&desktopReveal==DesktopReveal::None)SetPropW(window,MotionProtocol::OverviewOpen,reinterpret_cast<HANDLE>(1));
        else RemovePropW(window,MotionProtocol::OverviewOpen);
    }
    void TraceSwipe(const char* event,double goal,bool cancelled=false,double duration=0){
        SYSTEMTIME local{};
        GetLocalTime(&local);
        const auto motion=timeline->At(Now());
        std::fprintf(logFile,"%02u:%02u:%02u.%03u swipe=%u %s elapsed_ms=%.0f anchor=%d selected=%d dx_px=%.1f speed_px_s=%.1f peak_px_s=%.1f strip_x_px=%.1f strip_v_px_s=%.1f goal_px=%.1f samples=%u overlap=%d cancelled=%d curve_ms=%.0f tick=%llu\n",
            local.wHour,local.wMinute,local.wSecond,local.wMilliseconds,swipeId,event,
            (Now()-swipeStarted)*1000,anchor,selected,dragDelta,gestureSpeed,peakSwipeSpeed,
            motion.x,motion.v,goal,swipeSamples,overlappingSwipe,cancelled,duration*1000,GetTickCount64());
        std::fflush(logFile);
    }
    void Initialize(bool preflight,bool showTray,bool overviewOnly=false,bool displayCheck=false){
        overviewPilot=overviewOnly;
        const auto displays=ReadFlowDisplays();
        if(displays.empty()||displays.size()>2)
            throw std::runtime_error("Flow requires one or two active monitors");
        const auto primary=std::find_if(displays.begin(),displays.end(),[](const auto& display){return display.primary;});
        if(primary==displays.end())throw std::runtime_error("primary display unavailable");
        currentDisplay=*primary;
        displayLayout=displays;
        enableSecondary=!displayCheck&&!overviewOnly;
#ifdef FLOW_SPLIT_TEST
        auto top=currentDisplay;top.primary=false;top.bounds=top.work={0,0,1920,505};
        currentDisplay.bounds=currentDisplay.work={0,520,1920,1032};
        displayLayout={currentDisplay,top};
#endif
        shellSupport=InspectShell();
        if(shellSupport==ShellSupport::Unsupported)throw std::runtime_error("Windows shell build has not been verified for Flow");
        desktopBridgeConnected=overviewBridgeConnected=shellSupport==ShellSupport::Full;
        if(shellSupport==ShellSupport::RendererOnly||shellSupport==ShellSupport::RendererOnlyCurrent)
            std::fputs(shellSupport==ShellSupport::RendererOnlyCurrent?
                "WinFlow is checking touchpad input\n":
                "WinFlow renderer ready\n",logFile);
        work=currentDisplay.work;
        width=work.right-work.left;height=work.bottom-work.top;
        if(width<320||height<200)throw std::runtime_error("unsupported work area");
        if(!preflight&&!WaitForShellDesktop())
            throw std::runtime_error("Explorer desktop unavailable or unresponsive at startup");
        desktops.Initialize();
        std::set<std::wstring> wallpapers;
        for(const auto& d:desktops.desktops){HSTRING text{};Check(d->GetWallpaper(&text),"wallpaper compatibility query");UINT n=0;auto p=WindowsGetStringRawBuffer(text,&n);wallpapers.emplace(p,n);WindowsDeleteString(text);}
        if(wallpapers.size()!=1){
            std::fputs("WALLPAPER differing desktop settings; previews use the current desktop wallpaper\n",logFile);
        }
        Check(CoCreateInstance(CLSID_VirtualDesktopManager,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&publicManager)),"public desktop manager");
        WNDCLASSW cls{};cls.style=CS_DBLCLKS;cls.lpfnWndProc=WindowProc;cls.hInstance=GetModuleHandleW(nullptr);cls.lpszClassName=overviewOnly?L"DesktopMotion.OverviewPilot":MotionProtocol::ClassName;cls.hCursor=LoadCursorW(nullptr,IDC_ARROW);
        if(!RegisterClassW(&cls)&&GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)throw std::runtime_error("register renderer window");
        const DWORD style=WS_EX_NOREDIRECTIONBITMAP|
            (overviewOnly?0:WS_EX_TOOLWINDOW|WS_EX_TOPMOST|WS_EX_NOACTIVATE);
        const DWORD windowStyle=overviewOnly?WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU:WS_POPUP;
        if(overviewOnly){
            work.left+=width/10;work.top+=height/10;
            width=width*8/10;height=height*8/10;
        }
        RECT frame{0,0,width,height};
        AdjustWindowRectEx(&frame,windowStyle,FALSE,style);
        window=CreateWindowExW(style,cls.lpszClassName,
            overviewOnly?L"Desktop Overview Pilot | Left / Right to browse, Esc to close":L"Desktop Motion Helper",
            windowStyle,work.left,work.top,frame.right-frame.left,frame.bottom-frame.top,nullptr,nullptr,cls.hInstance,this);
        if(!window)throw std::runtime_error("create renderer window");
        BOOL noTransitions=TRUE;DwmSetWindowAttribute(window,DWMWA_TRANSITIONS_FORCEDISABLED,&noTransitions,sizeof(noTransitions));
        Check(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&d3d,nullptr,nullptr),"create GPU device");
        ComPtr<IDXGIDevice> dxgi;Check(d3d.As(&dxgi),"DXGI device");
        dcomp=LoadLibraryExW(L"dcomp.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);dwm=LoadLibraryExW(L"dwmapi.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        using CreateDevice=HRESULT(WINAPI*)(IUnknown*,REFIID,void**);
        auto create=reinterpret_cast<CreateDevice>(GetProcAddress(dcomp,"DCompositionCreateDevice3"));
        createShared=reinterpret_cast<SharedThumbnail>(GetProcAddress(dwm,MAKEINTRESOURCEA(147)));
        if(!create||!createShared)throw std::runtime_error("native compositor interfaces unavailable");
        Check(create(dxgi.Get(),IID_PPV_ARGS(&device)),"create native compositor");
        // Child controls such as the desktop-name editor sit above this layer.
        Check(device->CreateTargetForHwnd(window,FALSE,&target),"create persistent window target");
        const float black[]{0,0,0,1};
        edgeBackdrop=SolidSurface(width,height+(overviewPilot?0:FullscreenBottomInset(currentDisplay)),black);
        Rebuild();
        std::fprintf(logFile,"PREFLIGHT PASS desktops=%zu current=%d thumbnails=%zu scene-hidden=1\n",desktops.ids.size(),selected,thumbnails.size());std::fflush(logFile);
        if(!preflight){
            WNDCLASSW stopClass{};
            stopClass.hInstance=cls.hInstance;stopClass.lpfnWndProc=StopWindowProc;
            stopClass.lpszClassName=L"DesktopMotion.WinFlowStop";
            if(RegisterClassW(&stopClass)||GetLastError()==ERROR_CLASS_ALREADY_EXISTS){
                stopWindow=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,stopClass.lpszClassName,
                    L"Desktop Motion Flow",WS_POPUP,-10000,-10000,1,1,nullptr,nullptr,cls.hInstance,window);
                if(stopWindow)ShowWindow(stopWindow,SW_SHOWNOACTIVATE);
            }
            SetTimer(window,1,50,nullptr);
            eventHook=SetWinEventHook(EVENT_OBJECT_CREATE,EVENT_OBJECT_LOCATIONCHANGE,nullptr,WinEvent,0,0,WINEVENT_OUTOFCONTEXT|WINEVENT_SKIPOWNPROCESS);
            foregroundHook=SetWinEventHook(EVENT_SYSTEM_FOREGROUND,EVENT_SYSTEM_FOREGROUND,nullptr,
                ForegroundEvent,0,0,WINEVENT_OUTOFCONTEXT|WINEVENT_SKIPOWNPROCESS);
            windowActivityHook=SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART,EVENT_SYSTEM_MINIMIZEEND,nullptr,
                WindowActivityEvent,0,0,WINEVENT_OUTOFCONTEXT|WINEVENT_SKIPOWNPROCESS);
            if(showTray){
                tray.cbSize=sizeof(tray);tray.hWnd=window;tray.uID=1;tray.uFlags=NIF_MESSAGE|NIF_ICON|NIF_TIP;tray.uCallbackMessage=WM_APP+200;tray.hIcon=LoadIconW(nullptr,IDI_APPLICATION);lstrcpyW(tray.szTip,L"Desktop Motion Helper - right-click to stop");Shell_NotifyIconW(NIM_ADD,&tray);
            }
            if(!RegisterHotKey(window,1,MOD_CONTROL|MOD_ALT|MOD_SHIFT|MOD_NOREPEAT,VK_F12))std::fputs("Emergency hotkey unavailable; Stop helper still works.\n",logFile);
            shellSwitch.Start(window);
            acceptInputs=true;ReadFeatureFlags();RefreshShellRoutes(Now());Ready(true);
            StartTaskbarScan();
        }
    }
    static LRESULT CALLBACK StopWindowProc(HWND h,UINT message,WPARAM w,LPARAM l){
        if(message==WM_NCCREATE){
            const auto* create=reinterpret_cast<const CREATESTRUCTW*>(l);
            SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        if(message==WM_CLOSE){
            if(auto renderer=reinterpret_cast<HWND>(GetWindowLongPtrW(h,GWLP_USERDATA)))
                PostMessageW(renderer,WM_CLOSE,0,0);
            return 0;
        }
        return DefWindowProcW(h,message,w,l);
    }
    ComPtr<IDCompositionSurface> SolidSurface(int w,int h,const float (&color)[4],bool translucent=false){
        ComPtr<IDCompositionSurface> surface;
        Check(device->CreateSurface(w,h,DXGI_FORMAT_B8G8R8A8_UNORM,
            translucent?DXGI_ALPHA_MODE_PREMULTIPLIED:DXGI_ALPHA_MODE_IGNORE,&surface),"create solid surface");
        ComPtr<ID3D11Texture2D> texture;
        POINT offset{};
        Check(surface->BeginDraw(nullptr,IID_PPV_ARGS(&texture),&offset),"begin solid surface");
        ComPtr<ID3D11RenderTargetView> view;
        const HRESULT result=d3d->CreateRenderTargetView(texture.Get(),nullptr,&view);
        if(SUCCEEDED(result)){
            ComPtr<ID3D11DeviceContext> context;
            d3d->GetImmediateContext(&context);
            context->ClearRenderTargetView(view.Get(),color);
        }
        Check(surface->EndDraw(),"finish solid surface");
        Check(result,"create solid surface render target");
        return surface;
    }
    ComPtr<IDCompositionSurface> DockLabel(int width,const std::wstring& text,int height=16,HICON icon=nullptr,bool plain=false){
        if(!icon)for(const auto& entry:labelCache)
            if(entry.width==width&&entry.height==height&&entry.plain==plain&&entry.text==text)return entry.surface;
        BITMAPINFO info{};
        info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth=width;info.bmiHeader.biHeight=-height;
        info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
        HDC dc=CreateCompatibleDC(nullptr);
        void* pixels=nullptr;
        HBITMAP bitmap=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&pixels,nullptr,0);
        if(!dc||!bitmap||!pixels){if(bitmap)DeleteObject(bitmap);if(dc)DeleteDC(dc);return {};}
        const auto previous=SelectObject(dc,bitmap);
        RECT bounds{0,0,width,height};
        SetDCBrushColor(dc,RGB(0,0,0));
        FillRect(dc,&bounds,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        const bool closeButton=text==L"×";
        const bool centered=plain?text==L"+":closeButton||height==22||height>=40;
        HFONT font=CreateFontW(closeButton?-19:height>=40?-17:height>16?-14:-13,0,0,0,FW_MEDIUM,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,ANTIALIASED_QUALITY,0,L"Segoe UI");
        const auto previousFont=SelectObject(dc,font?font:GetStockObject(DEFAULT_GUI_FONT));
        bounds.left=centered||plain?0:9;
        if(icon)bounds.left=43;
        if(!centered||icon)bounds.right=std::max(bounds.left,bounds.right-7);
        SetBkMode(dc,TRANSPARENT);SetTextColor(dc,RGB(255,255,255));
        if(!closeButton)
            DrawTextW(dc,text.c_str(),-1,&bounds,DT_SINGLELINE|DT_VCENTER|DT_END_ELLIPSIS|DT_NOPREFIX|(centered&&!icon?DT_CENTER:DT_LEFT));
        GdiFlush();
        auto* bgra=static_cast<BYTE*>(pixels);
        for(int i=0;i<width*height;++i){
            BYTE* pixel=bgra+i*4;
            unsigned coverage=pixel[1];
            if(closeButton){
                // Rounded vector strokes sampled at pixel centers.
                const double x=std::abs(i%width+.5-width*.5);
                const double y=std::abs(i/width+.5-height*.5);
                const double along=std::min((x+y)*.5,3.6);
                const double distance=std::hypot(x-along,y-along);
                coverage=static_cast<unsigned>(255.*std::clamp(1.25-distance,0.,1.));
            }
            if(plain){
                pixel[0]=static_cast<BYTE>(248*coverage/255);
                pixel[1]=static_cast<BYTE>(242*coverage/255);
                pixel[2]=static_cast<BYTE>(236*coverage/255);
                pixel[3]=static_cast<BYTE>(coverage);
                continue;
            }
            const unsigned shine=height>20?static_cast<unsigned>(11.*(1.-(i/width)/static_cast<double>(height-1))):0;
            const unsigned blue=closeButton?56+shine:35+shine,green=closeButton?46+shine:28+shine,red=closeButton?41+shine:24+shine;
            const unsigned alpha=height>=40?255:closeButton?225:224;
            const unsigned background=alpha*(255-coverage)/255;
            pixel[0]=static_cast<BYTE>((blue*background+255*coverage)/255);
            pixel[1]=static_cast<BYTE>((green*background+244*coverage)/255);
            pixel[2]=static_cast<BYTE>((red*background+238*coverage)/255);
            pixel[3]=static_cast<BYTE>(alpha+(255-alpha)*coverage/255);
        }
        if(icon){
            DrawIconEx(dc,9,(height-26)/2,icon,26,26,0,nullptr,DI_NORMAL);
            GdiFlush();
            for(int y=(height-26)/2;y<(height+26)/2;++y)
                for(int x=9;x<35;++x)bgra[(y*width+x)*4+3]=255;
        }
        auto surface=UploadUiSurface(width,height,pixels);
        SelectObject(dc,previousFont);if(font)DeleteObject(font);
        SelectObject(dc,previous);DeleteObject(bitmap);DeleteDC(dc);
        if(!surface||icon)return surface;
        if(labelCache.size()>=128)labelCache.erase(labelCache.begin());
        labelCache.push_back({width,height,plain,text,surface});
        return surface;
    }
    ComPtr<IDCompositionSurface> UploadUiSurface(int width,int height,const void* pixels){
        D3D11_TEXTURE2D_DESC description{};
        description.Width=width;description.Height=height;description.MipLevels=description.ArraySize=1;
        description.Format=DXGI_FORMAT_B8G8R8A8_UNORM;description.SampleDesc.Count=1;
        description.Usage=D3D11_USAGE_IMMUTABLE;description.BindFlags=D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA data{pixels,static_cast<UINT>(width*4),0};
        ComPtr<ID3D11Texture2D> upload;
        const HRESULT created=d3d->CreateTexture2D(&description,&data,&upload);
        if(FAILED(created))return {};
        ComPtr<IDCompositionSurface> surface;
        if(FAILED(device->CreateSurface(width,height,description.Format,DXGI_ALPHA_MODE_PREMULTIPLIED,&surface)))return {};
        ComPtr<ID3D11Texture2D> destination;
        POINT offset{};
        if(FAILED(surface->BeginDraw(nullptr,IID_PPV_ARGS(&destination),&offset)))return {};
        ComPtr<ID3D11DeviceContext> context;
        d3d->GetImmediateContext(&context);
        context->CopySubresourceRegion(destination.Get(),0,offset.x,offset.y,0,upload.Get(),0,nullptr);
        if(FAILED(surface->EndDraw()))return {};
        return surface;
    }
    ComPtr<IDCompositionSurface> DockMaterial(int width,int height){
        std::vector<DWORD> pixels(static_cast<size_t>(width)*height);
        for(int y=0;y<height;++y){
            const double t=static_cast<double>(y)/std::max(1,height-1);
            for(int x=0;x<width;++x){
                const double u=(2.*x-width)/width;
                const double glow=(1.-u*u)*std::exp(-t*4.);
                const unsigned alpha=static_cast<unsigned>(204+21*t);
                const unsigned red=static_cast<unsigned>(19+14*glow);
                const unsigned green=static_cast<unsigned>(23+12*glow);
                const unsigned blue=static_cast<unsigned>(39+27*glow);
                pixels[static_cast<size_t>(y)*width+x]=(alpha<<24)|(red<<16)|(green<<8)|blue;
            }
        }
        return UploadUiSurface(width,height,pixels.data());
    }
    void ReadWindowCornerSettings(){
        normalCornerRadius=8.f;smallCornerRadius=4.f;roundMaximized=false;
        constexpr wchar_t mod[]=L"SOFTWARE\\Windhawk\\Engine\\Mods\\custom-corner-radius";
        constexpr wchar_t settings[]=L"SOFTWARE\\Windhawk\\Engine\\Mods\\custom-corner-radius\\Settings";
        DWORD disabled=1,size=sizeof(disabled);
        if(RegGetValueW(HKEY_LOCAL_MACHINE,mod,L"Disabled",RRF_RT_REG_DWORD,nullptr,&disabled,&size)!=ERROR_SUCCESS||disabled)return;
        const auto readRadius=[&](const wchar_t* name,float fallback){
            DWORD value=0,length=sizeof(value);
            if(RegGetValueW(HKEY_LOCAL_MACHINE,settings,name,RRF_RT_REG_DWORD,nullptr,&value,&length)!=ERROR_SUCCESS||
               value==MAXDWORD)return fallback;
            return static_cast<float>(std::min<DWORD>(value,64));
        };
        normalCornerRadius=readRadius(L"radius",8.f);
        smallCornerRadius=readRadius(L"smallRadius",4.f);
        wchar_t mode[32]{};
        size=sizeof(mode);
        if(RegGetValueW(HKEY_LOCAL_MACHINE,settings,L"roundMaximizedAndSnapped",RRF_RT_REG_SZ,nullptr,mode,&size)==ERROR_SUCCESS)
            roundMaximized=wcscmp(mode,L"snappedAndMaximized")==0;
    }
    float WindowCornerRadius(HWND source,const RECT& bounds) const {
        // A fullscreen or maximized window normally starts square.
        const bool full=bounds.left<=work.left&&bounds.top<=work.top&&
            bounds.right>=work.right&&bounds.bottom>=work.bottom;
        if((IsZoomed(source)||full)&&!roundMaximized)return 0.f;
        DWM_WINDOW_CORNER_PREFERENCE preference=DWMWCP_DEFAULT;
        DwmGetWindowAttribute(source,DWMWA_WINDOW_CORNER_PREFERENCE,&preference,sizeof(preference));
        if(preference==DWMWCP_DONOTROUND)return 0.f;
        const auto style=GetWindowLongPtrW(source,GWL_STYLE);
        if(preference==DWMWCP_DEFAULT&&(style&(WS_THICKFRAME|WS_DLGFRAME))==0)return 0.f;
        const UINT dpi=GetDpiForWindow(source);
        return (preference==DWMWCP_ROUNDSMALL?smallCornerRadius:normalCornerRadius)*(dpi?dpi:96)/96.f;
    }
    static RECT OverviewFrameInsets(HWND source,const RECT& bounds){
        RECT frame{};
        if(FAILED(DwmGetWindowAttribute(source,DWMWA_EXTENDED_FRAME_BOUNDS,&frame,sizeof(frame)))||
           IsRectEmpty(&frame)||frame.left<bounds.left||frame.top<bounds.top||
           frame.right>bounds.right||frame.bottom>bounds.bottom)return {};
        const RECT insets{frame.left-bounds.left,frame.top-bounds.top,bounds.right-frame.right,bounds.bottom-frame.bottom};
        return std::max({insets.left,insets.top,insets.right,insets.bottom})<=32?insets:RECT{};
    }
    void SetCornerRadius(IDCompositionRectangleClip* clip,float radius){
        Check(clip->SetTopLeftRadiusX(radius),"preview top left x");
        Check(clip->SetTopLeftRadiusY(radius),"preview top left y");
        Check(clip->SetTopRightRadiusX(radius),"preview top right x");
        Check(clip->SetTopRightRadiusY(radius),"preview top right y");
        Check(clip->SetBottomLeftRadiusX(radius),"preview bottom left x");
        Check(clip->SetBottomLeftRadiusY(radius),"preview bottom left y");
        Check(clip->SetBottomRightRadiusX(radius),"preview bottom right x");
        Check(clip->SetBottomRightRadiusY(radius),"preview bottom right y");
    }
    ComPtr<IDCompositionRectangleClip> RoundOverviewVisual(IDCompositionVisual2* visual,float width,float height,float radius){
        ComPtr<IDCompositionRectangleClip> clip;
        Check(device->CreateRectangleClip(&clip),"create rounded preview clip");
        Check(clip->SetLeft(0.f),"preview clip left");
        Check(clip->SetTop(0.f),"preview clip top");
        Check(clip->SetRight(width),"preview clip right");
        Check(clip->SetBottom(height),"preview clip bottom");
        SetCornerRadius(clip.Get(),std::min(radius,std::min(width,height)*.5f));
        if(radius>0.f)
            Check(visual->SetBorderMode(DCOMPOSITION_BORDER_MODE_SOFT),"antialias rounded preview edge");
        Check(visual->SetClip(clip.Get()),"round preview");
        return clip;
    }
    const RevealSnapshot* FindRevealSnapshot(HWND window) const {
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(window,&process);
        const auto match=std::find_if(revealSnapshots.begin(),revealSnapshots.end(),[&](const RevealSnapshot& item){
            return item.window==window&&item.thread==thread&&item.process==process;
        });
        return match==revealSnapshots.end()?nullptr:&*match;
    }
    static bool UnobstructedCapture(HWND source,const RECT& crop){
        HWND above=GetTopWindow(nullptr);
        for(int i=0;above&&above!=source&&i<128;++i,above=GetWindow(above,GW_HWNDNEXT)){
            RECT bounds{},intersection{};
            if(!IsWindowVisible(above)||IsIconic(above)||!GetWindowRect(above,&bounds)||
               !IntersectRect(&intersection,&bounds,&crop))continue;
            DWORD cloak=0;
            if(FAILED(DwmGetWindowAttribute(above,DWMWA_CLOAKED,&cloak,sizeof(cloak)))||!cloak)return false;
        }
        return above==source;
    }
    void CaptureRevealForeground(){
        if(!acceptInputs||IsWindowVisible(window))return;
        const HWND foreground=GetForegroundWindow();
        const auto item=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& source){
            return source.window==foreground&&source.desktop==selected&&!source.minimized;
        });
        if(item==overviewSources.end())return;
        RECT bounds{};
        if(!IntersectRect(&bounds,&item->bounds,&work))return;
        const int w=bounds.right-bounds.left,h=bounds.bottom-bounds.top;
        const int sampleWidth=std::min(w,1920),sampleHeight=std::max(1,h*sampleWidth/w);
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(foreground,&process);
        if(!thread)return;
        try{
            if(!UnobstructedCapture(foreground,bounds))return;
            auto pixels=Sample(bounds.left,bounds.top,w,h,sampleWidth,sampleHeight);
            if(GetForegroundWindow()!=foreground||IsIconic(foreground)||!UnobstructedCapture(foreground,bounds))return;
            for(auto& pixel:pixels)pixel|=0xff000000u;
            auto surface=UploadUiSurface(sampleWidth,sampleHeight,pixels.data());
            if(!surface)return;
            std::erase_if(revealSnapshots,[&](const RevealSnapshot& saved){
                return saved.window==foreground||!IsWindow(saved.window)||!IsIconic(saved.window);
            });
            if(revealSnapshots.size()>=4)revealSnapshots.erase(revealSnapshots.begin());
            revealSnapshots.push_back({foreground,thread,process,bounds,sampleWidth,sampleHeight,
                std::move(surface),OverviewFrameInsets(foreground,bounds)});
        }catch(const std::exception& error){
            std::fprintf(logFile,"DESKTOP REVEAL snapshot unavailable: %s\n",error.what());
        }
    }
    static RECT RestoreBounds(const WINDOWPLACEMENT& placement,const MONITORINFO& monitor){
        if(placement.flags&WPF_RESTORETOMAXIMIZED)return monitor.rcWork;
        RECT bounds=placement.rcNormalPosition;
        OffsetRect(&bounds,monitor.rcWork.left-monitor.rcMonitor.left,monitor.rcWork.top-monitor.rcMonitor.top);
        return bounds;
    }
    struct SourceEnumeration {
        const DesktopAdapter& desktops;
        IVirtualDesktopManager* manager;
        HWND window;
        RECT work;
        std::vector<RECT> secondaryAreas;
        std::vector<ScanSnapshot> snapshots;
        std::unordered_map<HWND,PinIdentity>& pinCache;
        std::vector<Source>& sources;
        const std::vector<Source>& previous;
        bool failed=false;
    };
    static BOOL CALLBACK EnumSource(HWND h,LPARAM data){
        auto& scan=*reinterpret_cast<SourceEnumeration*>(data);
        try{
        const bool minimized=IsIconic(h)!=FALSE;
        if(h==scan.window||h==GetShellWindow()||!IsWindowVisible(h))return TRUE;
        LONG_PTR ex=GetWindowLongPtrW(h,GWL_EXSTYLE);
        if((ex&WS_EX_TOOLWINDOW)||((ex&WS_EX_NOACTIVATE)&&!(ex&WS_EX_APPWINDOW)))return TRUE;
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(h,&process);
        if(!thread||process==GetCurrentProcessId())return TRUE;
        DWORD cloak=0;if(FAILED(DwmGetWindowAttribute(h,DWMWA_CLOAKED,&cloak,sizeof(cloak)))||
            (minimized?(cloak&4u):(cloak&~2u)))return TRUE;
        if(GetWindow(h,GW_OWNER)&&!(ex&WS_EX_APPWINDOW)&&GetLastActivePopup(GetAncestor(h,GA_ROOTOWNER))!=h)return TRUE;
        if(minimized&&GetWindow(h,GW_OWNER)&&!(ex&WS_EX_APPWINDOW))return TRUE;
        GUID id{};if(FAILED(scan.manager->GetWindowDesktopId(h,&id)))return TRUE;
        int index=-1;for(size_t i=0;i<scan.desktops.ids.size();i++)if(IsEqualGUID(id,scan.desktops.ids[i])){index=static_cast<int>(i);break;}
        const double now=Now();
        const auto cached=scan.pinCache.find(h);
        if(cached==scan.pinCache.end()||cached->second.process!=process||cached->second.thread!=thread||
           now-cached->second.checked>8.){
            const bool pinned=scan.desktops.IsPinned(h);
            scan.pinCache.insert_or_assign(h,PinIdentity{process,thread,pinned,now});
            if(pinned)index=-2;
        }else if(cached->second.pinned)index=-2;
        if(index==-1)return TRUE;
        RECT r{},intersection{},insets{};
        if(minimized){
            WINDOWPLACEMENT placement{sizeof(placement)};
            const auto snapshot=std::find_if(scan.snapshots.begin(),scan.snapshots.end(),[&](const auto& item){
                return item.window==h&&item.thread==thread&&item.process==process;
            });
            if(snapshot!=scan.snapshots.end())r=snapshot->bounds;
            else if(GetWindowPlacement(h,&placement)){
                MONITORINFO monitor{sizeof(monitor)};
                r=placement.rcNormalPosition;
                if(GetMonitorInfoW(MonitorFromWindow(h,MONITOR_DEFAULTTONEAREST),&monitor))
                    r=RestoreBounds(placement,monitor);
            }
            if(r.right<=r.left||r.bottom<=r.top||(!IntersectRect(&intersection,&r,&scan.work)&&
               !std::any_of(scan.secondaryAreas.begin(),scan.secondaryAreas.end(),
                   [&](const RECT& area){return IntersectRect(&intersection,&r,&area)!=FALSE;}))){
                const LONG width=scan.work.right-scan.work.left,height=scan.work.bottom-scan.work.top;
                const LONG w=width*3/5,h=height*3/5;
                const LONG left=scan.work.left+(width-w)/2,top=scan.work.top+(height-h)/2;
                r={left,top,left+w,top+h};
            }
            const auto old=std::find_if(scan.previous.begin(),scan.previous.end(),[&](const Source& source){
                return source.window==h&&source.thread==thread&&source.process==process&&
                    source.bounds.right-source.bounds.left==r.right-r.left&&
                    source.bounds.bottom-source.bounds.top==r.bottom-r.top;
            });
            if(old!=scan.previous.end())insets=old->frameInsets;
        }else if(!GetWindowRect(h,&r)||r.right<=r.left||r.bottom<=r.top||
            (!IntersectRect(&intersection,&r,&scan.work)&&!std::any_of(scan.secondaryAreas.begin(),scan.secondaryAreas.end(),
                [&](const RECT& area){return IntersectRect(&intersection,&r,&area); })))return TRUE;
        if(r.right-r.left>16384||r.bottom-r.top>16384)return TRUE;
        if(!minimized){
            const auto style=GetWindowLongPtrW(h,GWL_STYLE);
            if(style&WS_THICKFRAME)insets=OverviewFrameInsets(h,r);
            const RECT frame{r.left+insets.left,r.top+insets.top,r.right-insets.right,r.bottom-insets.bottom};
            const UINT dpi=GetDpiForWindow(h);
            const LONG minSide=MulDiv(32,dpi?dpi:96,96);
            if(frame.right-frame.left<minSide||frame.bottom-frame.top<minSide)return TRUE;
            DWORD affinity=0;
            if(GetWindowDisplayAffinity(h,&affinity)&&affinity==WDA_EXCLUDEFROMCAPTURE)return TRUE;
            // Completely transparent layered windows cannot provide an Overview card.
            if(ex&WS_EX_LAYERED){
                BYTE alpha=255;
                DWORD flags=0;
                if(GetLayeredWindowAttributes(h,nullptr,&alpha,&flags)&&(flags&LWA_ALPHA)&&!alpha)return TRUE;
            }
        }
        scan.sources.push_back({h,r,index,minimized,thread,process,insets});return scan.sources.size()<160;
        }catch(...){scan.failed=true;return FALSE;}
    }
    std::vector<RECT> SecondaryScanAreas() const {
        std::vector<RECT> result;
        for(const auto& display:displayLayout)if(!display.primary)result.push_back(display.work);
        return result;
    }
    std::vector<ScanSnapshot> ScanSnapshots() const {
        std::vector<ScanSnapshot> result;
        for(const auto& item:revealSnapshots)
            result.push_back({item.window,item.thread,item.process,item.bounds});
        return result;
    }
    static void RemoveHostedCoreWindows(std::vector<Source>& sources){
        struct Host {int desktop; std::wstring title;};
        std::vector<Host> hosts;
        for(const auto& source:sources){
            wchar_t kind[48]{},title[256]{};
            if(GetClassNameW(source.window,kind,ARRAYSIZE(kind))&&wcscmp(kind,L"ApplicationFrameWindow")==0&&
               GetWindowTextW(source.window,title,ARRAYSIZE(title))>0)
                hosts.push_back({source.desktop,title});
        }
        if(hosts.empty())return;
        std::erase_if(sources,[&](const Source& source){
            if((GetWindowLongPtrW(source.window,GWL_STYLE)&WS_CAPTION)==WS_CAPTION||
               (GetWindowLongPtrW(source.window,GWL_EXSTYLE)&WS_EX_APPWINDOW))return false;
            wchar_t kind[48]{},title[256]{};
            if(!GetClassNameW(source.window,kind,ARRAYSIZE(kind))||wcscmp(kind,L"Windows.UI.Core.CoreWindow")!=0||
               !GetWindowTextW(source.window,title,ARRAYSIZE(title)))return false;
            return std::any_of(hosts.begin(),hosts.end(),[&](const Host& host){
                return host.desktop==source.desktop&&host.title==title;
            });
        });
    }
    std::vector<Source> EnumerateSources(){
        std::vector<Source> sources;
        SourceEnumeration scan{desktops,publicManager.Get(),window,work,SecondaryScanAreas(),
            ScanSnapshots(),pinCache,sources,overviewSources};
        EnumWindows(EnumSource,reinterpret_cast<LPARAM>(&scan));
        if(scan.failed)throw std::runtime_error("source enumeration failed");
        RemoveHostedCoreWindows(sources);
        return sources;
    }
    bool AddThumbnail(HWND source,const RECT& r,IDCompositionVisual* parent,std::vector<Thumbnail>& next,bool optional=false,bool cached=false,SIZE* pixels=nullptr,HWND host=nullptr,const RECT* viewport=nullptr,IDCompositionVisual* relative=nullptr,const RECT* destination=nullptr){
        DWM_THUMBNAIL_PROPERTIES props{};props.dwFlags=DWM_TNP_VISIBLE|DWM_TNP_RECTDESTINATION|DWM_TNP_OPACITY|0x4000000;
        if(!cached)props.dwFlags|=DWM_TNP_RECTSOURCE|DWM_TNP_SOURCECLIENTAREAONLY;
        props.fVisible=TRUE;props.opacity=255;props.rcSource={0,0,r.right-r.left,r.bottom-r.top};props.rcDestination=props.rcSource;
        if(destination)props.rcDestination={0,0,destination->right-destination->left,destination->bottom-destination->top};
        Thumbnail thumbnail;
        thumbnail.source=source;thumbnail.parent=parent;
        const HRESULT result=createShared(host?host:window,source,2,&props,device.Get(),
            reinterpret_cast<void**>(thumbnail.visual.GetAddressOf()),&thumbnail.handle);
        if(optional&&(FAILED(result)||!thumbnail.visual))return false;
        Check(result,"create live desktop thumbnail");
        if(!thumbnail.visual)throw std::runtime_error("missing required desktop thumbnail");
        if(cached){
            SIZE dimensions{};
            if(FAILED(DwmQueryThumbnailSourceSize(thumbnail.handle,&dimensions)))return false;
            if(pixels)*pixels=dimensions;
            if(dimensions.cx<std::max(32L,(r.right-r.left)*3/4)||
               dimensions.cy<std::max(32L,(r.bottom-r.top)*3/4))return false;
        }
        const auto& origin=viewport?*viewport:work;
        const LONG x=destination?destination->left:r.left-origin.left;
        const LONG y=destination?destination->top:r.top-origin.top;
        Check(thumbnail.visual->SetOffsetX(static_cast<float>(x)),"source x");Check(thumbnail.visual->SetOffsetY(static_cast<float>(y)),"source y");
        // With a NULL reference, FALSE inserts ABOVE all existing siblings.
        if(parent)Check(parent->AddVisual(thumbnail.visual.Get(),relative?TRUE:FALSE,relative),"attach source visual");
        next.push_back(std::move(thumbnail));
        return true;
    }
    void ResetPreparedOverviewPreviews(){
        preparedOverviewPreviews.clear();
        overviewPrepareCursor=0;
        overviewPrepareDesktop=-1;
    }
    void PrepareNextOverviewPreview(){
        if(overviewSources.size()<CrowdedOverviewThreshold||selected<0)return;
        if(overviewPrepareDesktop!=selected){
            ResetPreparedOverviewPreviews();
            overviewPrepareDesktop=selected;
        }
        if(preparedOverviewPreviews.size()>=OverviewPrepareLimit)return;
        while(overviewPrepareCursor<overviewSources.size()){
            const auto& source=overviewSources[overviewPrepareCursor++];
            if(source.desktop!=selected||source.minimized||SecondaryOwnsCard(source)||OverviewAuxiliaryWindow(source,selected))continue;
            DWORD process=0;
            const DWORD thread=GetWindowThreadProcessId(source.window,&process);
            if(!thread)continue;
            const RECT local{work.left,work.top,work.left+source.bounds.right-source.bounds.left,
                work.top+source.bounds.bottom-source.bounds.top};
            std::vector<Thumbnail> staging;
            if(AddThumbnail(source.window,local,nullptr,staging,true))
                preparedOverviewPreviews.emplace(source.window,PreparedOverviewPreview{source.bounds,thread,process,std::move(staging.back())});
            return;
        }
    }
    bool AttachPreparedOverviewPreview(const Source& source,int page,IDCompositionVisual2* parent){
        if(page!=overviewPrepareDesktop||source.minimized)return false;
        auto prepared=preparedOverviewPreviews.extract(source.window);
        if(prepared.empty())return false;
        auto& cached=prepared.mapped();
        DWORD process=0;
        if(!EqualRect(&cached.bounds,&source.bounds)||
           GetWindowThreadProcessId(source.window,&process)!=cached.thread||process!=cached.process)return false;
        Check(parent->AddVisual(cached.thumbnail.visual.Get(),FALSE,nullptr),"attach prepared Overview preview");
        cached.thumbnail.parent=parent;
        overviewThumbnails.push_back(std::move(cached.thumbnail));
        return true;
    }
    static RECT CompactPreviewDestination(const RECT& bounds,const RECT& grid){
        const LONG w=bounds.right-bounds.left,h=bounds.bottom-bounds.top;
        const LONG tw=grid.right-grid.left;
        if(w<=0||h<=0||tw<=0)return {};
        const LONG th=std::lround(double(h)*tw/w);
        // Small reductions offer little benefit for an additional live registration.
        if(th<=0||tw*5LL>w*4LL||th*5LL>h*4LL)return {};
        return {0,0,tw,th};
    }
    void PrepareCompactPreview(HWND source,const RECT& bounds,const RECT& grid,IDCompositionVisual2* parent,
                               std::vector<Thumbnail>& registrations,PreviewResolution& resolution,
                               bool cached=false,HWND host=nullptr,IDCompositionVisual* nativePreview=nullptr){
        const RECT destination=CompactPreviewDestination(bounds,grid);
        if(IsRectEmpty(&destination))return;
        const LONG w=bounds.right-bounds.left,h=bounds.bottom-bounds.top;
        const auto native=nativePreview?ComPtr<IDCompositionVisual>(nativePreview):registrations.back().visual;
        ComPtr<IDCompositionVisual2> layer;
        Check(device->CreateVisual(&layer),"create compact preview layer");
        if(!AddThumbnail(source,bounds,layer.Get(),registrations,true,cached,nullptr,host,nullptr,nullptr,&destination))return;
        registrations.back().parentOwner=layer;
        // Keep the existing card coordinate space, so hit testing and animation use the same geometry.
        const D2D_MATRIX_3X2_F fit{float(w)/destination.right,0,0,float(h)/destination.bottom,0,0};
        Check(layer->SetTransform(fit),"fit compact preview to card coordinates");
        Check(device->CreateEffectGroup(&resolution.compactOpacity),"create compact preview opacity");
        Check(resolution.compactOpacity->SetOpacity(0.f),"hide compact preview until it fits");
        Check(layer->SetEffect(resolution.compactOpacity.Get()),"attach compact preview opacity");
        Check(device->CreateEffectGroup(&resolution.nativeOpacity),"create native preview opacity");
        Check(resolution.nativeOpacity->SetOpacity(1.f),"show full preview for the initial animation");
        Check(native->SetEffect(resolution.nativeOpacity.Get()),"attach native preview opacity");
        Check(parent->AddVisual(layer.Get(),FALSE,nullptr),"attach compact preview above the native preview");
    }
    static void SetPreviewResolution(PreviewResolution& resolution,float scale,const RECT& bounds,const RECT& grid){
        if(!resolution.compactOpacity)return;
        const double ratio=scale*(bounds.right-bounds.left)/(grid.right-grid.left);
        const double t=std::clamp((1.20-ratio)/.18,0.,1.);
        const float blend=static_cast<float>(t*t*(3.-2.*t));
        if(resolution.blend!=blend){
            Check(resolution.compactOpacity->SetOpacity(blend),"match preview resolution to card size");
            resolution.blend=blend;
        }
        const float nativeHidden=blend==1.f?1.f:0.f;
        if(resolution.nativeHidden!=nativeHidden){
            Check(resolution.nativeOpacity->SetOpacity(1.f-nativeHidden),"select native preview only when needed");
            resolution.nativeHidden=nativeHidden;
        }
    }
    void AddStaticDesktopRect(IDCompositionVisual* parent,IDCompositionSurface* surface,const RECT& rect){
        if(IsRectEmpty(&rect))return;
        ComPtr<IDCompositionVisual2> visual;
        Check(device->CreateVisual(&visual),"create static desktop placeholder");
        Check(visual->SetContent(surface),"set static desktop color");
        ComPtr<IDCompositionScaleTransform> scale;
        Check(device->CreateScaleTransform(&scale),"create placeholder transform");
        Check(scale->SetScaleX(static_cast<float>(rect.right-rect.left)),"size placeholder width");
        Check(scale->SetScaleY(static_cast<float>(rect.bottom-rect.top)),"size placeholder height");
        Check(visual->SetTransform(scale.Get()),"apply placeholder dimensions");
        Check(visual->SetOffsetX(static_cast<float>(rect.left-work.left)),"place placeholder x");
        Check(visual->SetOffsetY(static_cast<float>(rect.top-work.top)),"place placeholder y");
        Check(parent->AddVisual(visual.Get(),FALSE,nullptr),"attach static desktop rectangle");
    }
    static bool SwitchPreviewIdentity(const SwitchPreview& preview){
        const auto& image=preview.image;
        RECT bounds{};
        DWORD process=0,affinity=0;
        for(const auto& source:preview.identities){
            RECT actual{};
            DWORD pid=0;
            if(!source.presented||!IsWindowVisible(source.window)||!source.thread||
               GetWindowThreadProcessId(source.window,&pid)!=source.thread||pid!=source.process||
               !GetWindowRect(source.window,&actual)||!EqualRect(&actual,&source.bounds)||IsIconic(source.window))
                return false;
        }
        return image.thread&&GetWindowThreadProcessId(image.window,&process)==image.thread&&
            process==image.process&&GetWindowRect(image.window,&bounds)&&EqualRect(&bounds,&image.bounds)&&
            !IsIconic(image.window)&&!(GetWindowLongPtrW(image.window,GWL_EXSTYLE)&WS_EX_LAYERED)&&
            (!GetWindowDisplayAffinity(image.window,&affinity)||affinity==WDA_NONE);
    }
    static bool SwitchPreviewVisible(const SwitchPreview& preview){
        HWND source=preview.image.window;
        if(preview.captureHost&&IsWindowVisible(preview.captureHost))return false;
        if(preview.verifiedCenter){
            const auto& r=preview.workArea;
            if(GetAncestor(WindowFromPoint({(r.left+r.right)/2,(r.top+r.bottom)/2}),GA_ROOT)!=source)return false;
        }else if(GetForegroundWindow()!=source)return false;
        if(!SwitchPreviewIdentity(preview)||!RestorePresented(source))return false;
        if(preview.wholeDesktop){
            for(const auto& source:preview.identities)
                // Shell-cloaked windows do not contribute pixels. A change in presentation during capture still invalidates the sample.
                if(RestorePresented(source.window)!=source.presented)return false;
            return true;
        }
        return UnobstructedCapture(source,preview.crop);
    }

    static double LandingBlendDuration(double switchSeconds){
        return std::clamp(.070+.35*switchSeconds,.070,.135);
    }

    static bool CapturedSessionMatches(const SwitchCapture& result,unsigned long long session,
                                       std::optional<DWORD> currentInput){
        return result.session==session&&(!result.preview.wholeDesktop||result.inputTick==currentInput);
    }
    static bool WholePreviewMatchesScene(const SwitchPreview& preview,int desktop,const std::vector<Source>& sources){
        if(!preview.wholeDesktop)return true;
        size_t matched=0;
        for(const auto& source:sources){
            if(source.minimized)continue;
            if(source.desktop==-2)return false;
            if(source.desktop!=desktop)continue;
            if(matched>=preview.identities.size())return false;
            const auto& saved=preview.identities[matched++];
            if(saved.window!=source.window||saved.thread!=source.thread||saved.process!=source.process||
               !EqualRect(&saved.bounds,&source.bounds))return false;
        }
        return matched==preview.identities.size();
    }
    // A settled frame is a short-lived bridge. Live DWM content takes over
    // when the app kept its HWND but changed its document, tab or video.
    static bool FreshWholeFrame(const SwitchPreview& shot,int index,const std::vector<Source>& scene,double now){
        return shot.wholeDesktop&&!shot.invalidated&&now>=shot.captured&&now-shot.captured<3.&&
            !shot.identities.empty()&&WholePreviewMatchesScene(shot,index,scene);
    }
    void InvalidateSwitchCover(HWND source){
        for(auto& preview:switchPreviews){
            if(!preview.wholeDesktop||preview.invalidated)continue;
            if(preview.image.window==source||std::any_of(preview.identities.begin(),preview.identities.end(),
                [&](const auto& saved){return saved.window==source;}))preview.invalidated=true;
        }
    }
    void ObserveDesktopForeground(HWND source){
        const auto windowSource=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& item){
            return item.window==source&&item.desktop>=0;
        });
        if(windowSource==overviewSources.end()||windowSource->desktop>=static_cast<int>(desktops.ids.size()))return;
        const auto& desktop=desktops.ids[windowSource->desktop];
        // Foreground changes alter stacking even when this page has no screenshot.
        const auto front=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& item){
            return item.desktop==windowSource->desktop&&!item.minimized;
        });
        bool invalidated=front==overviewSources.end()||front->window!=source;
        for(auto& preview:switchPreviews){
            if(!preview.wholeDesktop||preview.invalidated||!IsEqualGUID(preview.desktop,desktop)||
               preview.image.window==source)continue;
            preview.invalidated=invalidated=true;
        }
        if(invalidated){
            dirty=true;overviewCacheDesktop=-1;lastWindowSetChange=Now();
            if(intensiveLogging)std::fprintf(logFile,"SWITCH CACHE invalidated desktop=%d reason=foreground-changed\n",windowSource->desktop);
        }
    }
    const SwitchPreview* FindSwitchPreview(HWND source,double now) const {
        const auto match=std::find_if(switchPreviews.begin(),switchPreviews.end(),[&](const SwitchPreview& preview){
            return !preview.wholeDesktop&&preview.image.window==source&&
                now-preview.captured<SwitchPreviewLifetime&&SwitchPreviewIdentity(preview);
        });
        return match==switchPreviews.end()?nullptr:&*match;
    }
    bool RestoreLiveSwitchPreview(Thumbnail& thumb){
        std::vector<Thumbnail> replacement;
        if(!AddThumbnail(thumb.source,*thumb.cachedBounds,thumb.parent,replacement,true,false,
                         nullptr,nullptr,nullptr,thumb.visual.Get()))return false;
        Check(thumb.parent->RemoveVisual(thumb.visual.Get()),"replace stale cached switch preview");
        thumb.visual.Swap(replacement.front().visual);
        std::swap(thumb.handle,replacement.front().handle);
        thumb.cachedBounds.reset();
        return true;
    }
    void RestoreExpiredSwitchPreviews(double now){
        if(!cacheSwitchPreviews||switchPreviews.empty())return;
        bool changed=false;
        for(auto& thumb:thumbnails){
            if(!thumb.cachedBounds||FindSwitchPreview(thumb.source,now))continue;
            if(!RestoreLiveSwitchPreview(thumb)){
                Check(thumb.parent->RemoveVisual(thumb.visual.Get()),"discard stale cached switch preview");
                thumb.cachedBounds.reset();
                thumb.visual.Reset();
                thumb.source=nullptr;
                dirty=true;
            }
            changed=true;
        }
        std::erase_if(switchPreviews,[&](const SwitchPreview& item){
            return !item.wholeDesktop&&(now-item.captured>=SwitchPreviewLifetime||!SwitchPreviewIdentity(item));
        });
        if(changed)Check(device->Commit(),"retire expired cached switch previews");
    }
    void AddCachedSwitchPreview(const SwitchPreview& preview,IDCompositionVisual* parent,std::vector<Thumbnail>& thumbnails){
        const auto& image=preview.image;
        Thumbnail thumb;
        thumb.source=image.window;
        thumb.parent=parent;
        thumb.parentOwner=parent;
        thumb.cachedBounds=image.bounds;
        ComPtr<IDCompositionVisual2> visual;
        Check(device->CreateVisual(&visual),"create cached switch preview");
        thumb.visual=visual;
        Check(thumb.visual->SetContent(image.surface.Get()),"set cached switch pixels");
        ComPtr<IDCompositionScaleTransform> scale;
        Check(device->CreateScaleTransform(&scale),"create cached switch scale");
        Check(scale->SetScaleX(static_cast<float>(preview.crop.right-preview.crop.left)/image.width),"scale cached switch width");
        Check(scale->SetScaleY(static_cast<float>(preview.crop.bottom-preview.crop.top)/image.height),"scale cached switch height");
        Check(thumb.visual->SetTransform(scale.Get()),"fit cached switch preview");
        Check(thumb.visual->SetOffsetX(static_cast<float>(preview.crop.left-work.left)),"place cached switch x");
        Check(thumb.visual->SetOffsetY(static_cast<float>(preview.crop.top-work.top)),"place cached switch y");
        Check(parent->AddVisual(thumb.visual.Get(),FALSE,nullptr),"attach cached switch preview");
        thumbnails.push_back(std::move(thumb));
    }
    void TickSwitchPreviews(double now){
        if(now>=captureUntil&&!switchCapture.valid())return;
        if(!cacheSwitchPreviews||!acceptInputs||displayLayout.size()!=1||active||overviewVisible||
           NativeSwitchPending()||externalForeground||movingWindow||IsWindowVisible(window))return;
        if(selected<0||selected>=static_cast<int>(desktops.ids.size()))return;
        if(overviewInput>0.&&now-overviewInput<.45)return;
        const GUID& desktop=desktops.ids[selected];
        HWND foreground=GetForegroundWindow();
        bool useCenter=false;
        if(animationFirst&&std::none_of(overviewSources.begin(),overviewSources.end(),[&](const Source& s){
            return s.desktop==selected&&s.window==foreground&&!s.minimized;
        })){
            // A shell focus transfer can lag behind a visible fullscreen page.
            // Accept only a known, presented window on the verified landing.
            const HWND hit=GetAncestor(WindowFromPoint({work.left+width/2,work.top+height/2}),GA_ROOT);
            if(IsFullscreenWindow(hit)&&RestorePresented(hit)&&
               std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& s){
                   return s.desktop==selected&&s.window==hit&&!s.minimized;
               })){
                foreground=hit;
                useCenter=true;
            }
        }
        if(!IsEqualGUID(captureVisitDesktop,desktop)||foreground!=captureForeground){
            captureVisitDesktop=desktop;
            captureForeground=foreground;
            captureForegroundSince=now;
            ++captureSession;
        }
        LASTINPUTINFO input{sizeof(input)};
        const bool hasInput=animationFirst&&GetLastInputInfo(&input);
        const auto inputTick=hasInput?std::optional<DWORD>(input.dwTime):std::nullopt;
        RestoreExpiredSwitchPreviews(now);
        if(switchCapture.valid()){
            if(switchCapture.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
            auto result=switchCapture.get();
            if(result.sampleMs>=24.)
                std::fprintf(logFile,"SWITCH PERF tick=%llu phase=snapshot-sample ms=%.1f\n",
                    static_cast<unsigned long long>(GetTickCount64()),result.sampleMs);
            auto& preview=result.preview;
            auto& image=preview.image;
            if(now>=captureUntil||!CapturedSessionMatches(result,captureSession,inputTick)||!IsEqualGUID(preview.desktop,desktop)||
               (preview.wholeDesktop&&(dirty||sourceScan.started||!WholePreviewMatchesScene(preview,selected,overviewSources)))||
               desktops.Current()!=selected){
                if(captureAttemptedForForeground)captureUntil=0.;
                CacheWait("capture-superseded");
                return;
            }
            if(result.pixels.empty()||now-preview.captured>=SwitchPreviewLifetime||
               !EqualRect(&preview.workArea,&work)||!SwitchPreviewIdentity(preview)){
                std::fprintf(logFile,"SWITCH CACHE rejected reason=%s desktop=%d\n",result.reason,selected);
                captureUntil=0.;
                return;
            }
            const double uploadStarted=Now();
            image.surface=UploadUiSurface(image.width,image.height,result.pixels.data());
            if(const double ms=(Now()-uploadStarted)*1000.;ms>=16.)
                std::fprintf(logFile,"SWITCH PERF tick=%llu phase=snapshot-upload ms=%.1f\n",
                    static_cast<unsigned long long>(GetTickCount64()),ms);
            if(!image.surface)return;
            std::erase_if(switchPreviews,[&](const SwitchPreview& item){
                return preview.wholeDesktop?IsEqualGUID(item.desktop,preview.desktop)!=FALSE:item.image.window==image.window;
            });
            if(!preview.wholeDesktop&&switchPreviews.size()>=4)switchPreviews.front().captured=-SwitchPreviewLifetime;
            switchPreviews.push_back(std::move(preview));
            RestoreExpiredSwitchPreviews(now);
            if(!switchPreviews.back().wholeDesktop)sceneLayoutStale=dirty=true;
            const auto& saved=switchPreviews.back();
            captureUntil=0.;
            std::fprintf(logFile,"SWITCH CACHE prepared desktop=%d hwnd=%llu whole=%d pixels=%dx%d cached=%zu\n",
                selected,static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(saved.image.window)),
                saved.wholeDesktop,saved.image.width,saved.image.height,switchPreviews.size());
            return;
        }
        if(now>=captureUntil||captureAttemptedForForeground||now<captureAfter||
           !IsEqualGUID(captureTarget,desktop)||keyboard.target>=0||deferredOverview.waiting)return;
        const DWORD idleMs=animationFirst?CaptureIdleMs:650;
        const double idle=idleMs/1000.;
        if(now<nextSwitchCapture||now-captureForegroundSince<idle||now-lastInput<idle)return;

        if(hasInput&&GetTickCount()-input.dwTime<idleMs)return;
        if(animationFirst&&IsFullscreenWindow(foreground)&&!CompositedShellOrBrowser(foreground)&&
           RestorePresented(foreground)&&PreviewDesktopMatches(foreground,selected)){
            // Avoid a synchronous GPU readback competing with the first frames of a game.
            captureUntil=0.;
            if(intensiveLogging)std::fputs("FULLSCREEN live-only; skip desktop readback\n",logFile);
            return;
        }
        if(animationFirst){
            if(dirty||sourceScan.started){CacheWait("scene-refresh-pending");return;}
            const auto saved=std::find_if(switchPreviews.begin(),switchPreviews.end(),[&](const auto& item){
                return item.wholeDesktop&&IsEqualGUID(item.desktop,desktop);
            });
            if(saved!=switchPreviews.end()&&!saved->invalidated&&saved->image.window==foreground&&
               now-saved->captured<(IsFullscreenWindow(foreground)?VisitRefreshSpacing:3.)&&
               WholePreviewMatchesScene(*saved,selected,overviewSources)&&SwitchPreviewIdentity(*saved)){
                captureUntil=0.;
                if(intensiveLogging)std::fprintf(logFile,"CACHE reuse landing=%llu desktop=%d\n",landingGeneration,selected);
                return;
            }
            if(desktops.Current()!=selected)return;
        }
        const auto source=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& item){
            return item.window==foreground&&item.desktop==selected&&!item.minimized;
        });
        if(source==overviewSources.end()){CacheWait("foreground-not-in-scene");return;}
        RECT frame{},crop{};
        if(FAILED(DwmGetWindowAttribute(foreground,DWMWA_EXTENDED_FRAME_BOUNDS,&frame,sizeof(frame)))||
           !IntersectRect(&crop,&frame,&work)){CacheWait("foreground-outside-work-area");return;}
        if(animationFirst){
            crop=work;
            // Keep the bottom row in the same frame as the rest of fullscreen
            // video. Never bake an exposed Explorer taskbar into a sliding page.
            if(FullscreenBottomInset(currentDisplay)>0&&IsFullscreenWindow(foreground)&&
               GetAncestor(WindowFromPoint({work.left+width/2,work.bottom+FullscreenBottomInset(currentDisplay)/2}),GA_ROOT)==foreground)
                crop.bottom=currentDisplay.bounds.bottom;
        }
        const int cropWidth=crop.right-crop.left,cropHeight=crop.bottom-crop.top;
        if(!animationFirst&&static_cast<double>(cropWidth)*cropHeight<.60*width*height)return;
        if(!animationFirst)if(const auto* cached=FindSwitchPreview(foreground,now);
                 cached&&now-cached->captured<SwitchPreviewLifetime-4.)return;
        SwitchPreview request{};
        request.desktop=desktops.ids[selected];request.crop=crop;request.workArea=work;request.captured=now;
        request.wholeDesktop=animationFirst;
        request.captureHost=window;
        request.verifiedCenter=useCenter;
        if(useCenter&&!PreviewDesktopMatches(foreground,selected))return;
        if(request.wholeDesktop){
            for(const auto& item:overviewSources){
                if(item.minimized||item.desktop!=selected)continue;
                SwitchPreview::WindowIdentity identity{};
                identity.window=item.window;identity.bounds=item.bounds;
                identity.thread=GetWindowThreadProcessId(item.window,&identity.process);
                identity.presented=RestorePresented(item.window);
                DWORD affinity=0;
                if(!identity.presented){CacheWait("window-not-presented");return;}
                if(!identity.thread||(GetWindowDisplayAffinity(item.window,&affinity)&&affinity!=WDA_NONE)){
                    CacheWait("source-restricted-or-gone");return;
                }
                request.identities.push_back(std::move(identity));
            }
            // Stationary pinned app pixels cannot be baked into a moving page.
            if(std::any_of(overviewSources.begin(),overviewSources.end(),[](const Source& item){
                return !item.minimized&&item.desktop==-2;
            })){CacheWait("pinned-window-in-scene");return;}
        }
        request.image.window=foreground;request.image.bounds=source->bounds;
        request.image.thread=GetWindowThreadProcessId(foreground,&request.image.process);
        if(animationFirst){
            const auto dimensions=FlowPerformance::PlanCoverSize(cropWidth,cropHeight,static_cast<int>(desktops.ids.size()));
            if(!dimensions)return;
            request.image.width=dimensions->width;
            request.image.height=dimensions->height;
        }else{
            request.image.width=std::max(1,std::min({cropWidth,1600,cropWidth*900/cropHeight}));
            request.image.height=std::max(1,cropHeight*request.image.width/cropWidth);
        }
        // Only consume the one-shot attempt after all preparation gates pass.
        // A pending ordinary scene refresh must not disable this foreground's capture.
        captureAttemptedForForeground=true;

        if(intensiveLogging)std::fprintf(logFile,"CACHE landing=%llu desktop=%d settled_ms=%.0f\n",
            landingGeneration,selected,(now-captureAfter+.42)*1000.);
        nextSwitchCapture=now+(animationFirst?DesktopCaptureSpacing:2.);
        lastCacheWait=nullptr;
        std::fprintf(logFile,"SWITCH CACHE capture desktop=%d hwnd=%llu whole=%d idle_ms=%lu post_motion=1\n",selected,
            static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(foreground)),request.wholeDesktop,
            hasInput?GetTickCount()-input.dwTime:0UL);
        std::fflush(logFile);
        std::packaged_task<SwitchCapture()> capture([request,session=captureSession,inputTick]{
            SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
            SwitchCapture result{request,{},"not-ready",session,inputTick};
            try{
                if(!SwitchPreviewVisible(request)){result.reason="source-not-stable";return result;}
                const auto& r=request.crop;
                const double started=Now();
                auto pixels=Sample(r.left,r.top,r.right-r.left,r.bottom-r.top,request.image.width,request.image.height);
                result.sampleMs=(Now()-started)*1000.;
                if(!SwitchPreviewVisible(request)||std::none_of(pixels.begin(),pixels.end(),[](DWORD pixel){return pixel&0xffffffu;}))
                    {result.reason="source-changed-or-empty";return result;}
                for(auto& pixel:pixels)pixel|=0xff000000u;
                result.pixels=std::move(pixels);
                result.reason="captured";
            }catch(const std::exception&){result.reason="capture-failed";}
            return result;
        });
        auto pending=capture.get_future();
        std::thread(std::move(capture)).detach();
        switchCapture=std::move(pending);
    }
    void CancelSourceScan(){
        if(sourceScan.started==0.)return;
        KillTimer(window,11);
        sourceScan={};
    }
    void QueueSourceScan(){
        if(sourceScan.started!=0.)return;
        sourceScan.started=Now();
        if(!EnumWindows([](HWND candidate,LPARAM context)->BOOL{
            auto& windows=*reinterpret_cast<std::vector<HWND>*>(context);
            try{windows.push_back(candidate);return TRUE;}catch(...){return FALSE;}
        },reinterpret_cast<LPARAM>(&sourceScan.windows)))throw std::runtime_error("could not collect window handles");
        SetTimer(window,11,16,nullptr);
    }
    bool CanRefreshOpenOverview() const {
        return overviewVisible&&!overviewDragging&&!overviewBrowsing&&!OverviewIsClosing()&&!NativeSwitchPending()&&
            (!upper||(upper->pressedApp<0&&upper->pressedDesktop<0&&!upper->closingApp))&&pressedApp<0&&pressedDesktop<0&&!renameEdit&&!closingApp&&!overviewExitAfterSlide&&
            desktopReveal==DesktopReveal::None&&overviewProgress==1.&&Now()>std::max({overviewSlideEnd,appReflowUntil,dockSlideUntil})&&
            (pendingNewTile<0||scrollTickAt[0]==0.)&&!retiringDockTile;
    }
    void TickSourceScan(){
        if(sourceScan.started==0.){KillTimer(window,11);return;}
        if(active||failed||displaySuspended||
           (overviewVisible?!CanRefreshOpenOverview():Now()>=std::max(captureUntil,upperRefreshUntil))){
            CancelSourceScan();
            return;
        }
        const double started=Now();
        const double scanStarted=sourceScan.started;
        SourceEnumeration scan{desktops,publicManager.Get(),window,work,SecondaryScanAreas(),
            ScanSnapshots(),pinCache,sourceScan.sources,overviewSources};
        while(sourceScan.next<sourceScan.windows.size()){
            const HWND candidate=sourceScan.windows[sourceScan.next++];
            const double windowStarted=Now();
            const bool keepScanning=EnumSource(candidate,reinterpret_cast<LPARAM>(&scan));
            const double windowMs=(Now()-windowStarted)*1000.;
            if(sourceScan.started!=scanStarted)return;
            if(intensiveLogging&&windowMs>=16.7)
                std::fprintf(logFile,"SCENE SCAN slow-window_ms=%.1f lookup=%zu\n",windowMs,sourceScan.next);
            if(!keepScanning){
                sourceScan.next=sourceScan.windows.size();
                break;
            }
            if(Now()-started>=.005)break;
        }
        if(scan.failed)throw std::runtime_error("incremental window enumeration failed");
        sourceScan.maxSlice=std::max(sourceScan.maxSlice,Now()-started);
        if(sourceScan.next<sourceScan.windows.size())return;
        const double captured=sourceScan.started;
        if(sourceScan.sources.size()>=24)
            std::fprintf(logFile,"SCENE SCAN windows=%zu wall_ms=%.1f max_slice_ms=%.1f\n",
                sourceScan.sources.size(),(Now()-captured)*1000,sourceScan.maxSlice*1000);
        auto fresh=std::move(sourceScan.sources);
        CancelSourceScan();
        // A scan spans several ticks. Never publish a mixed-generation window list.
        if(lastWindowSetChange>captured||lastGeometryChange>captured)return;
        RemoveHostedCoreWindows(fresh);
        const auto previousIds=desktops.ids;
        const int previousSelection=selected;
        const bool overviewChanged=overviewVisible&&!SameOverviewLayout(overviewSources,fresh);
        const bool changed=Rebuild(&fresh);
        // A scene refresh does not grant another capture for this landing.
        const bool desktopsChanged=!std::equal(previousIds.begin(),previousIds.end(),desktops.ids.begin(),desktops.ids.end(),
            [](const GUID& a,const GUID& b){return IsEqualGUID(a,b)!=FALSE;});
        if(changed&&overviewVisible&&(overviewChanged||desktopsChanged||previousSelection!=selected))ReflowOverview();
        else if(changed&&overviewVisible){
            overviewCacheDesktop=selected;
            if(intensiveLogging)std::fputs("OVERVIEW kept grid and desktop previews through scene refresh\n",logFile);
        }
    }
    static bool SameOverviewLayout(const std::vector<Source>& left,const std::vector<Source>& right){
        if(left.size()!=right.size())return false;
        return std::is_permutation(left.begin(),left.end(),right.begin(),right.end(),
            [](const Source& a,const Source& b){
                return a.window==b.window&&a.thread==b.thread&&a.process==b.process&&a.desktop==b.desktop&&
                    a.minimized==b.minimized&&EqualRect(&a.bounds,&b.bounds)&&EqualRect(&a.frameInsets,&b.frameInsets);
            });
    }
    bool Rebuild(std::vector<Source>* prepared=nullptr){
        // Detach covers while their old parent is still owned by desktopScenes.
        // parentOwner also protects any cover retained across another root swap.
        RemoveLandingCover();
        RemoveDepartureCover();
        CancelSourceScan();
        const double started=Now();
        // Gesture messages queue on this thread during refresh. Keep the
        // bridge advertised until the replacement scene is committed.
        const auto previousIds=desktops.ids;
        const int previousDesktop=selected;
        desktops.Refresh();selected=desktops.Current();if(selected<0)throw std::runtime_error("unknown current desktop");
        RememberDesktopForLaunch(selected);
        std::erase_if(switchPreviews,[&](const SwitchPreview& preview){
            return std::none_of(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& id){
                return IsEqualGUID(preview.desktop,id)!=FALSE;
            });
        });
        const bool sameDesktops=std::equal(previousIds.begin(),previousIds.end(),desktops.ids.begin(),desktops.ids.end(),
            [](const GUID& lhs,const GUID& rhs){return IsEqualGUID(lhs,rhs)!=FALSE;});
        auto sources=prepared&&sameDesktops?std::move(*prepared):EnumerateSources();
        std::erase_if(switchPreviews,[&](const SwitchPreview& preview){
            if(!preview.wholeDesktop)return false;
            const auto id=std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& value){
                return IsEqualGUID(value,preview.desktop)!=FALSE;
            });
            return preview.invalidated||!WholePreviewMatchesScene(preview,static_cast<int>(id-desktops.ids.begin()),sources);
        });
        std::erase_if(pinCache,[](const auto& item){return !IsWindow(item.first);});
        const double enumerated=Now();
        if(!sceneLayoutStale&&root&&previousDesktop==selected&&sameDesktops&&
           std::equal(sources.begin(),sources.end(),overviewSources.begin(),overviewSources.end(),
               [](const Source& lhs,const Source& rhs){
                   return lhs.window==rhs.window&&lhs.thread==rhs.thread&&lhs.process==rhs.process&&
                       lhs.desktop==rhs.desktop&&lhs.minimized==rhs.minimized&&
                       EqualRect(&lhs.bounds,&rhs.bounds)&&EqualRect(&lhs.frameInsets,&rhs.frameInsets);
               })){
            dirty=false;lastRefresh=Now();
            return false;
        }
        if(sources.size()>=160)std::fputs("SCENE preview limited to 160 windows\n",logFile);
        ResetPreparedOverviewPreviews();
        overviewCacheDesktop=-1;
        ComPtr<IDCompositionVisual2> nextRoot;Check(device->CreateVisual(&nextRoot),"create idle scene root");
        ComPtr<IDCompositionRectangleClip> clip;Check(device->CreateRectangleClip(&clip),"scene clip");
        Check(clip->SetLeft(0.0f),"clip left");Check(clip->SetTop(0.0f),"clip top");Check(clip->SetRight(static_cast<float>(width)),"clip right");Check(clip->SetBottom(static_cast<float>(height+FullscreenBottomInset(currentDisplay))),"clip bottom");
        std::vector<Thumbnail> next;
        std::vector<ComPtr<IDCompositionVisual2>> nextScenes;
        std::vector<ComPtr<IDCompositionVisual2>> nextContents;
        unsigned omitted=0;
        HWND shell=GetShellWindow();RECT background{};
        if(!shell||!GetWindowRect(shell,&background))throw std::runtime_error("desktop background unavailable");
        const bool staticContent=staticDesktopContent&&displayLayout.size()==1;
        ComPtr<IDCompositionSurface> staticWindow;
        std::array<ComPtr<IDCompositionSurface>,2> staticBackground;
        size_t placeholders=0;
        if(staticContent){
            const float windowColor[]{.54f,.61f,.70f,1.f};
            const float firstColor[]{.08f,.13f,.24f,1.f},secondColor[]{.16f,.11f,.21f,1.f};
            staticWindow=SolidSurface(1,1,windowColor);
            staticBackground[0]=SolidSurface(1,1,firstColor);
            staticBackground[1]=SolidSurface(1,1,secondColor);
        }
        auto addWindow=[&](const Source& source,IDCompositionVisual* parent){
            if(staticContent){
                AddStaticDesktopRect(parent,staticWindow.Get(),source.bounds);
                ++placeholders;
            }else if(const auto* cached=cacheSwitchPreviews&&source.desktop>=0&&displayLayout.size()==1?
                      FindSwitchPreview(source.window,Now()):nullptr;
                      cached&&IsEqualGUID(cached->desktop,desktops.ids[source.desktop])&&EqualRect(&cached->workArea,&work)){
                AddCachedSwitchPreview(*cached,parent,next);
            }else if(!AddThumbnail(source.window,source.bounds,parent,next,true))++omitted;
        };
        for(size_t index=0;index<desktops.ids.size();index++){
            ComPtr<IDCompositionVisual2> scene;Check(device->CreateVisual(&scene),"create desktop scene");
            ComPtr<IDCompositionVisual2> content;Check(device->CreateVisual(&content),"create live desktop layer");
            Check(scene->SetClip(clip.Get()),"clip desktop scene");
            if(staticContent){
                AddStaticDesktopRect(content.Get(),staticBackground[index%2].Get(),work);
                ++placeholders;
            }else AddThumbnail(shell,background,content.Get(),next);
            // EnumWindows returns top-to-bottom; build back-to-front.
            for(auto it=sources.rbegin();it!=sources.rend();++it){
                RECT visible{};
                if(!it->minimized&&it->desktop==static_cast<int>(index)&&IntersectRect(&visible,&it->bounds,&work))
                    addWindow(*it,content.Get());
            }
            Check(scene->AddVisual(content.Get(),FALSE,nullptr),"attach live desktop layer");
            Check(scene->SetOffsetX(static_cast<float>(index*width)),"desktop strip position");
            Check(nextRoot->AddVisual(scene.Get(),FALSE,nullptr),"attach desktop scene");
            nextScenes.push_back(scene);
            nextContents.push_back(content);
        }
        // Pinned windows remain stationary, above the sliding desktop strip.
        ComPtr<IDCompositionVisual2> fullRoot;Check(device->CreateVisual(&fullRoot),"create shared foreground");
        Check(fullRoot->SetContent(edgeBackdrop.Get()),"attach stationary edge backdrop");
        Check(fullRoot->AddVisual(nextRoot.Get(),FALSE,nullptr),"attach sliding strip");
        for(auto it=sources.rbegin();it!=sources.rend();++it)
            if(!it->minimized&&it->desktop==-2)addWindow(*it,fullRoot.Get());
        Check(nextRoot->SetOffsetX(static_cast<float>(-selected*width)),"align idle desktop");
        if(!overviewVisible){
            Check(target->SetRoot(fullRoot.Get()),"replace hidden scene");
            Check(device->Commit(),"commit hidden scenes");
            // Live refreshes build a hidden root. Show() waits for the latest
            // commit before revealing it, so the input loop need not stall here.
            if(!acceptInputs)Check(device->WaitForCommitCompletion(),"finish hidden scene setup");
        }
        externalScene=externalSlot=-1;externalLandingWindow=nullptr;
        externalSlots.clear();
        externalPrestageId=0;
        externalPrestageDesktop=-1;
        desktopScenes=std::move(nextScenes);
        desktopSceneContents=std::move(nextContents);
        attachedSceneFirst=0;
        attachedSceneLast=static_cast<int>(desktopScenes.size())-1;
        sceneDesktopIds=desktops.ids;
        thumbnails=std::move(next);root=nextRoot;sceneRoot=fullRoot;timeline=std::make_unique<CompositorTimeline>(Now(),-selected*width);
        transitionCue.Reset();transitionCueOpacity.Reset();transitionCueTrack.reset();
        overviewSources=std::move(sources);
        if(enableSecondary&&displayLayout.size()==2)BuildSecondary();
        if(limitDesktopScenes&&acceptInputs&&!desktopScenes.empty()){
            AttachDesktopSceneRange(std::max(0,selected-1),std::min(int(desktopScenes.size())-1,selected+1));
            Check(device->Commit(),"stage nearby desktop pages");
        }
        dirty=false;sceneLayoutStale=false;lastRefresh=Now();Ready(acceptInputs&&!failed);
        if(acceptInputs)StartTaskbarScan();
        std::fprintf(logFile,"SCENE windows=%zu thumbnails=%zu omitted=%u desktop=%d build_ms=%.1f enum_ms=%.1f\n",
            overviewSources.size(),thumbnails.size(),omitted,selected,(Now()-started)*1000,(enumerated-started)*1000);
        if(staticContent)std::fprintf(logFile,"STATIC DESKTOP placeholders=%zu live=%zu\n",placeholders,thumbnails.size());
        if(cacheSwitchPreviews)std::fprintf(logFile,"SWITCH CACHE scene cached=%zu\n",
            static_cast<size_t>(std::count_if(thumbnails.begin(),thumbnails.end(),[](const Thumbnail& item){return item.cachedBounds.has_value();})));
        std::fflush(logFile);
        return true;
    }
    void BuildOverview(bool deferCommit=false){upperRebuild=true;
        CancelAppDrag();
        const double started=Now();
        ReleaseRetiringDockTile();
        ClearOverviewSlideWallpaper();
        overviewWallpaperHost.Reset();
        pendingNewTile=-1;
        // Keep the outgoing thumbnail registrations alive until the new tree
        // has been submitted, including when the dock is reordered.
        for(auto& thumbnail:overviewThumbnails)retiringOverviewThumbnails.push_back(std::move(thumbnail));
        overviewThumbnails.clear();
        overviewCards.clear();
        processNames.clear();
        ReadWindowCornerSettings();
        selectedCard=-1;
        selectionFrame.Reset();
        ComPtr<IDCompositionVisual2> overviewRoot;
        Check(device->CreateVisual(&overviewRoot),"create overview root");
        Check(overviewRoot->SetContent(edgeBackdrop.Get()),"overview background");
        RECT wallpaper{};HWND shell=GetShellWindow();
        if(shell&&GetWindowRect(shell,&wallpaper)&&(!companionView||(wallpaper.top<=work.top&&wallpaper.bottom>=work.bottom))){
            ComPtr<IDCompositionVisual2> background;
            Check(device->CreateVisual(&background),"create overview wallpaper layer");
            RoundOverviewVisual(background.Get(),static_cast<float>(width),static_cast<float>(height+FullscreenBottomInset(currentDisplay)),0.f);
            AddThumbnail(shell,wallpaper,background.Get(),overviewThumbnails,companionView);
            Check(overviewRoot->AddVisual(background.Get(),FALSE,nullptr),"attach work area wallpaper");
        }
        Check(device->CreateVisual(&overviewWallpaperHost),"create sliding wallpaper layer");
        Check(overviewRoot->AddVisual(overviewWallpaperHost.Get(),FALSE,nullptr),"attach sliding wallpaper layer");
        const float tint[]{.008f,.012f,.025f,.29f};
        if(!overviewScrimSurface)overviewScrimSurface=SolidSurface(1,1,tint,true);
        ComPtr<IDCompositionScaleTransform> scrimScale;
        Check(device->CreateScaleTransform(&scrimScale),"create overview scrim scale");
        Check(scrimScale->SetScaleX(static_cast<float>(width)),"fit overview scrim width");
        Check(scrimScale->SetScaleY(static_cast<float>(height)),"fit overview scrim height");
        ComPtr<IDCompositionVisual2> scrim;
        overviewScrim.Reset();
        Check(device->CreateVisual(&scrim),"create overview scrim");
        Check(device->CreateEffectGroup(&overviewScrim),"create overview scrim opacity");
        Check(scrim->SetContent(overviewScrimSurface.Get()),"set overview scrim tint");
        Check(scrim->SetTransform(scrimScale.Get()),"fit overview scrim");
        Check(scrim->SetEffect(overviewScrim.Get()),"attach overview scrim opacity");
        Check(overviewRoot->AddVisual(scrim.Get(),FALSE,nullptr),"attach overview scrim");
        {
            const float blue[]{.39f,.68f,.93f,.96f};
            auto surface=SolidSurface(4,4,blue);
            Check(device->CreateVisual(&selectionFrame),"create selection frame");
            Check(selectionFrame->SetOffsetX(static_cast<float>(-2*width)),"hide selection frame");
            for(size_t i=0;i<selectionEdges.size();++i){
                selectionEdges[i].Reset();selectionScales[i].Reset();
                Check(device->CreateVisual(&selectionEdges[i]),"create selection edge");
                Check(device->CreateScaleTransform(&selectionScales[i]),"create selection scale");
                Check(selectionEdges[i]->SetTransform(selectionScales[i].Get()),"scale selection edge");
                Check(selectionEdges[i]->SetContent(surface.Get()),"set selection color");
                Check(selectionFrame->AddVisual(selectionEdges[i].Get(),FALSE,nullptr),"attach selection edge");
                if(!cornerSurfaces[i]){
                    std::array<DWORD,SelectionRadius*SelectionRadius> pixels{};
                    for(int y=0;y<SelectionRadius;++y)for(int x=0;x<SelectionRadius;++x){
                        const double dx=(i&1)?x+.5:SelectionRadius-x-.5;
                        const double dy=(i&2)?y+.5:SelectionRadius-y-.5;
                        const double coverage=std::clamp(1.35-std::abs(std::hypot(dx,dy)-(SelectionRadius-1.)),0.,1.);
                        for(int channel=0;channel<4;++channel){
                            const float color=blue[channel==3?3:2-channel];
                            pixels[y*SelectionRadius+x]|=static_cast<DWORD>(coverage*color*255.)<<(8*channel);
                        }
                    }
                    cornerSurfaces[i]=UploadUiSurface(SelectionRadius,SelectionRadius,pixels.data());
                }
                selectionCorners[i].Reset();cornerScales[i].Reset();
                Check(device->CreateVisual(&selectionCorners[i]),"create rounded selection corner");
                Check(device->CreateScaleTransform(&cornerScales[i]),"create selection corner scale");
                Check(selectionCorners[i]->SetTransform(cornerScales[i].Get()),"attach selection corner scale");
                Check(selectionCorners[i]->SetContent(cornerSurfaces[i].Get()),"draw rounded selection corner");
                Check(selectionFrame->AddVisual(selectionCorners[i].Get(),FALSE,nullptr),"attach rounded selection corner");
            }
        }
        Check(device->CreateVisual(&overviewStrip),"create overview strip");
        overviewPages.clear();overviewPageClips.clear();emptyPageLabels.clear();compactPage=compactSlot=-1;
        const auto previousGridScroll=std::move(gridScroll);
        const auto previousGridIds=std::move(gridDesktopIds);
        gridDesktopIds=desktops.ids;
        gridScroll.assign(desktops.ids.size(),0.);
        StopScroll(6);
        gridScrollSpeed=0.;
        gridScrollMax.assign(desktops.ids.size(),0.);
        gridScrollGoal=0;
        Check(overviewRoot->AddVisual(overviewStrip.Get(),FALSE,nullptr),"attach overview strip");
        const double gridStarted=Now();
        const size_t preparedBefore=preparedOverviewPreviews.size();
        for(int page=0;page<static_cast<int>(desktops.ids.size());++page){
            ComPtr<IDCompositionVisual2> pageVisual;
            Check(device->CreateVisual(&pageVisual),"create window grid");
            ComPtr<IDCompositionRectangleClip> clip;
            Check(device->CreateRectangleClip(&clip),"create window grid clip");
            Check(clip->SetRight(static_cast<float>(width)),"window grid clip width");
            Check(clip->SetBottom(static_cast<float>(height)),"window grid clip height");
            Check(pageVisual->SetClip(clip.Get()),"clip window grid");
            overviewPageClips.push_back(clip);
            Check(pageVisual->SetOffsetX(static_cast<float>(page*width)),"place window grid");
            Check(overviewStrip->AddVisual(pageVisual.Get(),FALSE,nullptr),"attach window grid");
            overviewPages.push_back(pageVisual);
            const size_t before=overviewCards.size();
            BuildOverviewPage(page,pageVisual.Get());
            const auto previous=std::find_if(previousGridIds.begin(),previousGridIds.end(),
                [&](const GUID& id){return IsEqualGUID(id,gridDesktopIds[page]);});
            if(previous!=previousGridIds.end()){
                const auto index=static_cast<size_t>(previous-previousGridIds.begin());
                gridScroll[page]=std::clamp(previousGridScroll[index],0.,gridScrollMax[page]);
            }
            ComPtr<IDCompositionEffectGroup> emptyOpacity;
            if(overviewCards.size()==before){
                if(auto surface=DockLabel(218,L"No windows on this desktop",42)){
                    ComPtr<IDCompositionVisual2> label;
                    Check(device->CreateVisual(&label),"create empty desktop label");
                    Check(device->CreateEffectGroup(&emptyOpacity),"create empty desktop opacity");
                    Check(label->SetContent(surface.Get()),"draw empty desktop label");
                    RoundOverviewVisual(label.Get(),218.f,42.f,13.f);
                    Check(label->SetOffsetX((width-218)*.5f),"center empty desktop label x");
                    Check(label->SetOffsetY(GridBottom()*.48f),"center empty desktop label y");
                    Check(label->SetEffect(emptyOpacity.Get()),"attach empty desktop opacity");
                    Check(pageVisual->AddVisual(label.Get(),FALSE,nullptr),"attach empty desktop label");
                }
            }
            emptyPageLabels.push_back(std::move(emptyOpacity));
        }
        const double gridsMs=(Now()-gridStarted)*1000.;
        const size_t preparedTaken=preparedBefore-preparedOverviewPreviews.size();
        ResetPreparedOverviewPreviews();
        gridScrollGoal=gridScroll[selected];
        if(selectionFrame)Check(overviewRoot->AddVisual(selectionFrame.Get(),FALSE,nullptr),"attach selection frame");
        overviewTimeline=std::make_unique<CompositorTimeline>(Now(),-selected*width);
        Check(overviewStrip->SetOffsetX(static_cast<float>(-selected*width)),"align overview strip");
        const double dockStarted=Now();
        const size_t beforeDock=overviewThumbnails.size();
        BuildDesktopDock(overviewRoot.Get(),shell,wallpaper);
        const double dockMs=(Now()-dockStarted)*1000.;
        if(intensiveLogging||gridsMs+dockMs>=32.)
            std::fprintf(logFile,"OVERVIEW BUILD tick=%llu grids_ms=%.1f dock_ms=%.1f grid_thumbnails=%zu dock_thumbnails=%zu\n",
                static_cast<unsigned long long>(GetTickCount64()),gridsMs,dockMs,beforeDock,overviewThumbnails.size()-beforeDock);
        Check(target->SetRoot(overviewRoot.Get()),"attach overview");
        overviewScene=overviewRoot;
        appCloseButton.Reset();appCloseOpacity.Reset();hoveredApp=-1;
        appCloseFade={};appCloseFadeStarted=0.;
        if(auto label=DockLabel(34,L"×",26)){
            Check(device->CreateVisual(&appCloseButton),"create app close control");
            Check(appCloseButton->SetContent(label.Get()),"draw app close control");
            RoundOverviewVisual(appCloseButton.Get(),34.f,26.f,13.f);
            Check(device->CreateEffectGroup(&appCloseOpacity),"create close control opacity");
            Check(appCloseOpacity->SetOpacity(0.f),"hide app close control");
            Check(appCloseButton->SetEffect(appCloseOpacity.Get()),"attach close control opacity");
            Check(overviewRoot->AddVisual(appCloseButton.Get(),FALSE,nullptr),"attach app close control");
        }
        BuildGlassGlow();
        versionBadge.Reset(); supportBadge.Reset();
        Check(device->CreateVisual(&versionBadge),"create Overview heading");
        Check(versionBadge->SetOffsetX(14.f),"position Overview heading");
        Check(overviewRoot->AddVisual(versionBadge.Get(),FALSE,nullptr),"attach Overview heading");
        ComPtr<IDCompositionVisual2> versionText;
        Check(device->CreateVisual(&versionText),"create beta version");
        Check(versionText->SetContent(DockLabel(138,L"WinFlow V2 Beta",20).Get()),"draw beta version");
        RoundOverviewVisual(versionText.Get(),138.f,20.f,10.f);
        Check(versionBadge->AddVisual(versionText.Get(),FALSE,nullptr),"attach beta version");
        if(currentDisplay.primary&&!companionView){
            Check(device->CreateVisual(&supportBadge),"create support badge");
            Check(supportBadge->SetOffsetX(144.f),"position support badge");
            DrawSupport();
            Check(versionBadge->AddVisual(supportBadge.Get(),FALSE,nullptr),"attach support badge");
        }
        overviewCacheDesktop=selected;
        RenderOverview(overviewProgress,!deferCommit);
        const auto minimized=std::count_if(overviewCards.begin(),overviewCards.end(),
            [](const OverviewCard& card){return card.minimized;});
        const auto cached=std::count_if(overviewCards.begin(),overviewCards.end(),[](const OverviewCard& card){return card.cachedMinimized;});
        const auto deferred=std::count_if(overviewCards.begin(),overviewCards.end(),[](const OverviewCard& card){return bool(card.compactPending);});
        std::fprintf(logFile,"OVERVIEW READY cards=%zu minimized=%td cached_minimized=%td desktops=%zu selected=%d build_ms=%.1f compact_deferred=%td prepared_taken=%zu\n",
            overviewCards.size(),minimized,cached,desktopTiles.size(),selected,(Now()-started)*1000,deferred,preparedTaken);
        std::fflush(logFile);
    }
    std::wstring ShortAppName(HWND hwnd){
        DWORD pid=0;
        GetWindowThreadProcessId(hwnd,&pid);
        auto [identity,created]=processNames.try_emplace(pid);
        if(created){
            wchar_t path[MAX_PATH]{};
            DWORD length=ARRAYSIZE(path);
            if(HANDLE process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid)){
                QueryFullProcessImageNameW(process,0,path,&length);
                CloseHandle(process);
            }
            const wchar_t* separator=wcsrchr(path,L'\\');
            identity->second=separator?separator+1:path;
            auto& file=identity->second;
            if(file.size()>4&&_wcsicmp(file.c_str()+file.size()-4,L".exe")==0)file.resize(file.size()-4);
        }
        std::wstring exe=identity->second;
        const std::pair<const wchar_t*,const wchar_t*> names[]{
            {L"msedge",L"Edge"},{L"explorer",L"File Explorer"},{L"PhoneExperienceHost",L"Phone Link"},
            {L"YourPhone",L"Phone Link"},{L"chrome",L"Chrome"},
            {L"WindowsTerminal",L"Terminal"},{L"ChatGPT",L"ChatGPT"},{L"ApplicationFrameHost",nullptr},
            {L"VSCodium",nullptr},{L"windhawk",L"Windhawk"}
        };
        for(const auto& [file,name]:names){
            if(_wcsicmp(exe.c_str(),file)!=0)continue;
            if(name)return name;
            exe.clear();break;
        }
        if(!exe.empty())return exe;
        wchar_t title[160]{};
        GetWindowTextW(hwnd,title,ARRAYSIZE(title));
        std::wstring name=title;
        const auto split=name.rfind(L" - ");
        if(split!=std::wstring::npos)name.erase(0,split+3);
        return name.empty()?L"App":name;
    }
    bool OverviewAuxiliaryWindow(const Source& source,int page) const {
        const HWND owner=GetWindow(source.window,GW_OWNER);
        if(!owner||(GetWindowLongPtrW(source.window,GWL_EXSTYLE)&WS_EX_APPWINDOW))return false;
        DWORD ownerProcess=0,childProcess=0;
        GetWindowThreadProcessId(owner,&ownerProcess);
        GetWindowThreadProcessId(source.window,&childProcess);
        if(!childProcess||ownerProcess!=childProcess)return false;
        return std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& item){
            return item.window==owner&&(!item.minimized||item.desktop!=page);
        });
    }
    void BuildOverviewPage(int page,IDCompositionVisual2* pageVisual,bool revealOnly=false){
        std::vector<const Source*> visible;
        for(const auto& source:overviewSources)
            if((source.desktop==page||source.desktop==-2)&&IsWindow(source.window)&&
               (revealOnly?!UpperRevealSource(source):(!SecondaryOwnsCard(source)&&!OverviewAuxiliaryWindow(source,page))))visible.push_back(&source);
        const int count=static_cast<int>(visible.size());
        const int columns=GridColumns(count);
        const int rows=std::max(1,(count+columns-1)/columns);
        const int margin=width/24;
        const int cellW=(width-2*margin)/columns;
        const int cellH=GridBottom()/std::min(rows,3);
        gridScrollMax[page]=std::max(0,rows*cellH-GridBottom());
        for(int i=count-1;i>=0;--i){
            const auto& source=*visible[i];
            const RECT& from=source.bounds;
            const int w=from.right-from.left,h=from.bottom-from.top;
            const double fit=std::min({1.,(cellW-36.)/w,(cellH-36.)/h});
            if(fit<=0)continue;
            OverviewCard card;
            card.from=from;
            card.source=source.window;card.desktop=page;card.page=pageVisual;card.pinned=source.desktop==-2;
            card.minimized=source.minimized;
            const LONG tw=static_cast<LONG>(w*fit),th=static_cast<LONG>(h*fit);
            const LONG x=work.left+margin+(i%columns)*cellW+(cellW-tw)/2;
            const LONG y=work.top+(i/columns)*cellH+(cellH-th+20)/2;
            card.to={x,y,x+tw,y+th};
            const auto name=ShortAppName(source.window);
            Check(device->CreateVisual(&card.slot),"create stable app stacking slot");
            Check(device->CreateVisual(&card.visual),"create overview card");
            Check(card.visual->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR),
                "filter scaled overview preview");
            card.nativeRadius=WindowCornerRadius(source.window,from);
            card.cornerClip=RoundOverviewVisual(card.visual.Get(),static_cast<float>(w),static_cast<float>(h),card.nativeRadius);
            card.lastRadius=std::min(card.nativeRadius,std::min(w,h)*.5f);
            RECT local{work.left,work.top,work.left+w,work.top+h};
            const auto* snapshot=source.minimized?FindRevealSnapshot(source.window):nullptr;
            if(snapshot&&(snapshot->width<w*.75||snapshot->height<h*.75))snapshot=nullptr;
            bool live=false;
            if(snapshot){
                ComPtr<IDCompositionVisual2> image;
                ComPtr<IDCompositionScaleTransform> stretch;
                Check(device->CreateVisual(&image),"create retained app preview");
                Check(image->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR),
                    "filter retained overview preview");
                Check(device->CreateScaleTransform(&stretch),"scale retained app preview");
                Check(stretch->SetScaleX(static_cast<float>(w)/snapshot->width),"set retained preview width");
                Check(stretch->SetScaleY(static_cast<float>(h)/snapshot->height),"set retained preview height");
                Check(image->SetContent(snapshot->surface.Get()),"show retained app preview");
                Check(image->SetTransform(stretch.Get()),"fit retained app preview");
                Check(card.visual->AddVisual(image.Get(),FALSE,nullptr),"attach retained app preview");
                live=true;
                card.retainedPreview=true;
                card.previewPixels={snapshot->width,snapshot->height};
            }else live=(!revealOnly&&AttachPreparedOverviewPreview(source,page,card.visual.Get()))||
                AddThumbnail(source.window,local,card.visual.Get(),overviewThumbnails,true,source.minimized,&card.previewPixels);
            card.hasPreview=live;card.cachedMinimized=source.minimized&&live;
            if(live&&!snapshot&&!revealOnly){
                const RECT compact=CompactPreviewDestination(local,card.to);
                if(!IsRectEmpty(&compact)){
                    // Build the visible entrance with one registration per card. The
                    // smaller preview can be prepared when the pane has settled.
                    card.compactPending=overviewThumbnails.back().visual;
                }
            }
            if(live&&!revealOnly){
                // A minimized window's current frame is offscreen. Use the frame from capture.
                card.frameInsets=source.frameInsets;
                if(snapshot&&EqualRect(&snapshot->bounds,&from))card.frameInsets=snapshot->frameInsets;
            }
            if(intensiveLogging&&source.minimized)
                std::fprintf(logFile,"OVERVIEW PREVIEW desktop=%d kind=%s bounds=%dx%d source=%ldx%ld\n",
                    page,snapshot?"retained":live?"dwm":"icon",w,h,card.previewPixels.cx,card.previewPixels.cy);
            if(!live){
                if(!IsWindow(source.window))continue;
                if(!minimizedFill)minimizedFill=DockMaterial(48,32);
                if(minimizedFill){
                    ComPtr<IDCompositionVisual2> fill;
                    ComPtr<IDCompositionScaleTransform> fitFill;
                    Check(device->CreateVisual(&fill),"create minimized app background");
                    Check(device->CreateScaleTransform(&fitFill),"create minimized app background scale");
                    Check(fitFill->SetScaleX(w/48.f),"size minimized app background width");
                    Check(fitFill->SetScaleY(h/32.f),"size minimized app background height");
                    Check(fill->SetTransform(fitFill.Get()),"scale minimized app background");
                    Check(fill->SetContent(minimizedFill.Get()),"draw minimized app card");
                    Check(card.visual->AddVisual(fill.Get(),FALSE,nullptr),"attach minimized app background");
                }
                auto icon=reinterpret_cast<HICON>(GetClassLongPtrW(source.window,GCLP_HICON));
                if(!icon)icon=reinterpret_cast<HICON>(GetClassLongPtrW(source.window,GCLP_HICONSM));
                if(!icon)icon=LoadIconW(nullptr,IDI_APPLICATION);
                const int labelWidth=std::clamp(56+static_cast<int>(name.size())*9,98,220);
                if(auto surface=DockLabel(labelWidth,name,42,icon)){
                    ComPtr<IDCompositionVisual2> label;
                    ComPtr<IDCompositionScaleTransform> labelScale;
                    const float scale=static_cast<float>(std::min({1./fit,w*.8/labelWidth,h*.7/42.}));
                    Check(device->CreateVisual(&label),"create minimized app identity");
                    Check(device->CreateScaleTransform(&labelScale),"create minimized identity scale");
                    Check(labelScale->SetScaleX(scale),"scale minimized identity x");
                    Check(labelScale->SetScaleY(scale),"scale minimized identity y");
                    Check(label->SetTransform(labelScale.Get()),"attach minimized identity scale");
                    Check(label->SetContent(surface.Get()),"draw minimized app identity");
                    RoundOverviewVisual(label.Get(),static_cast<float>(labelWidth),42.f,15.f);
                    Check(label->SetOffsetX((w-labelWidth*scale)*.5f),"center minimized identity x");
                    Check(label->SetOffsetY((h-42*scale)*.5f),"center minimized identity y");
                    Check(card.visual->AddVisual(label.Get(),FALSE,nullptr),"attach minimized app identity");
                }
            }
            Check(card.slot->AddVisual(card.visual.Get(),FALSE,nullptr),"attach overview card");
            if(!revealOnly&&tw>40&&live){
                const int labelWidth=std::min<int>(tw,std::clamp(20+static_cast<int>(name.size())*8,49,190));
                if(auto surface=DockLabel(labelWidth,name,22)){
                    card.captionWidth=labelWidth;
                    Check(device->CreateVisual(&card.title),"create app title");
                    Check(card.title->SetContent(surface.Get()),"set app title");
                    Check(device->CreateEffectGroup(&card.titleOpacity),"create app title opacity");
                    Check(card.title->SetEffect(card.titleOpacity.Get()),"attach app title opacity");
                    auto& clip=overviewCaptionClips[labelWidth];
                    if(!clip)clip=RoundOverviewVisual(card.title.Get(),static_cast<float>(labelWidth),22.f,10.f);
                    else Check(card.title->SetClip(clip.Get()),"reuse rounded app caption clip");
                    Check(card.title->SetOffsetX(static_cast<float>(x-work.left)),"align caption with window");
                    Check(card.slot->AddVisual(card.title.Get(),FALSE,nullptr),"attach app title");
                }
            }
            Check(pageVisual->AddVisual(card.slot.Get(),FALSE,nullptr),"attach stable app stacking slot");
            overviewCards.push_back(std::move(card));
        }
    }
    int GridBottom() const {
        return std::max(1,std::min(height*78/100,height*85/100-DockTitleHeight-30));
    }
    bool OverviewCardInScrollArea(const OverviewCard& card,float top,float cardHeight) const {
        return top+cardHeight>0.f&&top-(card.title?CaptionLift:0.f)<GridBottom();
    }
    void SetOverviewCardOpacity(OverviewCard& card,float opacity){
        if(card.viewportAlpha==opacity)return;
        if(!card.viewportOpacity){
            Check(device->CreateEffectGroup(&card.viewportOpacity),"create app scroll edge opacity");
            Check(card.slot->SetEffect(card.viewportOpacity.Get()),"attach app scroll edge opacity");
        }
        Check(card.viewportOpacity->SetOpacity(opacity),"fade app preview");
        card.viewportAlpha=opacity;
    }
    static void SetOverviewCardScale(OverviewCard& card,float x,float y){
        const D2D_MATRIX_3X2_F matrix{x,0.f,0.f,y,0.f,0.f};
        Check(card.visual->SetTransform(matrix),"scale app preview");
    }
    bool PreviewDesktopMatches(HWND hwnd,int index){
        GUID actual{};
        return index>=0&&static_cast<size_t>(index)<desktops.ids.size()&&
            SUCCEEDED(publicManager->GetWindowDesktopId(hwnd,&actual))&&IsEqualGUID(actual,desktops.ids[index]);
    }
    bool WarmDockPreview(){
        if(dockPreviewNext>=dockPreviewWork.size()||!CanRefreshOpenOverview()||
           scrollTickAt[0]||scrollTickAt[1]||Now()-overviewInput<.10)return false;
        const auto started=Now();
        auto item=std::move(dockPreviewWork[dockPreviewNext++]);
        DWORD process=0;
        if(GetWindowThreadProcessId(item.source,&process)==item.thread&&process==item.process&&
           IsWindowVisible(item.source)&&!IsIconic(item.source)&&PreviewDesktopMatches(item.source,item.desktop)&&AddThumbnail(item.source,item.bounds,item.parent.Get(),overviewThumbnails,
               true,false,nullptr,nullptr,nullptr,nullptr,&item.pixels)){
            overviewThumbnails.back().parentOwner=item.parent;
            dockAppHits.push_back({item.source,item.pixels,item.desktop,false,std::numeric_limits<double>::infinity()});
            ++dockPreviewRegistered;
        }
        if(item.lastInTile){
            if(dockPreviewRegistered){
                if(item.snapshotOpacity){
                    Check(item.tileOpacity->SetOpacity(1.f),"prepare complete live desktop tile");
                    auto clear=UiCurve(1.f,0.f,.16);
                    Check(item.snapshotOpacity->SetOpacity(clear.Get()),"fade cached picture into live desktop tile");
                }else{
                    auto fade=UiCurve(0.f,1.f,.16);
                    Check(item.tileOpacity->SetOpacity(fade.Get()),"fade in complete desktop app preview");
                }
                const double clickable=Now()+.10;
                for(size_t i=dockAppHits.size()-dockPreviewRegistered;i<dockAppHits.size();++i)
                    dockAppHits[i].readyAt=clickable;
                Check(device->Commit(),"submit complete desktop tile preview");
            }
            dockPreviewRegistered=0;
        }
        if(intensiveLogging||Now()-started>=.016)
            std::fprintf(logFile,"OVERVIEW DOCK WARM tick=%llu tile_ready=%d left=%zu ms=%.1f\n",
                static_cast<unsigned long long>(GetTickCount64()),item.lastInTile,dockPreviewWork.size()-dockPreviewNext,
                (Now()-started)*1000.);
        if(dockPreviewNext==dockPreviewWork.size()){dockPreviewWork.clear();dockPreviewNext=0;}
        return true;
    }
    unsigned WarmVisibleOverviewPreviews(){
        if(!CanRefreshOpenOverview()||dirty||sourceScan.started||scrollTickAt[0]||scrollTickAt[1]||
           Now()-overviewInput<.10)return 0;
        const double started=Now();
        unsigned attempted=0,prepared=0;
        for(auto& card:overviewCards){
            if(card.desktop!=selected||!card.compactPending||card.scrollCulled)continue;
            const float top=static_cast<float>(card.to.top-work.top-gridScroll[selected]);
            const LONG w=card.from.right-card.from.left,h=card.from.bottom-card.from.top;
            const float fit=static_cast<float>(card.to.right-card.to.left)/w;
            if(!OverviewCardInScrollArea(card,top,h*fit))continue;
            const RECT local{work.left,work.top,work.left+w,work.top+h};
            const auto native=std::move(card.compactPending);
            PrepareCompactPreview(card.source,local,card.to,card.visual.Get(),overviewThumbnails,
                card.resolution,card.minimized,nullptr,native.Get());
            if(card.resolution.compactOpacity){
                SetPreviewResolution(card.resolution,fit,card.from,card.to);
                ++prepared;
            }
            if(++attempted>=2||Now()-started>=.002)break;
        }
        if(prepared)Check(device->Commit(),"submit warmed app previews");
        if(const double ms=(Now()-started)*1000.;ms>=16.)
            std::fprintf(logFile,"OVERVIEW WARM tick=%llu attempted=%u prepared=%u ms=%.1f\n",
                static_cast<unsigned long long>(GetTickCount64()),attempted,prepared,ms);
        return prepared;
    }
    void BuildGlassGlow(){
        constexpr int size=144;
        if(!glassGlowSurface){
            std::vector<DWORD> pixels(size*size);
            for(int y=0;y<size;++y)for(int x=0;x<size;++x){
                const double falloff=std::max(0.,1.-std::hypot(x-size*.5,y-size*.5)/(size*.5));
                const auto a=static_cast<DWORD>(52.*falloff*falloff);
                pixels[y*size+x]=(a<<24)|(a*3/4<<16)|(a*7/8<<8)|a;
            }
            glassGlowSurface=UploadUiSurface(size,size,pixels.data());
        }
        const bool preserve=glassGlowHost&&glowPointer.has_value();
        const double now=Now();
        const double remaining=preserve?std::max(0.,glowFade.seconds-(now-glowFadeAt)):0.;
        const auto opacity=preserve?static_cast<float>(glowFade.Value(now-glowFadeAt)):0.f;
        const auto destination=preserve?static_cast<float>(glowFade.end):0.f;
        KillTimer(window,10);
        glowFrameScheduled=false;
        if(!preserve)glowPointer.reset();
        glowFadeAt=now;
        glassGlowHost.Reset();glassGlow.Reset();glassGlowOpacity.Reset();
        if(!glassGlowSurface)return;
        Check(device->CreateVisual(&glassGlowHost),"create glass highlight host");
        Check(device->CreateVisual(&glassGlow),"create glass highlight");
        Check(device->CreateEffectGroup(&glassGlowOpacity),"create glass highlight opacity");
        if(remaining>.001){
            glowFade={opacity,0,destination,remaining};
            auto fade=UiCurve(opacity,destination,remaining);
            Check(glassGlowOpacity->SetOpacity(fade.Get()),"resume glass highlight fade");
        }else{
            glowFade={destination,0,destination,.13};
            Check(glassGlowOpacity->SetOpacity(destination),"set glass highlight opacity");
        }
        Check(glassGlowHost->SetEffect(glassGlowOpacity.Get()),"attach glass highlight opacity");
        Check(glassGlow->SetContent(glassGlowSurface.Get()),"draw glass highlight");
        Check(glassGlowHost->AddVisual(glassGlow.Get(),FALSE,nullptr),"attach glass highlight");
        Check(overviewScene->AddVisual(glassGlowHost.Get(),FALSE,appCloseButton.Get()),"layer glass highlight beneath close control");
        if(preserve){
            PositionGlassGlow();
            if((destination>0.f||remaining>.001)&&std::hypot(glowGoalX-glowX,glowGoalY-glowY)>=.45&&
               SetTimer(window,10,16,nullptr)){
                glowFrameScheduled=true;glowTime=now;
            }
        }
    }
    void PositionGlassGlow(){
        Check(glassGlow->SetOffsetX(static_cast<float>(glowX-72.)),"position glass highlight x");
        Check(glassGlow->SetOffsetY(static_cast<float>(glowY-72.)),"position glass highlight y");
    }
    void UpdateGlassGlow(std::optional<POINT> pointer={},float strength=1.f){
        if(!glassGlowHost)return;
        glowPointer=pointer;
        if(pointer){glowGoalX=pointer->x;glowGoalY=pointer->y;}
        const float to=pointer?strength:0.f;
        if(glowFade.end!=to){
            const double now=Now();
            const float from=static_cast<float>(glowFade.Value(now-glowFadeAt));
            if(to>0.f&&from<.015f){
                glowX=glowGoalX;glowY=glowGoalY;glowTime=now;
                PositionGlassGlow();
            }
            glowFade={from,0,to,to==0.f?.18:.13};glowFadeAt=now;
            auto fade=UiCurve(from,to,glowFade.seconds);
            Check(glassGlowOpacity->SetOpacity(fade.Get()),"ease pointer highlight intensity");
            Check(device->Commit(),"submit pointer highlight fade");
        }
        // While fading, keep following the pointer into the space between surfaces.
        const bool moving=std::hypot(glowGoalX-glowX,glowGoalY-glowY)>=.45;
        if(moving&&!glowFrameScheduled&&(to>0.f||Now()-glowFadeAt<glowFade.seconds)&&SetTimer(window,10,16,nullptr)){
            glowFrameScheduled=true;glowTime=Now();
        }
    }
    bool glowFrameScheduled=false;
    void TickGlassGlow(){
        const double now=Now();
        if(!glassGlow||(glowFade.end==0.&&now-glowFadeAt>=glowFade.seconds)){
            KillTimer(window,10);glowFrameScheduled=false;return;
        }
        const double blend=1.-std::exp(-std::clamp(now-glowTime,.008,.045)/.060);
        glowTime=now;
        glowX+=(glowGoalX-glowX)*blend;
        glowY+=(glowGoalY-glowY)*blend;
        if(std::hypot(glowGoalX-glowX,glowGoalY-glowY)<.45){
            glowX=glowGoalX;glowY=glowGoalY;
            KillTimer(window,10);glowFrameScheduled=false;
        }
        PositionGlassGlow();
        Check(device->Commit(),"submit eased glass highlight");
    }
    float OverviewGlowStrength(POINT pointer,int desktop,int app){
        if(overviewProgress<.98||OverviewIsClosing())return 0.f;
        if(desktop>=0||app>=0)return 1.f;
        if(InDesktopTileGap(pointer))return .27f;
        if(Now()>=std::max(overviewSlideEnd,appReflowUntil)&&AppCardAt(pointer,18.f)>=0)return .27f;
        return 0.f;
    }
    void RefreshOverviewGlow(){
        if(!glowPointer||!overviewTimeline||pressedApp>=0||pressedDesktop>=0)return;
        const POINT p=*glowPointer;
        const bool appReady=overviewProgress>=.98&&Now()>=std::max(overviewSlideEnd,appReflowUntil);
        UpdateGlassGlow(p,OverviewGlowStrength(p,DesktopTileAt(p),appReady?AppCardAt(p):-1));
    }
    int GridColumns(int count) const {
        const int maxColumns=std::clamp(width/310,2,5);
        return std::clamp(static_cast<int>(std::ceil(std::sqrt(count))),1,maxColumns);
    }
    std::array<double,2> scrollTickAt{};
    void ArmScroll(UINT_PTR timer){
        auto& at=scrollTickAt[timer-5];
        if(at==0.&&SetTimer(window,timer,16,nullptr))at=Now();
    }
    void StopScroll(UINT_PTR timer){
        KillTimer(window,timer);
        scrollTickAt[timer-5]=0.;
    }
    double ScrollElapsed(UINT_PTR timer){
        auto& at=scrollTickAt[timer-5];
        const double now=Now(),elapsed=std::clamp(now-at,0.,.064);
        at=now;
        return elapsed;
    }
    void TickGridScroll(){
        if(!overviewVisible||gridScroll.empty()){StopScroll(6);return;}
        const double elapsed=ScrollElapsed(6);
        if(Now()<appReflowUntil)return;
        double& scroll=gridScroll[selected];
        StepScroll(scroll,gridScrollSpeed,gridScrollGoal,elapsed);
        scroll=std::clamp(scroll,0.,gridScrollMax[selected]);
        RenderOverview(overviewProgress,true,selected);
        RefreshOverviewGlow();
        if(scroll==gridScrollGoal)StopScroll(6);
    }
    static void StepScroll(double& position,double& speed,double target,double elapsed){
        StepSpring(position,speed,target,elapsed,18.,.4,4.);
    }
    static void StepSpring(double& position,double& speed,double target,double elapsed,double omega,double tolerance,double stopSpeed){
        const double damping=.9*omega;
        const double frequency=omega*std::sqrt(1.-.9*.9);
        const double offset=position-target;
        const double wave=(speed+damping*offset)/frequency;
        const double phase=frequency*elapsed;
        const double decay=std::exp(-damping*elapsed);
        const double displacement=offset*std::cos(phase)+wave*std::sin(phase);
        position=target+decay*displacement;
        speed=decay*(frequency*(-offset*std::sin(phase)+wave*std::cos(phase))-damping*displacement);
        if(std::abs(target-position)<tolerance&&std::abs(speed)<stopSpeed){
            position=target;speed=0.;
        }
    }
    static constexpr int DockTitleHeight=30;
    static constexpr int DockLabelInset=8;
    static constexpr int DockLabelY=4;
    static constexpr int DockLabelHeight=DockTitleHeight-8;
    static RECT MinimizedBadgeBounds(int width,int height){
        const int right=std::max(0,width-7);
        const int bottom=std::max(0,height-7);
        return {std::max(0,right-96),std::max(0,bottom-22),right,bottom};
    }

    static RECT DockPreviewPixels(const RECT& bounds,const RECT& area,int tileW,int tileH){
        const double sx=double(tileW)/(area.right-area.left);
        const double sy=double(tileH)/(area.bottom-area.top);
        return {std::lround((bounds.left-area.left)*sx),std::lround((bounds.top-area.top)*sy),
                std::lround((bounds.right-area.left)*sx),std::lround((bounds.bottom-area.top)*sy)};
    }
    void BuildDesktopDock(IDCompositionVisual2* parent,HWND shell,const RECT& wallpaper){
        desktopTiles.clear();
        dockTiles.clear();
        dockEdgeOpacity.clear();
        dockPreviewWork.clear();dockPreviewNext=0;
        if(!companionView)pairedNames.clear();
        dockCaptions.assign(desktops.ids.size(),{});
        dockMinimizedCounts.assign(desktops.ids.size(),0);
        dockPreviewRegistered=0;
        dockAppHits.clear();
        dockTileMotion.assign(desktops.ids.size(),{});
        Check(device->CreateVisual(&desktopDock),"create desktop dock");
        Check(parent->AddVisual(desktopDock.Get(),FALSE,nullptr),"attach desktop dock");
        const int count=static_cast<int>(desktops.ids.size());
        const int slots=count+(count<24?1:0);
        const int gap=12, visibleSlots=std::min(6,slots);
        const int tileW=std::max(1,std::min(width*15/100,(width*9/10-gap*(visibleSlots-1))/visibleSlots));
        const int tileH=std::max(1,tileW*height/width);
        const int start=(width-(visibleSlots*tileW+(visibleSlots-1)*gap))/2;
        dockLeft=start-5;dockRight=width-start+5;
        dockScrollMax=(slots-visibleSlots)*(tileW+gap);
        dockScroll=std::clamp(dockScroll,0.,dockScrollMax);
        if(preserveDockScroll)
            dockScrollGoal=std::clamp(dockScrollGoal,0.,dockScrollMax);
        else{
            dockScrollGoal=dockScroll;
            dockScrollSpeed=0.;
        }
        const int y=height-tileH-20;
        const int panelHeight=tileH+DockTitleHeight+15;
        const float panel[]{.028f,.033f,.064f,.78f};
        const float rim[]{.16f,.19f,.24f,.48f};
        const double outlineBgra[]{.95*.92,.65*.92,.32*.92,.92};
        const int panelWidth=std::min(width-8,visibleSlots*tileW+(visibleSlots-1)*gap+32);
        if(!dockPanelMaterial||dockPanelMaterialSize.cx!=panelWidth||dockPanelMaterialSize.cy!=panelHeight){
            dockPanelMaterial=DockMaterial(panelWidth,panelHeight);
            dockPanelMaterialSize={panelWidth,panelHeight};
        }
        auto panelSurface=dockPanelMaterial;
        if(!panelSurface)panelSurface=SolidSurface(panelWidth,panelHeight,panel,true);
        if(!dockRimSurface||dockRimSize.cx!=panelWidth||dockRimSize.cy!=panelHeight){
            dockRimSurface=SolidSurface(panelWidth+2,panelHeight+2,rim,true);
            dockRimSize={panelWidth,panelHeight};
        }
        ComPtr<IDCompositionVisual2> dockRim;
        Check(device->CreateVisual(&dockRim),"create dock rim");
        Check(dockRim->SetContent(dockRimSurface.Get()),"tint dock rim");
        Check(dockRim->SetOffsetX(static_cast<float>((width-panelWidth)/2-1)),"center dock rim");
        Check(dockRim->SetOffsetY(-1.f),"place dock rim");
        RoundOverviewVisual(dockRim.Get(),static_cast<float>(panelWidth+2),static_cast<float>(panelHeight+2),19.f);
        Check(desktopDock->AddVisual(dockRim.Get(),FALSE,nullptr),"attach dock rim");
        ComPtr<IDCompositionVisual2> dockPanel;
        Check(device->CreateVisual(&dockPanel),"create floating dock panel");
        Check(dockPanel->SetContent(panelSurface.Get()),"set desktop dock background");
        Check(dockPanel->SetOffsetX(static_cast<float>((width-panelWidth)/2)),"center desktop dock");
        RoundOverviewVisual(dockPanel.Get(),static_cast<float>(panelWidth),static_cast<float>(panelHeight),18.f);
        Check(desktopDock->AddVisual(dockPanel.Get(),FALSE,nullptr),"attach floating dock panel");
        ComPtr<IDCompositionVisual2> viewport;
        ComPtr<IDCompositionRectangleClip> clip;
        Check(device->CreateVisual(&viewport),"create dock viewport");
        Check(device->CreateRectangleClip(&clip),"create dock viewport clip");
        Check(clip->SetLeft(static_cast<float>(dockLeft)),"dock clip left");
        Check(clip->SetRight(static_cast<float>(dockRight)),"dock clip right");
        Check(clip->SetTop(-28.f),"dock clip top");
        Check(clip->SetBottom(static_cast<float>(panelHeight)),"dock clip bottom");
        Check(viewport->SetClip(clip.Get()),"clip desktop strip");
        Check(desktopDock->AddVisual(viewport.Get(),FALSE,nullptr),"attach dock viewport");
        dockContent.Reset();
        Check(device->CreateVisual(&dockContent),"create scrollable desktop strip");
        Check(viewport->AddVisual(dockContent.Get(),FALSE,nullptr),"attach scrollable desktop strip");
        Check(device->CreateVisual(&dockHighlight),"create desktop selection");
        const int outlineW=tileW+6,outlineH=tileH+6;
        if(!dockOutlineSurface||dockOutlineSize.cx!=outlineW||dockOutlineSize.cy!=outlineH){
            std::vector<DWORD> outline(outlineW*outlineH);
            for(int y=0;y<outlineH;++y)for(int x=0;x<outlineW;++x){
                const double dx=std::abs(x+.5-outlineW*.5)-(outlineW*.5-10.);
                const double dy=std::abs(y+.5-outlineH*.5)-(outlineH*.5-10.);
                const double distance=std::hypot(std::max(dx,0.),std::max(dy,0.))+std::min(std::max(dx,dy),0.)-10.;
                const double stroke=std::clamp(1.-std::abs(distance+1.1),0.,1.);
                const double halo=.19*std::clamp(1.-std::abs(distance+.7)/3.4,0.,1.);
                const double coverage=std::max(stroke,halo);
                for(int channel=0;channel<4;++channel)
                    outline[y*outlineW+x]|=static_cast<DWORD>(outlineBgra[channel]*coverage*255.)<<(8*channel);
            }
            dockOutlineSurface=UploadUiSurface(outlineW,outlineH,outline.data());
            dockOutlineSize={outlineW,outlineH};
        }
        if(dockOutlineSurface)Check(dockHighlight->SetContent(dockOutlineSurface.Get()),"draw rounded desktop outline");

        Check(dockHighlight->SetOffsetY(static_cast<float>(DockTitleHeight-3)),"desktop selection y");
        const float activeColor[]{.32f,.65f,.95f,.92f};
        if(!dockActiveSurface)dockActiveSurface=SolidSurface(14,3,activeColor,true);
        if(dockActiveSurface){
            ComPtr<IDCompositionVisual2> activeDot;
            Check(device->CreateVisual(&activeDot),"create active desktop dot");
            Check(activeDot->SetContent(dockActiveSurface.Get()),"draw active desktop dot");
            RoundOverviewVisual(activeDot.Get(),14.f,3.f,1.5f);
            Check(activeDot->SetOffsetX((outlineW-14)*.5f),"center active desktop dot");
            Check(activeDot->SetOffsetY(static_cast<float>(tileH+4)),"place active desktop dot");
            Check(dockHighlight->AddVisual(activeDot.Get(),FALSE,nullptr),"move dot with desktop selection");
        }
        for(int i=0;i<count;++i){
            const int x=start+i*(tileW+gap);
            desktopTiles.push_back({x,y,x+tileW,y+tileH});
            ComPtr<IDCompositionVisual2> item;
            Check(device->CreateVisual(&item),"create desktop tile");
            Check(item->SetOffsetX(static_cast<float>(x)),"place desktop tile");
            Check(dockContent->AddVisual(item.Get(),FALSE,nullptr),"attach desktop tile");
            dockTiles.push_back(item);
            ComPtr<IDCompositionVisual2> tileContent;
            Check(device->CreateVisual(&tileContent),"create desktop tile content");
            AddDockEdgeFade(item.Get(),tileContent.Get());
            ComPtr<IDCompositionVisual2> title;
            const auto name=companionView&&i<int(pairedNames.size())?pairedNames[i]:DesktopName(i);
            if(!companionView)pairedNames.push_back(name);
            const int labelWidth=std::max(1,tileW-2*DockLabelInset);
            if(auto surface=DockLabel(labelWidth,name,DockLabelHeight,nullptr,true)){
                Check(device->CreateVisual(&title),"create desktop label");
                Check(title->SetContent(surface.Get()),"set desktop label");
                Check(title->SetOffsetX(static_cast<float>(DockLabelInset)),"align desktop label");
                Check(title->SetOffsetY(static_cast<float>(DockLabelY)),"space label above desktop");
                dockCaptions[i].visual=title;
                dockCaptions[i].tileContent=tileContent;
            }
            ComPtr<IDCompositionVisual2> miniature;
            Check(device->CreateVisual(&miniature),"create desktop preview");
            Check(miniature->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR),
                "filter scaled desktop preview");
            RoundOverviewVisual(miniature.Get(),static_cast<float>(tileW),static_cast<float>(tileH),10.f);
            // Give DWM tile-size destinations and composite the tile at 1:1.
            // A scaled desktop-sized subtree resamples window edges and text as the dock moves.
            if(companionView){
                ComPtr<IDCompositionVisual2> back;
                Check(device->CreateVisual(&back),"upper dock background");
                Check(back->SetContent(edgeBackdrop.Get()),"reuse upper wallpaper");
                D2D_MATRIX_3X2_F m{float(tileW)/width,0,0,float(tileH)/height,0,0};
                Check(back->SetTransform(m),"scale dock wallpaper");
                Check(miniature->AddVisual(back.Get(),FALSE,nullptr),"attach upper wallpaper");
            }else if(shell){
                const RECT pixels=DockPreviewPixels(wallpaper,work,tileW,tileH);
                AddThumbnail(shell,wallpaper,miniature.Get(),overviewThumbnails,false,false,nullptr,nullptr,nullptr,nullptr,&pixels);
            }
            std::array<const Source*,8> miniatureWindows{};
            size_t cloned=0;
            for(const auto& source:overviewSources){
                if(source.desktop!=i||!IsWindow(source.window)||SecondaryOwnsCard(source)||OverviewAuxiliaryWindow(source,i))continue;
                if(source.minimized){
                    const bool returning=fullscreenReturn&&fullscreenReturn->departed&&
                        fullscreenReturn->window==source.window&&fullscreenReturn->process==source.process&&
                        fullscreenReturn->thread==source.thread&&IsEqualGUID(fullscreenReturn->desktop,desktops.ids[i]);
                    if(!returning)++dockMinimizedCounts[i];
                }
                else if(cloned<miniatureWindows.size())miniatureWindows[cloned++]=&source;
            }
            const auto startWork=dockPreviewWork.size();
            IDCompositionVisual* seed=nullptr;
            const auto landing=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& source){
                return dockLandingSource&&source.window==dockLandingSource&&source.desktop==i&&!source.minimized;
            });
            if(landing!=overviewSources.end()){
                const auto pixels=DockPreviewPixels(landing->bounds,work,tileW,tileH);
                if(!IsRectEmpty(&pixels)){
                    // Prepare the dropped window in the same scene transaction that
                    // removes the drag visual. The other thumbnails can warm later.
                    const auto existing=std::find(miniatureWindows.begin(),miniatureWindows.begin()+cloned,&*landing);
                    if(AddThumbnail(landing->window,landing->bounds,miniature.Get(),overviewThumbnails,
                       true,false,nullptr,nullptr,nullptr,nullptr,&pixels)){
                        seed=overviewThumbnails.back().visual.Get();
                        dockLandingPreviewReady=true;
                        dockAppHits.push_back({landing->window,pixels,i,true,0.});
                        if(existing!=miniatureWindows.begin()+cloned){
                            std::move(existing+1,miniatureWindows.begin()+cloned,existing);
                            --cloned;
                        }
                    }
                }
            }
            const bool visible=x+tileW>dockLeft+dockScroll&&x<dockRight+dockScroll;
            if(!seed&&i!=selected&&acceptInputs&&visible&&cloned){
                // Put one real window in each visible tile on the first frame.
                // Later windows belong underneath this frontmost preview.
                const auto* source=miniatureWindows[0];
                const RECT pixels=DockPreviewPixels(source->bounds,work,tileW,tileH);
                if(!IsRectEmpty(&pixels)&&AddThumbnail(source->window,source->bounds,miniature.Get(),
                   overviewThumbnails,true,false,nullptr,nullptr,nullptr,nullptr,&pixels)){
                    seed=overviewThumbnails.back().visual.Get();
                    dockAppHits.push_back({source->window,pixels,i,true,0.});
                    std::move(miniatureWindows.begin()+1,miniatureWindows.begin()+cloned,miniatureWindows.begin());
                    --cloned;
                }
            }
            while(cloned){
                const auto* source=miniatureWindows[--cloned];
                const RECT pixels=DockPreviewPixels(source->bounds,work,tileW,tileH);
                if(IsRectEmpty(&pixels))continue;
                // Keep the selected tile complete for the opening. Build other
                // tiles' app layers gradually with their wallpaper already present.
                if(i!=selected&&acceptInputs){
                    dockPreviewWork.push_back({source->window,source->bounds,pixels,{},source->thread,source->process,false,{},{},i});
                }else if(AddThumbnail(source->window,source->bounds,miniature.Get(),overviewThumbnails,true,false,
                    nullptr,nullptr,nullptr,nullptr,&pixels)){
                    dockAppHits.push_back({source->window,pixels,i,false,0.});
                }
            }
            if(startWork<dockPreviewWork.size()){
                ComPtr<IDCompositionVisual2> apps;
                ComPtr<IDCompositionEffectGroup> opacity;
                Check(device->CreateVisual(&apps),"create desktop app preview group");
                Check(device->CreateEffectGroup(&opacity),"create desktop app preview opacity");
                Check(opacity->SetOpacity(0.f),"stage desktop apps out of sight");
                Check(apps->SetEffect(opacity.Get()),"attach desktop app preview opacity");
                Check(miniature->AddVisual(apps.Get(),FALSE,seed),"attach desktop app preview group");
                for(size_t k=startWork;k<dockPreviewWork.size();++k)dockPreviewWork[k].parent=apps;
                auto& last=dockPreviewWork.back();
                last.lastInTile=true;
                last.tileOpacity=opacity;
                const auto snapshot=std::find_if(switchPreviews.begin(),switchPreviews.end(),[&](const SwitchPreview& item){
                    return IsEqualGUID(item.desktop,desktops.ids[i])&&FreshWholeFrame(item,i,overviewSources,Now())&&
                        item.image.surface&&item.image.width>0&&item.image.height>0&&CompleteCrop(item)&&
                        EqualRect(&item.workArea,&work)&&SwitchPreviewIdentity(item);
                });
                if(!seed&&snapshot!=switchPreviews.end()){
                    ComPtr<IDCompositionVisual2> image;
                    Check(device->CreateVisual(&image),"create cached desktop tile");
                    Check(image->SetContent(snapshot->image.surface.Get()),"draw cached desktop tile");
                    const D2D_MATRIX_3X2_F fit{float(tileW)/snapshot->image.width,0.f,0.f,float(tileH)/snapshot->image.height,0.f,0.f};
                    Check(image->SetTransform(fit),"fit cached desktop tile");
                    Check(image->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR),"filter cached desktop tile");
                    Check(device->CreateEffectGroup(&last.snapshotOpacity),"create cached tile blend");
                    Check(image->SetEffect(last.snapshotOpacity.Get()),"attach cached tile blend");
                    Check(miniature->AddVisual(image.Get(),FALSE,nullptr),"keep cached tile above warming apps");
                }
            }
            if(landing!=overviewSources.end()){
                RECT pixels=DockPreviewPixels(landing->bounds,work,tileW,tileH);
                const RECT inside{0,0,tileW,tileH};
                if(IntersectRect(&pixels,&pixels,&inside)){
                    ComPtr<IDCompositionVisual2> highlight;
                    ComPtr<IDCompositionEffectGroup> opacity;
                    Check(device->CreateVisual(&highlight),"create drop landing tint");
                    Check(device->CreateEffectGroup(&opacity),"create drop landing tint opacity");
                    const int w=pixels.right-pixels.left,h=pixels.bottom-pixels.top;
                    const float color[]{.24f,.43f,.64f,.42f};
                    Check(highlight->SetContent(SolidSurface(w,h,color,true).Get()),"draw placed window tint");
                    RoundOverviewVisual(highlight.Get(),static_cast<float>(w),static_cast<float>(h),4.f);
                    Check(highlight->SetOffsetX(static_cast<float>(pixels.left)),"align drop landing x");
                    Check(highlight->SetOffsetY(static_cast<float>(pixels.top)),"align drop landing y");
                    auto fade=UiCurve(dockLandingPreviewReady?.58f:1.f,0.f,dockLandingPreviewReady?.30:.52);
                    Check(opacity->SetOpacity(fade.Get()),"fade into the destination preview");
                    Check(highlight->SetEffect(opacity.Get()),"attach drop landing tint opacity");
                    Check(miniature->AddVisual(highlight.Get(),FALSE,nullptr),"keep landing visible over the tile");
                }
            }
            if(dockMinimizedCounts[i]){
                const RECT badge=MinimizedBadgeBounds(tileW,tileH);
                if(badge.right-badge.left>=38&&badge.bottom-badge.top==22){
                    const auto label=std::to_wstring(dockMinimizedCounts[i])+L" minimized";
                    if(auto surface=DockLabel(badge.right-badge.left,label,22)){
                        ComPtr<IDCompositionVisual2> indicator;
                        Check(device->CreateVisual(&indicator),"create minimized window indicator");
                        Check(indicator->SetContent(surface.Get()),"display minimized window count");
                        RoundOverviewVisual(indicator.Get(),static_cast<float>(badge.right-badge.left),22.f,9.f);
                        Check(indicator->SetOffsetX(static_cast<float>(badge.left)),"align minimized count x");
                        Check(indicator->SetOffsetY(static_cast<float>(badge.top)),"align minimized count y");
                        Check(miniature->AddVisual(indicator.Get(),FALSE,nullptr),"draw minimized count over desktop preview");
                    }
                }
            }
            ComPtr<IDCompositionVisual2> miniatureHost;
            Check(device->CreateVisual(&miniatureHost),"create desktop preview host");
            Check(miniatureHost->SetOffsetY(static_cast<float>(DockTitleHeight)),"place desktop preview y");
            Check(miniatureHost->AddVisual(miniature.Get(),FALSE,nullptr),"attach desktop preview at tile size");
            Check(tileContent->AddVisual(miniatureHost.Get(),FALSE,nullptr),"attach desktop preview");
            if(title)Check(tileContent->AddVisual(title.Get(),FALSE,nullptr),"keep desktop label above preview");
        }
        const float highlightX=static_cast<float>(desktopTiles[selected].left-3);

        Check(dockHighlight->SetOffsetX(highlightX),"align desktop selection");
        dockDropMarker.Reset();
        dockDropOpacity.Reset();markedDock=-1;dockDropFade={};dockDropFadeStarted=dockDropConfirmAt=0.;
        const float markerColor[]{.45f,.66f,.90f,.62f};
        if(!dockMarkerSurface)dockMarkerSurface=SolidSurface(24,3,markerColor,true);
        Check(device->CreateVisual(&dockDropMarker),"create dock drop marker");
        Check(dockDropMarker->SetContent(dockMarkerSurface.Get()),"draw dock drop marker");
        Check(device->CreateEffectGroup(&dockDropOpacity),"create drop marker opacity");
        Check(dockDropOpacity->SetOpacity(0.f),"hide drop marker");
        Check(dockDropMarker->SetEffect(dockDropOpacity.Get()),"attach drop marker opacity");
        RoundOverviewVisual(dockDropMarker.Get(),24.f,3.f,1.5f);
        Check(dockDropMarker->SetOffsetY(static_cast<float>(tileH+DockTitleHeight+5)),"place dock drop marker");
        Check(dockContent->AddVisual(dockDropMarker.Get(),FALSE,nullptr),"attach dock drop marker");
        ShowDockDrop(-1);
        newDesktopTile={};
        newDesktopVisual.Reset();
        if(slots>count){
            const int x=start+count*(tileW+gap);
            newDesktopTile={x,y-DockTitleHeight,x+tileW,y+tileH};
            ComPtr<IDCompositionVisual2> tile,content,preview;
            Check(device->CreateVisual(&tile),"create new desktop tile");
            newDesktopVisual=tile;
            Check(tile->SetOffsetX(static_cast<float>(x)),"place new desktop tile x");
            Check(dockContent->AddVisual(tile.Get(),FALSE,nullptr),"attach new desktop tile");
            Check(device->CreateVisual(&content),"create new desktop content");
            AddDockEdgeFade(tile.Get(),content.Get());
            const float fill[]{.045f,.067f,.10f,.8f};
            auto surface=SolidSurface(tileW,tileH,fill,true);
            Check(device->CreateVisual(&preview),"create new desktop preview");
            Check(preview->SetContent(surface.Get()),"fill new desktop preview");
            Check(preview->SetOffsetY(static_cast<float>(DockTitleHeight)),"align new desktop preview");
            RoundOverviewVisual(preview.Get(),static_cast<float>(tileW),static_cast<float>(tileH),10.f);
            Check(content->AddVisual(preview.Get(),FALSE,nullptr),"attach new desktop preview");
            const int captionWidth=std::max(1,tileW-2*DockLabelInset);
            if(auto title=DockLabel(captionWidth,L"New desktop",DockTitleHeight-8,nullptr,true)){
                ComPtr<IDCompositionVisual2> caption;
                Check(device->CreateVisual(&caption),"create new desktop label");
                Check(caption->SetContent(title.Get()),"set new desktop label");
                Check(caption->SetOffsetX(static_cast<float>(DockLabelInset)),"align new desktop label");
                Check(caption->SetOffsetY(4.f),"place new desktop label");
                Check(content->AddVisual(caption.Get(),FALSE,nullptr),"attach new desktop label");
            }
            const int glyphWidth=std::min(32,tileW);
            if(auto glyph=DockLabel(glyphWidth,L"+",22,nullptr,true)){
                ComPtr<IDCompositionVisual2> plus;
                Check(device->CreateVisual(&plus),"create new desktop glyph");
                Check(plus->SetContent(glyph.Get()),"draw new desktop glyph");
                Check(plus->SetOffsetX((tileW-glyphWidth)*.5f),"center new desktop glyph");
                Check(plus->SetOffsetY(std::max(0.f,(tileH-22)*.5f)),"place new desktop glyph");
                Check(preview->AddVisual(plus.Get(),FALSE,nullptr),"attach new desktop glyph");
            }
        }
        Check(dockContent->AddVisual(dockHighlight.Get(),FALSE,nullptr),"float desktop outline above previews");
        dockClose.Reset();dockCloseOpacity.Reset();dockHover=-1;
        dockCloseFade={};dockCloseFadeAt=0.;
        if(count>1){
            if(auto label=DockLabel(30,L"×",22)){
                Check(device->CreateVisual(&dockClose),"create close desktop button");
                Check(dockClose->SetContent(label.Get()),"set close desktop button");
                RoundOverviewVisual(dockClose.Get(),30.f,22.f,11.f);
                Check(device->CreateEffectGroup(&dockCloseOpacity),"create desktop close opacity");
                Check(dockCloseOpacity->SetOpacity(0.f),"hide close desktop button");
                Check(dockClose->SetEffect(dockCloseOpacity.Get()),"attach desktop close opacity");
                Check(dockContent->AddVisual(dockClose.Get(),FALSE,nullptr),"attach close desktop button");
            }
        }
        if(dockScrollMax>0.){
            constexpr int feather=16;
            if(dockFeatherHeight!=panelHeight){
                dockFeatherSurfaces={};
                dockFeatherHeight=panelHeight;
            }
            for(bool right:{false,true}){
                auto& surface=dockFeatherSurfaces[right?1:0];
                if(!surface){
                    std::vector<DWORD> pixels(feather*panelHeight);
                    for(int y=0;y<panelHeight;++y)for(int x=0;x<feather;++x){
                        const double t=double(right?x:feather-1-x)/(feather-1);
                        // Taper both ends so the feather joins the glass instead of a solid stripe.
                        const double edge=std::min(1.,(1.-t)*3.);
                        const double a=.62*t*t*(3.-2.*t)*edge*edge*(3.-2.*edge);
                        const unsigned alpha=static_cast<unsigned>(255*a);
                        pixels[y*feather+x]=(alpha<<24)|(static_cast<unsigned>(24*a)<<16)|
                            (static_cast<unsigned>(29*a)<<8)|static_cast<unsigned>(49*a);
                    }
                    surface=UploadUiSurface(feather,panelHeight,pixels.data());
                }
                if(!surface)continue;
                ComPtr<IDCompositionVisual2> veil;
                Check(device->CreateVisual(&veil),"create desktop strip feather");
                Check(veil->SetContent(surface.Get()),"draw desktop strip feather");
                Check(veil->SetOffsetX(static_cast<float>(right?dockRight-feather:dockLeft)),"align desktop strip feather");
                Check(viewport->AddVisual(veil.Get(),FALSE,nullptr),"layer feather over desktop previews and names");
            }
        }
        if(preserveDockScroll)PositionDockForScroll();
        else KeepDesktopInView(false);
        UpdateDockEdgeFade();
    }
    void AddDockEdgeFade(IDCompositionVisual2* parent,IDCompositionVisual2* content){
        ComPtr<IDCompositionEffectGroup> effect;
        Check(device->CreateEffectGroup(&effect),"create desktop scroll edge opacity");
        Check(content->SetEffect(effect.Get()),"attach desktop scroll edge opacity");
        Check(parent->AddVisual(content,FALSE,nullptr),"attach desktop tile content");
        dockEdgeOpacity.push_back(std::move(effect));
    }
    void PositionDockForScroll(){
        if(coordinator&&(pressedApp>=0||pressedDesktop>=0||coordinator->pressedApp>=0)&&coordinator->dockContent){
            auto& main=*coordinator;
            main.dockScroll=main.dockScrollGoal=dockScrollMax>0?dockScroll*main.dockScrollMax/dockScrollMax:0;
            main.dockContent->SetOffsetX(float(-std::round(main.dockScroll)));main.UpdateDockEdgeFade();
        }
        if(upper&&!upperRebuild)MirrorDock();
        // Preserve smooth scroll physics and move the rendered pixels together.
        Check(dockContent->SetOffsetX(static_cast<float>(-std::round(dockScroll))),"position desktop strip");
    }
    void UpdateDockEdgeFade(){
        for(size_t i=0;i<dockEdgeOpacity.size();++i){
            const auto& tile=i<desktopTiles.size()?desktopTiles[i]:newDesktopTile;
            const double visible=std::min(tile.right-dockScroll,static_cast<double>(dockRight))-
                std::max(tile.left-dockScroll,static_cast<double>(dockLeft));
            const double edge=std::clamp(visible/44.,0.,1.);
            Check(dockEdgeOpacity[i]->SetOpacity(static_cast<float>(edge*edge*(3.-2.*edge))),"fade desktop tile near scroll edge");
        }
    }
    double DockHighlightScale() const {
        return -static_cast<double>(desktopTiles[1].left-desktopTiles[0].left)/width;
    }
    void RaiseDockHighlight(){
        if(!dockHighlight)return;
        Check(dockContent->RemoveVisual(dockHighlight.Get()),"lift desktop outline");
        Check(dockContent->AddVisual(dockHighlight.Get(),FALSE,nullptr),"keep desktop outline above previews");
    }
    static NativeCurve DropConfirmRise(){return {.24,0.,.88,.13};}
    static NativeCurve DropConfirmFade(){return {.88,0.,0.,.42};}
    void ShowDockDrop(int index){
        if(index==markedDock||!dockDropMarker)return;
        const double now=Now();
        const double confirmAge=now-dockDropConfirmAt;
        const auto rise=DropConfirmRise();
        const float opacity=static_cast<float>(!dockDropConfirmAt?dockDropFade.Value(now-dockDropFadeStarted):
            confirmAge<rise.seconds?rise.Value(confirmAge):DropConfirmFade().Value(confirmAge-rise.seconds));
        dockDropConfirmAt=0.;
        if(index>=0){
            const auto center=[&](int i){return static_cast<float>((desktopTiles[i].left+desktopTiles[i].right)/2-12);};
            const float destination=center(index);
            if(markedDock>=0||opacity>.02f){
                const float from=static_cast<float>(dockDropMotion.Value(now-dockDropMotionAt));
                dockDropMotion={from,0,destination,.14};dockDropMotionAt=now;
                auto slide=UiCurve(from,destination,.14);
                Check(dockDropMarker->SetOffsetX(slide.Get()),"glide drop marker between tiles");
            }else{
                dockDropMotion={destination,0,destination,.14};dockDropMotionAt=now;
                Check(dockDropMarker->SetOffsetX(destination),"place dock drop marker");
            }
        }
        const float target=index>=0?1.f:0.f;
        if(dockDropFade.end!=target){
            dockDropFade={opacity,0,target,.14};dockDropFadeStarted=now;
            auto fade=UiCurve(opacity,target,.14);
            Check(dockDropOpacity->SetOpacity(fade.Get()),"fade drop marker");
        }
        markedDock=index;
    }
    bool CloseDesktopButtonAt(POINT p,int index) const {
        p=DockPoint(p);
        const auto& tile=desktopTiles[index];
        const RECT close{tile.right-34,tile.top+3,tile.right-4,tile.top+25};
        return dockHover==index&&dockClose&&PtInRect(&close,p);
    }
    void SetDockHover(int index){
        if(!dockClose||dockHover==index)return;
        dockHover=index;
        if(index>=0){
            Check(dockClose->SetOffsetX(static_cast<float>(desktopTiles[index].right-34)),"place close desktop button");
            Check(dockClose->SetOffsetY(static_cast<float>(DockTitleHeight+3)),"place close desktop button y");
        }
        const double now=Now();
        const float from=static_cast<float>(dockCloseFade.Value(now-dockCloseFadeAt));
        const float to=index>=0?1.f:0.f;
        dockCloseFade={from,0,to,.12};dockCloseFadeAt=now;
        auto fade=UiCurve(from,to,.12);
        Check(dockCloseOpacity->SetOpacity(fade.Get()),"fade desktop close button");
        Check(device->Commit(),"update desktop hover");
    }
    void KeepDesktopInView(bool animated){
        if(desktopTiles.empty())return;
        const auto& tile=desktopTiles[selected];
        if(tile.left-dockScrollGoal<dockLeft+5)dockScrollGoal=tile.left-dockLeft-5;
        if(tile.right-dockScrollGoal>dockRight-5)dockScrollGoal=tile.right-dockRight+5;
        dockScrollGoal=std::clamp(dockScrollGoal,0.,dockScrollMax);
        if(animated)ArmScroll(5);
        else{
            dockScroll=dockScrollGoal;
            PositionDockForScroll();
        }
    }
    POINT DockPoint(POINT p) const {
        p.x+=static_cast<LONG>(std::lround(dockScroll));
        return p;
    }
    void TickDockScroll(){
        if(!overviewVisible||!dockContent||desktopDragging){StopScroll(5);return;}
        StepScroll(dockScroll,dockScrollSpeed,dockScrollGoal,ScrollElapsed(5));
        dockScroll=std::clamp(dockScroll,0.,dockScrollMax);
        if(dockScroll==dockScrollGoal)StopScroll(5);
        if(pendingNewTile>=0&&desktopTiles[pendingNewTile].left-dockScroll<dockRight-24)
            StartNewTileEntrance();
        PositionDockForScroll();
        UpdateDockEdgeFade();
        Check(device->Commit(),"show desktop scroll");
        RefreshOverviewGlow();
    }
    void StartNewTileEntrance(){
        if(pendingNewTile<0)return;
        const int index=pendingNewTile;
        pendingNewTile=-1;
        AnimateTileVisibility(dockTiles[index].Get(),desktopTiles[index],true);
        std::fprintf(logFile,"OVERVIEW TILE ENTER index=%d visible=1\n",index);std::fflush(logFile);
    }
    static constexpr double TileVisibilitySeconds=.28;
    void AnimateTileVisibility(IDCompositionVisual2* tile,const RECT& bounds,bool entering){
        const double duration=TileVisibilitySeconds;
        auto opacity=UiCurve(entering?0.f:1.f,entering?1.f:0.f,duration);
        auto vertical=UiCurve(entering?24.f:0.f,entering?0.f:20.f,duration);
        auto scale=UiCurve(entering?.82f:1.f,entering?1.f:.84f,duration);
        ComPtr<IDCompositionEffectGroup> effect;
        Check(device->CreateEffectGroup(&effect),"create tile opacity");
        Check(effect->SetOpacity(opacity.Get()),"animate tile opacity");
        Check(tile->SetEffect(effect.Get()),"attach tile opacity");
        ComPtr<IDCompositionScaleTransform> transform;
        Check(device->CreateScaleTransform(&transform),"create tile scale");
        Check(transform->SetCenterX((bounds.right-bounds.left)*.5f),"center tile scale x");
        Check(transform->SetCenterY(DockTitleHeight+(bounds.bottom-bounds.top)*.5f),"center tile scale y");
        Check(transform->SetScaleX(scale.Get()),"animate tile width");
        Check(transform->SetScaleY(scale.Get()),"animate tile height");
        Check(tile->SetTransform(transform.Get()),"attach tile scale");
        Check(tile->SetOffsetY(vertical.Get()),"animate tile lift");
        dockSlideUntil=std::max(dockSlideUntil,Now()+duration);
    }
    void ReleaseRetiringDockTile(){
        KillTimer(window,7);
        if(retiringDockTile&&dockContent)
            Check(dockContent->RemoveVisual(retiringDockTile.Get()),"detach closed desktop tile");
        retiringDockTile.Reset();
        retiringDockThumbnails.clear();
    }
    void AddOverviewDesktop(){
        if(desktops.ids.size()>=24||OverviewIsClosing()||NativeSwitchPending())return;
        DesktopAdapter::Desktop added;
        const HRESULT result=desktops.manager->CreateDesktopW(&added);
        std::fprintf(logFile,"OVERVIEW NEW DESKTOP hr=%08lx\n",static_cast<unsigned long>(result));
        std::fflush(logFile);
        if(FAILED(result))return;
        const auto oldIds=desktops.ids;
        const auto oldTiles=desktopTiles;
        const auto oldNewTile=newDesktopTile;
        const double oldScroll=dockScroll;
        desktops.Refresh();
        selected=desktops.Current();
        RemapOverviewSources(oldIds);
        dirty=true;sceneLayoutStale=true;
        preserveDockScroll=true;
        BuildOverview(true);
        preserveDockScroll=false;
        GUID addedId{};
        Check(added->GetId(&addedId),"identify new desktop tile");
        for(int i=0;i<static_cast<int>(desktops.ids.size());++i){
            if(IsEqualGUID(desktops.ids[i],addedId)){
                pendingNewTile=i;
                dockScrollGoal=std::clamp(std::max(dockScroll,static_cast<double>(desktopTiles[i].right-dockRight+5)),0.,dockScrollMax);
                if(dockScrollGoal!=dockScroll){
                    ComPtr<IDCompositionEffectGroup> hidden;
                    Check(device->CreateEffectGroup(&hidden),"prepare incoming desktop tile");
                    Check(hidden->SetOpacity(0.f),"hide new tile until it is in view");
                    Check(dockTiles[i]->SetEffect(hidden.Get()),"wait for desktop scroll");
                    ArmScroll(5);
                }else StartNewTileEntrance();
                continue;
            }
            const auto previous=std::find_if(oldIds.begin(),oldIds.end(),[&](const GUID& id){return IsEqualGUID(id,desktops.ids[i]);});
            if(previous!=oldIds.end()){
                const auto oldIndex=static_cast<size_t>(previous-oldIds.begin());
                SlideDockTile(i,static_cast<float>(oldTiles[oldIndex].left+dockScroll-oldScroll));
            }
        }
        SlideNewDesktopControl(oldNewTile,oldScroll);
        Check(device->Commit(),"show new desktop entrance");
    }
    void RemoveOverviewDesktop(int index){
        const int count=static_cast<int>(desktops.ids.size());
        if(count<=1||index<0||index>=count||OverviewIsClosing()||NativeSwitchPending())return;
        const int neighbor=index==0?1:index-1;
        const auto oldIds=desktops.ids;
        const auto oldTiles=desktopTiles;
        const auto oldNewTile=newDesktopTile;
        const double oldScroll=dockScroll;
        const HRESULT result=desktops.manager->RemoveDesktop(
            desktops.desktops[index].Get(),desktops.desktops[neighbor].Get());
        std::fprintf(logFile,"OVERVIEW REMOVE index=%d hr=%08lx\n",index,static_cast<unsigned long>(result));std::fflush(logFile);
        if(SUCCEEDED(result)){
            auto retired=dockTiles[index];
            Check(dockContent->RemoveVisual(retired.Get()),"lift closed desktop tile");
            auto retiredThumbnails=std::move(overviewThumbnails);
            desktops.Refresh();
            selected=desktops.Current();
            if(selected<0)throw std::runtime_error("unknown desktop after close");
            overviewSources=EnumerateSources();
            dirty=true;sceneLayoutStale=true;
            preserveDockScroll=true;
            BuildOverview(true);
            preserveDockScroll=false;
            const double newScroll=dockScroll;
            retiringDockTile=retired;
            retiringDockThumbnails=std::move(retiredThumbnails);
            Check(retiringDockTile->SetOffsetX(static_cast<float>(oldTiles[index].left+newScroll-oldScroll)),"place closing desktop tile");
            Check(dockContent->AddVisual(retiringDockTile.Get(),FALSE,nullptr),"show closing desktop tile above dock");
            RaiseDockHighlight();
            AnimateTileVisibility(retiringDockTile.Get(),oldTiles[index],false);
            SetTimer(window,7,static_cast<UINT>(TileVisibilitySeconds*1000)+55,nullptr);
            for(int i=0;i<static_cast<int>(desktopTiles.size());++i){
                const auto previous=std::find_if(oldIds.begin(),oldIds.end(),
                    [&](const GUID& id){return IsEqualGUID(id,desktops.ids[i]);});
                if(previous==oldIds.end())continue;
                const size_t oldIndex=static_cast<size_t>(previous-oldIds.begin());
                SlideDockTile(i,static_cast<float>(oldTiles[oldIndex].left+newScroll-oldScroll),0,true);
            }
            SlideNewDesktopControl(oldNewTile,oldScroll);
            Check(device->Commit(),"settle dock after desktop close");
            std::fputs("OVERVIEW TILE EXIT submitted\n",logFile);
            std::fprintf(logFile,"OVERVIEW REMOVE DOCK scroll_before=%.1f scroll_after=%.1f\n",oldScroll,newScroll);
            std::fflush(logFile);
        }
    }
    std::wstring DesktopName(int index){
        std::wstring name;
        HSTRING value{};
        if(SUCCEEDED(desktops.desktops[index]->GetName(&value))){
            UINT length=0;
            const wchar_t* raw=WindowsGetStringRawBuffer(value,&length);
            if(length)name.assign(raw,length);
            WindowsDeleteString(value);
        }
        return name.empty()?L"Desktop "+std::to_wstring(index+1):name;
    }
    HRESULT SetDesktopName(int index,const std::wstring& name){
        HSTRING text{};
        HRESULT result=WindowsCreateString(name.data(),static_cast<UINT32>(name.size()),&text);
        if(SUCCEEDED(result)){
            result=desktops.manager->SetDesktopName(desktops.desktops[index].Get(),text);
            WindowsDeleteString(text);
        }
        return result;
    }
    inline static constexpr wchar_t RenameController[]=L"Flow.RenameController";
    inline static WNDPROC systemRenameEditProc{};
    static HWND RenameControllerWindow(HWND host){
        return reinterpret_cast<HWND>(GetPropW(host,RenameController));
    }
    static LRESULT CALLBACK RenameEditProc(HWND edit,UINT message,WPARAM w,LPARAM l){
        if(message==WM_KEYDOWN&&(w==VK_RETURN||w==VK_ESCAPE||w==VK_F2)){
            if(w==VK_F2&&(l&(1LL<<30)))return 0;
            const HWND host=GetParent(edit);
            if(HWND owner=RenameControllerWindow(host))PostMessageW(owner,WM_APP+119,reinterpret_cast<WPARAM>(host),w==VK_RETURN);
            return 0;
        }
        if(message==WM_CHAR&&(w==L'\r'||w==L'\x1b'))return 0;
        return CallWindowProcW(systemRenameEditProc,edit,message,w,l);
    }
    static constexpr double RenameSeconds=.23;
    static RenamePose DesktopRenamePose(int width,double elapsed,RenamePose start){
        const double t=std::clamp(elapsed/RenameSeconds,0.,1.);
        const double open=1.-std::pow(1.-t,3.);
        const double y=start.y*std::pow(1.-t,2.)-2.4*std::sin(t*3.141592653589793)*open;
        return {static_cast<int>(std::lround(std::lerp(start.width,width,open))),
            static_cast<int>(std::lround(std::lerp(start.height,RenameHeight,open))),
            static_cast<int>(std::lround(y)),
            static_cast<BYTE>(std::lround(std::lerp(start.alpha,255.,std::min(1.,open*1.16))))};
    }
    static void ClipRenameInput(HWND host,const RenamePose& pose){
        const int top=(pose.height-20)/2;
        // The HWND only draws the native edit control. DirectComposition draws
        // the rounded outline, so no pixel-stepped window region forms its edge.
        HRGN region=CreateRectRgn(RenameTextInset,top,pose.width-9,top+20);
        if(region&&!SetWindowRgn(host,region,TRUE))DeleteObject(region);
    }
    ComPtr<IDCompositionSurface> DrawRenamePill(int width){
        if(!renameGraphicsToken){
            const float fill[]{.098f,.122f,.184f,1.f};
            return SolidSurface(width,RenameHeight,fill,true);
        }
        using namespace Gdiplus;
        Bitmap bitmap(width,RenameHeight,PixelFormat32bppPARGB);
        if(bitmap.GetLastStatus()!=Ok)return {};
        {
            Graphics graphics(&bitmap);
            graphics.Clear(Color(0,0,0,0));
            graphics.SetSmoothingMode(SmoothingModeAntiAlias);
            const float right=width-.8f,bottom=RenameHeight-.8f;
            constexpr float diameter=20.f;
            GraphicsPath outline;
            outline.AddArc(.8f,.8f,diameter,diameter,180.f,90.f);
            outline.AddArc(right-diameter,.8f,diameter,diameter,270.f,90.f);
            outline.AddArc(right-diameter,bottom-diameter,diameter,diameter,0.f,90.f);
            outline.AddArc(.8f,bottom-diameter,diameter,diameter,90.f,90.f);
            outline.CloseFigure();
            SolidBrush fill(Color(255,GetRValue(RenameFill),GetGValue(RenameFill),GetBValue(RenameFill)));
            graphics.FillPath(&fill,&outline);
            graphics.SetClip(&outline);
            LinearGradientBrush sheen(PointF(0.f,0.f),PointF(0.f,7.f),
                Color(43,164,188,250),Color(0,164,188,250));
            graphics.FillRectangle(&sheen,0.f,0.f,right,7.f);
            Pen edge(Color(168,105,132,186),1.25f);
            graphics.DrawPath(&edge,&outline);
            Pen pencil(Color(255,157,198,255),1.35f);
            pencil.SetLineJoin(LineJoinRound);
            const float y=RenameHeight*.5f;
            const PointF points[]{PointF(11.f,y+4.f),PointF(12.f,y+.5f),PointF(18.5f,y-6.f),
                PointF(21.f,y-3.5f),PointF(14.5f,y+3.f),PointF(11.f,y+4.f)};
            graphics.DrawLines(&pencil,points,ARRAYSIZE(points));
        }
        BitmapData data{};
        const Rect rect(0,0,width,RenameHeight);
        if(bitmap.LockBits(&rect,ImageLockModeRead,PixelFormat32bppPARGB,&data)!=Ok)return {};
        std::vector<DWORD> pixels(static_cast<size_t>(width)*RenameHeight);
        for(int y=0;y<RenameHeight;++y)
            std::memcpy(pixels.data()+y*width,static_cast<BYTE*>(data.Scan0)+y*data.Stride,width*sizeof(DWORD));
        bitmap.UnlockBits(&data);
        return UploadUiSurface(width,RenameHeight,pixels.data());
    }
    void PaintRenameChrome(const RenamePose& pose){
        if(renameTile<0||renameTile>=static_cast<int>(dockCaptions.size()))return;
        auto& caption=dockCaptions[renameTile];
        if(!caption.closingPill)return;
        Check(caption.pillScale->SetScaleX(pose.width/float(renameBounds.right-renameBounds.left)),"grow rename pill width");
        Check(caption.pillScale->SetScaleY(pose.height/float(RenameHeight)),"grow rename pill height");
        Check(caption.closingPill->SetOffsetY(static_cast<float>(pose.y-7)),"lift rename pill");
        Check(caption.pillOpacity->SetOpacity(pose.alpha/255.f),"blend rename pill");
        Check(device->Commit(),"submit curved rename chrome");
    }
    void TickRenameEditor(){
        if(!renameHost||!renameEdit)return;
        const double elapsed=Now()-renameOpenedAt;
        const auto pose=DesktopRenamePose(renameBounds.right-renameBounds.left,elapsed,renameStart);
        RECT current{};
        GetWindowRect(renameHost,&current);
        if(current.top!=renameBounds.top+pose.y||current.right-current.left!=pose.width||
           current.bottom-current.top!=pose.height){
            SetWindowPos(renameHost,nullptr,renameBounds.left,renameBounds.top+pose.y,pose.width,pose.height,
                SWP_NOACTIVATE|SWP_NOZORDER);
            SetWindowPos(renameEdit,nullptr,RenameTextInset,(pose.height-20)/2,0,0,SWP_NOSIZE|SWP_NOACTIVATE|SWP_NOZORDER);
            ClipRenameInput(renameHost,pose);
            InvalidateRect(renameHost,nullptr,FALSE);
        }
        PaintRenameChrome(pose);
        if(renameChromeSubmitted.QuadPart){
            DCOMPOSITION_FRAME_STATISTICS frame{};
            if(SUCCEEDED(device->GetFrameStatistics(&frame))&&frame.lastFrameTime.QuadPart>=renameChromeSubmitted.QuadPart)
                renameChromeSubmitted={};
            else if(elapsed<.075)return;
            else renameChromeSubmitted={};
        }
        SetLayeredWindowAttributes(renameHost,0,pose.alpha,LWA_ALPHA);
        if(elapsed>=RenameSeconds)KillTimer(renameHost,1);
    }
    void BeginRename(int index){
        if(renameEdit||!overviewVisible||OverviewIsClosing()||overviewProgress<.98||
           index<0||index>=static_cast<int>(desktopTiles.size()))return;
        StopScroll(5);
        dockScrollGoal=dockScroll;dockScrollSpeed=0.;
        const RECT& tile=desktopTiles[index];
        const LONG tileLeft=tile.left-static_cast<LONG>(std::lround(dockScroll));
        const LONG editorLeft=std::max<LONG>(dockLeft+2,tileLeft+3);
        const LONG editorRight=std::min<LONG>(dockRight-2,tileLeft+tile.right-tile.left-3);
        if(editorRight-editorLeft<76)return;
        const auto name=DesktopName(index);
        if(!renameFont)
            renameFont=CreateFontW(-15,0,0,0,FW_MEDIUM,FALSE,FALSE,FALSE,DEFAULT_CHARSET,0,0,
                ANTIALIASED_QUALITY,0,L"Segoe UI");
        SIZE measured{};
        if(HDC dc=GetDC(window)){
            const auto previous=SelectObject(dc,renameFont?renameFont:GetStockObject(DEFAULT_GUI_FONT));
            GetTextExtentPoint32W(dc,name.c_str(),static_cast<int>(name.size()),&measured);
            SelectObject(dc,previous);
            ReleaseDC(window,dc);
        }
        const int editorWidth=std::min<int>(editorRight-editorLeft,std::clamp<int>(measured.cx+67,148,226));
        POINT origin{editorLeft,tile.top-DockTitleHeight-7};
        ClientToScreen(window,&origin);
        renameBounds={origin.x,origin.y,origin.x+editorWidth,origin.y+RenameHeight};
        renameStart={std::min(editorWidth,100),27,5,91};
        if(index<static_cast<int>(dockCaptions.size())){
            const auto& caption=dockCaptions[index];
            const double elapsed=Now()-caption.closingAt;
            if(caption.closingAt&&elapsed<RenameSeconds){
                const double t=std::clamp(elapsed/RenameSeconds,0.,1.);
                const double close=t*t*(3.-2.*t);
                const auto& from=caption.closeFrom;
                renameStart={std::clamp<int>(std::lround(from.width*(1.-.44*close)),48,editorWidth),
                    static_cast<int>(std::lround(from.height*(1.-.32*close))),
                    static_cast<int>(std::lround(std::lerp(from.y,11,close))),
                    static_cast<BYTE>(std::lround(from.alpha*(1.-close)))};
            }
        }
        const auto first=DesktopRenamePose(editorWidth,0.,renameStart);
        if(!renameGraphicsToken){
            Gdiplus::GdiplusStartupInput startup;
            Gdiplus::GdiplusStartup(&renameGraphicsToken,&startup,nullptr);
        }
        WNDCLASSW cls{};
        cls.hInstance=GetModuleHandleW(nullptr);cls.lpfnWndProc=RenameHostProc;
        cls.lpszClassName=L"DesktopMotion.RenamePill";
        RegisterClassW(&cls);
        renameHost=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_TOPMOST|WS_EX_LAYERED,cls.lpszClassName,L"Rename desktop",
            WS_POPUP|WS_CLIPCHILDREN,origin.x,origin.y+first.y,first.width,first.height,nullptr,nullptr,cls.hInstance,nullptr);
        if(!renameHost)return;
        // An owned popup can follow its owner's shell desktop, even while the
        // compositor draws that owner on another desktop. Bind the editor to
        // the current desktop independently of the thumbnail being renamed.
        const int activeDesktop=desktops.Current();
        GUID editorDesktop{};
        if(activeDesktop<0||!SetPropW(renameHost,RenameController,window)||
           (SUCCEEDED(publicManager->GetWindowDesktopId(renameHost,&editorDesktop))&&
            !IsEqualGUID(editorDesktop,GUID_NULL)&&!IsEqualGUID(editorDesktop,desktops.ids[activeDesktop])&&
            FAILED(publicManager->MoveWindowToDesktop(renameHost,desktops.ids[activeDesktop])))){
            DestroyWindow(renameHost);renameHost=nullptr;
            return;
        }
        ClipRenameInput(renameHost,first);
        renameEdit=CreateWindowExW(0,L"EDIT",name.c_str(),
            WS_CHILD|WS_VISIBLE|ES_AUTOHSCROLL,RenameTextInset,(first.height-20)/2,editorWidth-RenameTextInset-9,20,
            renameHost,nullptr,cls.hInstance,nullptr);
        if(!renameEdit){DestroyWindow(renameHost);renameHost=nullptr;return;}
        renameDesktopId=desktops.ids[index];
        const auto previous=reinterpret_cast<WNDPROC>(SetWindowLongPtrW(renameEdit,GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(RenameEditProc)));
        if(previous)systemRenameEditProc=previous;
        if(index<static_cast<int>(dockCaptions.size())&&dockCaptions[index].visual){
            auto& caption=dockCaptions[index];
            if(caption.closingPill)
                Check(caption.tileContent->RemoveVisual(caption.closingPill.Get()),"retarget earlier rename motion");
            caption.closingPill.Reset();caption.pillScale.Reset();caption.pillOpacity.Reset();
            if(auto material=DrawRenamePill(editorWidth)){
                Check(device->CreateVisual(&caption.closingPill),"create alpha-edged rename pill");
                Check(device->CreateScaleTransform(&caption.pillScale),"create rename pill transform");
                Check(device->CreateEffectGroup(&caption.pillOpacity),"create rename pill opacity");
                Check(caption.closingPill->SetContent(material.Get()),"draw antialiased rename pill");
                Check(caption.closingPill->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR),
                    "filter the rename pill through its morph");
                Check(caption.closingPill->SetTransform(caption.pillScale.Get()),"attach rename scale");
                Check(caption.closingPill->SetEffect(caption.pillOpacity.Get()),"attach rename opacity");
                Check(caption.closingPill->SetOffsetX(static_cast<float>(editorLeft-tileLeft)),"align popup glass");
                Check(caption.tileContent->AddVisual(caption.closingPill.Get(),FALSE,
                    caption.labelAttached?caption.visual.Get():nullptr),"place rename glass in desktop tile");
            }
            if(!caption.opacity){
                Check(device->CreateEffectGroup(&caption.opacity),"create desktop caption opacity");
                Check(caption.visual->SetEffect(caption.opacity.Get()),"attach desktop caption opacity");
            }
            Check(caption.opacity->SetOpacity(0.f),"hide caption underneath desktop editor");
            if(caption.labelAttached){
                Check(caption.tileContent->RemoveVisual(caption.visual.Get()),"detach desktop name while editor owns its text");
                caption.labelAttached=false;
            }
            renameTile=index;
            QueryPerformanceCounter(&renameChromeSubmitted);
            PaintRenameChrome(first);
        }
        SendMessageW(renameEdit,WM_SETFONT,reinterpret_cast<WPARAM>(renameFont?renameFont:GetStockObject(DEFAULT_GUI_FONT)),TRUE);
        SendMessageW(renameEdit,EM_SETLIMITTEXT,80,0);
        SendMessageW(renameEdit,EM_SETMARGINS,EC_LEFTMARGIN|EC_RIGHTMARGIN,MAKELPARAM(2,3));
        renameOpenedAt=Now();
        if(SetTimer(renameHost,1,15,nullptr))SetLayeredWindowAttributes(renameHost,0,0,LWA_ALPHA);
        else{
            renameOpenedAt-=.23;
            TickRenameEditor();
        }
        ShowWindow(renameHost,SW_SHOW);SetForegroundWindow(renameHost);
        SetFocus(renameEdit);SendMessageW(renameEdit,EM_SETSEL,0,-1);
        std::fprintf(logFile,"OVERVIEW RENAME EDIT index=%d focused=%d\n",index,GetFocus()==renameEdit);std::fflush(logFile);
    }
    static LRESULT CALLBACK RenameHostProc(HWND h,UINT message,WPARAM w,LPARAM l){
        const HWND controller=RenameControllerWindow(h);
        auto* renderer=controller?reinterpret_cast<Renderer*>(GetWindowLongPtrW(controller,GWLP_USERDATA)):nullptr;
        if(message==WM_TIMER&&w==1){
            if(renderer&&renderer->renameHost==h)renderer->TickRenameEditor();
            else KillTimer(h,1);
            return 0;
        }
        if(message==WM_ACTIVATE&&LOWORD(w)==WA_INACTIVE){
            if(HWND owner=RenameControllerWindow(h))
                PostMessageW(owner,WM_APP+119,reinterpret_cast<WPARAM>(h),reinterpret_cast<HWND>(l)==owner?2:0);
        }
        if(message==WM_CTLCOLOREDIT||message==WM_CTLCOLORSTATIC){
            HDC dc=reinterpret_cast<HDC>(w);
            SetTextColor(dc,RGB(240,245,255));SetBkColor(dc,RenameFill);
            SetDCBrushColor(dc,RenameFill);
            return reinterpret_cast<LRESULT>(GetStockObject(DC_BRUSH));
        }
        if(message==WM_ERASEBKGND)return 1;
        if(message==WM_PAINT){
            PAINTSTRUCT paint{};HDC dc=BeginPaint(h,&paint);
            RECT r{};GetClientRect(h,&r);
            SetDCBrushColor(dc,RenameFill);
            FillRect(dc,&r,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
            EndPaint(h,&paint);return 0;
        }
        if(message==WM_NCDESTROY)RemovePropW(h,RenameController);
        return DefWindowProcW(h,message,w,l);
    }
    void FinishRename(bool save){
        if(!renameEdit)return;
        wchar_t value[81]{};
        GetWindowTextW(renameEdit,value,ARRAYSIZE(value));
        const GUID id=renameDesktopId;
        const auto pose=DesktopRenamePose(renameBounds.right-renameBounds.left,Now()-renameOpenedAt,renameStart);
        HWND host=renameHost;renameEdit=renameHost=nullptr;
        renameTile=-1;
        renameChromeSubmitted={};
        RECT oldEditor{};
        GetWindowRect(host,&oldEditor);
        MapWindowPoints(HWND_DESKTOP,window,reinterpret_cast<POINT*>(&oldEditor),2);
        const bool hadFocus=GetForegroundWindow()==host;
        DestroyWindow(host);
        if(hadFocus&&overviewVisible&&IsWindowVisible(window)){
            BOOL local=FALSE;
            if(FAILED(publicManager->IsWindowOnCurrentVirtualDesktop(window,&local))||local)
                SetForegroundWindow(window);
        }
        const auto desktop=std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& candidate){
            return IsEqualGUID(candidate,id)!=FALSE;
        });
        if(desktop==desktops.ids.end())return;
        const int index=static_cast<int>(desktop-desktops.ids.begin());
        if(save&&value[0]&&DesktopName(index)!=value){
            const HRESULT result=SetDesktopName(index,value);
            std::fprintf(logFile,"OVERVIEW RENAME index=%d hr=%08lx\n",index,static_cast<unsigned long>(result));
            std::fflush(logFile);
        }
        // The tile and its thumbnails remain attached while its label settles.
        if(index>=static_cast<int>(dockCaptions.size())||!dockCaptions[index].visual)return;
        const int width=std::max(1L,desktopTiles[index].right-desktopTiles[index].left-2*DockLabelInset);
        auto surface=DockLabel(width,DesktopName(index),DockLabelHeight,nullptr,true);
        if(!surface)return;
        auto& caption=dockCaptions[index];
        if(!caption.labelAttached){
            Check(caption.tileContent->AddVisual(caption.visual.Get(),FALSE,nullptr),"return name above closing rename glass");
            caption.labelAttached=true;
        }
        Check(caption.visual->SetContent(surface.Get()),"update desktop caption in place");
        if(!caption.opacity){
            Check(device->CreateEffectGroup(&caption.opacity),"create desktop caption opacity");
            Check(caption.visual->SetEffect(caption.opacity.Get()),"attach desktop caption opacity");
        }
        const float tileLeft=static_cast<float>(desktopTiles[index].left-std::lround(dockScroll));
        const float labelTop=static_cast<float>(desktopTiles[index].top-DockTitleHeight);
        const float fromX=std::clamp(oldEditor.left-tileLeft+RenameTextInset,static_cast<float>(DockLabelInset),40.f);
        const float fromY=std::clamp(oldEditor.top-labelTop+6.f,-6.f,static_cast<float>(DockLabelY));
        auto fade=UiCurve(.52f,1.f,.22);
        auto settleX=UiCurve(fromX,static_cast<float>(DockLabelInset),.22);
        auto settleY=UiCurve(fromY,static_cast<float>(DockLabelY),.22);
        Check(caption.opacity->SetOpacity(fade.Get()),"restore desktop caption contrast");
        Check(caption.visual->SetOffsetX(settleX.Get()),"slide caption out of the field");
        Check(caption.visual->SetOffsetY(settleY.Get()),"settle desktop caption into place");
        if(caption.closingPill){
            caption.closingAt=Now();caption.closeFrom=pose;
            const float x=pose.width/float(renameBounds.right-renameBounds.left);
            const float y=pose.height/float(RenameHeight);
            auto opacity=UiCurve(pose.alpha/255.f,0.f,RenameSeconds);
            auto sx=UiCurve(x,x*.56f,RenameSeconds),sy=UiCurve(y,y*.68f,RenameSeconds);
            auto lift=UiCurve(static_cast<float>(pose.y-7),static_cast<float>(DockLabelY),RenameSeconds);
            Check(caption.pillOpacity->SetOpacity(opacity.Get()),"fade closing rename pill");
            Check(caption.pillScale->SetScaleX(sx.Get()),"contract rename pill width");
            Check(caption.pillScale->SetScaleY(sy.Get()),"contract rename pill height");
            Check(caption.closingPill->SetOffsetY(lift.Get()),"settle closing rename pill");
        }
        Check(device->Commit(),"submit animated desktop caption");
    }
    void SlideNewDesktopControl(const RECT& previous,double oldScroll){
        if(!newDesktopVisual||IsRectEmpty(&previous))return;
        const float start=static_cast<float>(previous.left+dockScroll-oldScroll);
        const float end=static_cast<float>(newDesktopTile.left);
        if(std::abs(end-start)<.5f)return;
        auto slide=UiCurve(start,end,.28);
        Check(newDesktopVisual->SetOffsetX(slide.Get()),"slide new desktop control with its neighbors");
        dockSlideUntil=std::max(dockSlideUntil,Now()+.28);
    }
    void SlideDockTile(int index,float from,float fromY=0,bool spring=false){
        const float to=static_cast<float>(desktopTiles[index].left);
        if(std::abs(from-to)<.1f&&std::abs(fromY)<.1f)return;
        constexpr double duration=.24;
        const float overshoot=spring?std::clamp((to-from)*.045f,-8.f,8.f):0.f;
        const NativeCurve curve{from,0,to+overshoot,duration};
        dockTileMotion[index]={curve,{fromY,0,0,duration},Now()};
        ComPtr<IDCompositionAnimation> animation;
        Check(device->CreateAnimation(&animation),"create desktop tile animation");
        Check(animation->AddCubic(0,from,0,static_cast<float>(curve.Quadratic()),
            static_cast<float>(curve.Cubic())),"slide desktop tile");
        if(overshoot!=0){
            const NativeCurve tail{to+overshoot,0,to,.10};
            Check(animation->AddCubic(duration,to+overshoot,0,static_cast<float>(tail.Quadratic()),
                static_cast<float>(tail.Cubic())),"spring desktop tile into place");
        }
        Check(animation->End(duration+(overshoot!=0?.10:0.),to),"finish desktop tile animation");
        Check(dockTiles[index]->SetOffsetX(animation.Get()),"animate desktop tile placement");
        if(fromY!=0){
            ComPtr<IDCompositionAnimation> vertical;
            const NativeCurve settle{fromY,0,0,duration};
            Check(device->CreateAnimation(&vertical),"create tile vertical animation");
            Check(vertical->AddCubic(0,fromY,0,static_cast<float>(settle.Quadratic()),
                static_cast<float>(settle.Cubic())),"settle desktop tile y");
            Check(vertical->End(duration,0),"finish tile vertical animation");
            Check(dockTiles[index]->SetOffsetY(vertical.Get()),"animate desktop tile y");
        }
        dockSlideUntil=std::max(dockSlideUntil,Now()+duration+(overshoot!=0?.10:0.));
    }
    void HighlightCard(int index){
        if(!selectionFrame||index<0||index>=static_cast<int>(overviewCards.size()))return;
        selectionTo=overviewCards[index].to;
        const LONG top=selectionTo.top-work.top,bottom=selectionTo.bottom-work.top;
        double& scroll=gridScroll[selected];
        const double desired=top-scroll<16?top-16.:bottom-scroll>GridBottom()-10?bottom-GridBottom()+10.:scroll;
        const double next=std::clamp(desired,0.,gridScrollMax[selected]);
        if(next!=scroll){
            scroll=gridScrollGoal=next;
            RenderOverview(overviewProgress);
            selectedCard=-1;
        }
        OffsetRect(&selectionTo,0,-static_cast<LONG>(std::lround(scroll)));
        const bool continuing=selectedCard>=0;
        if(!continuing)selectionMorph=morphAnimations;
        if(!continuing){
            selectionFrom=selectionTo;
            InflateRect(&selectionFrom,-3,-3);
        }else selectionFrom=selectionCurrent;
        selectedCard=index;
        selectionStart=Now();
        if(selectionMorph){
            const LONG start[]={selectionFrom.left,selectionFrom.top,selectionFrom.right,selectionFrom.bottom};
            const LONG end[]={selectionTo.left,selectionTo.top,selectionTo.right,selectionTo.bottom};
            for(size_t i=0;i<selectionTracks.size();++i){
                auto& track=selectionTracks[i];
                if(!continuing||!track)track.emplace(selectionStart,start[i]);
                Check(track->Retarget(selectionStart,selectionStart+.016,end[i],.17)?S_OK:E_FAIL,
                    "retarget overview selection");
            }
        }
        SetTimer(window,3,16,nullptr);
        TickSelection();
    }
    void CycleCard(bool backwards){
        if(overviewProgress<.98||Now()<std::max(overviewSlideEnd,appReflowUntil))return;
        std::vector<int> choices;
        for(int i=0;i<static_cast<int>(overviewCards.size());++i)
            if(overviewCards[i].desktop==selected&&overviewCards[i].source!=closingApp)choices.push_back(i);
        if(choices.empty())return;
        const auto current=std::find(choices.begin(),choices.end(),selectedCard);
        const auto count=static_cast<int>(choices.size());
        const int next=current==choices.end()?(backwards?count-1:0):
            (static_cast<int>(current-choices.begin())+(backwards?count-1:1))%count;
        HighlightCard(choices[next]);
    }
    void TickSelection(){
        if(!selectionFrame||selectedCard<0){KillTimer(window,3);return;}
        const double now=Now();
        const double p=std::clamp((now-selectionStart)/(selectionMorph?.186:.16),0.,1.);
        const double eased=1.-std::pow(1.-p,3);
        auto mix=[&](LONG a,LONG b){return static_cast<LONG>(std::lround(a+(b-a)*eased));};
        selectionCurrent={mix(selectionFrom.left,selectionTo.left),mix(selectionFrom.top,selectionTo.top),
            mix(selectionFrom.right,selectionTo.right),mix(selectionFrom.bottom,selectionTo.bottom)};
        if(selectionMorph){
            const auto edge=[&](size_t i){return static_cast<LONG>(std::lround(selectionTracks[i]->At(now).x));};
            selectionCurrent={edge(0),edge(1),edge(2),edge(3)};
        }
        const auto& box=selectionCurrent;
        Check(selectionFrame->SetOffsetX(static_cast<float>(box.left-work.left-3)),"selection x");
        Check(selectionFrame->SetOffsetY(static_cast<float>(box.top-work.top-3)),"selection y");
        const float width=static_cast<float>(box.right-box.left+6);
        const float height=static_cast<float>(box.bottom-box.top+6);
        const LONG radius=std::min<LONG>(SelectionRadius,static_cast<LONG>(std::min(width,height)*.5f));
        const LONG w=static_cast<LONG>(width),h=static_cast<LONG>(height);
        const RECT edges[]={{radius,0,w-radius,2},{radius,h-2,w-radius,h},
            {0,radius,2,h-radius},{w-2,radius,w,h-radius}};
        for(size_t i=0;i<selectionEdges.size();++i){
            Check(selectionEdges[i]->SetOffsetX(static_cast<float>(edges[i].left)),"position selection edge x");
            Check(selectionEdges[i]->SetOffsetY(static_cast<float>(edges[i].top)),"position selection edge y");
            Check(selectionScales[i]->SetScaleX((edges[i].right-edges[i].left)/4.f),"selection edge width");
            Check(selectionScales[i]->SetScaleY((edges[i].bottom-edges[i].top)/4.f),"selection edge height");
            Check(selectionCorners[i]->SetOffsetX(i&1?width-radius:0.f),"selection corner x");
            Check(selectionCorners[i]->SetOffsetY(i&2?height-radius:0.f),"selection corner y");
            const float scale=radius/static_cast<float>(SelectionRadius);
            Check(cornerScales[i]->SetScaleX(scale),"selection corner width");
            Check(cornerScales[i]->SetScaleY(scale),"selection corner height");
        }
        Check(device->Commit(),"animate window selection");
        if(p==1.)KillTimer(window,3);
    }
    void NavigateCards(WPARAM key){
        if(overviewCards.empty()||overviewProgress<.98||Now()<std::max(overviewSlideEnd,appReflowUntil))return;
        int first=-1,last=-1,count=0;
        for(int i=0;i<static_cast<int>(overviewCards.size());++i)
            if(overviewCards[i].desktop==selected){if(last<0)last=i;first=i;++count;}
        if(first<0)return;
        if(selectedCard<0){HighlightCard(first);return;}
        const int columns=GridColumns(count);
        const int step=key==VK_LEFT?1:key==VK_RIGHT?-1:key==VK_UP?columns:-columns;
        HighlightCard(std::clamp(selectedCard+step,last,first));
    }
    void RememberOverviewOpen(HWND source,int desktop){
        overviewOpenTarget={source,0,0,desktops.ids[desktop]};
        overviewOpenTarget.thread=GetWindowThreadProcessId(source,&overviewOpenTarget.process);
    }
    bool MatchesOverviewOpen(HWND source,int desktop) const {
        if(!source||overviewOpenTarget.window!=source||!overviewOpenTarget.thread||
           desktop<0||desktop>=static_cast<int>(desktops.ids.size())||
           !IsEqualGUID(overviewOpenTarget.desktop,desktops.ids[desktop]))return false;
        DWORD process=0;
        return GetWindowThreadProcessId(source,&process)==overviewOpenTarget.thread&&
            process==overviewOpenTarget.process;
    }
    void SyncOverviewStacking(){
        // Keep the grid positions stable and match the real desktop when
        // cards overlap at the beginning and end of the vertical motion.
        std::vector<const OverviewCard*> page;
        for(const auto& card:overviewCards)
            if(card.desktop==selected&&card.page&&card.slot&&card.source!=closingApp)
                page.push_back(&card);
        if(page.size()<2)return;
        std::unordered_map<HWND,size_t> order;
        order.reserve(page.size());
        for(const auto* card:page)order.try_emplace(card->source,0);
        struct Scan { std::unordered_map<HWND,size_t>& order; size_t seen=0; } scan{order};
        EnumWindows([](HWND hwnd,LPARAM context)->BOOL{
            auto& scan=*reinterpret_cast<Scan*>(context);
            if(const auto found=scan.order.find(hwnd);found!=scan.order.end())found->second=++scan.seen;
            return scan.seen<scan.order.size();
        },reinterpret_cast<LPARAM>(&scan));
        std::stable_sort(page.begin(),page.end(),[&](const OverviewCard* a,const OverviewCard* b){
            return order.at(a->source)>order.at(b->source);
        });
        for(const auto* card:page){
            if(card->source==openingWindow)continue;
            Check(card->page->RemoveVisual(card->slot.Get()),"detach overview card for stack sync");
            Check(card->page->AddVisual(card->slot.Get(),FALSE,nullptr),"sync overview card to Windows stack");
        }
        if(openingWindow){
            // Insert the chosen card last, so selection wins over the normal stack.
            const auto chosen=std::find_if(page.begin(),page.end(),[&](const auto* card){return card->source==openingWindow;});
            if(chosen!=page.end()){
                Check((*chosen)->page->RemoveVisual((*chosen)->slot.Get()),"detach chosen overview card");
                Check((*chosen)->page->AddVisual((*chosen)->slot.Get(),FALSE,nullptr),"keep chosen overview card in front");
            }
        }
    }
    static constexpr double OverviewReflowSeconds=.27;
    DragBounds AppReflowPose(const OverviewCard& card,double now) const {
        const double elapsed=now-card.reflowStarted;
        const double x=NativeCurve{card.reflowX,0.,double(card.to.left-work.left),OverviewReflowSeconds}.Value(elapsed);
        const double y=NativeCurve{card.reflowY,0.,card.to.top-work.top-gridScroll[card.desktop],OverviewReflowSeconds}.Value(elapsed);
        const double w=NativeCurve{card.reflowWidth,0.,double(card.to.right-card.to.left),OverviewReflowSeconds}.Value(elapsed);
        return {x,y,w/(card.from.right-card.from.left)};
    }
    void OpenCard(int index){
        if(index>=0&&index<static_cast<int>(overviewCards.size()))
            OpenOverviewApp(overviewCards[index].source,overviewCards[index].desktop);
    }
    void OpenOverviewApp(HWND source,int destination,bool retry=false,bool shellAlreadySwitched=false){
        if(!source||source==closingApp||!IsWindow(source)||destination<0||
           destination>=static_cast<int>(desktops.ids.size()))return;
        if(!retry){
            if(fullscreenReturn&&source!=fullscreenReturn->window&&
               IsEqualGUID(fullscreenReturn->desktop,desktops.ids[destination]))fullscreenReturn.reset();
            restoringWindow=nullptr;
            overviewOpenIntentUntil=Now()+1.35;
        }
        else if(Now()>=overviewOpenIntentUntil){RequestOverviewClose();return;}
        if(overviewOverPendingDesktop||NativeSwitchPending()){
            RememberOverviewOpen(source,destination);
            pendingOpenWindow=source;
            overviewExitAfterSlide=true;
            SetTimer(window,2,12,nullptr);
            return;
        }
        if(destination!=selected){
            BrowseOverview(destination-selected,true,true,shellAlreadySwitched);
            // Keep the clicked app even if the worker rejects an outdated
            // anchor during rapid browsing.
            RememberOverviewOpen(source,destination);
            pendingOpenWindow=source;
            overviewExitAfterSlide=true;
            SetTimer(window,2,12,nullptr);
            return;
        }
        if(Now()<overviewSlideEnd){
            RememberOverviewOpen(source,destination);
            pendingOpenWindow=source;
            overviewExitAfterSlide=true;
            SetTimer(window,2,12,nullptr);
            return;
        }

        BeginOverviewAppClose(source,destination);
    }
    void BeginOverviewAppClose(HWND source,int destination){
        openingWindow=source;
        overviewFullscreen=IsFullscreenWindow(source)?source:nullptr;
        RememberOverviewOpen(source,destination);
        ++overviewOpenId;
        overviewWindowReadyAt=overviewFocusStarted=overviewFocusConfirmedAt=overviewFocusRetryAt=0.;
        const auto match=std::find_if(overviewCards.begin(),overviewCards.end(),[&](const OverviewCard& card){
            return card.source==source&&card.desktop==destination;
        });
        if(match!=overviewCards.end()){
            auto& card=*match;
            if(card.reflowStarted&&Now()<appReflowUntil){
                const auto frame=AppReflowPose(card,Now());
                const LONG left=work.left+std::lround(frame.x),top=work.top+std::lround(frame.y+gridScroll[card.desktop]);
                card.to={left,top,left+std::lround(frame.scale*(card.from.right-card.from.left)),
                    top+std::lround(frame.scale*(card.from.bottom-card.from.top))};
                card.reflowStarted=0.;
            }
            if(card.page){
                Check(card.page->RemoveVisual(card.slot.Get()),"raise chosen window preview");
                Check(card.page->AddVisual(card.slot.Get(),FALSE,nullptr),"show chosen window above neighbors");
                overviewCacheDesktop=-1;
            }
        }
        std::fprintf(logFile,"OVERVIEW APP SELECT desktop=%d minimized=%d\n",selected,IsIconic(source)!=FALSE);
        std::fflush(logFile);
        RequestOverviewClose();
    }
    int AppCardAt(POINT client,float padding=0.f){
        if(appDragging&&pressedApp>=0){
            const auto& card=overviewCards[pressedApp];
            if(client.x>=appDragBounds.x&&client.y>=appDragBounds.y&&
               client.x<appDragBounds.x+(card.from.right-card.from.left)*appDragBounds.scale&&
               client.y<appDragBounds.y+(card.from.bottom-card.from.top)*appDragBounds.scale)return pressedApp;
        }
        const double amount=overviewProgress;
        const double p=amount*amount*(3.-2.*amount);
        if(client.y>height+p*(GridBottom()-height))return -1;
        const double now=Now();
        const double stripX=overviewTimeline->At(now).x;
        for(int i=static_cast<int>(overviewCards.size())-1;i>=0;--i){
            const auto& card=overviewCards[i];
            if(card.minimized&&amount<.12)continue;
            const int slot=card.desktop==compactPage?compactSlot:
                card.desktop==compactSlot?compactPage:card.desktop;
            const double pageX=stripX+slot*width;
            if(client.x<pageX||client.x>=pageX+width)continue;
            const auto& a=card.from;const auto& b=card.to;
            double x=a.left-work.left+p*(b.left-a.left)+pageX;
            double y=a.top-work.top+p*(b.top-a.top-gridScroll[card.desktop]);
            double scale=1.+p*((b.right-b.left)/double(a.right-a.left)-1.);
            if(card.reflowStarted&&now<appReflowUntil&&amount>=.98){
                const auto frame=AppReflowPose(card,now);
                x=pageX+frame.x;y=frame.y;scale=frame.scale;
            }
            if(client.x>=x-padding&&client.x<x+(a.right-a.left)*scale+padding&&
               client.y>=y-padding&&client.y<y+(a.bottom-a.top)*scale+padding)return i;
            if(amount>=.90&&card.captionWidth>0&&client.x>=x-padding&&client.x<x+card.captionWidth+padding&&
               client.y>=y-CaptionLift-padding&&client.y<y-CaptionLift+22.f+padding)return i;
        }
        return -1;
    }
    void ClearOverviewSlideWallpaper(){
        if(!overviewSlideWallpaper)return;
        Check(overviewWallpaperHost->RemoveVisual(overviewSlideWallpaper.Get()),"remove sliding wallpaper layer");
        overviewSlideWallpaper.Reset();
        overviewSlideWallpaperThumbnails.clear();
    }
    void BuildOverviewSlideWallpaper(){
        HWND shell=GetShellWindow();RECT wallpaper{};
        if(!overviewWallpaperHost||!shell||!GetWindowRect(shell,&wallpaper))return;
        Check(device->CreateVisual(&overviewSlideWallpaper),"create moving overview wallpaper");
        for(size_t index=0;index<desktops.ids.size();++index){
            ComPtr<IDCompositionVisual2> page;
            Check(device->CreateVisual(&page),"create moving wallpaper page");
            RoundOverviewVisual(page.Get(),static_cast<float>(width),static_cast<float>(height),0.f);
            Check(page->SetOffsetX(static_cast<float>(index*width)),"position moving wallpaper page");
            AddThumbnail(shell,wallpaper,page.Get(),overviewSlideWallpaperThumbnails);
            Check(overviewSlideWallpaper->AddVisual(page.Get(),FALSE,nullptr),"attach moving wallpaper page");
        }
        Check(overviewWallpaperHost->AddVisual(overviewSlideWallpaper.Get(),FALSE,nullptr),"show moving overview wallpaper");
    }
    static double OverviewPreviewOpacity(double progress,bool minimized,bool opening,bool retained){
        if(!minimized||(opening&&retained))return 1.;
        // Stop showing the mutable preview before the restore can replace its backing image.
        const double opacity=std::clamp(progress*(opening?2.:2.5),0.,1.);
        return opacity*opacity*(3.-2.*opacity);
    }
    void RenderOverview(double progress,bool commit=true,int onlyPage=-1){
        if(onlyPage<0&&!companionView)RenderSecondaryOverview(progress);
        if(desktopReveal!=DesktopReveal::None){RenderDesktopReveal(progress);return;}
        const double p=progress*progress*(3.-2.*progress);
        // During vertical travel animate a visual, not an HWND resize per frame.
        // At rest hand the bottom strip back to the clickable Explorer taskbar.
        if(onlyPage<0&&overviewVisible&&!revealBottom){
            const double trayProgress=std::min(1.,p/.94);
            if(trayProgress>=1.||!overviewFullscreen||!IsWindow(overviewFullscreen)){
                if(fullscreenBottom||!traySlide.empty())ResetFullscreenBottom();
            }else{
                if(!fullscreenBottom)SetBottomCover(FullscreenBottomInset(currentDisplay));
                if(fullscreenBottom&&AttachTray(overviewScene.Get()))
                    Check(traySlide.back().visual->SetOffsetY(static_cast<float>(height+fullscreenBottom*(1.-trayProgress))),"track overview tray");
            }
        }
        const bool scrollOnly=onlyPage>=0&&progress==1.;
        const double now=Now();
        if(overviewSlideWallpaper&&now>=overviewSlideEnd)ClearOverviewSlideWallpaper();
        const double stripX=overviewTimeline?overviewTimeline->At(now).x:-selected*width;
        if(versionBadge&&onlyPage<0)Check(versionBadge->SetOffsetY(static_cast<float>(-22.+30.*p)),"move version badge with overview");
        if(overviewScrim&&onlyPage<0)Check(overviewScrim->SetOpacity(static_cast<float>(p)),"ease overview background tint");
        if(onlyPage<0)for(const auto& label:emptyPageLabels)
            if(label)Check(label->SetOpacity(static_cast<float>(p)),"fade empty desktop label");
        // The dock and the app clip must share the same offscreen endpoint.
        // Using work height here left one taskbar-height of the dock on video.
        if(progress>0.)fullscreenExitAt=0.;
        const double closedEdge=height+(overviewFullscreen?FullscreenBottomInset(currentDisplay):0);
        if(!scrollOnly)for(const auto& clip:overviewPageClips)
            Check(clip->SetBottom(static_cast<float>(closedEdge+p*(GridBottom()-closedEdge))),"set app grid viewport");
        if(!scrollOnly&&desktopDock&&!desktopTiles.empty()){
            const float y=static_cast<float>(closedEdge+2.+p*(desktopTiles.front().top-DockTitleHeight-closedEdge-2.));
            Check(desktopDock->SetOffsetY(y),"animate desktop dock");
        }
        for(auto& card:overviewCards){
            if(onlyPage>=0&&card.desktop!=onlyPage)continue;
            if(progress>0.&&progress<1.&&card.desktop!=selected){
                const int slot=card.desktop==compactPage?compactSlot:
                    card.desktop==compactSlot?compactPage:card.desktop;
                const double left=stripX+slot*width;
                if(left<=-2.*width||left>=2.*width)continue;
            }
            if(appDragging&&pressedApp>=0&& &card==&overviewCards[pressedApp])continue;
            const auto& a=card.from;const auto& b=card.to;
            const float scale=static_cast<float>(1.+p*((b.right-b.left)/double(a.right-a.left)-1.));
            const double positionY=a.top-work.top+p*(b.top-a.top-gridScroll[card.desktop]);
            const bool scrollSettled=card.desktop!=selected||gridScroll[card.desktop]==gridScrollGoal;
            const float y=static_cast<float>(progress==1.&&scrollSettled?std::round(positionY):positionY);
            if(scrollOnly&&card.source!=closingApp&&!OverviewCardInScrollArea(card,y,(a.bottom-a.top)*scale)){
                if(!card.scrollCulled){
                    Check(card.visual->SetOffsetY(y),"move app beyond scroll viewport");
                    if(card.title)Check(card.title->SetOffsetY(y-CaptionLift),"move caption beyond scroll viewport");
                    card.scrollCulled=true;
                }
                continue;
            }
            card.scrollCulled=false;
            if(!scrollOnly){
                const float radius=std::min<double>(std::lerp(card.nativeRadius,12.f,static_cast<float>(p))/scale,
                    std::min(a.right-a.left-p*(card.frameInsets.left+card.frameInsets.right),
                        a.bottom-a.top-p*(card.frameInsets.top+card.frameInsets.bottom))*.5f);
                if(card.cornerClip&&std::abs(card.lastRadius-radius)>.15f){
                    SetCornerRadius(card.cornerClip.Get(),radius);
                    card.lastRadius=radius;
                }
                const auto& inset=card.frameInsets;
                if((inset.left||inset.top||inset.right||inset.bottom)&&card.lastFrameCrop!=static_cast<float>(p)){
                    if(inset.left)Check(card.cornerClip->SetLeft(static_cast<float>(p*inset.left)),"crop overview resize border left");
                    if(inset.top)Check(card.cornerClip->SetTop(static_cast<float>(p*inset.top)),"crop overview resize border top");
                    if(inset.right)Check(card.cornerClip->SetRight(static_cast<float>(a.right-a.left-p*inset.right)),"crop overview resize border right");
                    if(inset.bottom)Check(card.cornerClip->SetBottom(static_cast<float>(a.bottom-a.top-p*inset.bottom)),"crop overview resize border bottom");
                    card.lastFrameCrop=static_cast<float>(p);
                }
                SetOverviewCardScale(card,scale,scale);
                SetPreviewResolution(card.resolution,scale,a,b);
                Check(card.visual->SetOffsetX(static_cast<float>(a.left-work.left+p*(b.left-a.left))),"overview x");
            }
            Check(card.visual->SetOffsetY(y),"overview y");
            if(card.title){
                if(!scrollOnly)Check(card.title->SetOffsetX(static_cast<float>(a.left-work.left+p*(b.left-a.left))),"follow app title x");
                Check(card.title->SetOffsetY(y-CaptionLift),"follow app title y");
                if(!scrollOnly)Check(card.titleOpacity->SetOpacity(static_cast<float>(progress*(.52+.48*progress))),"fade app title with overview");
            }
            const double top=gridScroll[card.desktop]>1.?std::clamp((y+(a.bottom-a.top)*scale)/54.,0.,1.):1.;
            const double bottom=gridScroll[card.desktop]<gridScrollMax[card.desktop]-1.?
                std::clamp((GridBottom()-y)/60.,0.,1.):1.;
            const double minimizedOpacity=OverviewPreviewOpacity(
                progress,card.minimized,card.source==openingWindow,card.retainedPreview);
            if(card.source!=closingApp)SetOverviewCardOpacity(card,static_cast<float>(minimizedOpacity*(1.-p*(1.-top*bottom))));
        }
        if(commit){Check(device->Commit(),"submit overview frame");++overviewFrameCommits;}
        if(onlyPage<0)renderedOverviewProgress=progress;
    }
    bool CanGestureRestore(HWND source,double at) const {
        const auto found=gestureMinimized.find(source);
        if(found==gestureMinimized.end()||at>=found->second.at+10.||!IsIconic(source))return false;
        // The COM query can dispatch queued WinEvents, including one that
        // erases this map entry while the query is still in progress.
        const auto saved=found->second;
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(source,&process);
        GUID desktop{};
        return thread==saved.thread&&process==saved.process&&
            SUCCEEDED(publicManager->GetWindowDesktopId(source,&desktop))&&
            IsEqualGUID(desktop,saved.desktop);
    }
    void RecoverGestureSources(double at){
        // A minimized app may disappear from the latest visible-window scan.
        // Never revive an unrelated HWND, a closed window or a different desktop.
        const auto saved=gestureMinimized;
        for(const auto& [h,rec]:saved){
            if(!IsEqualGUID(rec.desktop,desktops.ids[selected])||!CanGestureRestore(h,at)||
               IsRectEmpty(&rec.original)||!IsWindowVisible(h))continue;
            auto hit=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const auto& item){return item.window==h;});
            if(hit==overviewSources.end())
                overviewSources.push_back({h,rec.original,selected,true,rec.thread,rec.process});
            else if(hit->desktop==selected){
                hit->bounds=rec.original;hit->minimized=true;
            }
        }
    }
    bool HasRevealWindows(bool minimized,bool explicitRestore=false,double at=-1.) const {
        return std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& source){
            const bool iconic=IsIconic(source.window)!=FALSE;
            return source.desktop==selected&&IsWindow(source.window)&&iconic==minimized&&
                (iconic||IsWindowVisible(source.window))&&
                (!minimized||explicitRestore||CanGestureRestore(source.window,at<0?Now():at));
        });
    }
    bool ReconcileOverviewSources(int actual){
        const bool desktopChanged=actual!=selected;
        selected=actual;
        bool changed=desktopChanged;
        changed|=std::erase_if(overviewSources,[&](const Source& source){
            DWORD process=0;
            const DWORD thread=GetWindowThreadProcessId(source.window,&process);
            if(!thread||!IsWindowVisible(source.window)||(source.thread&&(thread!=source.thread||process!=source.process)))return true;
            if(source.desktop==actual&&actual>=0&&static_cast<size_t>(actual)<desktops.ids.size()){
                GUID id{};
                if(SUCCEEDED(publicManager->GetWindowDesktopId(source.window,&id))&&
                   !IsEqualGUID(id,desktops.ids[actual]))return true;
                DWORD cloak=0;
                if(SUCCEEDED(DwmGetWindowAttribute(source.window,DWMWA_CLOAKED,&cloak,sizeof(cloak)))&&
                   (cloak&DWM_CLOAKED_INHERITED||((cloak&DWM_CLOAKED_APP)&&!IsIconic(source.window))))return true;
            }
            return false;
        })!=0;
        for(auto& source:overviewSources){
            const bool minimized=IsIconic(source.window)!=FALSE;
            const bool stateChanged=minimized!=source.minimized;
            if(stateChanged){
                source.minimized=minimized;
                changed=true;
            }
            if(!minimized&&(source.desktop==selected||source.desktop==-2)&&(stateChanged||dirty)){
                RECT bounds{};
                if(GetWindowRect(source.window,&bounds)&&!IsRectEmpty(&bounds)&&!EqualRect(&source.bounds,&bounds)){
                    source.bounds=bounds;
                    source.frameInsets=OverviewFrameInsets(source.window,bounds);
                    changed=true;
                }
            }
        }
        if(changed){
            dirty=sceneLayoutStale=true;
            overviewCacheDesktop=-1;
        }
        return changed;
    }
    static TaskbarSnapshot ScanTaskbar(RECT work,bool secondary=false){
        TaskbarSnapshot snapshot;
        snapshot.workArea=work;
        auto& buttons=snapshot.buttons;
        const HWND taskbar=FindWindowW(secondary?L"Shell_SecondaryTrayWnd":L"Shell_TrayWnd",nullptr);
        RECT bar{};
        GetWindowRect(taskbar,&bar);
        auto& trayTarget=snapshot.trayTarget;
        trayTarget={work.right-28,work.bottom-1};
        if(HWND tray=FindWindowExW(taskbar,nullptr,L"TrayNotifyWnd",nullptr)){
            RECT bounds{};
            if(GetWindowRect(tray,&bounds))trayTarget={bounds.left+14,(bounds.top+bounds.bottom)/2};
        }
        const double started=Now();
        ComPtr<IUIAutomation2> automation;
        if(taskbar&&SUCCEEDED(CoCreateInstance(__uuidof(CUIAutomation8),nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&automation)))){
            automation->put_ConnectionTimeout(45);
            automation->put_TransactionTimeout(55);
            ComPtr<IUIAutomationElement> root;
            ComPtr<IUIAutomationCondition> buttonType,listType,condition;
            ComPtr<IUIAutomationCacheRequest> cache;
            ComPtr<IUIAutomationElementArray> found;
            VARIANT type{};type.vt=VT_I4;type.lVal=UIA_ButtonControlTypeId;
            VARIANT list{};list.vt=VT_I4;list.lVal=UIA_ListItemControlTypeId;
            if(SUCCEEDED(automation->ElementFromHandle(taskbar,&root))&&
               SUCCEEDED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId,type,&buttonType))&&
               SUCCEEDED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId,list,&listType))&&
               SUCCEEDED(automation->CreateOrCondition(buttonType.Get(),listType.Get(),&condition))&&
               SUCCEEDED(automation->CreateCacheRequest(&cache))&&
               SUCCEEDED(cache->AddProperty(UIA_NamePropertyId))&&
               SUCCEEDED(cache->AddProperty(UIA_BoundingRectanglePropertyId))&&
               SUCCEEDED(root->FindAllBuildCache(TreeScope_Descendants,condition.Get(),cache.Get(),&found))){
                int count=0;found->get_Length(&count);
                for(int i=0;i<count;++i){
                    ComPtr<IUIAutomationElement> button;
                    if(FAILED(found->GetElement(i,&button)))continue;
                    BSTR label=nullptr;RECT bounds{},overlap{};
                    const HRESULT named=button->get_CachedName(&label);
                    std::wstring name=SUCCEEDED(named)&&label?label:L"";
                    SysFreeString(label);
                    if(name.empty()||FAILED(button->get_CachedBoundingRectangle(&bounds))||
                       !IntersectRect(&overlap,&bar,&bounds))continue;
                    if(_wcsicmp(name.c_str(),L"Show hidden icons")==0){
                        trayTarget={(bounds.left+bounds.right)/2,(bounds.top+bounds.bottom)/2};
                        continue;
                    }
                    buttons.push_back({std::move(name),bounds});
                }
            }
        }
        snapshot.scanMs=(Now()-started)*1000;
        return snapshot;
    }
    void StartTaskbarScan(){
        if(taskbarScan.valid()&&taskbarScan.wait_for(std::chrono::milliseconds(0))==std::future_status::ready)
            taskbarSnapshot=taskbarScan.get();
        if(secondScan.valid()&&secondScan.wait_for(std::chrono::milliseconds(0))==std::future_status::ready)
            secondSnapshot=secondScan.get();
        const double now=Now();
        if(taskbarScan.valid()||now-lastTaskbarScan<1.)return;
        lastTaskbarScan=now;
        if(secondaryWindow&&!secondScan.valid())for(auto& output:displayLayout)if(!output.primary){
            secondScan=std::async(std::launch::async,[bounds=output.work]{
                if(FAILED(CoInitializeEx(nullptr,COINIT_MULTITHREADED)))return TaskbarSnapshot{};
                auto snap=ScanTaskbar(bounds,true);
                CoUninitialize();return snap;
            });
            break;
        }
        taskbarScan=std::async(std::launch::async,[bounds=work]{
            const HRESULT initialized=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
            if(FAILED(initialized))return TaskbarSnapshot{};
            auto result=ScanTaskbar(bounds);
            CoUninitialize();
            return result;
        });
    }
    void PrepareRevealTargets(){
        if(acceptInputs)StartTaskbarScan();
        else if(!companionView)taskbarSnapshot=ScanTaskbar(work);
        const double started=Now();
        const bool sameWork=EqualRect(&taskbarSnapshot.workArea,&work)!=FALSE;
        const std::vector<TaskbarButton> noButtons;
        const auto& buttons=sameWork?taskbarSnapshot.buttons:noButtons;
        unsigned matched=0, ordinal=0;
        for(auto& card:overviewCards){
            if(card.desktop!=selected)continue;
            if(desktopReveal==DesktopReveal::Restore&&revealAnchors.contains(card.source)){
                card.revealTarget=revealAnchors.at(card.source);continue;
            }
            card.revealTarget={work.left+width/2,work.bottom-1};
            if(buttons.empty())continue;
            auto app=ShortAppName(card.source);
            if(app==L"Edge")app=L"Microsoft Edge";
            else if(app==L"Chrome")app=L"Google Chrome";
            wchar_t title[256]{};
            GetWindowTextW(card.source,title,ARRAYSIZE(title));
            auto match=std::find_if(buttons.begin(),buttons.end(),[&](const TaskbarButton& button){
                return title[0]&&_wcsicmp(button.name.c_str(),title)==0;
            });
            if(match==buttons.end())match=std::find_if(buttons.begin(),buttons.end(),[&](const TaskbarButton& button){
                const auto& name=button.name;
                if(title[0]&&_wcsicmp(name.c_str(),title)==0)return true;
                if(_wcsicmp(name.c_str(),app.c_str())==0)return true;
                return name.size()>app.size()&&_wcsnicmp(name.c_str(),app.c_str(),app.size())==0&&
                    (name[app.size()]==L','||name[app.size()]==L' '||name[app.size()]==L':'||name[app.size()]==L'(');
            });
            if(match!=buttons.end()){
                card.revealTarget={(match->bounds.left+match->bounds.right)/2,(match->bounds.top+match->bounds.bottom)/2};
                ++matched;
            }
            if(intensiveLogging){
                std::fprintf(logFile,"REVEAL TARGET id=%llu window=%u matched=%d target=(%ld,%ld) bounds=(%ld,%ld,%ld,%ld) cached=%d\n",
                    revealId,++ordinal,match!=buttons.end(),card.revealTarget.x,card.revealTarget.y,
                    card.from.left,card.from.top,card.from.right,card.from.bottom,card.cachedMinimized);
            }
        }
        std::fprintf(logFile,"DESKTOP REVEAL TARGETS buttons=%zu matched=%u scan_ms=%.1f match_ms=%.1f\n",
            buttons.size(),matched,sameWork?taskbarSnapshot.scanMs:0.,(Now()-started)*1000.);
    }
    bool UpperRevealSource(const Source& src)const{
        if(!secondaryWindow||!acceptInputs)return false;
        RECT rect=src.bounds;
        if(auto it=gestureMinimized.find(src.window);src.minimized&&it!=gestureMinimized.end()&&!IsRectEmpty(&it->second.original))
            rect=it->second.original;
        return MonitorFromRect(&rect,MONITOR_DEFAULTTONEAREST)!=currentDisplay.monitor;
    }
    void BuildUpperReveal(){
        auto out=std::find_if(displayLayout.begin(),displayLayout.end(),[](auto& d){return !d.primary;});
        if(out==displayLayout.end())return;
        upper=std::make_unique<Renderer>();auto& u=*upper;
        u.companionView=true;u.coordinator=this;u.window=secondaryWindow;
        u.currentDisplay=*out;u.work=out->work;u.width=secondaryWidth;u.height=u.work.bottom-u.work.top;
        u.device=device;u.d3d=d3d;u.createShared=createShared;u.edgeBackdrop=secondaryWallpaper;
        u.target=secondaryTarget;u.desktops=desktops;u.publicManager=publicManager;u.selected=selected;
        u.desktopReveal=desktopReveal;u.revealMorphAnimations=revealMorphAnimations;
        u.revealRestoreExplicit=revealRestoreExplicit;u.revealEligibilityAt=revealEligibilityAt;
        u.gestureMinimized=gestureMinimized;u.revealSnapshots=revealSnapshots;u.renderedRevealProgress=-1.;
        for(auto src:overviewSources)if(src.desktop==selected&&UpperRevealSource(src)){
            auto it=gestureMinimized.find(src.window);
            if(src.minimized&&it!=gestureMinimized.end()&&!IsRectEmpty(&it->second.original))src.bounds=it->second.original;
            u.overviewSources.push_back(src);
        }
        u.BuildRevealScene();
        u.taskbarSnapshot=secondSnapshot;
        u.revealAnchors=revealAnchors;
        u.PrepareRevealTargets();
        secondaryOverviewRoot=u.overviewScene;upperRebuild=true;
        std::fprintf(logFile,"REVEAL paired main=%zu upper=%zu\n",overviewCards.size(),u.overviewCards.size());
    }
    void BuildRevealScene(){
        ReleaseOverviewCache();
        versionBadge.Reset();supportBadge.Reset();
        ReadWindowCornerSettings();
        ComPtr<IDCompositionVisual2> background,page;
        Check(device->CreateVisual(&overviewScene),"create gesture-only reveal scene");
        Check(overviewScene->SetContent(edgeBackdrop.Get()),"set reveal background");
        Check(device->CreateVisual(&background),"create reveal wallpaper");
        RoundOverviewVisual(background.Get(),static_cast<float>(width),static_cast<float>(height+FullscreenBottomInset(currentDisplay)),0.f);
        RECT wallpaper{};
        if(HWND shell=GetShellWindow();shell&&GetWindowRect(shell,&wallpaper))
            AddThumbnail(shell,wallpaper,background.Get(),overviewThumbnails,companionView);
        Check(overviewScene->AddVisual(background.Get(),FALSE,nullptr),"attach reveal wallpaper");
        Check(device->CreateVisual(&page),"create current desktop reveal layer");
        auto clip=RoundOverviewVisual(page.Get(),static_cast<float>(width),static_cast<float>(height),0.f);
        overviewPageClips.push_back(std::move(clip));
        gridScrollMax.assign(desktops.ids.size(),0.);
        BuildOverviewPage(selected,page.Get(),true);
        Check(overviewScene->AddVisual(page.Get(),FALSE,nullptr),"attach current desktop reveal layer");
        Check(target->SetRoot(overviewScene.Get()),"set gesture-only reveal root");
    }
    static DWORD IntegrityLevel(DWORD process){
        HANDLE handle=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,process),token=nullptr;
        if(!handle)return 0;
        const BOOL opened=OpenProcessToken(handle,TOKEN_QUERY,&token);
        CloseHandle(handle);
        if(!opened)return 0;
        alignas(TOKEN_MANDATORY_LABEL) BYTE buffer[128]{};
        DWORD size=0,level=0;
        if(GetTokenInformation(token,TokenIntegrityLevel,buffer,sizeof(buffer),&size)){
            const auto sid=reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buffer)->Label.Sid;
            const auto count=*GetSidSubAuthorityCount(sid);
            if(count)level=*GetSidSubAuthority(sid,count-1);
        }
        CloseHandle(token);
        return level;
    }
    static ULONGLONG FileTimeValue(FILETIME time){
        return (static_cast<ULONGLONG>(time.dwHighDateTime)<<32)|time.dwLowDateTime;
    }
    static ULONGLONG WallClock(){
        FILETIME time{};
        GetSystemTimePreciseAsFileTime(&time);
        return FileTimeValue(time);
    }
    void RememberDesktopForLaunch(int actual){
        if(actual<0||actual>=static_cast<int>(desktops.ids.size()))return;
        const auto& id=desktops.ids[actual];
        if(!launchDesktopHistory.empty()&&IsEqualGUID(launchDesktopHistory.back().desktop,id))return;
        const auto time=WallClock();
        if(!launchDesktopHistory.empty()&&time<launchDesktopHistory.back().at)launchDesktopHistory.clear();
        if(launchDesktopHistory.size()==64)launchDesktopHistory.erase(launchDesktopHistory.begin());
        launchDesktopHistory.push_back({time,id});
    }
    static std::optional<GUID> LaunchOrigin(const std::vector<DesktopVisit>& visits,ULONGLONG birth,ULONGLONG now){
        if(birth>now||now-birth>100000000ULL)return std::nullopt;
        const auto visit=std::find_if(visits.rbegin(),visits.rend(),[&](const DesktopVisit& item){return item.at<=birth;});
        return visit==visits.rend()?std::nullopt:std::optional<GUID>(visit->desktop);
    }
    static std::optional<WordWindow> WordWindowKind(std::wstring_view cls){
        if(cls==L"MsoSplash")return WordWindow::Splash;
        if(cls==L"OpusApp")return WordWindow::Main;
        return std::nullopt;
    }
    bool TrackWordLaunch(HWND candidate,bool shown){
        if(!acceptInputs||failed||!SwitchingEnabled()||GetWindow(candidate,GW_OWNER))return false;
        wchar_t cls[24]{};
        if(!GetClassNameW(candidate,cls,ARRAYSIZE(cls)))return false;
        const auto kind=WordWindowKind(cls);
        if(!kind)return false;
        DWORD pid=0;
        const DWORD thread=GetWindowThreadProcessId(candidate,&pid);
        if(!thread)return false;
        if(auto existing=std::find_if(pendingWordLaunches.begin(),pendingWordLaunches.end(),
            [&](const WordLaunch& entry){return entry.window==candidate&&entry.process==pid&&entry.thread==thread;});
            existing!=pendingWordLaunches.end()){
            if(shown&&!existing->shown){
                existing->shown=true;
                existing->nextAttempt=0.;
                existing->expires=std::min(existing->expires,Now()+.30);
            }
            return true;
        }
        HANDLE process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
        if(!process)return false;
        wchar_t path[MAX_PATH]{};
        DWORD length=ARRAYSIZE(path);
        FILETIME birth{},exit{},kernel{},user{};
        const bool identified=QueryFullProcessImageNameW(process,0,path,&length)&&
            GetProcessTimes(process,&birth,&exit,&kernel,&user);
        CloseHandle(process);
        const auto* name=wcsrchr(path,L'\\');
        if(!identified||!name||_wcsicmp(name+1,L"WINWORD.EXE")!=0)return false;
        const auto now=WallClock(),started=FileTimeValue(birth);
        const auto origin=LaunchOrigin(launchDesktopHistory,started,now);
        if(!origin)return false;
        std::erase_if(seenWordLaunches,[now](const WordProcess& item){
            return item.started>now||now-item.started>100000000ULL;
        });
        auto match=std::find_if(seenWordLaunches.begin(),seenWordLaunches.end(),
            [&](const WordProcess& item){return item.pid==pid&&item.started==started;});
        if(match==seenWordLaunches.end()){
            if(seenWordLaunches.size()>=32)return false;
            seenWordLaunches.push_back({pid,started});
            match=std::prev(seenWordLaunches.end());
        }
        HWND& first=*kind==WordWindow::Splash?match->splash:match->main;
        if(first||pendingWordLaunches.size()>=8)return false;
        first=candidate;
        pendingWordLaunches.push_back({candidate,pid,thread,*origin,
            Now()+(shown?.30:std::min(6.,(100000000ULL-(now-started))*1e-7)),0.,*kind,shown,false});
        SetTimer(window,WordPlacementTimer,16,nullptr);
        return true;
    }
    void ObserveWordLaunch(HWND candidate,bool shown){
        // An STA shell call can deliver a nested window event. Keep the pending list stable.
        if(routingWordLaunches){
            PostMessageW(window,WordPlacementEvent,shown,reinterpret_cast<LPARAM>(candidate));
            return;
        }
        if(TrackWordLaunch(candidate,shown))RoutePendingWordLaunches(Now());
    }
    void RoutePendingWordLaunches(double now){
        if(routingWordLaunches)return;
        if(pendingWordLaunches.empty()){KillTimer(window,WordPlacementTimer);return;}
        if(failed||!SwitchingEnabled()){
            pendingWordLaunches.clear();KillTimer(window,WordPlacementTimer);return;
        }
        struct RoutingScope {
            bool& routing;
            explicit RoutingScope(bool& value):routing(value){routing=true;}
            ~RoutingScope(){routing=false;}
        } scope(routingWordLaunches);
        std::erase_if(pendingWordLaunches,[&](WordLaunch& entry){
            DWORD process=0;
            if(now>=entry.expires||GetWindowThreadProcessId(entry.window,&process)!=entry.thread||
               process!=entry.process)return true;
            if(now<entry.nextAttempt||displaySuspended)return false;
            // A hidden window already placed can still be reassigned when Word shows it.
            if(entry.placed&&!entry.shown)return false;
            entry.nextAttempt=now+.050;
            GUID current{};
            const bool known=SUCCEEDED(publicManager->GetWindowDesktopId(entry.window,&current))&&
                !IsEqualGUID(current,GUID_NULL);
            if(!known&&(launchDesktopHistory.empty()||
               IsEqualGUID(launchDesktopHistory.back().desktop,entry.origin)))return false;
            if(known&&IsEqualGUID(current,entry.origin)){
                entry.placed=true;
                return entry.shown;
            }
            const auto origin=std::find_if(desktops.ids.begin(),desktops.ids.end(),
                [&](const GUID& id){return IsEqualGUID(id,entry.origin)!=FALSE;});
            if(origin==desktops.ids.end()||desktops.IsPinned(entry.window))return true;
            ComPtr<MotionAppView> view;
            BOOL allowed=FALSE;
            HRESULT status=desktops.views->GetViewForHwnd(entry.window,&view);
            if(SUCCEEDED(status)&&view)status=desktops.manager->CanMove(view.Get(),&allowed);
            if(SUCCEEDED(status)&&allowed)status=desktops.manager->MoveView(view.Get(),desktops.desktops[origin-desktops.ids.begin()].Get());
            else if(SUCCEEDED(status))status=E_ACCESSDENIED;
            // The public route can sometimes resolve a created HWND before it has an app view.
            if(!view&&FAILED(status))status=publicManager->MoveWindowToDesktop(entry.window,entry.origin);
            GUID updated{};
            entry.placed=SUCCEEDED(status)&&SUCCEEDED(publicManager->GetWindowDesktopId(entry.window,&updated))&&
                IsEqualGUID(updated,entry.origin);
            if(entry.placed){
                InvalidateSwitchCover(entry.window);
                for(auto& preview:switchPreviews)
                    if(preview.wholeDesktop&&(IsEqualGUID(preview.desktop,current)||IsEqualGUID(preview.desktop,entry.origin)))
                        preview.invalidated=true;
                dirty=sceneLayoutStale=true;lastWindowSetChange=now;
            }
            if(entry.placed||intensiveLogging)
                std::fprintf(logFile,"WORD LAUNCH kind=%s visible=%d origin=%td hr=%08lx confirmed=%d\n",
                    entry.kind==WordWindow::Splash?"splash":"main",IsWindowVisible(entry.window)!=FALSE,
                    origin-desktops.ids.begin(),static_cast<unsigned long>(status),entry.placed);
            return entry.placed&&entry.shown;
        });
        if(pendingWordLaunches.empty())KillTimer(window,WordPlacementTimer);
    }
    void ClearRevealEffects(){
        for(auto& card:overviewCards)if(card.revealEffect){
            Check(card.visual->SetEffect(nullptr),"restore normal preview after desktop reveal");
            card.revealEffect.Reset();
        }
    }
    struct RevealFrame { double x,y,width,height,opacity,bend=0.; };
    static RevealFrame RevealGeometry(double x,double y,double w,double h,double targetX,double targetY,double amount,bool morph=true){
        const auto ease=[](double t){t=std::clamp(t,0.,1.);return t*t*(3.-2.*t);};
        const double travel=ease(amount);
        const double tipScale=std::min(1.,12./std::max(w,h));
        if(!morph){
            const double scale=std::lerp(1.,tipScale,travel);
            return {std::lerp(x+w*.5,targetX,travel)-w*scale*.5,
                std::lerp(y+h*.5,targetY,travel)-h*scale*.5,
                w*scale,h*scale,ease((1.-amount)/.16)};
        }
        const double width=w*std::lerp(1.,tipScale,ease((amount-.06)/.94));
        const double tipHeight=h*tipScale;
        const double top=std::lerp(y,targetY-tipHeight*.5,ease((amount-.20)/.80));
        const double bottom=std::lerp(y+h,targetY+tipHeight*.5,ease(amount));
        // The edge nearest the taskbar leads. Keep a positive surface when
        // the taskbar is above the source window or beside a screen edge.
        const double height=std::clamp(bottom-top,tipHeight,h);
        // The lower edge leads toward its button. The upper edge catches up
        // as the preview folds, with no residual skew at either endpoint.
        const double arc=16.*travel*travel*(1.-travel)*(1.-travel);
        const double bend=std::clamp((targetX-x-w*.5)*.24,-height*.21,height*.21)*arc;
        const double horizontal=travel-.105*arc;
        return {std::lerp(x+w*.5,targetX,horizontal)-width*.5-bend*.5,
            (top+bottom-height)*.5,
            width,height,ease((1.-amount)/.16),bend};
    }
    static double RevealRestoreOpacity(double progress,bool retained){
        if(retained)return 1.;
        const double fade=std::clamp((progress-.025)/.28,0.,1.);
        return fade*fade*(3.-2.*fade);
    }
    double settleAt=0.,settleLength=0.,settleFrom=0.,settleSlope=0.;
    double RevealAt(double t)const{
        t=std::clamp(t,0.,1.);
        return settleFrom+(overviewGoal-settleFrom)*(t*t*(3.-2.*t)+settleSlope*t*(1.-t)*(1.-t));
    }
    void AdvanceReveal(bool interrupt){
        if(!settleAt)return;
        double t=(Now()-settleAt)/settleLength;
        overviewProgress=RevealAt(t);
        verticalFrameAt=Now();verticalVelocity=verticalResidual=0.;
        if(interrupt||t>=1.){
            settleAt=0.;renderedRevealProgress=-1.;
            if(upper)upper->renderedRevealProgress=-1.;
            RenderDesktopReveal(overviewProgress);
        }
    }
    void QueueRevealMotion(){
        if(!acceptInputs||!IsWindowVisible(window))return;
        if(std::abs(overviewGoal-overviewProgress)<.015){
            overviewProgress=overviewGoal;verticalVelocity=verticalResidual=0.;
            RenderDesktopReveal(overviewProgress);return;
        }
        settleFrom=overviewProgress;
        settleLength=.084+.151*std::abs(overviewGoal-settleFrom);
        settleSlope=std::clamp(verticalVelocity*settleLength/(overviewGoal-settleFrom),0.,2.7);
        const bool restoring=desktopReveal==DesktopReveal::Restore;
        // Same transaction for all windows, with samples of the original morph.
        auto schedule=[&](Renderer& v){
            for(auto& card:v.overviewCards){
                if(!card.revealEffect||card.pinned||card.minimized!=restoring||card.desktop!=selected)continue;
                const auto& b=card.from;
                const double w=b.right-b.left,h=b.bottom-b.top;
                if(w<=0||h<=0)continue;
                double x=std::clamp<double>(card.revealTarget.x-v.work.left,8.,v.width-8.);
                double y=std::clamp<double>(card.revealTarget.y-v.work.top,8.,v.height+v.revealBottom-2.);
                constexpr int n=38;
                float values[6][n+1];
                for(int i=0;i<=n;++i){
                    double p=RevealAt(double(i)/n);
                    auto f=RevealGeometry(b.left-v.work.left,b.top-v.work.top,w,h,x,y,p,revealMorphAnimations);
                    values[5][i]=float(f.bend/h);
                    values[0][i]=float(f.x);values[1][i]=float(f.y);
                    values[2][i]=float(f.width/w);values[3][i]=float(f.height/h);
                    values[4][i]=float(f.opacity*(restoring?RevealRestoreOpacity(p,card.retainedPreview||card.hasPreview):1.));
                }
                ComPtr<IDCompositionAnimation> a[6];
                for(int j=0;j<6;++j){
                    Check(device->CreateAnimation(&a[j]),"create reveal path");
                    for(int i=0;i<n;++i)
                        Check(a[j]->AddCubic(settleLength*i/n,values[j][i],float((values[j][i+1]-values[j][i])*n/settleLength),0,0),"sample reveal curve");
                    Check(a[j]->End(settleLength,values[j][n]),"finish reveal path");
                }
                ComPtr<IDCompositionMatrixTransform> scale;
                Check(device->CreateMatrixTransform(&scale),"create reveal transform");
                Check(scale->SetMatrixElement(0,0,a[2].Get()),"animate reveal width");
                Check(scale->SetMatrixElement(1,1,a[3].Get()),"animate reveal height");
                Check(scale->SetMatrixElement(1,0,a[5].Get()),"animate reveal bend");
                Check(card.visual->SetTransform(scale.Get()),"apply reveal scale");
                Check(card.visual->SetOffsetX(a[0].Get()),"animate reveal x");
                Check(card.visual->SetOffsetY(a[1].Get()),"animate reveal y");
                Check(card.revealEffect->SetOpacity(a[4].Get()),"animate reveal opacity");
            }
        };
        schedule(*this);if(upper&&upper->desktopReveal!=DesktopReveal::None)schedule(*upper);
        Check(device->Commit(),"submit paired release");settleAt=Now();
        std::fprintf(logFile,"REVEAL compositor duration_ms=%.0f\n",settleLength*1000.);
    }
    void RenderDesktopReveal(double progress){

        const double p=std::clamp(progress,0.,1.);
        if(p==renderedRevealProgress)return;
        renderedRevealProgress=p;
        if(overviewScrim)Check(overviewScrim->SetOpacity(0.f),"clear reveal background tint");
        if(versionBadge)Check(versionBadge->SetOffsetY(-22.f),"hide version badge during reveal");
        for(const auto& label:emptyPageLabels)if(label)Check(label->SetOpacity(0.f),"hide empty label during reveal");
        if(desktopDock)Check(desktopDock->SetOffsetY(static_cast<float>(height+revealBottom)),"hide dock beyond reveal viewport");
        for(const auto& clip:overviewPageClips)
            Check(clip->SetBottom(static_cast<float>(height+revealBottom)),"restore desktop reveal viewport");
        for(auto& card:overviewCards){
            if(card.desktop!=selected)continue;
            if(card.title)Check(card.titleOpacity->SetOpacity(0.f),"hide title during desktop reveal");
            const bool minimized=IsIconic(card.source)!=FALSE;
            if(minimized&&desktopReveal==DesktopReveal::Minimize){
                SetOverviewCardOpacity(card,0.f);
                continue;
            }
            const bool restoring=desktopReveal==DesktopReveal::Restore;
            if(restoring&&minimized&&!revealRestoreExplicit&&!card.revealEffect&&!CanGestureRestore(card.source,revealEligibilityAt)){
                SetOverviewCardOpacity(card,0.f);
                continue;
            }
            SetOverviewCardOpacity(card,1.f);
            const bool eligible=!card.pinned&&minimized==restoring;
            const double amount=eligible?p:0.;
            const auto& bounds=card.from;
            const double w=bounds.right-bounds.left,h=bounds.bottom-bounds.top;
            const double x=bounds.left-work.left,y=bounds.top-work.top;
            const double targetX=std::clamp<double>(card.revealTarget.x-work.left,8.,width-8.);
            const double targetY=std::clamp<double>(card.revealTarget.y-work.top,8.,height+revealBottom-2.);
            const auto frame=RevealGeometry(x,y,w,h,targetX,targetY,amount,revealMorphAnimations);
            if(!card.revealEffect){
                Check(device->CreateEffectGroup(&card.revealEffect),"create reveal opacity");
                Check(card.visual->SetEffect(card.revealEffect.Get()),"attach reveal opacity");
            }
            const D2D_MATRIX_3X2_F pose{float(frame.width/w),0.f,float(frame.bend/h),float(frame.height/h),0.f,0.f};
            Check(card.visual->SetTransform(pose),"track reveal bend");
            Check(card.visual->SetOffsetX(static_cast<float>(frame.x)),"position reveal window x");
            Check(card.visual->SetOffsetY(static_cast<float>(frame.y)),"position reveal window y");
            const double imageOpacity=restoring&&eligible?RevealRestoreOpacity(p,card.retainedPreview||card.hasPreview):1.;
            Check(card.revealEffect->SetOpacity(static_cast<float>(frame.opacity*imageOpacity)),"fade reveal preview");
        }
        if(companionView)return;
        if(upper&&upper->desktopReveal!=DesktopReveal::None)upper->RenderDesktopReveal(progress);
        Check(device->Commit(),"submit desktop reveal");
        if(intensiveLogging){
            const double now=Now();
            if(!revealFrames)std::fprintf(logFile,"REVEAL TRACE id=%llu first_commit_ms=%.1f\n",revealId,(now-revealStarted)*1000.);
            else largestRevealGap=std::max(largestRevealGap,now-lastRevealFrame);
            ++revealFrames;
            lastRevealFrame=now;
        }
    }
    void BeginOverview(int initial,bool hiddenCheck=false,bool forceOverview=false,bool button=false,
                       bool continueRestore=false,bool keyboard=false){
        const double gestureBegan=Now();
        if(floatSource||!ready||!overviewEnabled||(forceOverview&&!OverviewEnabled()))return;
        StopFullscreenSlide();
        if(dragging){
            if(initial<0&&OverviewEnabled()&&!button)
                deferredOverview={true,false,false,forceOverview,initial,0,false,keyboard};
            return;
        }
        const bool inOverview=overviewVisible&&desktopReveal==DesktopReveal::None;
        if(!inOverview&&!(initial>0?RevealEnabled():OverviewEnabled()||RevealEnabled()))return;
        const bool coveredUp=initial<0&&!button&&!inOverview&&active&&OverviewEnabled()&&
            !secondaryWindow&&NativeSwitchPending()&&!nativeDiscarded&&Now()<animationEnd&&
            (hiddenCheck||IsWindowVisible(window))&&selected>=0&&
            selected<static_cast<int>(desktopScenes.size());
        if(!inOverview&&NativeSwitchPending()&&!coveredUp){
            deferredOverview={true,false,false,forceOverview,initial,0,button,keyboard};
            return;
        }
        if(!hiddenCheck)TransferKeyboardSwitch();
        if(failed)return;
        CancelSourceScan();
        restoringWindow=nullptr;
        if(revealCommitted){
            deferredOverview={true,false,false,forceOverview,initial,0,button,keyboard};
            std::fputs("DESKTOP REVEAL queued gesture until window handoff settles\n",logFile);
            std::fflush(logFile);
            return;
        }
        if(inOverview&&!hiddenCheck)BeginOverviewTaskbarGesture();
        if(pressedApp>=0)ReturnAppDrag();
        if(overviewVisible&&openingWindow){
            interruptedOpeningWindow=openingWindow;
            openingWindow=nullptr;
            std::fprintf(logFile,"OVERVIEW reversed app opening at progress=%.3f\n",overviewProgress);
            std::fflush(logFile);
        }
        const bool slideInFlight=active&&Now()<animationEnd;
        const bool overlapDown=!acceptInputs&&slideInFlight&&initial>0&&!inOverview&&!dragging&&RevealEnabled()&&
            HasRevealWindows(false);
        const bool overlapSlide=slideInFlight&&(overlapDown||(initial<0&&OverviewEnabled()))&&!button&&
            !externalLandingWindow&&(coveredUp||desktops.Current()==selected)&&
            (coveredUp||overlapDown||forceOverview||!RevealEnabled()||HasRevealWindows(false)||!HasRevealWindows(true));
        if(!hiddenCheck&&slideInFlight&&!overlapSlide){
            deferredOverview={true,false,false,forceOverview,initial,0,button,keyboard};
            std::fputs("OVERVIEW queued behind current animation\n",logFile);std::fflush(logFile);
            return;
        }
        if(settleAt)AdvanceReveal(true);
        else if(overviewVisible&&verticalFrameAt)StepVerticalMotion();
        if(!overviewVisible){
            const int actual=overlapSlide?selected:desktops.Current();
            if(actual<0){
                dirty=sceneLayoutStale=true;
                return;
            }
            RestoreExternalLayout();
            active=false;
            overviewOverPendingDesktop=coveredUp&&overlapSlide;
            if(!overlapSlide){
                if(SceneNeedsRefresh()||actual!=selected){
                    Rebuild();
                }else if(keyboard){
                    ReconcileOverviewSources(actual);
                }else{
                    const bool changedMinimize=std::any_of(overviewSources.begin(),overviewSources.end(),
                        [](const Source& item){return IsWindow(item.window)&&((IsIconic(item.window)!=FALSE)!=item.minimized);});
                    if(actual!=selected||changedMinimize||(dirty&&
                       (initial>0||button||continueRestore||!CanReuseDesktopScenes())))Rebuild();
                    else ReconcileOverviewSources(actual);
                }
            }
            revealRestoreExplicit=button;
            revealMorphAnimations=morphAnimations;
            revealFromGesture=!button&&!hiddenCheck;
            revealEligibilityAt=gestureBegan;
            if(initial<0&&!forceOverview&&!button&&!hiddenCheck&&!gestureMinimized.empty())RecoverGestureSources(gestureBegan);
            desktopReveal=initial>0?DesktopReveal::Minimize:
                RevealEnabled()&&!overviewOverPendingDesktop&&!forceOverview&&!hiddenCheck&&
                HasRevealWindows(true,button,revealEligibilityAt)?
                    DesktopReveal::Restore:DesktopReveal::None;
            if(((button||continueRestore)&&desktopReveal==DesktopReveal::None)||
               (desktopReveal==DesktopReveal::Minimize&&!HasRevealWindows(false))||
               (desktopReveal==DesktopReveal::None&&!OverviewEnabled())){
                desktopReveal=DesktopReveal::None;
                PublishOverview();
                return;
            }
            revealCommitted=false;
            if(!hiddenCheck)++captureSession;
            const bool revealing=desktopReveal!=DesktopReveal::None;
            if(revealing){
                if(desktopReveal==DesktopReveal::Minimize){
                    revealFront=GetForegroundWindow();revealFrontThread=GetWindowThreadProcessId(revealFront,&revealFrontPid);
                    CaptureRevealOrder();
                }
                orderAligned=false;orderPass=0;nextOrderCheck=0.;
                {
                    // Match the preview order before and after the Windows handoff.
                    auto rank=[&](HWND h){return std::find(revealOrder.begin(),revealOrder.end(),h);};
                    std::stable_sort(overviewSources.begin(),overviewSources.end(),[&](const Source& a,const Source& b){
                        return rank(a.window)<rank(b.window);
                    });
                }
                renderedRevealProgress=-1.;
                ++revealId;revealStarted=Now();revealFrames=0;largestRevealGap=0.;
                std::fprintf(logFile,"REVEAL START id=%llu input=%s desktop=%d\n",revealId,button?"button":"gesture",selected);
            }

            if(!hiddenCheck)UpdateRenderPriority(acceptInputs);
            overviewProgress=desktopReveal==DesktopReveal::Restore?1.:0.;
            verticalVelocity=verticalResidual=0.;
            if(revealing){
                if(overlapDown&&!secondaryWindow&&!acceptInputs){
                    desktopReveal=DesktopReveal::None;
                    BuildOverview(true);
                    desktopReveal=DesktopReveal::Minimize;
                }else BuildRevealScene();
            }else if(!dirty&&overviewScene&&overviewCacheDesktop==selected&&Now()<overviewCacheUntil){
                overviewTimeline=std::make_unique<CompositorTimeline>(Now(),-selected*width);
                Check(overviewStrip->SetOffsetX(static_cast<float>(-selected*width)),"align cached overview");
                if(dockHighlight)Check(dockHighlight->SetOffsetX(static_cast<float>(desktopTiles[selected].left-3)),
                    "align cached desktop outline");
                Check(target->SetRoot(overviewScene.Get()),"reuse overview scene");
                if(selectionFrame)Check(selectionFrame->SetOffsetX(static_cast<float>(-2*width)),"reset selection outline");
                if(desktopReveal==DesktopReveal::None)RenderOverview(overviewProgress,!overlapSlide);
                std::fputs("OVERVIEW CACHE HIT\n",logFile);std::fflush(logFile);
            }else BuildOverview(overlapSlide);
            if(!hiddenCheck&&desktopReveal==DesktopReveal::None&&!coveredUp){
                SyncOverviewStacking();
                if(!overlapSlide)Check(device->Commit(),"submit overview entrance stack");
            }
            if(overlapSlide){
                const double now=Now();
                overviewTimeline=std::make_unique<CompositorTimeline>(*timeline);
                overviewSlideEnd=animationEnd;
                BuildOverviewSlideWallpaper();
                PublishTrajectory(*overviewTimeline,overviewStrip.Get(),overviewSlideWallpaper.Get());
                const auto state=overviewTimeline->At(now);
                std::fprintf(logFile,"OVERVIEW OVERLAP slide_remaining_ms=%.1f x=%.1f velocity=%.1f\n",
                    (animationEnd-now)*1000.,state.x,state.v);
                std::fflush(logFile);
            }
            if(desktopReveal!=DesktopReveal::None){
                const bool minimize=desktopReveal==DesktopReveal::Minimize;
                const auto targets=std::count_if(overviewSources.begin(),overviewSources.end(),[&](const Source& source){
                    const bool iconic=IsIconic(source.window)!=FALSE;
                    return source.desktop==selected&&IsWindow(source.window)&&iconic!=minimize&&
                        (iconic||IsWindowVisible(source.window))&&
                        (minimize||revealRestoreExplicit||CanGestureRestore(source.window,revealEligibilityAt));
                });
                std::fprintf(logFile,"DESKTOP REVEAL BEGIN desktop=%d action=%s targets=%td\n",
                    selected,minimize?"minimize":"restore",targets);
                // Keep both taskbars owned by Explorer throughout the entire swipe.
                if(!hiddenCheck){
                    ResetFullscreenBottom();
                    if(upper)upper->ResetFullscreenBottom();
                    auto fit=[](HWND h,const RECT& r){
                        RECT old{};
                        if(h&&GetWindowRect(h,&old)&&!EqualRect(&old,&r))
                            SetWindowPos(h,nullptr,r.left,r.top,r.right-r.left,r.bottom-r.top,SWP_NOACTIVATE|SWP_NOZORDER);
                    };
                    fit(window,work);
                    if(secondaryWindow)for(auto& d:displayLayout)if(!d.primary)fit(secondaryWindow,d.work);
                }
                PrepareRevealTargets();
                if(secondaryWindow&&acceptInputs&&!hiddenCheck)BuildUpperReveal();
                if(minimize){
                    for(auto& card:overviewCards)revealAnchors[card.source]=card.revealTarget;
                    if(upper)for(auto& card:upper->overviewCards)revealAnchors[card.source]=card.revealTarget;
                }
                if(minimize&&!hiddenCheck&&!secondaryWindow)CaptureRevealForeground();
                RenderDesktopReveal(overviewProgress);
                if(!hiddenCheck&&acceptInputs&&!displaySuspended){
                    // Both new visual trees must be latched before either host is made visible.
                    Check(device->WaitForCommitCompletion(),"latch paired reveal before showing");
                    if(displaySuspended||failed)return;
                }
            }
            if(!hiddenCheck){
                if(desktopReveal==DesktopReveal::None){
                    ExtendFullscreenBottom(coveredUp?nativeConfirmed:selected,true,true);
                }
                SetWindowPos(window,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
                if(desktopReveal==DesktopReveal::None){
                    overviewEntryForeground=GetForegroundWindow();
                    // Exclusive games can minimize synchronously on loss of activation.
                    RememberFullscreenGame(overviewEntryForeground,selected,true);
                    SetWindowLongPtrW(window,GWL_EXSTYLE,GetWindowLongPtrW(window,GWL_EXSTYLE)&~WS_EX_NOACTIVATE);
                    ShowWindow(window,SW_SHOW);
                    SetForegroundWindow(window);
                    overviewFullscreen=IsFullscreenWindow(overviewEntryForeground)?overviewEntryForeground:TopFullscreen(selected);
                    if(!fullscreenBottom&&!coveredUp)overviewFullscreen=nullptr;
                    RefreshOverviewTray(overviewFullscreen);
                    ScheduleTrayCheck();
                }else ShowWindow(window,SW_SHOWNOACTIVATE);
            }
            if(secondaryWindow)ShowWindow(secondaryWindow,secondaryOverviewRoot?SW_SHOWNOACTIVATE:SW_HIDE);
            overviewVisible=true;
            if(acceptInputs&&desktopReveal==DesktopReveal::None&&!hiddenCheck)
                overviewTaskbarMouseHook=SetWindowsHookExW(WH_MOUSE_LL,OverviewTaskbarMouse,GetModuleHandleW(nullptr),0);
        }
        overviewKeyboardMotion=keyboard;
        overviewDragging=true;overviewBase=overviewProgress;overviewDelta=verticalTravel=0.;
        verticalGestureAt=verticalFrameAt=Now();
        RestoreCompactPages();
        overviewExitAfterSlide=false;
        pendingOpenWindow=nullptr;
        overviewGoal=overviewProgress;
        PublishOverview();
        MoveOverview(initial);
        if(!hiddenCheck)SetTimer(window,2,12,nullptr);
    }
    void MoveOverview(int delta){
        if(deferredOverview.waiting){deferredOverview.movement+=delta;return;}
        if(!overviewDragging)return;
        // Consume the old goal's elapsed time before applying this input.
        if(acceptInputs)StepVerticalMotion();
        overviewInput=Now();
        overviewDelta+=delta;
        const double direction=desktopReveal==DesktopReveal::None?-1.:1.;
        verticalTravel=std::clamp(verticalTravel+direction*delta,
            -VerticalTravelLimit(overviewBase),VerticalTravelLimit(1.-overviewBase));
        overviewGoal=std::clamp(overviewBase+VerticalPreviewTravel(verticalTravel),0.,1.);
    }
    static double VerticalPreviewTravel(double delta){
        const double travel=std::max(0.,std::abs(delta)-180.)/3000.;
        return std::copysign(travel*(.70+.30*travel),delta);
    }
    static double VerticalTravelLimit(double progress){
        return 180.+3000.*(std::sqrt(.49+1.2*progress)-.70)/.60;
    }
    void EndOverview(bool cancel){
        if(deferredOverview.waiting){deferredOverview.finished=true;deferredOverview.cancelled=cancel;return;}
        if(!overviewDragging)return;
        if(acceptInputs)StepVerticalMotion();
        overviewDragging=false;
        const double travel=std::copysign(std::max(0.,std::abs(verticalTravel)-180.),verticalTravel);
        overviewGoal=std::clamp(overviewBase+travel/3000.,0.,1.);
        if(cancel)overviewGoal=overviewBase>=.5?1.:0.;
        else if(desktopReveal==DesktopReveal::Minimize)
            overviewGoal=overviewGoal>=(overviewBase>=.5?.76:.22)?1.:0.;
        else if(desktopReveal==DesktopReveal::Restore)
            overviewGoal=overviewGoal>(overviewBase>=.5?.78:.24)?1.:0.;
        else {
            const double elapsed=Now()-verticalGestureAt;
            const bool deliberateBurst=acceptInputs&&elapsed<=.18&&Now()-overviewInput<=.075&&
                std::abs(verticalTravel)>=700.;
            overviewGoal=(deliberateBurst?verticalTravel>0.:overviewGoal>=.5)?1.:0.;
        }
        if(desktopReveal!=DesktopReveal::None){
            QueueRevealMotion();
            std::fprintf(logFile,"DESKTOP REVEAL RELEASE delta=%.1f progress=%.3f goal=%.0f cancelled=%d\n",
                overviewDelta,overviewProgress,overviewGoal,cancel);
            std::fflush(logFile);
        }
        if(overviewGoal==0.&&interruptedOpeningWindow)openingWindow=interruptedOpeningWindow;
        interruptedOpeningWindow=nullptr;
        if(overviewGoal==0.&&desktopReveal==DesktopReveal::None)RequestOverviewClose();
    }
    void RequestRevealButton(bool minimize){
        if(!ready||!RevealEnabled())return;
        const double goal=minimize?1.:0.;
        if(desktopReveal!=DesktopReveal::None&&overviewGoal==goal&&!overviewDragging){
            if(revealCommitted)deferredOverview={};
            return;
        }
        if(overviewVisible&&desktopReveal==DesktopReveal::None)CloseOverview();
        BeginOverview(minimize?3300:-3300,false,false,true);
        EndOverview(false);
    }
    void StartDeferredOverview(bool continueRestore=false){
        const auto pending=deferredOverview;
        deferredOverview={};
        if(!pending.waiting||pending.cancelled)return;
        if(pending.button){RequestRevealButton(pending.initial>0);return;}
        BeginOverview(pending.initial,false,pending.forceOverview,false,continueRestore,pending.keyboard);
        MoveOverview(static_cast<int>(std::clamp(pending.movement,-100000LL,100000LL)));
        if(pending.finished)EndOverview(false);
    }
    bool OverviewIsClosing() const {return overviewVisible&&!overviewDragging&&overviewGoal==0.;}
    static bool PendingOverviewToggleIsOdd(HWND window){
        bool odd=true; // The caller owns the first toggle.
        for(unsigned i=0;i<15;++i){
            MSG next{};
            if(!PeekMessageW(&next,window,0,0,PM_NOREMOVE|PM_QS_POSTMESSAGE)||
               next.message!=MotionProtocol::OverviewToggle)break;
            if(!PeekMessageW(&next,window,0,0,PM_REMOVE|PM_QS_POSTMESSAGE))break;
            odd=!odd;
        }
        return odd;
    }
    void ToggleOverviewKeyboard(){
        ResetVerticalQueue();
        if(!OverviewEnabled())return;
        if(deferredOverview.waiting&&deferredOverview.keyboard){
            deferredOverview={};
            return;
        }
        if(dragging){
            deferredOverview={true,true,false,true,-3300,0,false,true};
            return;
        }
        if(revealCommitted){
            BeginOverview(-3300,false,true,false,false,true);
            EndOverview(false);
            return;
        }
        if(desktopReveal!=DesktopReveal::None)CloseOverview(overviewTimeline&&Now()<overviewSlideEnd);
        if(overviewVisible){
            BeginOverviewTaskbarGesture();
            if(!OverviewIsClosing()){RequestOverviewClose(true);return;}
            if(acceptInputs)StepVerticalMotion();
            openingWindow=interruptedOpeningWindow=pendingOpenWindow=nullptr;
            overviewExitAfterSlide=false;
            overviewKeyboardMotion=true;
            overviewGoal=1.;
            verticalFrameAt=Now();
            RestoreCompactPages();
            PublishOverview();
            SetTimer(window,2,12,nullptr);
            return;
        }
        if(deferredOverview.waiting){deferredOverview={};return;}
        BeginOverview(-3300,false,true,false,false,true);
        EndOverview(false);
    }
    void RequestOverviewClose(bool keyboard=false){
        if(acceptInputs&&overviewVisible)StepVerticalMotion();
        overviewKeyboardMotion=keyboard;
        overviewDragging=false;overviewGoal=0.;
        verticalFrameAt=Now();
        if(pressedApp>=0)ReturnAppDrag();
        if(pressedDesktop>=0)CancelDesktopDrag();
        if(acceptInputs&&overviewVisible&&desktopReveal==DesktopReveal::None)SyncOverviewStacking();
        selectedCard=-1;KillTimer(window,3);
        if(selectionFrame)Check(selectionFrame->SetOffsetX(static_cast<float>(-2*width)),"hide window selection");
        SetAppHover(-1);
        SetDockHover(-1);
        UpdateGlassGlow({});
        SetTimer(window,2,12,nullptr);
    }
    enum class TaskbarSurface { None, Bar, Popup };
    static TaskbarSurface OverviewTaskbarSurface(HWND source){
        if(!source)return TaskbarSurface::None;
        const HWND root=GetAncestor(source,GA_ROOT);
        const HWND owner=GetAncestor(source,GA_ROOTOWNER);
        const auto classify=[](HWND window){
            wchar_t name[64]{};
            GetClassNameW(window,name,_countof(name));
            if(wcscmp(name,L"Shell_TrayWnd")==0||wcscmp(name,L"Shell_SecondaryTrayWnd")==0)
                return TaskbarSurface::Bar;
            if(wcscmp(name,L"TaskListThumbnailWnd")==0)return TaskbarSurface::Popup;
            if(wcscmp(name,L"XamlExplorerHostIslandWindow")!=0&&wcscmp(name,L"Xaml_WindowedPopupClass")!=0&&
               wcscmp(name,L"Windows.UI.Core.CoreWindow")!=0)
                return TaskbarSurface::None;
            // Explorer can use a separate, full-monitor XAML host for the popup.
            DWORD shellProcess=0,popupProcess=0;
            const HWND tray=FindWindowW(L"Shell_TrayWnd",nullptr);
            GetWindowThreadProcessId(tray,&shellProcess);
            GetWindowThreadProcessId(window,&popupProcess);
            return shellProcess&&popupProcess==shellProcess?TaskbarSurface::Popup:TaskbarSurface::None;
        };
        const auto surface=classify(root);
        return surface==TaskbarSurface::None&&owner!=root?classify(owner):surface;
    }
    static bool IsOverviewTaskbarWindow(HWND source){
        return OverviewTaskbarSurface(source)!=TaskbarSurface::None;
    }
    static bool OverviewTaskbarPointer(){
        POINT pointer{};
        return GetCursorPos(&pointer)&&IsOverviewTaskbarWindow(WindowFromPoint(pointer));
    }
    static LRESULT CALLBACK OverviewTaskbarMouse(int code,WPARAM message,LPARAM data){
        auto* self=instance;
        if(code==HC_ACTION&&self&&self->overviewVisible&&!self->OverviewIsClosing()&&
           (message==WM_LBUTTONDOWN||message==WM_LBUTTONUP)){
            const auto point=reinterpret_cast<const MSLLHOOKSTRUCT*>(data)->pt;
            const HWND hit=GetAncestor(WindowFromPoint(point),GA_ROOT);
            const auto surface=OverviewTaskbarSurface(hit);
            if(message==WM_LBUTTONDOWN){
                // A fresh click after lifting gets the taskbar back even if
                // the pointer is still on the thumbnail that was hovered.
                if(self->overviewTaskbarGesturePointer&&!self->overviewBrowsing&&!self->overviewDragging&&
                   surface!=TaskbarSurface::None)self->overviewTaskbarGesturePointer.reset();
                self->overviewTaskbarPressedPopup=!self->overviewTaskbarGesturePointer&&surface==TaskbarSurface::Popup?hit:nullptr;
                if(surface==TaskbarSurface::Popup)self->overviewTaskbarPreviewAt=Now();
                else if(surface==TaskbarSurface::Bar)self->overviewTaskbarPreviewAt=0.;
                self->overviewTaskbarBarClickUntil=!self->overviewTaskbarGesturePointer&&surface==TaskbarSurface::Bar
                    ?Now()+.95:0.;
                self->overviewTaskbarPreviewClick=false;
                if(self->overviewTaskbarBarClickUntil)self->AwaitOverviewTaskbar();
            }else if(const HWND pressed=std::exchange(self->overviewTaskbarPressedPopup,nullptr);pressed&&
                     pressed==hit&&surface==TaskbarSurface::Popup&&self->AwaitOverviewTaskbar()){
                self->overviewTaskbarPreviewClick=true;
                self->overviewTaskbarUntil=Now()+.95;
            }
        }
        return CallNextHookEx(nullptr,code,message,data);
    }
    void StopOverviewTaskbarMouse(){
        if(overviewTaskbarMouseHook)UnhookWindowsHookEx(std::exchange(overviewTaskbarMouseHook,nullptr));
        overviewTaskbarPressedPopup=nullptr;
        overviewTaskbarPreviewAt=overviewTaskbarBarClickUntil=0.;
        overviewTaskbarPreviewClick=false;
        overviewTaskbarGesturePointer.reset();
    }
    bool MovedPastTaskbarGesture(POINT cursor) const {
        return overviewTaskbarGesturePointer&&
            (std::abs(cursor.x-overviewTaskbarGesturePointer->x)>8||
             std::abs(cursor.y-overviewTaskbarGesturePointer->y)>8);
    }
    bool OverviewTaskbarGestureMoving() const {
        return overviewBrowsing||overviewDragging||NativeSwitchPending()||Now()<overviewSlideEnd;
    }
    void BeginOverviewTaskbarGesture(){
        POINT cursor{};
        if(GetCursorPos(&cursor)&&(IsOverviewTaskbarWindow(WindowFromPoint(cursor))||
           overviewUnderTaskbar||overviewTaskbarUntil||overviewTaskbarPreviewClick)){
            if(!overviewTaskbarGesturePointer)std::fputs("OVERVIEW SWIPE owns taskbar hover\n",logFile);
            overviewTaskbarGesturePointer=cursor;
        }
        overviewTaskbarUntil=overviewTaskbarHoverAt=overviewTaskbarPreviewAt=overviewTaskbarBarClickUntil=0.;
        overviewTaskbarMinimizing=overviewTaskbarPressedPopup=nullptr;
        overviewTaskbarPreviewClick=false;
        // Explorer keeps its native popup. Do not let its hover or focus
        // notifications start a second transition during the gesture.
        SetOverviewUnderTaskbar(false);
        SetAppHover(-1);
        SetDockHover(-1);
        UpdateGlassGlow({});
    }
    bool HoveringOverviewTaskbarPreview() const {
        const double now=Now();
        return overviewTaskbarPreviewAt>0.&&now-overviewTaskbarPreviewAt<.45;
    }
    void SetOverviewUnderTaskbar(bool under){
        if(overviewUnderTaskbar==under||!IsWindowVisible(window))return;
        if(SetWindowPos(window,under?HWND_NOTOPMOST:HWND_TOPMOST,0,0,0,0,
                        SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_NOOWNERZORDER))
            overviewUnderTaskbar=under;
    }
    void TrackOverviewTaskbar(double now){
        if(desktopReveal!=DesktopReveal::None||OverviewIsClosing()||overviewExitAfterSlide)return;
        POINT cursor{};
        if(!GetCursorPos(&cursor))return;
        if(overviewTaskbarGesturePointer){
            if(OverviewTaskbarGestureMoving()||!MovedPastTaskbarGesture(cursor))return;
            overviewTaskbarGesturePointer.reset();
        }
        const HWND hovered=GetAncestor(WindowFromPoint(cursor),GA_ROOT);
        auto surface=OverviewTaskbarSurface(hovered);
        if(surface==TaskbarSurface::None&&hovered==window){
            // After a fullscreen work-area change, Overview can cover the
            // taskbar before there is a shell hit to lower the overlay.
            const HWND tray=FindWindowW(L"Shell_TrayWnd",nullptr);
            RECT bar{};
            if(tray&&RestorePresented(tray)&&GetWindowRect(tray,&bar)&&PtInRect(&bar,cursor))
                surface=TaskbarSurface::Bar;
        }
        if(surface!=TaskbarSurface::None){
            overviewTaskbarHoverAt=now;
            if(surface==TaskbarSurface::Popup)overviewTaskbarPreviewAt=now;
            // Keep Overview below the shell popup without changing keyboard focus.
            SetOverviewUnderTaskbar(surface==TaskbarSurface::Popup);
        }else if(overviewUnderTaskbar&&!overviewTaskbarPreviewClick&&now-overviewTaskbarHoverAt>.22){
            SetOverviewUnderTaskbar(false);
        }
    }
    bool RecentOverviewTaskbarInput() const {
        const double now=Now();
        return overviewTaskbarPreviewClick||now<overviewTaskbarBarClickUntil;
    }
    bool AwaitOverviewTaskbar(){
        if(!overviewVisible||OverviewIsClosing()||desktopReveal!=DesktopReveal::None||
           overviewExitAfterSlide||NativeSwitchPending()||overviewTaskbarGesturePointer)return false;
        if(!overviewTaskbarUntil){
            overviewTaskbarInitialForeground=GetForegroundWindow();
            std::fputs("OVERVIEW TASKBAR waiting for app activation\n",logFile);
        }
        if(!overviewTaskbarPreviewClick)overviewTaskbarUntil=Now()+.65;
        SetTimer(window,2,12,nullptr);
        return true;
    }
    bool ObserveOverviewTaskbarActivation(HWND source,bool fromTaskbar=true){
        if(!overviewVisible||OverviewIsClosing()||desktopReveal!=DesktopReveal::None||
           overviewExitAfterSlide||NativeSwitchPending()||overviewTaskbarGesturePointer||
           overviewTaskbarMinimizing||!source||source==window||
           source==secondaryWindow||source==renameHost||IsShellFocus(source)||IsOverviewTaskbarWindow(source))return false;
        if(fromTaskbar&&!RecentOverviewTaskbarInput())return false;
        if(HoveringOverviewTaskbarPreview()&&!overviewTaskbarPreviewClick&&Now()>=overviewTaskbarBarClickUntil)return false;
        const int actual=desktops.Current();
        if(actual<0||actual>=static_cast<int>(desktops.ids.size())||(!fromTaskbar&&actual==selected))return false;
        GUID id{};
        if(FAILED(publicManager->GetWindowDesktopId(source,&id))||!IsEqualGUID(id,desktops.ids[actual])||
           !RestorePresented(source))return false;
        overviewTaskbarUntil=overviewTaskbarBarClickUntil=0.;
        // An actual thumbnail click takes the same route as a single button.
        overviewTaskbarPreviewClick=false;
        SetOverviewUnderTaskbar(false);
        std::fprintf(logFile,"OVERVIEW TASKBAR app activated from=%d desktop=%d\n",selected,actual);
        std::fflush(logFile);
        OpenOverviewApp(source,actual,false,true);
        return true;
    }
    void OverviewLostFocus(HWND focus){
        if(!focus||focus==window||focus==renameHost||GetWindow(focus,GW_OWNER)==window||
           !overviewVisible||OverviewIsClosing()||desktopReveal!=DesktopReveal::None)return;
        if(NativeSwitchPending())return;
        const bool taskbar=IsOverviewTaskbarWindow(focus)||RecentOverviewTaskbarInput();
        if(overviewTaskbarGesturePointer&&(taskbar||OverviewTaskbarGestureMoving()))return;
        if(taskbar){
            if(RecentOverviewTaskbarInput())AwaitOverviewTaskbar();
            return;
        }
        if(!RecentOverviewTaskbarInput()&&(overviewBrowsing||Now()<std::max(overviewFocusUntil,overviewSlideEnd+.20))){
            GUID desktop{};
            if(focus==GetShellWindow()||
               (SUCCEEDED(publicManager->GetWindowDesktopId(focus,&desktop))&&IsEqualGUID(desktop,overviewFocusDestination)))return;
        }
        if(ObserveOverviewTaskbarActivation(focus,false))return;
        openingWindow=interruptedOpeningWindow=pendingOpenWindow=nullptr;
        overviewExitAfterSlide=false;
        SetWindowPos(window,HWND_NOTOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE);
        RequestOverviewClose();
        std::fputs("OVERVIEW dismissed for external focus\n",logFile);
    }
    void CloseOverview(bool resumeHorizontal=false,bool completeAppOpen=false){
        overviewKeyboardMotion=false;
        if(overviewOverPendingDesktop&&overviewTimeline&&NativeSwitchPending())resumeHorizontal=true;
        overviewOverPendingDesktop=false;

        if(upper){upper->CancelAppDrag(false);upper->CancelDesktopDrag();upper->UpdateGlassGlow({});upper->SetAppHover(-1);}
        if(secondaryWindow&&GetCapture()==secondaryWindow)ReleaseCapture();
        if(resumeHorizontal){
            timeline=std::make_unique<CompositorTimeline>(*overviewTimeline);
            animationEnd=overviewSlideEnd;
        }
        const bool wasDraggingDesktop=desktopDragging;
        pressedDesktop=-1;desktopDragging=false;dockPressedApp=nullptr;
        CancelAppDrag(false);
        if(GetCapture()==window)ReleaseCapture();
        const bool didRestore=revealCommitted&&desktopReveal==DesktopReveal::Restore&&!displaySuspended;
        const bool reversed=std::exchange(reversingExclusive,false)&&!revealCommitted&&
            desktopReveal==DesktopReveal::Minimize&&overviewGoal==0.&&!displaySuspended&&!closing;
        const bool continueRestore=revealCommitted&&desktopReveal==DesktopReveal::Minimize&&deferredOverview.initial<0;
        FinishRevealHandoff();
        std::erase_if(revealSnapshots,[](const RevealSnapshot& saved){
            return !IsWindow(saved.window)||!IsIconic(saved.window);
        });
        ClearRevealEffects();
        if(revealDissolve){
            // Do not submit a full-opacity frame while disconnecting the finished scene.
            ShowWindow(window,SW_HIDE);
            if(secondaryWindow)ShowWindow(secondaryWindow,SW_HIDE);
            Check(overviewScene->SetEffect(nullptr),"reset completed reveal opacity");
            revealDissolve.Reset();
        }
        revealCoverUntil=revealSettledAt=revealDissolveEnd=0.;
        const HWND requested=completeAppOpen?openingWindow:nullptr;
        if(intensiveLogging&&!requested&&(openingWindow||interruptedOpeningWindow))
            TraceOverviewOpen("cancelled-before-handoff");
        const HWND activate=MatchesOverviewOpen(requested,selected)?requested:nullptr;
        if(fullscreenReturn&&selected>=0&&selected<static_cast<int>(desktops.ids.size())&&
           IsEqualGUID(fullscreenReturn->desktop,desktops.ids[selected])){
            if(requested||desktopReveal==DesktopReveal::Minimize)fullscreenReturn.reset();
            else nextFullscreenCheck=0.;
        }
        openingWindow=interruptedOpeningWindow=nullptr;
        if(pendingNewTile>=0){
            Check(dockTiles[pendingNewTile]->SetEffect(nullptr),"finish hidden tile before closing overview");
            pendingNewTile=-1;
        }
        FinishRename(false);
        KillTimer(window,2);KillTimer(window,3);KillTimer(window,4);StopScroll(5);StopScroll(6);
        ReleaseRetiringDockTile();
        KillTimer(window,10);
        glowFrameScheduled=false;glowPointer.reset();glowFade={};glowFadeAt=0.;
        if(glassGlowOpacity)Check(glassGlowOpacity->SetOpacity(0.f),"hide cached overview glow");
        const bool restoring=activate&&IsIconic(activate);
        if(restoring&&overviewRestore.window!=activate){
            ReleaseWindowTransitions(overviewRestore);
            overviewRestore=SuppressWindowTransitions(activate);
            overviewRestoreUntil=Now()+.65;
            const bool submitted=RestoreWithoutAnimation(activate);
            if(!submitted)ShowWindowAsync(activate,SW_RESTORE);
            std::fprintf(logFile,"OVERVIEW RESTORE submitted=%d fallback=%d transitions_suppressed=%d\n",
                submitted,!submitted,overviewRestore.restoreTransitions);
            std::fflush(logFile);
        }
        if(!resumeHorizontal){
            ShowWindow(window,SW_HIDE);
            ResetFullscreenBottom();
            RemoveDepartureCover();
            if(secondaryWindow){ShowWindow(secondaryWindow,SW_HIDE);if(upper)upper->ResetFullscreenBottom();}
        }
        if(revealBottom){
            SetWindowPos(window,nullptr,0,0,width,height+fullscreenBottom,SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOMOVE);
            revealBottom=0;
        }
        RestoreCompactPages();
        if(!overviewPilot)SetWindowLongPtrW(window,GWL_EXSTYLE,GetWindowLongPtrW(window,GWL_EXSTYLE)|WS_EX_NOACTIVATE);
        if(upper){upper->overviewVisible=false;upper->StopScroll(6);upper->SetDockHover(-1);}
        overviewVisible=overviewDragging=overviewBrowsing=false;overviewProgress=overviewGoal=0;
        verticalVelocity=verticalResidual=0.;
        overviewFocusUntil=overviewTaskbarUntil=overviewTaskbarHoverAt=0.;
        fullscreenExitAt=0.;overviewFullscreen=nullptr;
        overviewEntryForeground=overviewTaskbarMinimizing=nullptr;
        overviewUnderTaskbar=false;
        StopOverviewTaskbarMouse();
        if(upper&&upper->desktopReveal!=DesktopReveal::None){
            secondaryTarget->SetRoot(secondaryDesktopRoot.Get());secondaryOverviewRoot.Reset();
            upper.reset();upperRebuild=true;secondaryOverviewDesktop=-1;
        }
        if(desktopReveal!=DesktopReveal::None)overviewCacheDesktop=-1;
        settleAt=0.;desktopReveal=DesktopReveal::None;revealCommitted=false;
        overviewExitAfterSlide=false;
        pendingOpenWindow=nullptr;
        ClearOverviewSlideWallpaper();
        Check(target->SetRoot(sceneRoot.Get()),"restore desktop renderer");
        if(resumeHorizontal){
            PublishTrajectory(*timeline,root.Get());
            active=true;
        }else Check(device->Commit(),"restore desktop scene");
        if(wasDraggingDesktop||overviewCacheDesktop!=selected)overviewCacheDesktop=-1;
        overviewCacheUntil=Now()+2.5;
        pressedDesktop=-1;selectedCard=-1;overviewSlideEnd=0;
        desktopDragging=false;dockSlideUntil=0;
        PublishOverview();
        if(activate&&IsWindow(activate)){
            // The idle desktop scene was captured before the chosen app rose.
            sceneLayoutStale=dirty=true;
            if(RestorePresented(activate)&&OverviewAppOnCurrentDesktop(activate)&&!OverviewAppFocused(activate))
                SetForegroundWindow(activate);
            const HWND observed=GetForegroundWindow();
            const bool focused=OverviewAppFocused(activate);
            if(focused)ObserveDesktopForeground(activate);
            else{
                LASTINPUTINFO input{sizeof(input)};
                if(GetLastInputInfo(&input)){
                    restoringWindow=activate;
                    GetWindowThreadProcessId(activate,&restoringProcess);
                    restoreForeground=observed;
                    restoreInputTick=input.dwTime;
                    restoreDeadline=Now()+(restoring?.65:.18);
                }
            }
            std::fprintf(logFile,"OVERVIEW OPEN WINDOW focused=%d pending=%d\n",focused,restoringWindow==activate);
            std::fflush(logFile);
        }
        if(reversed&&!requested&&!deferredOverview.waiting&&selected==desktops.Current())ReturnExclusive();
        if(didRestore&&!deferredOverview.waiting&&!requested&&selected==desktops.Current()){
            DWORD pid=0;
            if(pendingGame&&IsEqualGUID(pendingGame->desktop,desktops.ids[selected])&&
                CanGestureRestore(pendingGame->window,revealEligibilityAt)){
                ReturnExclusive();
            }else if(revealFront&&!revealOrder.empty()&&revealOrder.front()==revealFront&&
                GetWindowThreadProcessId(revealFront,&pid)==revealFrontThread&&pid==revealFrontPid&&
                RestorePresented(revealFront)&&OverviewAppOnCurrentDesktop(revealFront)&&IsShellFocus(GetForegroundWindow()))
                SetForegroundWindow(revealFront);
        }
        if(deferredOverview.waiting)StartDeferredOverview(continueRestore);
        else if(!resumeHorizontal)AllowPostMotionCapture();
        if(standaloneOverview)PostMessageW(window,WM_CLOSE,0,0);
    }
    void ReleaseOverviewCache(){
        if(upper){
            ClearContinuation();upper->ClearContinuation();upper->StopScroll(6);
            if(secondaryTarget)secondaryTarget->SetRoot(secondaryDesktopRoot.Get());
            secondaryOverviewRoot.Reset();upper.reset();upperRebuild=true;
            secondaryOverviewDesktop=-1;
        }
        ClearOverviewSlideWallpaper();
        overviewWallpaperHost.Reset();
        revealDissolve.Reset();
        revealCoverUntil=revealSettledAt=revealDissolveEnd=0.;
        overviewCards.clear();overviewThumbnails.clear();retiringOverviewThumbnails.clear();
        overviewScene.Reset();overviewScrim.Reset();selectionFrame.Reset();
        for(auto& edge:selectionEdges)edge.Reset();
        for(auto& scale:selectionScales)scale.Reset();
        for(auto& corner:selectionCorners)corner.Reset();
        for(auto& scale:cornerScales)scale.Reset();
        overviewStrip.Reset();desktopDock.Reset();dockHighlight.Reset();dockDropMarker.Reset();overviewTimeline.reset();
        glassGlowHost.Reset();glassGlow.Reset();glassGlowOpacity.Reset();
        emptyPageLabels.clear();
        dockEdgeOpacity.clear();
        dockCaptions.clear();dockMinimizedCounts.clear();
        dockPreviewWork.clear();dockPreviewNext=0;
        dockTileMotion.assign(desktops.ids.size(),{});
        appCloseButton.Reset();appCloseOpacity.Reset();
        desktopTiles.clear();dockTiles.clear();dockAppHits.clear();dockPressedApp=nullptr;
        dockContent.Reset();dockClose.Reset();
        dockCloseOpacity.Reset();newDesktopVisual.Reset();overviewPages.clear();overviewPageClips.clear();
        compactPage=compactSlot=-1;overviewCacheDesktop=-1;
    }
    void RestoreCompactPages(){
        if(compactPage<0)return;
        if(upper)upper->RestoreCompactPages();
        Check(overviewPages[compactPage]->SetOffsetX(static_cast<float>(compactPage*width)),"restore destination page position");
        Check(overviewPages[compactSlot]->SetOffsetX(static_cast<float>(compactSlot*width)),"restore neighboring page position");
        overviewTimeline=std::make_unique<CompositorTimeline>(Now(),-selected*width);
        Check(overviewStrip->SetOffsetX(static_cast<float>(-selected*width)),"align compact transition");
        if(dockHighlight)Check(dockHighlight->SetOffsetX(static_cast<float>(desktopTiles[selected].left-3)),
            "align outline after compact transition");
        compactPage=compactSlot=-1;
        Check(device->Commit(),"finish compact app transition");
    }
    bool BrowseOverview(int step,bool exitAfter=false,bool compact=false,bool shellAlreadySwitched=false){
        if(OverviewIsClosing()||overviewOverPendingDesktop||pressedDesktop>=0||(upper&&upper->pressedDesktop>=0))return false;
        StartCarry();if(upper)upper->StartCarry();
        if((pressedApp>=0&&!Carrying())||(upper&&upper->pressedApp>=0&&!upper->Carrying()))return false;
        SetAppHover(-1);
        FinishRename(false);
        RestoreCompactPages();
        pendingOpenWindow=nullptr;overviewExitAfterSlide=false;
        const int next=std::clamp(selected+step,0,static_cast<int>(desktops.ids.size())-1);
        if(next==selected){if(exitAfter)RequestOverviewClose();return false;}
        overviewFocusDestination=desktops.ids[next];overviewFocusUntil=Now()+.20;
        const double started=Now();
        const int origin=selected;
        const HRESULT switched=(shellAlreadySwitched||RequestNativeDesktop(next))?S_OK:E_FAIL;
        if(intensiveLogging)
            std::fprintf(logFile,"OVERVIEW SWITCH tick=%llu from=%d target=%d exit=%d compact=%d submit_ms=%.1f hr=%08lx\n",
                static_cast<unsigned long long>(GetTickCount64()),origin,next,exitAfter,compact,
                (Now()-started)*1000.,static_cast<unsigned long>(switched));
        if(FAILED(switched)){
            overviewFocusUntil=0.;
            std::fprintf(logFile,"OVERVIEW SWITCH DECLINED to=%d hr=%08lx\n",next,static_cast<unsigned long>(switched));
            dirty=true;
            Animate(-selected*width,.24,.016,true,true);
            return false;
        }
        selected=next;
        ScheduleTrayCheck();
        overviewFullscreen=TopFullscreen(selected);
        if(!NativeSwitchPending())RefreshOverviewTray(overviewFullscreen);
        StopScroll(6);gridScrollGoal=gridScroll[selected];gridScrollSpeed=0.;
        KeepDesktopInView(true);
        overviewDragging=false;
        overviewGoal=1.;
        if(overviewProgress<1.){
            verticalFrameAt=Now();
            SetTimer(window,2,12,nullptr);
        }else KillTimer(window,2);
        selectedCard=-1;
        SetAppHover(-1);
        if(glowPointer){
            const POINT pointer=*glowPointer;
            UpdateGlassGlow(pointer,OverviewGlowStrength(pointer,DesktopTileAt(pointer),-1));
        }
        if(selectionFrame)Check(selectionFrame->SetOffsetX(static_cast<float>(-2*width)),"hide window selection");
        RenderOverview(overviewProgress,false);
        int destinationSlot=selected;
        if(compact){
            const int visiblePage=std::clamp(static_cast<int>(std::lround(-overviewTimeline->At(Now()+.016).x/width)),
                0,static_cast<int>(overviewPages.size())-1);
            if(std::abs(selected-visiblePage)>1){
                compactPage=selected;
                compactSlot=visiblePage+(selected>visiblePage?1:-1);
                destinationSlot=compactSlot;
                if(upper&&upper->overviewPages.size()==overviewPages.size()){
                    auto& u=*upper;u.compactPage=compactPage;u.compactSlot=compactSlot;
                    u.overviewPages[compactPage]->SetOffsetX(float(compactSlot*u.width));
                    u.overviewPages[compactSlot]->SetOffsetX(float(compactPage*u.width));
                }
                Check(overviewPages[compactPage]->SetOffsetX(static_cast<float>(compactSlot*width)),"bring destination one screen away");
                Check(overviewPages[compactSlot]->SetOffsetX(static_cast<float>(compactPage*width)),"move skipped page aside");
            }
            std::fprintf(logFile,"OVERVIEW APP SLIDE from_visible=%d desktop=%d visual_slot=%d\n",visiblePage,selected,destinationSlot);
            std::fflush(logFile);
        }
        if(compactPage>=0&&dockHighlight&&desktopTiles.size()>1){
            const auto from=desktopTiles.front().left-3+DockHighlightScale()*overviewTimeline->At(Now()).x;
            const auto to=desktopTiles[selected].left-3;
            auto animation=UiCurve(static_cast<float>(from),static_cast<float>(to),.38);
            Check(dockHighlight->SetOffsetX(animation.Get()),"glide outline to compact transition destination");
        }
        Animate(-destinationSlot*width,.38,.016,true,true);
        overviewExitAfterSlide=exitAfter;
        if(exitAfter)SetTimer(window,2,12,nullptr);
        dirty=true;
        std::fprintf(logFile,"OVERVIEW DESKTOP index=%d\n",selected);
        std::fflush(logFile);
        return true;
    }
    POINT DockTileOffset(int index,double now) const {
        if(index<0||index>=static_cast<int>(dockTileMotion.size()))return {};
        const auto& slide=dockTileMotion[index];
        if(!slide.started||now-slide.started>=slide.x.seconds)return {};
        const auto elapsed=std::max(0.,now-slide.started);
        return {static_cast<LONG>(std::lround(slide.x.Value(elapsed)-desktopTiles[index].left)),
                static_cast<LONG>(std::lround(slide.y.Value(elapsed)))};
    }
    int DesktopTileAt(POINT p,bool includeCaption=false) const {
        if(overviewProgress<.98||p.x<dockLeft||p.x>=dockRight)return -1;
        p=DockPoint(p);
        const double now=Now();
        for(int i=static_cast<int>(desktopTiles.size())-1;i>=0;--i){
            auto bounds=desktopTiles[i];
            const auto offset=DockTileOffset(i,now);
            OffsetRect(&bounds,offset.x,offset.y);
            if(includeCaption)bounds.top-=DockTitleHeight;
            if(PtInRect(&bounds,p))return i;
        }
        return -1;
    }
    HWND DockAppAt(POINT point,int desktop) const {
        if(desktop<0||desktop>=static_cast<int>(desktopTiles.size())||point.x<dockLeft||point.x>=dockRight)
            return nullptr;
        point=DockPoint(point);
        const auto& tile=desktopTiles[desktop];
        const double now=Now();
        const auto offset=DockTileOffset(desktop,now);
        point.x-=tile.left+offset.x;point.y-=tile.top+offset.y;
        if(point.x<0||point.y<0||point.x>=tile.right-tile.left||point.y>=tile.bottom-tile.top)return nullptr;
        HWND visible=nullptr;
        for(const auto& hit:dockAppHits){
            if(hit.desktop!=desktop||now<hit.readyAt||!PtInRect(&hit.pixels,point)||
               !IsWindow(hit.source)||IsIconic(hit.source))continue;
            if(hit.front)return hit.source;
            visible=hit.source;
        }
        return visible;
    }
    bool InDesktopTileGap(POINT p) const {
        if(overviewProgress<.98||p.x<dockLeft||p.x>=dockRight)return false;
        p=DockPoint(p);
        const double now=Now();
        for(int i=1;i<static_cast<int>(desktopTiles.size());++i){
            auto left=desktopTiles[i-1],right=desktopTiles[i];
            const auto leftOffset=DockTileOffset(i-1,now),rightOffset=DockTileOffset(i,now);
            OffsetRect(&left,leftOffset.x,leftOffset.y);
            OffsetRect(&right,rightOffset.x,rightOffset.y);
            if(left.right<=p.x&&p.x<right.left&&p.y>=std::max(left.top,right.top)&&
               p.y<std::min(left.bottom,right.bottom))
                return true;
        }
        return false;
    }
    int DragSlotAt(POINT p) const {
        if(p.y<desktopTiles.front().top-30||p.y>desktopTiles.front().bottom+26)return -1;
        p.x=std::clamp(p.x,dockLeft,dockRight-1);
        p=DockPoint(p);
        for(int i=0;i<static_cast<int>(desktopTiles.size());++i){
            RECT target=desktopTiles[i];
            InflateRect(&target,6,30);
            if(PtInRect(&target,p))return i;
        }
        return -1;
    }
    bool carryRelease=false;
    double carryAt=0;
    POINT carryPoint{};
    bool Carrying() const {return pressedApp>=0&&appDragging&&!appReturnStarted&&!appDropStarted;}
    void StartCarry(){
        if(pressedApp>=0&&!appDragging&&!appReturnStarted&&!appDropStarted)TrackAppDrag(appPointer,true);
    }
    void TrackAppDrag(POINT pointer,bool lift=false){
        if(appDropStarted>0.)return;
        appPointer=pointer;
        if(pressedApp<0)return;
        auto& card=overviewCards[pressedApp];
        if(appDragging||(!lift&&std::abs(pointer.x-appPress.x)+std::abs(pointer.y-appPress.y)<9))return;
        appDragging=true;appDragFactor=1.;
        SetPropW(MainView()->window,L"Flow.CardHeld",HANDLE(1));
        StopScroll(5);StopScroll(6);
        dockScrollGoal=dockScroll;dockScrollSpeed=0.;
        appDragX=card.to.left-work.left;
        appDragY=card.to.top-work.top-gridScroll[card.desktop];
        appDragBounds={appDragX,appDragY,(card.to.right-card.to.left)/double(card.from.right-card.from.left)};
        Check(card.slot->RemoveVisual(card.visual.Get()),"lift app from grid");
        Check(overviewScene->AddVisual(card.visual.Get(),FALSE,nullptr),"raise dragged app");
        if(card.title){
            Check(card.slot->RemoveVisual(card.title.Get()),"lift app title from grid");
            Check(overviewScene->AddVisual(card.title.Get(),FALSE,nullptr),"raise dragged app title");
        }
        SetDockHover(-1);
        SetAppHover(-1);
        UpdateGlassGlow({});
        SetTimer(window,8,12,nullptr);
    }
    void PaintDraggedApp(OverviewCard& card,DragBounds bounds,float labelOpacity=1.f){
        appDragBounds=bounds;ContinueDrag(card,bounds);
        const float scale=static_cast<float>(bounds.scale);
        SetOverviewCardScale(card,scale,scale);
        SetPreviewResolution(card.resolution,scale,card.from,card.to);
        Check(card.visual->SetOffsetX(static_cast<float>(bounds.x)),"position dragged app x");
        Check(card.visual->SetOffsetY(static_cast<float>(bounds.y)),"position dragged app y");
        if(card.title){
            Check(card.title->SetOffsetX(static_cast<float>(bounds.x)),"position dragged app title x");
            Check(card.title->SetOffsetY(static_cast<float>(bounds.y-CaptionLift)),"position dragged app title y");
            Check(card.titleOpacity->SetOpacity(labelOpacity),"fade dragged app title");
        }
    }
    void ReturnAppDrag(){
        carryRelease=false;RemovePropW(MainView()->window,L"Flow.CardHeld");
        if(!appDragging){CancelAppDrag();return;}
        if(appReturnStarted==0.){
            appReturnFrom=appDragBounds;appReturnStarted=Now();
            appDropStarted=0.;appDropDesktop=-1;
            ShowDockDrop(-1);
        }
        if(GetCapture()==window)ReleaseCapture();
    }
    void GrabReturningApp(POINT pointer){
        auto& card=overviewCards[pressedApp];
        const double scale=(card.to.right-card.to.left)/double(card.from.right-card.from.left);
        const double x=card.to.left-work.left,y=card.to.top-work.top-gridScroll[card.desktop];
        const double grabX=(pointer.x-appDragBounds.x)*scale/appDragBounds.scale;
        const double grabY=(pointer.y-appDragBounds.y)*scale/appDragBounds.scale;
        appPress={static_cast<LONG>(std::lround(x+grabX)),static_cast<LONG>(std::lround(y+grabY))};
        appDragFactor=appDragBounds.scale/scale;
        appDragX=appDragBounds.x-grabX*(1.-appDragFactor);
        appDragY=appDragBounds.y-grabY*(1.-appDragFactor);
        appPointer=pointer;appReturnStarted=0.;
        SetCapture(window);
    }
    void TickAppDrag(){
        if(carryRelease){
            auto& main=*MainView();
            if(main.overviewBrowsing||main.NativeSwitchPending()||Now()<main.overviewSlideEnd){
                if(Now()-carryAt>2.5)ReturnAppDrag();
                return;
            }
            carryRelease=false;
            FinishAppDrag(carryPoint);return;
        }
        if(pressedApp>=0&&!appDragging&&appClickStarted){
            if(Now()-appClickStarted<.045||(GetAsyncKeyState(VK_LBUTTON)&0x8000))return;
            POINT pointer{};
            if(GetCursorPos(&pointer)&&GetAncestor(WindowFromPoint(pointer),GA_ROOT)==window&&
               ScreenToClient(window,&pointer))
                FinishAppDrag(pointer);
            else CancelAppDrag();
            return;
        }
        if(!appDragging||pressedApp<0){KillTimer(window,8);return;}
        auto& card=overviewCards[pressedApp];
        if(appReturnStarted>0.){
            const double t=std::clamp((Now()-appReturnStarted)/.26,0.,1.);
            const double ease=1.-std::pow(1.-t,3.);
            const double p=overviewProgress*overviewProgress*(3.-2.*overviewProgress);
            const auto& a=card.from;const auto& b=card.to;
            const DragBounds target{
                a.left-work.left+p*(b.left-a.left),
                a.top-work.top+p*(b.top-a.top-gridScroll[card.desktop]),
                1.+p*((b.right-b.left)/double(a.right-a.left)-1.)};
            PaintDraggedApp(card,{std::lerp(appReturnFrom.x,target.x,ease),
                std::lerp(appReturnFrom.y,target.y,ease),std::lerp(appReturnFrom.scale,target.scale,ease)},static_cast<float>(p));
            if(t==1.)CancelAppDrag();
            else Check(device->Commit(),"animate dragged app back to its slot");
            return;
        }
        const double grabX=appPress.x-(card.to.left-work.left);
        const double grabY=appPress.y-(card.to.top-work.top-gridScroll[card.desktop]);
        if(appDropStarted>0.){
            auto& targetView=dropView?*dropView:*this;
            const auto& tile=targetView.desktopTiles[appDropDesktop];
            const double p=std::clamp((Now()-appDropStarted)/.23,0.,1.);
            const double eased=p*p*(3.-2.*p);
            const int tileW=tile.right-tile.left,tileH=tile.bottom-tile.top;
            auto pixels=DockPreviewPixels(appDropBounds,targetView.work,tileW,tileH);
            if(appDropMinimized){
                const auto badge=MinimizedBadgeBounds(tileW,tileH);
                const auto size=std::max(1L,std::min(42L,badge.right-badge.left));
                const auto center=(badge.left+badge.right)/2;
                pixels={center-size/2,badge.top,center+(size+1)/2,badge.bottom};
            }
            const auto offset=targetView.DockTileOffset(appDropDesktop,Now());
            const double endScale=std::max(1.,double(pixels.right-pixels.left))/(card.from.right-card.from.left);
            const double x=tile.left+offset.x+pixels.left-std::round(targetView.dockScroll)+targetView.work.left-work.left;
            const double y=tile.top+offset.y+pixels.top+targetView.work.top-work.top;
            PaintDraggedApp(card,{std::lerp(appDropStart.x,x,eased),std::lerp(appDropStart.y,y,eased),
                std::lerp(appDropStart.scale,endScale,eased)},static_cast<float>(1.-eased));
            Check(device->Commit(),"animate app into desktop");
            if(p==1.&&Now()-appDropStarted>=.26)CommitAppDrop();
            return;
        }
        const double x=card.to.left-work.left+appPointer.x-appPress.x;
        const double y=card.to.top-work.top-gridScroll[card.desktop]+appPointer.y-appPress.y;
        appDragX+=(x-appDragX)*.46;appDragY+=(y-appDragY)*.46;
        const double w=card.to.right-card.to.left,h=card.to.bottom-card.to.top;
        POINT local=appPointer;Renderer* over=AtPointer(local);
        if(over!=dropView){if(dropView)dropView->ShowDockDrop(-1);dropView=over;dockEntry=0;}
        const auto& tile=over->desktopTiles.front();
        bool inDock=local.y>=tile.top-DockTitleHeight&&local.y<=over->height&&local.x>=over->dockLeft-12&&local.x<=over->dockRight+12;
        if(!inDock)dockEntry=0;
        else{
            over->ScrollDockDuringDrag(local);
            if(!dockEntry)dockEntry=Now();
            if(Peer()&&Now()-dockEntry<.085)inDock=false;
        }
        const double dockFactor=std::min({.58,(tile.right-tile.left)*.78/w,(tile.bottom-tile.top)*.78/h});
        const double desired=inDock?dockFactor:1.065;
        if(std::abs(x-appDragX)<.05&&std::abs(y-appDragY)<.05&&std::abs(desired-appDragFactor)<.0001&&
            appDropDesktop==over->DesktopTileAt(local,true)&&!inDock&&!dockEntry)return;
        appDragFactor+=(desired-appDragFactor)*.24;
        const float scale=static_cast<float>(w/(card.from.right-card.from.left)*appDragFactor);
        PaintDraggedApp(card,{appDragX+grabX*(1.-appDragFactor),appDragY+grabY*(1.-appDragFactor),scale});
        appDropDesktop=over->DesktopTileAt(local,true);
        // Keep the marker visible between tiles. A drop still needs a tile.
        if(appDropDesktop>=0||!over->InDesktopTileGap(local))over->ShowDockDrop(appDropDesktop);
        Check(device->Commit(),"show app drag");
    }
    void CancelAppDrag(bool commit=true){ClearContinuation();
        if(pressedApp>=0)RemovePropW(MainView()->window,L"Flow.CardHeld");
        carryRelease=false;
        KillTimer(window,8);
        const int index=pressedApp;
        pressedApp=-1;
        appClickStarted=0.;
        if(appDragging&&index>=0){
            auto& card=overviewCards[index];
            Check(overviewScene->RemoveVisual(card.visual.Get()),"return dragged app to grid");
            Check(card.slot->AddVisual(card.visual.Get(),FALSE,nullptr),"restore app preview layer");
            if(card.title){
                Check(overviewScene->RemoveVisual(card.title.Get()),"return dragged app title to grid");
                Check(card.slot->AddVisual(card.title.Get(),FALSE,nullptr),"restore app title layer");
            }
            ShowDockDrop(-1);
        }
        appDragging=false;appDropDesktop=-1;appDropStarted=appReturnStarted=0.;
        if(index>=0&&commit)RenderOverview(overviewProgress);
        if(GetCapture()==window&&pressedDesktop<0)ReleaseCapture();
    }
    static RECT PlaceDroppedWindow(const RECT& bounds,const RECT& area,const RECT& tile,POINT cursor){
        const LONG w=bounds.right-bounds.left,h=bounds.bottom-bounds.top;
        if(w<=0||h<=0||w>area.right-area.left||h>area.bottom-area.top||IsRectEmpty(&tile))return bounds;
        const double x=std::clamp(double(cursor.x-tile.left)/(tile.right-tile.left),0.,1.);
        const double y=std::clamp(double(cursor.y-tile.top)/(tile.bottom-tile.top),0.,1.);
        const LONG left=std::clamp(std::lround(area.left+x*(area.right-area.left)-w*.5),area.left,area.right-w);
        const LONG top=std::clamp(std::lround(area.top+y*(area.bottom-area.top)-h*.5),area.top,area.bottom-h);
        return {left,top,left+w,top+h};
    }
    bool PointInsidePressedApp(POINT pointer){
        return pressedApp>=0&&AppCardAt(pointer,7.f)==pressedApp;
    }
    void FinishAppDrag(POINT pointer){
        const int index=pressedApp;
        if(index<0||appDropStarted>0.||appReturnStarted>0.)return;
        const HWND source=overviewCards[index].source;
        const bool moved=appDragging;
        POINT local=pointer;auto& destinationView=*AtPointer(local);
        const int destination=destinationView.DesktopTileAt(local,true);
        const int from=overviewCards[index].desktop;
        if(!moved){
            const bool overCard=PointInsidePressedApp(pointer)||
                std::abs(pointer.x-appPress.x)+std::abs(pointer.y-appPress.y)<=8;
            CancelAppDrag();
            if(overCard)MainView()->OpenOverviewApp(source,from);
            return;
        }
        auto& main=*MainView();
        RemovePropW(main.window,L"Flow.CardHeld");
        if(main.overviewBrowsing||main.NativeSwitchPending()||Now()<main.overviewSlideEnd){
            carryPoint=pointer;carryRelease=true;carryAt=Now();
            if(GetCapture()==window)ReleaseCapture();
            return;
        }
        const POINT screen{pointer.x+work.left,pointer.y+work.top};
        const bool changed=main.selected!=from;
        const bool across=&destinationView!=this;
        if((destination<0||destination==main.selected)&&(changed||across)){
            if(!IsWindow(source)||main.desktops.Current()!=main.selected){ReturnAppDrag();return;}
            auto& card=overviewCards[index];
            const LONG x=work.left+std::lround(appDragBounds.x),y=work.top+std::lround(appDragBounds.y);
            RECT start{x,y,x+LONG(std::lround((card.from.right-card.from.left)*appDragBounds.scale)),
                y+LONG(std::lround((card.from.bottom-card.from.top)*appDragBounds.scale))};
            if(changed&&!main.MoveOverviewWindow(source,main.selected)){ReturnAppDrag();return;}
            bool moved=across&&main.MoveOverviewWindowToMonitor(source,screen);
            if(!changed&&!moved){ReturnAppDrag();return;}
            CancelAppDrag(false);
            main.ReflowOverview(source,start);
            std::fprintf(logFile,"CARRY landed from=%d to=%d monitor=%d\n",from,main.selected,moved);std::fflush(logFile);
            return;
        }
        if(destination<0||destination==from||!IsWindow(source)||desktops.IsPinned(source)){ReturnAppDrag();return;}
        StopScroll(5);
        dockScrollGoal=dockScroll;dockScrollSpeed=0.;
        dropView=&destinationView;
        auto tile=dropView->desktopTiles[destination];
        const auto offset=dropView->DockTileOffset(destination,Now());
        OffsetRect(&tile,offset.x,offset.y);
        const auto& card=overviewCards[index];
        appDropBounds=card.from;
        appDropMinimized=IsIconic(source)!=FALSE;
        if(!appDropMinimized&&!IsZoomed(source)&&!IsFullscreenWindow(source))
            appDropBounds=PlaceDroppedWindow(card.from,dropView->work,tile,dropView->DockPoint(local));
        appDropStart=appDragBounds;
        appDropDesktop=destination;
        appDropStarted=Now();
        std::fprintf(logFile,"OVERVIEW DROP ANIMATION from=%d to=%d\n",from,destination);std::fflush(logFile);
    }
    void CommitAppDrop(){
        const HWND source=overviewCards[pressedApp].source;
        const int destination=appDropDesktop;
        auto* owner=MainView();
        if(!owner->MoveOverviewWindow(source,destination,&appDropBounds)){
            ReturnAppDrag();
            return;
        }
        auto* landing=dropView?dropView:this;
        owner->dockLandingSource=landing->dockLandingSource=source;
        owner->dockLandingPreviewReady=landing->dockLandingPreviewReady=false;
        CancelAppDrag(false);
        owner->ReflowOverview();
        owner->dockLandingSource=landing->dockLandingSource=nullptr;
        landing->ConfirmDrop(source,destination);
    }
    void ConfirmDrop(HWND source,int destination){
        std::fprintf(logFile,"OVERVIEW DROP HANDOFF desktop=%d minimized=%d live_preview=%d\n",
            destination,IsIconic(source)!=FALSE,dockLandingPreviewReady);
        std::fflush(logFile);
        if(dockDropMarker&&destination<static_cast<int>(desktopTiles.size())){
            ShowDockDrop(destination);
            ComPtr<IDCompositionAnimation> pulse;
            Check(device->CreateAnimation(&pulse),"create desktop drop confirmation");
            const auto rise=DropConfirmRise(),fade=DropConfirmFade();
            Check(pulse->AddCubic(0,static_cast<float>(rise.x),0,static_cast<float>(rise.Quadratic()),
                static_cast<float>(rise.Cubic())),"lift drop confirmation opacity");
            Check(pulse->AddCubic(rise.seconds,static_cast<float>(fade.x),0,static_cast<float>(fade.Quadratic()),
                static_cast<float>(fade.Cubic())),"fade desktop drop confirmation");
            Check(pulse->End(rise.seconds+fade.seconds,0.f),"finish desktop drop confirmation");
            Check(dockDropOpacity->SetOpacity(pulse.Get()),"show desktop drop confirmation");
            dockDropConfirmAt=Now();
            markedDock=-1;
            dockDropFade={};
            Check(device->Commit(),"submit desktop drop confirmation");
        }
    }
    bool MoveOverviewWindow(HWND source,int destination,const RECT* dropBounds=nullptr){
        if(!IsWindow(source)||destination<0||destination>=static_cast<int>(desktops.desktops.size()))return false;
        const auto item=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& entry){return entry.window==source;});
        if(item==overviewSources.end()||item->desktop<0||item->desktop==destination||desktops.IsPinned(source))return false;
        const int from=item->desktop;
        ComPtr<MotionAppView> view;
        BOOL allowed=FALSE;
        HRESULT result=desktops.views->GetViewForHwnd(source,&view);
        if(SUCCEEDED(result))result=desktops.manager->CanMove(view.Get(),&allowed);
        if(SUCCEEDED(result)&&allowed)result=desktops.manager->MoveView(view.Get(),desktops.desktops[destination].Get());
        else if(SUCCEEDED(result))result=E_ACCESSDENIED;
        std::fprintf(logFile,"OVERVIEW MOVE APP from=%d to=%d hr=%08lx\n",from,destination,static_cast<unsigned long>(result));
        std::fflush(logFile);
        if(FAILED(result))return false;
        CancelSourceScan();
        overviewCacheDesktop=-1;
        preparedOverviewPreviews.erase(source);
        for(auto& preview:switchPreviews)
            if(IsEqualGUID(preview.desktop,desktops.ids[from])||IsEqualGUID(preview.desktop,desktops.ids[destination]))
                preview.invalidated=true;
        if(dropBounds&&!EqualRect(&item->bounds,dropBounds)&&!IsIconic(source)&&!IsZoomed(source)&&
           !IsFullscreenWindow(source)){
            // Move only the position. Recheck state after the desktop move because
            // another process may have maximized or minimized in the meantime.
            if(SetWindowPos(source,nullptr,dropBounds->left,dropBounds->top,0,0,
                SWP_NOSIZE|SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_ASYNCWINDOWPOS)){
                const auto dx=dropBounds->left-item->bounds.left,dy=dropBounds->top-item->bounds.top;
                OffsetRect(&item->bounds,dx,dy);
            }
        }
        item->desktop=destination;
        item->minimized=IsIconic(source)!=FALSE;
        gestureMinimized.erase(source);
        lastWindowSetChange=Now();
        dirty=true;sceneLayoutStale=true;
        return true;
    }
    ComPtr<IDCompositionAnimation> UiCurve(float from,float to,double duration){
        const NativeCurve curve{from,0,to,duration};
        ComPtr<IDCompositionAnimation> animation;
        Check(device->CreateAnimation(&animation),"create overview UI curve");
        Check(animation->AddCubic(0,from,0,static_cast<float>(curve.Quadratic()),
            static_cast<float>(curve.Cubic())),"ease overview UI curve");
        Check(animation->End(duration,to),"finish overview UI curve");
        return animation;
    }
    struct Position{HWND source;int desktop;RECT box;};
    std::vector<Position> BeforeReflow(HWND held,RECT start){
        std::vector<Position> result;
        for(const auto& card:overviewCards){
            if(card.source==held||card.desktop!=selected)continue;
            RECT r=card.to;OffsetRect(&r,0,-LONG(gridScroll[card.desktop]));
            result.push_back({card.source,card.desktop,r});
        }
        if(held)result.push_back({held,selected,start});
        return result;
    }
    unsigned GlideGrid(const std::vector<Position>& previous,double started){
        constexpr double duration=OverviewReflowSeconds;
        
        unsigned moved=0;
        for(auto& card:overviewCards){
            if(card.desktop!=selected)continue;
            const auto old=std::find_if(previous.begin(),previous.end(),[&](const Position& p){
                return p.source==card.source&&p.desktop==card.desktop;
            });
            if(old==previous.end())continue;
            const float oldX=static_cast<float>(old->box.left-work.left),newX=static_cast<float>(card.to.left-work.left);
            const float oldY=static_cast<float>(old->box.top-work.top);
            const float newY=static_cast<float>(card.to.top-work.top-gridScroll[card.desktop]);
            const float oldWidth=static_cast<float>(old->box.right-old->box.left);
            const float newWidth=static_cast<float>(card.to.right-card.to.left);
            if(std::abs(oldX-newX)<.5f&&std::abs(oldY-newY)<.5f&&oldWidth==newWidth)continue;
            const float sourceWidth=static_cast<float>(card.from.right-card.from.left);
            card.reflowStarted=started;
            card.reflowX=oldX;card.reflowY=oldY;card.reflowWidth=oldWidth;
            auto x=UiCurve(oldX,newX,duration),y=UiCurve(oldY,newY,duration);
            auto scale=UiCurve(oldWidth/sourceWidth,newWidth/sourceWidth,duration);
            Check(card.visual->SetOffsetX(x.Get()),"glide app to grid column");
            Check(card.visual->SetOffsetY(y.Get()),"glide app to grid row");
            ComPtr<IDCompositionScaleTransform> reflowScale;
            Check(device->CreateScaleTransform(&reflowScale),"create animated reflow scale");
            Check(reflowScale->SetScaleX(scale.Get()),"ease reflow width");
            Check(reflowScale->SetScaleY(scale.Get()),"ease reflow height");
            Check(card.visual->SetTransform(reflowScale.Get()),"animate app preview reflow scale");
            if(card.title){
                auto captionY=UiCurve(oldY-CaptionLift,newY-CaptionLift,duration);
                Check(card.title->SetOffsetX(x.Get()),"move caption horizontally");
                Check(card.title->SetOffsetY(captionY.Get()),"move caption vertically");
            }
            ++moved;
        }
        appReflowUntil=moved?started+duration:0.;
        return moved;
    }
    void ReflowOverview(HWND held=nullptr,RECT start={}){
        if(!overviewVisible||OverviewIsClosing())return;
        if(overviewProgress<.98){BuildOverview();return;}
        auto previous=BeforeReflow(held,start);
        auto other=upper?upper->BeforeReflow(held,start):std::vector<Position>{};
        const double previousDockScroll=dockScroll;
        preserveDockScroll=true;BuildOverview(true);preserveDockScroll=false;
        RenderOverview(1.,false);
        const double at=Now();
        unsigned moved=GlideGrid(previous,at);
        if(upper){
            moved+=upper->GlideGrid(other,at);
            appReflowUntil=std::max(appReflowUntil,upper->appReflowUntil);
        }
        Check(device->Commit(),"submit app grid reflow");
        std::fprintf(logFile,"OVERVIEW APP REFLOW moved=%u dock=%.1f->%.1f\n",moved,previousDockScroll,dockScroll);
        std::fflush(logFile);
    }
    static constexpr double AppCloseDuration=.24;
    bool closingAppMorph=true;
    void AnimateAppCloseCard(const OverviewCard& card,bool returning){
        const double duration=returning?.18:AppCloseDuration;
        auto opacity=UiCurve(returning?0.f:1.f,returning?1.f:0.f,duration);
        const float closedScale=closingAppMorph?.86f:.96f;
        auto scale=UiCurve(returning?closedScale:1.f,returning?1.f:closedScale,duration);
        ComPtr<IDCompositionEffectGroup> effect;
        ComPtr<IDCompositionScaleTransform> transform;
        Check(device->CreateEffectGroup(&effect),"create app close opacity");
        Check(effect->SetOpacity(opacity.Get()),"fade app close card");
        Check(card.slot->SetEffect(effect.Get()),"attach app close opacity");
        Check(device->CreateScaleTransform(&transform),"create app close scale");
        Check(transform->SetCenterX((card.to.left+card.to.right)*.5f-work.left),"center app close x");
        Check(transform->SetCenterY((card.to.top+card.to.bottom)*.5f-work.top-static_cast<float>(gridScroll[card.desktop])),"center app close y");
        Check(transform->SetScaleX(scale.Get()),"animate app close width");
        Check(transform->SetScaleY(scale.Get()),"animate app close height");
        Check(card.slot->SetTransform(transform.Get()),"attach app close scale");
        Check(device->Commit(),"submit app close animation");
    }
    void BeginAppClose(int index){
        if(closingApp||index<0||index>=static_cast<int>(overviewCards.size()))return;
        const auto& card=overviewCards[index];
        if(!IsWindow(card.source))return;
        closingAppMorph=morphAnimations;
        closingApp=card.source;
        closingAppThread=GetWindowThreadProcessId(closingApp,&closingAppProcess);
        closeRequestSent=false;
        closingAppReturnEnd=0.;
        closingAppUntil=Now()+2.;
        SetAppHover(-1);
        AnimateAppCloseCard(card,false);
        SetTimer(window,9,static_cast<UINT>(AppCloseDuration*1000)+22,nullptr);
    }
    void SendAppClose(){
        KillTimer(window,9);
        if(!closingApp||closeRequestSent)return;
        closeRequestSent=true;
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(closingApp,&process);
        const bool sent=thread&&thread==closingAppThread&&process==closingAppProcess&&PostMessageW(closingApp,WM_CLOSE,0,0);
        if(!sent)closingAppUntil=Now();
        std::fprintf(logFile,"OVERVIEW APP CLOSE posted=%d\n",sent);std::fflush(logFile);
    }
    void UpdateClosingApp(double now){
        if(!closingApp)return;
        if(!IsWindow(closingApp)||(!IsWindowVisible(closingApp)&&!IsIconic(closingApp))){
            closingApp=nullptr;
            closingAppReturnEnd=0.;
            dirty=true;
        }else if(closingAppReturnEnd&&now>=closingAppReturnEnd){
            for(auto& card:overviewCards)if(card.source==closingApp){
                Check(card.slot->SetTransform(static_cast<IDCompositionTransform*>(nullptr)),"reset returned app scale");
                Check(card.slot->SetEffect(card.viewportOpacity.Get()),"reset returned app opacity");
            }
            closingApp=nullptr;
            closingAppReturnEnd=0.;
            Check(device->Commit(),"settle app close return");
        }else if(!closingAppReturnEnd&&closeRequestSent&&now>=closingAppUntil){
            for(const auto& card:overviewCards)if(card.source==closingApp)AnimateAppCloseCard(card,true);
            closingAppReturnEnd=now+.20;
            std::fputs("OVERVIEW APP CLOSE returned unclosed card\n",logFile);
        }
    }
    void SetAppHover(int index){
        if(!appCloseButton||hoveredApp==index)return;
        hoveredApp=index;
        if(index>=0){
            const auto& card=overviewCards[index];
            const LONG right=card.to.right-work.left;
            const LONG top=card.to.top-work.top-static_cast<LONG>(gridScroll[card.desktop]);
            appCloseBounds={right-40,top+6,right-6,top+32};
            Check(appCloseButton->SetOffsetX(static_cast<float>(appCloseBounds.left)),"place app close button x");
            Check(appCloseButton->SetOffsetY(static_cast<float>(appCloseBounds.top)),"place app close button y");
        }
        const double now=Now();
        const float from=static_cast<float>(appCloseFade.Value(now-appCloseFadeStarted));
        const float to=index>=0?1.f:0.f;
        appCloseFade={from,0,to,.13};
        appCloseFadeStarted=now;
        auto fade=UiCurve(from,to,.13);
        Check(appCloseOpacity->SetOpacity(fade.Get()),"fade app close control");
        Check(device->Commit(),"update app close control");
    }
    void MoveDesktopDrag(POINT p){
        dragPointer=p;
        const int index=pressedDesktop;
        const auto& tile=desktopTiles[index];
        const LONG dx=p.x-desktopPress.x,dy=p.y-desktopPress.y;
        if(!desktopDragging){
            if(std::abs(dx)<=8&&std::abs(dy)<=8)return;
            desktopDragging=true;
            dockTileMotion[index]={};
            UpdateGlassGlow({});
            Check(dockContent->RemoveVisual(dockTiles[index].Get()),"lift desktop from dock layer");
            Check(dockContent->AddVisual(dockTiles[index].Get(),FALSE,nullptr),"raise dragged desktop over dock");
            RaiseDockHighlight();
            dragSlotOffsets.assign(desktopTiles.size(),0.);
            SetTimer(window,4,16,nullptr);
            std::fprintf(logFile,"OVERVIEW DRAG BEGIN index=%d\n",index);std::fflush(logFile);
        }
        dragTarget=DragSlotAt(p);
        dragGoalX=desktopPressOffset.x+dx+dockScroll-dragScrollOrigin;
        dragGoalY=desktopPressOffset.y+20.*std::tanh(dy/28.);
        if(dragTarget>=0){
            const double slot=desktopTiles[dragTarget].left-tile.left;
            const double pull=.52*std::max(0.,1.-std::abs(slot-dragGoalX)/52.);
            dragGoalX+=(slot-dragGoalX)*pull;
            dragGoalY*=1.-pull;
        }
    }
    bool ScrollDockDuringDrag(POINT pointer){
        constexpr double dt=.016;
        constexpr double edgeZone=64.;
        double edgeSpeed=0;
        if(pointer.x<dockLeft+edgeZone)edgeSpeed=-520.*std::clamp((dockLeft+edgeZone-pointer.x)/edgeZone,0.,1.);
        if(pointer.x>dockRight-edgeZone)edgeSpeed=520.*std::clamp((pointer.x-dockRight+edgeZone)/edgeZone,0.,1.);
        const double remaining=edgeSpeed<0?dockScroll:dockScrollMax-dockScroll;
        edgeSpeed*=.38+.62*std::clamp(remaining/145.,0.,1.);
        const double next=std::clamp(dockScroll+edgeSpeed*dt,0.,dockScrollMax);
        if(next==dockScroll)return false;
        dockScroll=dockScrollGoal=next;
        PositionDockForScroll();
        UpdateDockEdgeFade();
        return true;
    }
    void TickDesktopDrag(){
        if(!desktopDragging||pressedDesktop<0){KillTimer(window,4);return;}
        constexpr double dt=.016,omega=24.;
        if(ScrollDockDuringDrag(dragPointer))MoveDesktopDrag(dragPointer);
        const double pitch=desktopTiles.front().right-desktopTiles.front().left+12;
        for(int i=0;i<static_cast<int>(desktopTiles.size());++i){
            if(i==pressedDesktop)continue;
            double shift=0;
            if(dragTarget>pressedDesktop&&i>pressedDesktop&&i<=dragTarget)shift=-pitch;
            if(dragTarget>=0&&dragTarget<pressedDesktop&&i>=dragTarget&&i<pressedDesktop)shift=pitch;
            const double difference=shift-dragSlotOffsets[i];
            if(std::abs(difference)<.15)continue;
            dragSlotOffsets[i]+=std::abs(difference)<.45?difference:difference*.27;
            Check(dockTiles[i]->SetOffsetX(static_cast<float>(desktopTiles[i].left+dragSlotOffsets[i])),"open desktop drop gap");
        }
        dragVisualX+=(dragGoalX-dragVisualX)*.48;
        dragVelocityY+=((dragGoalY-dragVisualY)*omega*omega-2*.72*omega*dragVelocityY)*dt;
        dragVisualY+=dragVelocityY*dt;
        desktopDragOffset=static_cast<LONG>(std::lround(dragVisualX));
        desktopDragY=static_cast<LONG>(std::lround(dragVisualY));
        const auto& tile=desktopTiles[pressedDesktop];
        Check(dockTiles[pressedDesktop]->SetOffsetX(static_cast<float>(tile.left+dragVisualX)),"drag desktop x");
        Check(dockTiles[pressedDesktop]->SetOffsetY(static_cast<float>(dragVisualY)),"spring desktop y");
        Check(device->Commit(),"show dragged desktop preview");
    }
    void RestoreDesktopDragSlots(int from){
        for(int i=0;i<static_cast<int>(dragSlotOffsets.size());++i){
            if(i==from)continue;
            SlideDockTile(i,static_cast<float>(desktopTiles[i].left+dragSlotOffsets[i]));
        }
        dragSlotOffsets.clear();
    }
    void CancelDesktopDrag(){
        const int index=pressedDesktop;
        pressedDesktop=-1;
        if(index<0)return;
        if(desktopDragging){
            desktopDragging=false;
            KillTimer(window,4);
            RestoreDesktopDragSlots(index);
            SlideDockTile(index,desktopTiles[index].left+desktopDragOffset,desktopDragY);
            ShowDockDrop(-1);
            Check(device->Commit(),"restore cancelled desktop drag");
        }
        if(GetCapture()==window)ReleaseCapture();
    }
    void ReorderOverview(int from,int to){
        if(from==to)return;
        const auto oldIds=desktops.ids;
        const auto oldTiles=desktopTiles;
        const double oldScroll=dockScroll;
        const double now=Now();
        const float outlineStart=reorderOutlineAt&&now-reorderOutlineAt<reorderOutline.seconds
            ?static_cast<float>(reorderOutline.Value(now-reorderOutlineAt))
            :static_cast<float>(oldTiles[selected].left-3);
        const float draggedX=static_cast<float>(desktopPress.x+desktopDragOffset);
        auto moved=desktops.desktops[from];
        const HRESULT result=desktops.manager->MoveDesktop(moved.Get(),static_cast<UINT>(to));
        if(FAILED(result)){
            if(desktopDragging){
                RestoreDesktopDragSlots(from);
                SlideDockTile(from,oldTiles[from].left+desktopDragOffset,desktopDragY);
                Check(device->Commit(),"restore declined desktop reorder");
            }
            std::fprintf(logFile,"OVERVIEW REORDER declined hr=%08lx\n",static_cast<unsigned long>(result));
            std::fflush(logFile);
            return;
        }
        desktops.Refresh();
        selected=desktops.Current();
        RemapOverviewSources(oldIds);
        overviewSlideEnd=0;dirty=true;sceneLayoutStale=true;
        preserveDockScroll=true;
        BuildOverview(true);
        preserveDockScroll=false;
        for(int i=0;i<static_cast<int>(desktopTiles.size());++i){
            const auto previous=std::find_if(oldIds.begin(),oldIds.end(),
                [&](const GUID& id){return IsEqualGUID(id,desktops.ids[i]);});
            if(previous==oldIds.end())continue;
            const int previousIndex=static_cast<int>(previous-oldIds.begin());
            const float start=desktopDragging&&previousIndex==from
                ? draggedX-static_cast<float>(desktopPress.x-oldTiles[from].left)
                : static_cast<float>(oldTiles[previousIndex].left+
                    (desktopDragging&&previousIndex<static_cast<int>(dragSlotOffsets.size())?dragSlotOffsets[previousIndex]:0.));
            SlideDockTile(i,start+static_cast<float>(dockScroll-oldScroll),desktopDragging&&previousIndex==from?static_cast<float>(desktopDragY):0.f);
        }
        if(dockHighlight){
            const float fromX=outlineStart+static_cast<float>(dockScroll-oldScroll);
            const float toX=static_cast<float>(desktopTiles[selected].left-3);
            reorderOutline={fromX,0,toX,.24};
            reorderOutlineAt=Now();
            auto outline=UiCurve(fromX,toX,reorderOutline.seconds);
            Check(dockHighlight->SetOffsetX(outline.Get()),"glide selected desktop outline through reorder");
        }
        dragSlotOffsets.clear();
        Check(device->Commit(),"animate reordered desktops");
        std::fprintf(logFile,"OVERVIEW REORDER from=%d to=%d selected=%d\n",from,to,selected);
        std::fflush(logFile);
    }
    void RemapOverviewSources(const std::vector<GUID>& oldIds){
        for(auto& source:overviewSources){
            if(source.desktop<0||source.desktop>=static_cast<int>(oldIds.size()))continue;
            const GUID id=oldIds[source.desktop];
            auto match=std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& candidate){return IsEqualGUID(id,candidate);});
            source.desktop=match==desktops.ids.end()?-1:static_cast<int>(match-desktops.ids.begin());
        }
    }
    static void ReleaseWindowTransitions(RevealCommit& request){
        DWORD process=0;
        if(request.restoreTransitions&&GetWindowThreadProcessId(request.window,&process)==request.thread&&
           process==request.process){
            const BOOL disabled=FALSE;
            DwmSetWindowAttribute(request.window,DWMWA_TRANSITIONS_FORCEDISABLED,&disabled,sizeof(disabled));
        }
        request={};
    }
    static RevealCommit SuppressWindowTransitions(HWND source){
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(source,&process);
        BOOL disabled=FALSE;
        bool restoreTransitions=false;
        const HRESULT query=thread?DwmGetWindowAttribute(source,DWMWA_TRANSITIONS_FORCEDISABLED,
            &disabled,sizeof(disabled)):E_HANDLE;
        HRESULT set=S_FALSE;
        if(SUCCEEDED(query)&&!disabled){
            const BOOL suppress=TRUE;
            set=DwmSetWindowAttribute(source,DWMWA_TRANSITIONS_FORCEDISABLED,&suppress,sizeof(suppress));
            restoreTransitions=SUCCEEDED(set);
        }
        std::fprintf(logFile,"WINDOW HANDOFF transitions_query=%08lx set=%08lx already_disabled=%d\n",
            static_cast<unsigned long>(query),static_cast<unsigned long>(set),disabled);
        return {source,thread,process,restoreTransitions};
    }
    static bool RestoreWithoutAnimation(HWND source){
        WINDOWPLACEMENT placement{sizeof(placement)};
        if(!GetWindowPlacement(source,&placement))return false;
        placement.showCmd=(placement.flags&WPF_RESTORETOMAXIMIZED)?SW_SHOWMAXIMIZED:SW_SHOWNOACTIVATE;
        placement.flags|=WPF_ASYNCWINDOWPLACEMENT;
        return SetWindowPlacement(source,&placement)!=FALSE;
    }
    void TraceOverviewOpen(const char* stage,int detail=0) const {
        if(intensiveLogging)
            std::fprintf(logFile,"OVERVIEW OPEN TRACE tick=%llu id=%llu stage=%s detail=%d\n",
                static_cast<unsigned long long>(GetTickCount64()),overviewOpenId,stage,detail);
    }
    static bool RestorePresented(HWND source){
        DWORD cloak=0;
        return IsWindowVisible(source)&&!IsIconic(source)&&
            SUCCEEDED(DwmGetWindowAttribute(source,DWMWA_CLOAKED,&cloak,sizeof(cloak)))&&!cloak;
    }
    void FinishRevealHandoff(){
        for(auto& request:revealCommits)ReleaseWindowTransitions(request);
        revealCommits.clear();
    }
    bool SubmitRevealWindow(HWND source,bool minimize,bool* nativeUsed=nullptr){
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(source,&process);
        if(!thread)return false;
        static const DWORD local=IntegrityLevel(GetCurrentProcessId());
        const DWORD integrity=process==GetCurrentProcessId()?local:IntegrityLevel(process);
        const bool native=!integrity||!local||integrity>local;
        if(nativeUsed)*nativeUsed=native;
        bool accepted=false;
        if(native){
            accepted=PostMessageW(source,WM_SYSCOMMAND,minimize?SC_MINIMIZE:SC_RESTORE,0)!=FALSE;
            if(accepted)revealCommits.push_back({source,thread,process,false});
        }else{
            // The DWM disable flag cannot be queried reliably for foreign windows.
            // Keep their settings intact and conceal the transition under our own scene.
            RevealCommit request{source,thread,process,false};
            accepted=minimize?ShowWindowAsync(source,SW_FORCEMINIMIZE)!=FALSE:RestoreWithoutAnimation(source);
            if(accepted)revealCommits.push_back(request);
            else ReleaseWindowTransitions(request);
        }
        if(intensiveLogging)
            std::fprintf(logFile,"REVEAL WINDOW id=%llu pid=%lu integrity=%lu local=%lu native=%d accepted=%d\n",
                revealId,static_cast<unsigned long>(process),static_cast<unsigned long>(integrity),
                static_cast<unsigned long>(local),native,accepted);
        return accepted;
    }
    double VerticalResponse() const {
        if(desktopReveal!=DesktopReveal::None)return overviewDragging?37.:34.;
        if(overviewKeyboardMotion)return 16.5;
        return overviewDragging?28.:24.;
    }
    void StepVerticalMotion(){
        const double now=Now();
        const double elapsed=acceptInputs?std::max(0.,now-verticalFrameAt):.016;
        verticalFrameAt=now;
        if(acceptInputs&&!VerticalMotionSettled()&&elapsed>(intensiveLogging?.045:.064)&&now-verticalGapLoggedAt>.5){
            std::fprintf(logFile,"OVERVIEW MOTION tick=%llu gap_ms=%.1f progress=%.4f velocity=%.4f goal=%.3f dragging=%d\n",
                static_cast<unsigned long long>(GetTickCount64()),elapsed*1000.,overviewProgress,verticalVelocity,
                overviewGoal,overviewDragging);
            verticalGapLoggedAt=now;
        }
        PanelMotion::Advance(overviewProgress,verticalVelocity,verticalResidual,overviewGoal,
            elapsed,VerticalResponse());
    }
    bool VerticalMotionSettled() const {
        return PanelMotion::Settled(overviewProgress,verticalVelocity,verticalResidual,overviewGoal);
    }
    static bool OverviewAppFocused(HWND source){
        const HWND foreground=GetForegroundWindow();
        return foreground==source||(foreground&&GetAncestor(foreground,GA_ROOTOWNER)==source);
    }
    bool OverviewAppOnCurrentDesktop(HWND source){
        BOOL current=FALSE;
        return SUCCEEDED(publicManager->IsWindowOnCurrentVirtualDesktop(source,&current))&&current;
    }
    bool StageOverviewForeground(HWND source){
        const double now=Now();
        if(!overviewFocusStarted)overviewFocusStarted=now;
        if(!OverviewAppOnCurrentDesktop(source)||!RestorePresented(source))
            return now-overviewFocusStarted>=.16;
        if(!OverviewAppFocused(source)&&now>=overviewFocusRetryAt){
            overviewFocusRetryAt=now+.045;
            if(!SetForegroundWindow(source)&&now-overviewFocusStarted>=.085)
                SetWindowPos(source,HWND_TOP,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_NOOWNERZORDER|SWP_ASYNCWINDOWPOS);
        }
        if(OverviewAppFocused(source)){
            if(!overviewFocusConfirmedAt){
                overviewFocusConfirmedAt=now;
                std::fputs("OVERVIEW selected app focused under cover\n",logFile);
                std::fflush(logFile);
            }
            return now-overviewFocusConfirmedAt>=.019;
        }
        overviewFocusConfirmedAt=0.;
        return now-overviewFocusStarted>=.16;
    }
    void TickOverview(){
        if(desktopReveal!=DesktopReveal::None){
            if(revealCommitted){
                if(acceptInputs&&desktops.Current()!=selected){
                    CloseOverview();
                    dirty=true;
                    return;
                }
                if(revealDissolveEnd){
                    if(stroke.at||Now()>=revealDissolveEnd)CloseOverview();
                    return;
                }
                const bool minimizing=desktopReveal==DesktopReveal::Minimize;
                const auto settled=std::count_if(revealCommits.begin(),revealCommits.end(),[&](const RevealCommit& request){
                    DWORD process=0;
                    return GetWindowThreadProcessId(request.window,&process)!=request.thread||process!=request.process||
                        (minimizing?IsIconic(request.window)!=FALSE:RestorePresented(request.window));
                });
                const double now=Now();
                const bool finished=settled==static_cast<ptrdiff_t>(revealCommits.size());
                if(!finished)revealSettledAt=0.;
                else if(!revealSettledAt)revealSettledAt=now;
                if(!minimizing&&finished&&now-revealSettledAt>.009)AlignRevealOrder();
                const bool following=stroke.at!=0.;
                const bool orderReady=minimizing||orderAligned||revealOrder.size()<2||revealRestoreExplicit;
                const double settleNeeded=minimizing?(following?.009:.026):(following?.025:.043);
                const bool canUncover=finished&&now-revealSettledAt>=settleNeeded&&
                    (orderReady||now-revealSettledAt>.14)&&now>=revealCoverUntil;
                if(minimizing&&revealFromGesture){
                    for(const auto& req:revealCommits){
                        if(!IsIconic(req.window)||gestureMinimized.contains(req.window))continue;
                        DWORD pid=0;GUID id{};
                        if(GetWindowThreadProcessId(req.window,&pid)!=req.thread||pid!=req.process||
                           FAILED(publicManager->GetWindowDesktopId(req.window,&id))||
                           !IsEqualGUID(id,desktops.ids[selected]))continue;
                        RECT original{};
                        for(auto& src:overviewSources)if(src.window==req.window){original=src.bounds;break;}
                        gestureMinimized[req.window]={req.thread,pid,id,now,original};
                    }
                }
                if(now>=revealHandoff&&!canUncover){
                    std::fprintf(logFile,"DESKTOP REVEAL TIMEOUT id=%llu settled=%td requested=%zu\n",
                        revealId,settled,revealCommits.size());
                    std::fflush(logFile);
                    CloseOverview();
                    return;
                }
                if(canUncover){
                    std::fprintf(logFile,"COVER ms=%.1f settled_ms=%.1f\n",(now-handoffStarted)*1000,(now-revealSettledAt)*1000);
                    std::fprintf(logFile,"DESKTOP REVEAL HANDOFF settled=%td requested=%zu\n",settled,revealCommits.size());
                    std::fflush(logFile);
                    if(intensiveLogging)std::fprintf(logFile,"REVEAL TRACE id=%llu commits=%u max_gap_ms=%.1f elapsed_ms=%.1f\n",
                        revealId,revealFrames,largestRevealGap*1000.,(now-revealStarted)*1000.);
                    for(const auto& request:revealCommits){
                        DWORD process=0;
                        const DWORD thread=GetWindowThreadProcessId(request.window,&process);
                        GUID desktop{};
                        if(minimizing&&revealFromGesture&&thread==request.thread&&process==request.process&&
                           IsIconic(request.window)&&SUCCEEDED(publicManager->GetWindowDesktopId(request.window,&desktop))&&
                           IsEqualGUID(desktop,desktops.ids[selected]))
                            {
                            auto& record=gestureMinimized[request.window];
                            record.at=now;record.thread=thread;record.process=process;record.desktop=desktop;
                            if(IsRectEmpty(&record.original))for(auto& src:overviewSources)
                                if(src.window==request.window){record.original=src.bounds;break;}
                        }
                        else if(!IsIconic(request.window))gestureMinimized.erase(request.window);
                    }
                    if(!following&&overviewScene&&IsWindowVisible(window)&&!revealCommits.empty()){
                        constexpr double duration=.043;
                        auto fade=UiCurve(1.f,0.f,duration);
                        Check(device->CreateEffectGroup(&revealDissolve),"create desktop handoff fade");
                        Check(revealDissolve->SetOpacity(fade.Get()),"blend reveal into the real desktop");
                        Check(overviewScene->SetEffect(revealDissolve.Get()),"attach desktop handoff fade");
                        if(upper&&upper->desktopReveal!=DesktopReveal::None)
                            Check(upper->overviewScene->SetEffect(revealDissolve.Get()),"fade upper reveal");
                        Check(device->Commit(),"submit desktop handoff fade");
                        revealDissolveEnd=Now()+duration+.016;
                        std::fputs("DESKTOP REVEAL HANDOFF dissolve\n",logFile);
                    }else CloseOverview();
                }
                return;
            }
            if(overviewDragging&&Now()-overviewInput>2.)EndOverview(true);
            if(settleAt){
                AdvanceReveal(false);
                if(settleAt)return;
            }else{
                StepVerticalMotion();
                RenderDesktopReveal(overviewProgress);
            }
            if(!overviewDragging&&VerticalMotionSettled()){
                const bool minimize=desktopReveal==DesktopReveal::Minimize;
                const bool commit=minimize?overviewGoal==1.:overviewGoal==0.;
                if(!commit){CloseOverview(overviewTimeline&&Now()<overviewSlideEnd);return;}
                if(Now()<overviewSlideEnd)return;
                if(desktops.Current()!=selected){CloseOverview();dirty=true;return;}
                unsigned eligible=0,submitted=0,nativeRequests=0;
                auto order=overviewSources;
                if(!minimize)std::reverse(order.begin(),order.end());
                for(const auto& source:order){
                    if(source.desktop!=selected||!IsWindow(source.window))continue;
                    if(!minimize&&pendingGame&&source.window==pendingGame->window&&
                       CanGestureRestore(source.window,revealEligibilityAt))continue;
                    const bool iconic=IsIconic(source.window)!=FALSE;
                    if(iconic==minimize||(!iconic&&!IsWindowVisible(source.window))||
                       (!minimize&&!revealRestoreExplicit&&!CanGestureRestore(source.window,revealEligibilityAt)))continue;
                    GUID id{};
                    if(FAILED(publicManager->GetWindowDesktopId(source.window,&id))||
                       !IsEqualGUID(id,desktops.ids[selected]))continue;
                    ++eligible;
                    bool native=false;
                    if(SubmitRevealWindow(source.window,minimize,&native)){
                        ++submitted;
                        if(native)++nativeRequests;
                    }
                }
                sceneLayoutStale=dirty=true;revealCommitted=true;
                ANIMATIONINFO pref{sizeof(pref)};
                bool animated=!SystemParametersInfoW(SPI_GETANIMATION,sizeof(pref),&pref,0)||pref.iMinAnimate;
                revealCoverUntil=Now()+(animated&&nativeRequests?.315:.016);
                handoffStarted=Now();revealHandoff=handoffStarted+1.25;
                revealSettledAt=revealDissolveEnd=0.;
                std::fprintf(logFile,"DESKTOP REVEAL %s eligible=%u submitted=%u native=%u rejected=%u\n",
                    minimize?"MINIMIZE":"RESTORE",eligible,submitted,nativeRequests,eligible-submitted);
                std::fflush(logFile);
            }
            return;
        }
        if(overviewTaskbarUntil){
            if(OverviewIsClosing()||overviewExitAfterSlide){
                overviewTaskbarUntil=0.;
                overviewTaskbarMinimizing=nullptr;
            }else if(overviewTaskbarMinimizing&&IsIconic(overviewTaskbarMinimizing)){
                const HWND source=std::exchange(overviewTaskbarMinimizing,nullptr);
                overviewTaskbarUntil=0.;
                GUID id{};
                if(SUCCEEDED(publicManager->GetWindowDesktopId(source,&id))&&IsEqualGUID(id,desktops.ids[selected])){
                    SetOverviewUnderTaskbar(false);
                    std::fputs("OVERVIEW TASKBAR restoring app toggled by repeated click\n",logFile);
                    OpenOverviewApp(source,selected);
                }
            }else if(const HWND focus=GetForegroundWindow();
                !(focus!=overviewTaskbarInitialForeground&&ObserveOverviewTaskbarActivation(focus))&&Now()>=overviewTaskbarUntil){
                overviewTaskbarUntil=0.;
                overviewTaskbarMinimizing=nullptr;
                const bool previewClick=std::exchange(overviewTaskbarPreviewClick,false);
                const int actual=desktops.Current();
                if(previewClick&&actual>=0&&actual!=selected){
                    std::fputs("OVERVIEW TASKBAR PREVIEW desktop changed; release to Windows\n",logFile);
                    selected=nativeConfirmed=actual;
                    dirty=sceneLayoutStale=true;
                    CloseOverview();
                    return;
                }
                if(!HoveringOverviewTaskbarPreview()&&actual!=selected){
                    std::fputs("OVERVIEW TASKBAR desktop changed without a ready app; closing stale overview\n",logFile);
                    RequestOverviewClose();
                }
            }
        }
        if(overviewExitAfterSlide&&pendingOpenWindow&&Now()>=overviewOpenIntentUntil){
            pendingOpenWindow=nullptr;
            RequestOverviewClose();
        }
        if(overviewExitAfterSlide&&NativeSwitchPending())return;
        const double slideRemaining=overviewSlideEnd-Now();
        if(overviewExitAfterSlide&&slideRemaining>0.&&!openingWindow){
            if(slideRemaining>.185||desktops.Current()!=selected)return;
            if(pendingOpenWindow){
                if(!MatchesOverviewOpen(pendingOpenWindow,selected))return;
                BeginOverviewAppClose(std::exchange(pendingOpenWindow,nullptr),selected);
                std::fprintf(logFile,"OVERVIEW APP EXIT overlaps slide remaining_ms=%.1f\n",slideRemaining*1000.);
            }else{
                overviewExitAfterSlide=false;
                RequestOverviewClose();
                std::fputs("OVERVIEW DESKTOP EXIT overlaps slide\n",logFile);
            }
            std::fflush(logFile);
        }
        if(overviewExitAfterSlide&&slideRemaining<=0.){
            const int actual=desktops.Current();
            if(actual!=selected){
                if(Now()<overviewSlideEnd+.30)return;
                overviewExitAfterSlide=pendingOpenWindow!=nullptr;
                dirty=true;
                if(actual<0){
                    overviewExitAfterSlide=false;pendingOpenWindow=nullptr;RequestOverviewClose();
                    return;
                }
                selected=actual;
                std::fputs("OVERVIEW HANDOFF resynced to the actual desktop\n",logFile);
                BuildOverview();
                if(overviewExitAfterSlide)SetTimer(window,2,12,nullptr);
                return;
            }
            overviewExitAfterSlide=false;
            RestoreCompactPages();
            const HWND requested=pendingOpenWindow;
            pendingOpenWindow=nullptr;
            if(requested){
                const auto destination=std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& id){
                    return IsEqualGUID(id,overviewOpenTarget.desktop)!=FALSE;
                });
                const int index=static_cast<int>(destination-desktops.ids.begin());
                if(MatchesOverviewOpen(requested,index)){
                    OpenOverviewApp(requested,index,true);
                    return;
                }
            }
            if(!openingWindow)RequestOverviewClose();
        }
        if(overviewDragging&&Now()-overviewInput>2.)EndOverview(true);
        StepVerticalMotion();
        const bool waitingOnRestoredWindow=openingWindow&&overviewRestore.window==openingWindow&&
            overviewProgress==0.&&overviewGoal==0.&&!overviewDragging;
        // Scroll, hover, drag and scene rebuild paths submit their own frames.
        // Avoid resending every card's properties while the pose is unchanged.
        if(!waitingOnRestoredWindow&&(renderedOverviewProgress!=overviewProgress||
           (overviewSlideWallpaper&&Now()>=overviewSlideEnd)))RenderOverview(overviewProgress);
        if(!waitingOnRestoredWindow&&overviewProgress>=.98&&!OverviewIsClosing())RefreshOverviewGlow();
        if(!overviewDragging&&VerticalMotionSettled()){
            if(overviewGoal==0.){
                if(NativeSwitchPending()||(overviewExitAfterSlide&&slideRemaining>0.))return;
                if(!acceptInputs||Now()>=overviewSlideEnd||openingWindow){
                    if(openingWindow&&!MatchesOverviewOpen(openingWindow,selected)){
                        TraceOverviewOpen("target-invalidated");
                        openingWindow=nullptr;
                    }
                    if(acceptInputs&&openingWindow&&desktops.Current()!=selected){
                        if(Now()<overviewSlideEnd+.30)return;
                        TraceOverviewOpen("desktop-mismatch");
                        openingWindow=nullptr;
                    }
                    if(acceptInputs&&openingWindow&&IsIconic(openingWindow)&&overviewRestore.window!=openingWindow){
                        ReleaseWindowTransitions(overviewRestore);
                        overviewRestore=SuppressWindowTransitions(openingWindow);
                        overviewRestoreUntil=Now()+.65;
                        const bool submitted=RestoreWithoutAnimation(openingWindow);
                        const bool fallback=!submitted&&ShowWindowAsync(openingWindow,SW_RESTORE);
                        overviewWindowReadyAt=0.;
                        TraceOverviewOpen("restore-request",submitted?1:fallback?2:0);
                        if(!submitted&&!fallback){
                            TraceOverviewOpen("restore-rejected");
                            openingWindow=nullptr;
                            CloseOverview();
                        }
                        return;
                    }
                    if(openingWindow&&overviewRestore.window==openingWindow){
                        RECT bounds{};
                        const double now=Now();
                        const bool ready=RestorePresented(openingWindow)&&GetWindowRect(openingWindow,&bounds)&&
                            bounds.right>bounds.left&&bounds.bottom>bounds.top;
                        if(!ready)overviewWindowReadyAt=0.;
                        else if(!overviewWindowReadyAt||!EqualRect(&bounds,&overviewReadyBounds)){
                            overviewReadyBounds=bounds;
                            overviewWindowReadyAt=now;
                            QueryPerformanceCounter(&overviewReadyFrame);
                            TraceOverviewOpen("window-ready");
                        }
                        DCOMPOSITION_FRAME_STATISTICS frame{};
                        const bool composited=ready&&SUCCEEDED(device->GetFrameStatistics(&frame))&&
                            frame.lastFrameTime.QuadPart>=overviewReadyFrame.QuadPart;
                        if(now<overviewRestoreUntil&&(!ready||now-overviewWindowReadyAt<.032||
                           (!composited&&now-overviewWindowReadyAt<.080)))return;
                        TraceOverviewOpen(ready?"overlay-handoff":"restore-timeout",composited);
                        if(!ready)openingWindow=nullptr;
                    }
                    if((acceptInputs||standaloneOverview)&&openingWindow&&!StageOverviewForeground(openingWindow))return;
                    if(!openingWindow&&overviewFullscreen&&fullscreenBottom&&acceptInputs&&
                       desktopReveal==DesktopReveal::None&&!NativeSwitchPending()){
                        // Give the final clipped frame a chance to present before
                        // switching roots. Never block the gesture thread.
                        if(!fullscreenExitAt){fullscreenExitAt=Now();return;}
                        if(!DesktopFrameReady(fullscreenExitAt,Now(),.045))return;
                    }
                    CloseOverview(false,true);
                }
            }else if(!overviewTaskbarUntil)KillTimer(window,2);
        }
    }
    static std::vector<DWORD> Sample(int x,int y,int sourceWidth,int sourceHeight,int sampleWidth,int sampleHeight){
        BITMAPINFO info{};info.bmiHeader.biSize=sizeof(BITMAPINFOHEADER);info.bmiHeader.biWidth=sampleWidth;info.bmiHeader.biHeight=-sampleHeight;info.bmiHeader.biPlanes=1;info.bmiHeader.biBitCount=32;info.bmiHeader.biCompression=BI_RGB;
        HDC screen=GetDC(nullptr),memory=CreateCompatibleDC(screen);void* bits=nullptr;
        HBITMAP bitmap=CreateDIBSection(screen,&info,DIB_RGB_COLORS,&bits,nullptr,0);
        if(!screen||!memory||!bitmap){if(bitmap)DeleteObject(bitmap);if(memory)DeleteDC(memory);if(screen)ReleaseDC(nullptr,screen);throw std::runtime_error("preview sampling allocation");}
        auto old=SelectObject(memory,bitmap);SetStretchBltMode(memory,HALFTONE);SetBrushOrgEx(memory,0,0,nullptr);
        BOOL ok=StretchBlt(memory,0,0,sampleWidth,sampleHeight,screen,x,y,sourceWidth,sourceHeight,SRCCOPY|CAPTUREBLT);GdiFlush();
        std::vector<DWORD> pixels;if(ok)pixels.assign(static_cast<DWORD*>(bits),static_cast<DWORD*>(bits)+sampleWidth*sampleHeight);
        SelectObject(memory,old);DeleteObject(bitmap);DeleteDC(memory);ReleaseDC(nullptr,screen);
        if(!ok)throw std::runtime_error("preview sampling failed");return pixels;
    }
    void PreviewCheck(){
        // Compare a small live view of the production scene with a reduced image
        // of the currently presented desktop. Images exist only in RAM; only
        // aggregate differences are logged. No desktops are switched.
        const int sampleWidth=320,sampleHeight=height*sampleWidth/width;
        auto reference=Sample(work.left,work.top,width,height,sampleWidth,sampleHeight);
        ComPtr<IDCompositionScaleTransform> scale;Check(device->CreateScaleTransform(&scale),"preview scale");
        Check(scale->SetScaleX(static_cast<float>(sampleWidth)/width),"preview x scale");Check(scale->SetScaleY(static_cast<float>(sampleHeight)/height),"preview y scale");
        Check(sceneRoot->SetTransform(scale.Get()),"scale production scene for preview");Check(device->Commit(),"commit preview scale");Check(device->WaitForCommitCompletion(),"finish preview scale");
        int left=work.right-sampleWidth-16,top=work.bottom-sampleHeight-16;
        SetWindowPos(window,HWND_TOPMOST,left,top,sampleWidth,sampleHeight,SWP_NOACTIVATE|SWP_SHOWWINDOW);
        double end=Now()+.3;while(Now()<end){MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}Sleep(8);}
        Check(DwmFlush(),"preview presentation");auto presented=Sample(left,top,sampleWidth,sampleHeight,sampleWidth,sampleHeight);ShowWindow(window,SW_HIDE);
        unsigned long long total=0;size_t changed=0;
        for(size_t i=0;i<reference.size();i++){unsigned sum=0;for(unsigned shift:{0u,8u,16u})sum+=abs(static_cast<int>((reference[i]>>shift)&255)-static_cast<int>((presented[i]>>shift)&255));total+=sum;if(sum>96)++changed;}
        double mean=static_cast<double>(total)/(reference.size()*3),fraction=static_cast<double>(changed)/reference.size();
        std::fprintf(logFile,"PRODUCTION PREVIEW mean-channel-error=%.2f changed-over-32-per-channel=%.3f desktop-switches=0\n",mean,fraction);std::fflush(logFile);
        if(mean>25||fraction>.25)throw std::runtime_error("production scene differs too much from presented desktop");
        std::fputs("PRODUCTION PREVIEW PASS - aggregate check, not pixel-perfect visual certification.\n",logFile);
    }
    void DockPixelCheck(){
        struct Fixture {
            HWND hwnd{};
            ~Fixture(){if(hwnd)DestroyWindow(hwnd);}
        } fixture,output;
        WNDCLASSW cls{};
        cls.hInstance=GetModuleHandleW(nullptr);
        cls.lpszClassName=L"Flow.DockPixelFixture";
        cls.hbrBackground=static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
        cls.lpfnWndProc=DefWindowProcW;
        if(!RegisterClassW(&cls))throw std::runtime_error("cannot register thumbnail pixel fixture");
        const int x=work.right-160,y=work.bottom-112;
        constexpr int gap=144;
        fixture.hwnd=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,cls.lpszClassName,L"",WS_POPUP,
            x-gap,y,128,84,nullptr,nullptr,cls.hInstance,nullptr);
        if(!fixture.hwnd)throw std::runtime_error("cannot create thumbnail pixel fixture");
        SetWindowPos(fixture.hwnd,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);
        RedrawWindow(fixture.hwnd,nullptr,nullptr,RDW_INVALIDATE|RDW_ERASE|RDW_UPDATENOW);
        Check(DwmFlush(),"present thumbnail fixture source");
        output.hwnd=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE|WS_EX_NOREDIRECTIONBITMAP,
            cls.lpszClassName,L"",WS_POPUP,x,y,128,84,nullptr,nullptr,cls.hInstance,nullptr);
        if(!output.hwnd)throw std::runtime_error("cannot create thumbnail pixel output");
        ComPtr<IDCompositionTarget> testTarget;
        Check(device->CreateTargetForHwnd(output.hwnd,FALSE,&testTarget),"create thumbnail pixel output target");
        ComPtr<IDCompositionVisual2> testRoot;
        Check(device->CreateVisual(&testRoot),"create thumbnail pixel fixture root");
        const float black[]{0.f,0.f,0.f,1.f};
        AddStaticDesktopRect(testRoot.Get(),SolidSurface(1,1,black).Get(),{work.left,work.top,work.left+128,work.top+84});
        std::vector<Thumbnail> registered;
        const RECT bounds{x-gap,y,x-gap+128,y+84},pixels{8,8,40,29};
        if(!AddThumbnail(fixture.hwnd,bounds,testRoot.Get(),registered,true,false,nullptr,output.hwnd,nullptr,nullptr,&pixels))
            throw std::runtime_error("failed to register tile-size thumbnail");
        Check(testTarget->SetRoot(testRoot.Get()),"attach thumbnail pixel fixture root");
        Check(device->Commit(),"submit thumbnail pixel fixture");
        Check(device->WaitForCommitCompletion(),"commit thumbnail pixel fixture");
        SetWindowPos(output.hwnd,HWND_TOPMOST,x,y,128,84,SWP_NOACTIVATE|SWP_SHOWWINDOW);
        std::vector<DWORD> inside,outside;
        for(int attempt=0;attempt<8;++attempt){
            Check(DwmFlush(),"present tile-size thumbnail");
            inside=Sample(x+18,y+14,4,4,1,1);
            outside=Sample(x+64,y+42,4,4,1,1);
            if((inside.front()&0x00ffffffu)>0x00e0e0e0u&&(outside.front()&0x00ffffffu)<0x000f0f0fu)break;
            Sleep(20);
        }
        const auto sourcePixel=Sample(x-gap+18,y+14,4,4,1,1).front()&0x00ffffffu;
        std::fprintf(logFile,"OVERVIEW TILE PIXELS source=%06lx sample=%06lx outside=%06lx\n",
            static_cast<unsigned long>(sourcePixel),inside.front()&0x00fffffful,outside.front()&0x00fffffful);
        if((inside.front()&0x00ffffffu)<=0x00e0e0e0u||(outside.front()&0x00ffffffu)>=0x000f0f0fu)
            throw std::runtime_error("DWM did not render the thumbnail at the requested size");
        std::fputs("OVERVIEW DWM TILE PIXELS PASS; 128x84 source drawn at 32x21\n",logFile);

        Check(testRoot->RemoveVisual(registered.back().visual.Get()),"replace direct tile fixture with adaptive app card");
        ComPtr<IDCompositionVisual2> card;
        Check(device->CreateVisual(&card),"create adaptive app fixture");
        const RECT local{work.left,work.top,work.left+128,work.top+84};
        if(!AddThumbnail(fixture.hwnd,local,card.Get(),registered,true,false,nullptr,output.hwnd))
            throw std::runtime_error("failed to register native app fixture");
        PreviewResolution resolution;
        PrepareCompactPreview(fixture.hwnd,local,pixels,card.Get(),registered,resolution,false,output.hwnd);
        if(!resolution.compactOpacity||registered.size()!=3)
            throw std::runtime_error("failed to register compact app fixture");
        Check(testRoot->AddVisual(card.Get(),FALSE,nullptr),"attach adaptive app fixture");
        for(const float scale:{.25f,1.f,.25f}){
            const D2D_MATRIX_3X2_F transform{scale,0,0,scale,0,0};
            Check(card->SetTransform(transform),"resize adaptive app fixture");
            SetPreviewResolution(resolution,scale,local,pixels);
            const bool compact=scale<1.f;
            if(resolution.nativeHidden!=float(compact)||resolution.blend!=float(compact))
                throw std::runtime_error("app preview selected the wrong resolution");
            Check(device->Commit(),"submit adaptive app fixture");
            Check(device->WaitForCommitCompletion(),"commit adaptive app fixture");
            bool presented=false;
            for(int attempt=0;attempt<8;++attempt){
                Check(DwmFlush(),"present adaptive app fixture");
                const auto left=Sample(x+12,y+10,4,4,1,1).front()&0x00ffffffu;
                const auto right=Sample(x+64,y+42,4,4,1,1).front()&0x00ffffffu;
                if(left>0x00e0e0e0u&&(compact?right<0x000f0f0fu:right>0x00e0e0e0u)){
                    presented=true;break;
                }
                Sleep(20);
            }
            if(!presented)throw std::runtime_error("adaptive app preview shifted or disappeared on resolution change");
        }
        std::fputs("OVERVIEW APP PIXEL ADAPTATION AND REVERSAL PASS\n",logFile);
    }
    void InputCheck(){
        const int initial=desktops.Current();auto* identity=root.Get();size_t thumbnailCount=thumbnails.size();
        ready=true; // Member only: do not advertise readiness to an external bridge.
        acceptInputs=true;
        WindowProc(window,WM_SETTINGCHANGE,0,0);
        acceptInputs=false;
        if(failed)throw std::runtime_error("an unrelated settings change disabled desktop input");
        auto pump=[](unsigned milliseconds){double end=Now()+milliseconds*.001;do{MSG msg;while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}Sleep(4);}while(Now()<end);};
        PostMessageW(window,MotionProtocol::Begin,10161,1920);pump(30);
        if(!dragging)throw std::runtime_error("input protocol did not begin a gesture");
        if(displayLayout.size()==2&&(!secondaryWindow||!secondaryStrip||!IsWindowVisible(secondaryWindow)))
            throw std::runtime_error("second overlay did not join the gesture");
        for(int delta:{240,240,-240,-240}){PostMessageW(window,MotionProtocol::Move,static_cast<WPARAM>(static_cast<LONG_PTR>(delta)),GetTickCount());pump(35);}
        PostMessageW(window,MotionProtocol::Cancel,0,GetTickCount());pump(35);
        const double settlingAt=animationEnd;
        PostMessageW(window,MotionProtocol::Finish,0,GetTickCount());pump(35);
        if(animationEnd!=settlingAt)throw std::runtime_error("late swipe release replaced its landing curve");
        pump(650);
        if(dragging||desktops.Current()!=initial||selected!=initial||root.Get()!=identity||thumbnails.size()!=thumbnailCount)
            throw std::runtime_error("cancelled-input lifecycle check failed");
        ShowWindow(window,SW_HIDE);
        if(secondaryWindow){
            ShowWindow(secondaryWindow,SW_HIDE);
            std::fputs("DUAL DISPLAY INPUT PASS; both overlays joined and submitted the same gesture timeline\n",logFile);
        }
        active=false;ready=false;
        std::fputs("INPUT PROTOCOL PASS begin/move/reversal/cancel; no real desktop change; native root and thumbnail identities retained.\n",logFile);std::fflush(logFile);
        const RECT originalWork=work;
        RECT adjustedWork=work;
        adjustedWork.bottom-=4;
        SuspendForDisplayChange();
        if(!displaySuspended||ready)throw std::runtime_error("display reconfiguration did not suspend input");
        ResumeForWorkArea(adjustedWork);
        if(displaySuspended||!EqualRect(&work,&adjustedWork)||height!=adjustedWork.bottom-adjustedWork.top)
            throw std::runtime_error("display reconfiguration did not rebuild the usable area");
        SuspendForDisplayChange();
        ResumeForWorkArea(originalWork);
        if(!EqualRect(&work,&originalWork))throw std::runtime_error("display reconfiguration did not restore the original area");
        std::fputs("DISPLAY RECONFIGURATION PASS; only the test overlay was resized\n",logFile);
    }
    void Animate(double destination,double duration,double lead=.04,bool softLanding=false,bool overview=false){
        auto& track=overview?overviewTimeline:timeline;
        const double now=Now(),splice=now+std::max(.001,lead);
        if(softLanding){
            const double tail=std::max(.08,duration*.35);
            const double tailDistance=(destination-track->At(splice).x)*.065;
            const double approach=duration-tail;
            if(!track->Retarget(now,splice,destination-tailDistance,approach,3*tailDistance/tail)||
               !track->Retarget(now,splice+approach,destination,tail))
                throw std::runtime_error("landing retarget declined");
        }else if(!track->Retarget(now,splice,destination,duration))throw std::runtime_error("timeline retarget declined");
        // Only cue an actual landing. Tinting each subpixel adjustment makes a held preview pulse.
        if(animationFirst&&!overview&&!secondaryWindow&&!dragging){
            if(!transitionCue){
                Check(device->CreateVisual(&transitionCue),"create transition cue");
                const float tint[]{.65f,.65f,.65f,1.f};
                auto surface=SolidSurface(1,1,tint);
                Check(transitionCue->SetContent(surface.Get()),"fill transition cue");
                ComPtr<IDCompositionScaleTransform> fit;
                Check(device->CreateScaleTransform(&fit),"create transition cue bounds");
                Check(fit->SetScaleX(static_cast<float>(width)),"size transition cue width");
                Check(fit->SetScaleY(static_cast<float>(height)),"size transition cue height");
                Check(transitionCue->SetTransform(fit.Get()),"fit transition cue");
                Check(device->CreateEffectGroup(&transitionCueOpacity),"create transition cue fade");
                Check(transitionCue->SetEffect(transitionCueOpacity.Get()),"apply transition cue fade");
                Check(sceneRoot->AddVisual(transitionCue.Get(),FALSE,nullptr),"attach transition cue");
                transitionCueTrack=std::make_unique<CompositorTimeline>(now,0.);
            }
            const double first=std::max(.08,duration*.55),second=std::max(.08,duration-first);
            if(!transitionCueTrack->Retarget(now,splice,.035,first)||
               !transitionCueTrack->Retarget(now,splice+first,0.,second))
                throw std::runtime_error("transition cue retarget failed");
            auto cue=CreateTrajectory(*transitionCueTrack);
            Check(transitionCueOpacity->SetOpacity(cue.Get()),"animate subtle transition cue");
        }
        PublishTrajectory(*track,overview?overviewStrip.Get():root.Get(),overview?overviewSlideWallpaper.Get():nullptr);
        (overview?overviewSlideEnd:animationEnd)=splice+duration;
    }
    ComPtr<IDCompositionAnimation> CreateTrajectory(const CompositorTimeline& track,double scale=1.,double offset=0.){
        ComPtr<IDCompositionAnimation> animation;Check(device->CreateAnimation(&animation),"create trajectory");
        const auto& list=track.Segments();double epoch=list.front().begin;LARGE_INTEGER begin{};begin.QuadPart=static_cast<LONGLONG>(std::llround(epoch*frequency));
        Check(animation->SetAbsoluteBeginTime(begin),"trajectory clock");
        for(size_t i=0;i<list.size();i++){
            const auto& s=list[i];const auto& c=s.curve;double a=c.Quadratic(),b=c.Cubic();
            Check(animation->AddCubic(s.begin-epoch,static_cast<float>(offset+scale*c.x),static_cast<float>(scale*c.v),
                static_cast<float>(scale*a),static_cast<float>(scale*b)),"trajectory segment");
            if(i+1<list.size()&&s.begin+c.seconds<list[i+1].begin)
                Check(animation->AddCubic(s.begin+c.seconds-epoch,static_cast<float>(offset+scale*c.end),0,0,0),"trajectory hold");
        }
        const auto& final=list.back();
        Check(animation->End(final.begin+final.curve.seconds-epoch,static_cast<float>(offset+scale*final.curve.end)),
            "trajectory destination");
        return animation;
    }
    void AttachDesktopSceneRange(int first,int last){
        if(first==attachedSceneFirst&&last==attachedSceneLast)return;
        if(secondaryStrip&&upperPages.size()==desktopScenes.size()){
            for(int i=first;i<=last;i++)if(i<attachedSceneFirst||i>attachedSceneLast)
                Check(secondaryStrip->AddVisual(upperPages[i].Get(),FALSE,nullptr),"stage upper desktop");
            for(int i=attachedSceneFirst;i<=attachedSceneLast;i++)if(i<first||i>last)
                Check(secondaryStrip->RemoveVisual(upperPages[i].Get()),"retire upper desktop");
        }
        for(int i=first;i<=last;++i)
            if(i<attachedSceneFirst||i>attachedSceneLast)
                Check(root->AddVisual(desktopScenes[i].Get(),FALSE,nullptr),"attach desktop scene in range");
        for(int i=attachedSceneFirst;i<=attachedSceneLast;++i)
            if(i<first||i>last)
                Check(root->RemoveVisual(desktopScenes[i].Get()),"detach offscreen desktop scene");
        attachedSceneFirst=first;
        attachedSceneLast=last;
        if(intensiveLogging)std::fprintf(logFile,"DESKTOP SCENES tick=%llu first=%d last=%d total=%zu\n",
            static_cast<unsigned long long>(GetTickCount64()),first,last,desktopScenes.size());
    }
    void StageDesktopTrajectory(const CompositorTimeline& track){
        if(!limitDesktopScenes||desktopScenes.empty()||width<=0)return;
        if(externalLandingWindow||externalPrestageDesktop>=0||externalScene>=0||!externalSlots.empty()){
            AttachDesktopSceneRange(0,static_cast<int>(desktopScenes.size())-1);
            return;
        }
        const auto [low,high]=track.PositionBounds(Now()-.034);
        const int limit=static_cast<int>(desktopScenes.size())-1;
        const int first=static_cast<int>(std::floor(std::clamp(-high/width,0.,static_cast<double>(limit))));
        const int last=static_cast<int>(std::ceil(std::clamp(-low/width,0.,static_cast<double>(limit))));
        AttachDesktopSceneRange(std::max(0,first-1),std::min(limit,last+1));
    }
    void PublishTrajectory(const CompositorTimeline& track,IDCompositionVisual2* strip,IDCompositionVisual2* companion=nullptr){
        auto animation=CreateTrajectory(track);
        if(strip==root.Get())StageDesktopTrajectory(track);
        Check(strip->SetOffsetX(animation.Get()),"retarget persistent strip");
        if(strip==overviewStrip.Get()&&desktopReveal==DesktopReveal::None&&compactPage<0&&dockHighlight&&desktopTiles.size()>1){
            auto highlight=CreateTrajectory(track,DockHighlightScale(),desktopTiles.front().left-3);
            Check(dockHighlight->SetOffsetX(highlight.Get()),"track the overview swipe with the desktop outline");
        }
        if(strip==overviewStrip.Get()&&upper&&upper->overviewStrip&&upper->overviewPages.size()==overviewPages.size()){
            auto& u=*upper;
            if(u.selected!=selected)u.overviewFullscreen=u.TopFullscreen(selected);u.selected=selected;secondaryOverviewDesktop=selected;
            u.overviewTimeline=std::make_unique<CompositorTimeline>(Now(),-selected*u.width);
            u.SetAppHover(-1);
            auto slide=u.width==width?animation:CreateTrajectory(track,double(u.width)/width);
            Check(u.overviewStrip->SetOffsetX(slide.Get()),"sync overview pages");
            if(u.dockHighlight&&u.desktopTiles.size()>1){
                auto outline=CreateTrajectory(track,u.DockHighlightScale()*double(u.width)/width,u.desktopTiles.front().left-3);
                Check(u.dockHighlight->SetOffsetX(outline.Get()),"sync overview selection");
            }
        }
        if(companion)Check(companion->SetOffsetX(animation.Get()),"keep wallpaper on the same trajectory");
        if(strip==root.Get()&&secondaryStrip&&IsWindowVisible(secondaryWindow)){
            auto secondaryMotion=secondaryWidth==width?animation:CreateTrajectory(track,static_cast<double>(secondaryWidth)/width);
            Check(secondaryStrip->SetOffsetX(secondaryMotion.Get()),"retarget secondary strip");
        }
        Check(device->Commit(),"submit trajectory");
    }
    void ResetSecondary(){ClearContinuation();
        if(!secondaryWindow)return;
        ShowWindow(secondaryWindow,SW_HIDE);
        if(secondaryTarget){secondaryTarget->SetRoot(nullptr);device->Commit();}
        retiredUpper.clear();secondaryThumbnails.clear();
        if(upper)upper->ClearContinuation();upper.reset();upperRebuild=true;

        secondaryOverviewDesktop=-1;
        secondaryOverviewRoot.Reset();
        secondaryDesktopRoot.Reset();
        secondaryWallpaper.Reset();
        upperPages.clear();secondaryStrip.Reset();
        secondaryTarget.Reset();
        DestroyWindow(secondaryWindow);
        secondaryWindow=nullptr;
    }
    bool MoveOverviewWindowToMonitor(HWND source,POINT pointer){
        if(!secondaryWindow||!IsWindow(source)||IsIconic(source))return false;
        const HMONITOR destination=MonitorFromPoint(pointer,MONITOR_DEFAULTTONULL);
        const HMONITOR origin=MonitorFromWindow(source,MONITOR_DEFAULTTONULL);
        if(!destination||!origin||destination==origin)return false;
        MONITORINFO from{sizeof(from)},to{sizeof(to)};
        if(!GetMonitorInfoW(origin,&from)||!GetMonitorInfoW(destination,&to))return false;
        WINDOWPLACEMENT placement{sizeof(placement)};
        RECT bounds{};
        if(!GetWindowPlacement(source,&placement)||!GetWindowRect(source,&bounds))return false;
        if(bounds.left<=from.rcMonitor.left&&bounds.top<=from.rcMonitor.top&&
           bounds.right>=from.rcMonitor.right&&bounds.bottom>=from.rcMonitor.bottom&&!IsZoomed(source))return false;
        const auto& area=to.rcWork;
        const RECT normal=placement.rcNormalPosition;
        const LONG width=std::min(normal.right-normal.left,area.right-area.left);
        const LONG height=std::min(normal.bottom-normal.top,area.bottom-area.top);
        if(width<=0||height<=0)return false;
        const LONG x=std::clamp(pointer.x-width/2,area.left,area.right-width);
        const LONG y=std::clamp(pointer.y-height/2,area.top,area.bottom-height);
        if(IsZoomed(source)){
            const auto prior=placement;
            // Relocate the maximized frame too. Changing the normal rectangle alone
            // only changes where some apps land when they are later restored.
            if(IsHungAppWindow(source))return false;
            const LONG left=bounds.left-from.rcWork.left,top=bounds.top-from.rcWork.top;
            const LONG right=bounds.right-from.rcWork.right,bottom=bounds.bottom-from.rcWork.bottom;
            const UINT how=SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOOWNERZORDER;
            if(!SetWindowPos(source,nullptr,area.left+left,area.top+top,
                area.right-area.left+right-left,area.bottom-area.top+bottom-top,how))return false;
            placement.rcNormalPosition={x,y,x+width,y+height};
            OffsetRect(&placement.rcNormalPosition,to.rcMonitor.left-area.left,to.rcMonitor.top-area.top);
            placement.ptMaxPosition={-1,-1};
            placement.flags=0;placement.showCmd=SW_SHOWMAXIMIZED;
            if(!SetWindowPlacement(source,&placement)||!IsZoomed(source)||
               MonitorFromWindow(source,MONITOR_DEFAULTTONULL)!=destination){
                SetWindowPos(source,nullptr,bounds.left,bounds.top,bounds.right-bounds.left,bounds.bottom-bounds.top,how);
                SetWindowPlacement(source,&prior);return false;
            }
        }else if(!SetWindowPos(source,nullptr,x,y,width,height,SWP_NOACTIVATE|SWP_NOZORDER|SWP_ASYNCWINDOWPOS))return false;
        for(auto& item:overviewSources)if(item.window==source){
            if(IsZoomed(source))item.bounds=area;
            else item.bounds={x,y,x+width,y+height};
        }
        secondaryOverviewDesktop=-1;dirty=sceneLayoutStale=true;
        return true;
    }
    void HoverAt(POINT p){
                TRACKMOUSEEVENT tracking{sizeof(tracking),TME_LEAVE,window,0};
                TrackMouseEvent(&tracking);
                const int desktop=DesktopTileAt(p);
                SetDockHover(desktop);
                int index=overviewProgress>=.98&&Now()>=std::max(overviewSlideEnd,appReflowUntil)?AppCardAt(p):-1;
                UpdateGlassGlow(p,OverviewGlowStrength(p,desktop,index));
                if(index>=0){
                    const auto& card=overviewCards[index];
                    const LONG top=card.to.top-work.top-static_cast<LONG>(gridScroll[card.desktop]);
                    if(p.x<card.to.right-work.left-62||p.y>top+48)index=-1;
                }
                SetAppHover(index);

    }
    void PressTile(int tile,POINT p){
        auto offset=DockTileOffset(tile,Now());
                        pressedDesktop=tile;desktopPress=p;
                        dockPressedApp=DockAppAt(p,tile);
                        dragScrollOrigin=dockScroll;
                        SetDockHover(-1);
                        dragTarget=-1;
                        desktopPressOffset=offset;
                        dragGoalX=dragVisualX=offset.x;
                        dragGoalY=dragVisualY=offset.y;
                        dragVelocityY=0.;
                        desktopDragging=false;desktopDragOffset=offset.x;desktopDragY=offset.y;SetCapture(window);
    }
    static LRESULT CALLBACK SecondaryProc(HWND hwnd,UINT message,WPARAM w,LPARAM l){
        auto* self=reinterpret_cast<Renderer*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        if(!self)return DefWindowProcW(hwnd,message,w,l);
        if(message==WM_MOUSEACTIVATE)return MA_NOACTIVATE;
        if(message==WM_ERASEBKGND)return 1;
        if(message==WM_NCHITTEST&&self->upper&&self->upper->fullscreenBottom&&short(HIWORD(l))>=self->upper->work.bottom)return HTTRANSPARENT;
        if(!self->upper)return DefWindowProcW(hwnd,message,w,l);
        auto& u=*self->upper;
        POINT p{short(LOWORD(l)),short(HIWORD(l))};
        try{
            if(message==WM_TIMER){
                if(w==9){u.SendAppClose();return 0;}
                if(!self->overviewVisible){KillTimer(hwnd,w);return 0;}
                switch(w){
                case 4:u.TickDesktopDrag();break;
                case 6:u.TickGridScroll();break;
                case 8:u.TickAppDrag();break;
                case 10:u.TickGlassGlow();break;
                }
                return 0;
            }
            if(message==WM_CAPTURECHANGED){
                if(u.Carrying()&&!u.carryRelease){if(GetAsyncKeyState(VK_LBUTTON)&0x8000)u.ReturnAppDrag();else u.FinishAppDrag(u.appPointer);}
                if(u.pressedDesktop>=0)u.CancelDesktopDrag();
                return 0;
            }
            if(message==WM_MOUSELEAVE){u.UpdateGlassGlow({});u.SetAppHover(-1);u.SetDockHover(-1);return 0;}
            if(self->overviewVisible&&self->overviewProgress>.97&&(!self->overviewBrowsing||u.pressedApp>=0)){
                u.overviewSlideEnd=self->overviewSlideEnd;
                if(u.pressedApp>=0){
                    if(message==WM_MOUSEMOVE){u.TrackAppDrag(p);return 0;}
                    if(message==WM_LBUTTONUP){u.FinishAppDrag(p);return 0;}
                }
                if(u.pressedDesktop>=0){
                    if(message==WM_MOUSEMOVE){u.MoveDesktopDrag(p);return 0;}
                    if(message==WM_LBUTTONUP){
                        int from=u.pressedDesktop;
                        if(!u.desktopDragging)u.MoveDesktopDrag(p);
                        int to=u.desktopDragging?u.DragSlotAt(p):u.DesktopTileAt(p);
                        if(u.desktopDragging){
                            if(to>=0&&to!=from&&!self->NativeSwitchPending()){
                                auto old=u.desktopTiles;auto offsets=u.dragSlotOffsets;
                                auto x=u.desktopDragOffset,y=u.desktopDragY;
                                u.pressedDesktop=-1;u.desktopDragging=false;KillTimer(hwnd,4);ReleaseCapture();
                                u.ShowDockDrop(-1);self->ReorderOverview(from,to);
                                if(u.desktopTiles.size()==old.size()){
                                    for(int i=0;i<int(old.size());++i){
                                        int prev=i==to?from:i>=from&&i<to?i+1:i>to&&i<=from?i-1:i;
                                        u.SlideDockTile(i,float(old[prev].left+(prev==from?x:offsets[prev])),prev==from?float(y):0.f);
                                    }
                                    self->device->Commit();
                                }
                            }else u.CancelDesktopDrag();
                        }else{
                            HWND source=u.dockPressedApp;u.CancelDesktopDrag();
                            if(to==from){
                                if(IsWindow(source))self->OpenOverviewApp(source,to);
                                else if(to==self->selected)self->RequestOverviewClose();
                                else self->BrowseOverview(to-self->selected,true,true);
                            }
                        }
                        return 0;
                    }
                }
                if(message==WM_MOUSEWHEEL||message==WM_MOUSEHWHEEL){
                    if(self->BlockDragScroll()||u.BlockDragScroll())return 0;
                    ScreenToClient(hwnd,&p);
                    if(p.y>=u.GridBottom()&&!self->desktopTiles.empty()){
                        POINT d{self->width/2,self->desktopTiles.front().top+12};ClientToScreen(self->window,&d);
                        PostMessageW(self->window,message,w,MAKELPARAM(d.x,d.y));
                    }else if(u.selected>=0&&u.selected<int(u.gridScrollMax.size())){
                        u.gridScrollGoal=std::clamp(u.gridScrollGoal-short(HIWORD(w))*u.height*.19/WHEEL_DELTA,0.,u.gridScrollMax[u.selected]);
                        u.ArmScroll(6);
                    }
                    return 0;
                }
                if(message==WM_MOUSEMOVE){u.HoverAt(p);return 0;}
                if(message==WM_LBUTTONDOWN&&!self->OverviewIsClosing()){
                    if(u.appDropStarted)return 0;
                    if(u.appReturnStarted){
                        if(u.AppCardAt(p)==u.pressedApp){u.GrabReturningApp(p);return 0;}
                        u.CancelAppDrag();
                    }
                    int tile=u.DesktopTileAt(p);
                    if(tile>=0){
                        if(u.CloseDesktopButtonAt(p,tile)){self->RemoveOverviewDesktop(tile);return 0;}
                        u.PressTile(tile,p);return 0;
                    }
                    POINT local=u.DockPoint(p);
                    if(p.x>=u.dockLeft&&p.x<u.dockRight&&PtInRect(&u.newDesktopTile,local)){
                        self->AddOverviewDesktop();return 0;
                    }
                    if(Now()<self->overviewSlideEnd)return 0;
                    if(u.hoveredApp>=0&&PtInRect(&u.appCloseBounds,p)){u.BeginAppClose(u.hoveredApp);return 0;}
                    int hit=u.AppCardAt(p);
                    if(hit>=0){
                        u.pressedApp=hit;u.appPointer=u.appPress=p;u.appClickStarted=Now();SetPropW(self->window,L"Flow.CardHeld",HANDLE(1));
                        SetCapture(hwnd);SetTimer(hwnd,8,12,nullptr);
                    }else if(p.y<u.GridBottom())self->RequestOverviewClose();
                    return 0;
                }
            }
        }catch(const std::exception& e){self->Fail(e.what());return 0;}
        return DefWindowProcW(hwnd,message,w,l);
    }
    bool SecondaryOwnsCard(const Source& source) const {
        if(!secondaryWindow||!acceptInputs||source.minimized)return false;
        const auto output=std::find_if(displayLayout.begin(),displayLayout.end(),[](const auto& d){return !d.primary;});
        RECT other{},primary{};
        if(output==displayLayout.end()||!IntersectRect(&other,&source.bounds,&output->work))return false;
        IntersectRect(&primary,&source.bounds,&work);
        return (other.right-other.left)*(other.bottom-other.top)>(primary.right-primary.left)*(primary.bottom-primary.top);
    }

    void MirrorDock(){
        if(!upper||!upper->dockContent||upper->desktopTiles.size()!=desktopTiles.size())return;
        auto& u=*upper;
        u.dockScroll=dockScrollMax>0?dockScroll*u.dockScrollMax/dockScrollMax:0;
        u.PositionDockForScroll();u.UpdateDockEdgeFade();
    }
    void RenderSecondaryOverview(double progress){
        if(!secondaryWindow||!acceptInputs)return;
        if(desktopReveal!=DesktopReveal::None){ShowWindow(secondaryWindow,SW_HIDE);return;}
        const auto output=std::find_if(displayLayout.begin(),displayLayout.end(),[](auto& d){return !d.primary;});
        if(output==displayLayout.end())return;
        if(!upper){
            upper=std::make_unique<Renderer>();upper->companionView=true;
            upperRebuild=true;
        }
        auto& u=*upper;
        if(u.selected!=selected||!IsWindowVisible(secondaryWindow))u.overviewFullscreen=u.TopFullscreen(selected);
        u.selected=selected;u.overviewProgress=progress;
        u.overviewVisible=true;u.overviewEnabled=true;u.overviewGoal=1.;u.morphAnimations=morphAnimations;
        u.overviewDragging=overviewDragging;u.overviewBrowsing=overviewBrowsing;
        if(upperRebuild||!u.overviewScene||u.overviewPages.size()!=desktops.ids.size()){
            u.coordinator=this;u.window=secondaryWindow;u.target=secondaryTarget;u.device=device;u.d3d=d3d;
            u.createShared=createShared;u.edgeBackdrop=secondaryWallpaper;
            u.currentDisplay=*output;u.work=output->work;
            u.width=secondaryWidth;u.height=u.work.bottom-u.work.top;
            u.desktops=desktops;u.publicManager=publicManager;
            u.pairedNames=pairedNames;u.labelCache=labelCache;
            u.cornerSurfaces=cornerSurfaces;
            u.overviewScrimSurface=overviewScrimSurface;
            u.overviewSources.clear();
            for(auto& src:overviewSources)if(SecondaryOwnsCard(src))u.overviewSources.push_back(src);
            u.overviewFullscreen=u.TopFullscreen(selected);
            u.compactPage=u.compactSlot=-1;
            u.BuildOverview(true);
            u.SyncOverviewStacking();
            secondaryOverviewRoot=u.overviewScene;
            upperRebuild=false;
            MirrorDock();
        }else{
            if(secondaryOverviewDesktop<0){
                Check(secondaryTarget->SetRoot(u.overviewScene.Get()),"resume upper overview");
                u.overviewTimeline=std::make_unique<CompositorTimeline>(Now(),-selected*u.width);
                Check(u.overviewStrip->SetOffsetX(float(-selected*u.width)),"align upper grid");
                if(u.dockHighlight)Check(u.dockHighlight->SetOffsetX(float(u.desktopTiles[selected].left-3)),"align upper selection");
                MirrorDock();
            }
            u.RenderOverview(progress,false);
        }
        secondaryOverviewDesktop=selected;
        if(overviewVisible&&IsWindowVisible(window)&&!IsWindowVisible(secondaryWindow))
            ShowWindow(secondaryWindow,SW_SHOWNOACTIVATE);
    }
    void BuildSecondary(){
        const auto output=std::find_if(displayLayout.begin(),displayLayout.end(),[](const auto& display){return !display.primary;});
        if(output==displayLayout.end())return;
        const auto& area=output->work;
        const LONG outputHeight=area.bottom-area.top;
        secondaryWidth=area.right-area.left;
        if(secondaryWidth<320||outputHeight<200)throw std::runtime_error("secondary work area unsupported");
        if(!secondaryWindow){
            secondaryWindow=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOREDIRECTIONBITMAP|WS_EX_NOACTIVATE|WS_EX_TOPMOST,
                L"Static",L"Flow secondary display",WS_POPUP,
                area.left,area.top,secondaryWidth,outputHeight,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
            if(!secondaryWindow)throw std::runtime_error("secondary overlay creation failed");
            const BOOL off=TRUE;
            DwmSetWindowAttribute(secondaryWindow,DWMWA_TRANSITIONS_FORCEDISABLED,&off,sizeof(off));
            SetWindowLongPtrW(secondaryWindow,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(this));
            SetWindowLongPtrW(secondaryWindow,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(SecondaryProc));
            Check(device->CreateTargetForHwnd(secondaryWindow,FALSE,&secondaryTarget),"create secondary target");
        }
        ComPtr<IDCompositionVisual2> full,strip;
        Check(device->CreateVisual(&full),"create secondary root");
        Check(device->CreateVisual(&strip),"create secondary strip");
        Check(full->AddVisual(strip.Get(),FALSE,nullptr),"attach secondary strip");
        if(!secondaryWallpaper||!EqualRect(&secondaryWallpaperArea,&area)){
            secondaryWallpaper=LoadDisplayWallpaper(*output);
            secondaryWallpaperArea=area;
        }
        Check(full->SetContent(secondaryWallpaper.Get()),"attach secondary backdrop");
        ComPtr<IDCompositionRectangleClip> clip;
        Check(device->CreateRectangleClip(&clip),"create secondary scene clip");
        upperPages.clear();upperPages.reserve(desktops.ids.size());
        Check(clip->SetLeft(0.f),"secondary clip left");
        Check(clip->SetTop(0.f),"secondary clip top");
        Check(clip->SetRight(static_cast<float>(secondaryWidth)),"secondary clip right");
        Check(clip->SetBottom(static_cast<float>(outputHeight+FullscreenBottomInset(*output))),"secondary clip bottom");
        std::vector<Thumbnail> registrations;
        for(size_t i=0;i<desktops.ids.size();++i){
            ComPtr<IDCompositionVisual2> page;
            Check(device->CreateVisual(&page),"create secondary page");
            Check(page->SetClip(clip.Get()),"clip secondary page");
            Check(page->SetOffsetX(static_cast<float>(i*secondaryWidth)),"position secondary page");
            Check(page->SetContent(secondaryWallpaper.Get()),"attach secondary page wallpaper");
            RECT desk{};HWND shell=GetShellWindow();
            if(shell&&GetWindowRect(shell,&desk)&&desk.top<=area.top&&desk.bottom>=area.bottom)
                AddThumbnail(shell,desk,page.Get(),registrations,true,false,nullptr,secondaryWindow,&area);

            for(auto source=overviewSources.rbegin();source!=overviewSources.rend();++source){
                RECT intersection{};
                if(!source->minimized&&source->desktop==static_cast<int>(i)&&IntersectRect(&intersection,&source->bounds,&area))
                    AddThumbnail(source->window,source->bounds,page.Get(),registrations,true,false,nullptr,secondaryWindow,&area);
            }
            Check(strip->AddVisual(page.Get(),FALSE,nullptr),"stage secondary page");upperPages.push_back(page);
        }
        for(auto source=overviewSources.rbegin();source!=overviewSources.rend();++source){
            RECT intersection{};
            if(!source->minimized&&source->desktop==-2&&IntersectRect(&intersection,&source->bounds,&area))
                AddThumbnail(source->window,source->bounds,full.Get(),registrations,true,false,nullptr,secondaryWindow,&area);
        }
        Check(strip->SetOffsetX(static_cast<float>(-selected*secondaryWidth)),"align secondary desktop");
        if(!overviewVisible||!secondaryOverviewRoot||desktopReveal!=DesktopReveal::None)
            Check(secondaryTarget->SetRoot(full.Get()),"attach secondary desktop scenes");
        Check(device->Commit(),"submit secondary desktop scenes");
        if(acceptInputs){
            for(auto& old:secondaryThumbnails)retiredUpper.push_back(std::move(old));
        }else Check(device->WaitForCommitCompletion(),"retire previous secondary scenes");
        secondaryStrip=std::move(strip);
        secondaryDesktopRoot=std::move(full);
        secondaryOverviewDesktop=-1;
        secondaryThumbnails=std::move(registrations);
        std::fprintf(logFile,"SECONDARY SCENE desktops=%zu app_thumbnails=%zu wallpaper=1\n",
            desktops.ids.size(),secondaryThumbnails.size());
    }
    ComPtr<IDCompositionSurface> LoadDisplayWallpaper(const FlowDisplay& output){
        ComPtr<IDesktopWallpaper> desktopWallpaper;
        COLORREF fill=GetSysColor(COLOR_BACKGROUND);
        std::wstring path;
        if(SUCCEEDED(CoCreateInstance(CLSID_DesktopWallpaper,nullptr,CLSCTX_ALL,IID_PPV_ARGS(&desktopWallpaper)))){
            desktopWallpaper->GetBackgroundColor(&fill);
            UINT count=0;
            if(SUCCEEDED(desktopWallpaper->GetMonitorDevicePathCount(&count))){
                for(UINT i=0;i<count;++i){
                    wchar_t* id=nullptr;
                    if(FAILED(desktopWallpaper->GetMonitorDevicePathAt(i,&id)))continue;
                    RECT bounds{};
                    const bool match=SUCCEEDED(desktopWallpaper->GetMonitorRECT(id,&bounds))&&EqualRect(&bounds,&output.bounds);
                    wchar_t* file=nullptr;
                    if(match&&SUCCEEDED(desktopWallpaper->GetWallpaper(id,&file))&&file)path=file;
                    CoTaskMemFree(file);
                    CoTaskMemFree(id);
                    if(match)break;
                }
            }
        }
        const LONG w=output.work.right-output.work.left,h=output.work.bottom-output.work.top+FullscreenBottomInset(output);
        struct GraphicsSession {
            ULONG_PTR token{};
            ~GraphicsSession(){if(token)Gdiplus::GdiplusShutdown(token);}
        } session;
        Gdiplus::GdiplusStartupInput startup;
        if(!path.empty()&&Gdiplus::GdiplusStartup(&session.token,&startup,nullptr)==Gdiplus::Ok){
            Gdiplus::Bitmap image(path.c_str());
            Gdiplus::Bitmap canvas(w,h,PixelFormat32bppPARGB);
            if(image.GetLastStatus()==Gdiplus::Ok&&image.GetWidth()&&image.GetHeight()&&canvas.GetLastStatus()==Gdiplus::Ok){
                const double scale=std::max((output.bounds.right-output.bounds.left)/double(image.GetWidth()),
                    (output.bounds.bottom-output.bounds.top)/double(image.GetHeight()));
                const int iw=static_cast<int>(image.GetWidth()*scale),ih=static_cast<int>(image.GetHeight()*scale);
                {
                    Gdiplus::Graphics graphics(&canvas);
                    graphics.Clear(Gdiplus::Color(255,GetRValue(fill),GetGValue(fill),GetBValue(fill)));
                    const int x=(output.bounds.left+output.bounds.right-iw)/2-output.work.left;
                    const int y=(output.bounds.top+output.bounds.bottom-ih)/2-output.work.top;
                    graphics.DrawImage(&image,x,y,iw,ih);
                }
                Gdiplus::BitmapData data{};
                const Gdiplus::Rect box(0,0,w,h);
                if(canvas.LockBits(&box,Gdiplus::ImageLockModeRead,PixelFormat32bppPARGB,&data)==Gdiplus::Ok){
                    auto surface=data.Stride==w*4?UploadUiSurface(w,h,data.Scan0):ComPtr<IDCompositionSurface>{};
                    canvas.UnlockBits(&data);
                    if(surface){std::fputs("SECONDARY WALLPAPER image decoded\n",logFile);return surface;}
                }
            }
        }
        const float color[]{GetRValue(fill)/255.f,GetGValue(fill)/255.f,GetBValue(fill)/255.f,1.f};
        std::fputs("SECONDARY WALLPAPER configured background color\n",logFile);
        return SolidSurface(w,h,color);
    }
    void DisplayTargetsCheck(){
        const auto displays=ReadFlowDisplays();
        if(displays.size()!=2)throw std::runtime_error("display-target check requires two active monitors");
        const auto other=std::find_if(displays.begin(),displays.end(),[](const auto& display){return !display.primary;});
        if(other==displays.end())throw std::runtime_error("secondary display unavailable");
        const auto& area=other->work;
        const LONG outputWidth=area.right-area.left,outputHeight=area.bottom-area.top;
        if(outputWidth<320||outputHeight<200)throw std::runtime_error("secondary work area unsupported");
        struct DisplayHost {
            HWND hwnd{};
            ~DisplayHost(){if(hwnd)DestroyWindow(hwnd);}
        } host{CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOREDIRECTIONBITMAP|WS_EX_NOACTIVATE,
            L"Static",L"Flow secondary display check",WS_POPUP,
            area.left,area.top,outputWidth,outputHeight,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr)};
        if(!host.hwnd)throw std::runtime_error("secondary overlay creation failed");
        ComPtr<IDCompositionTarget> secondaryTarget;
        Check(device->CreateTargetForHwnd(host.hwnd,FALSE,&secondaryTarget),"create secondary target");
        ComPtr<IDCompositionVisual2> strip;
        Check(device->CreateVisual(&strip),"create secondary strip");
        ComPtr<IDCompositionRectangleClip> clip;
        Check(device->CreateRectangleClip(&clip),"create secondary scene clip");
        upperPages.clear();upperPages.reserve(desktops.ids.size());
        Check(clip->SetLeft(0.f),"secondary clip left");
        Check(clip->SetTop(0.f),"secondary clip top");
        Check(clip->SetRight(static_cast<float>(outputWidth)),"secondary clip right");
        Check(clip->SetBottom(static_cast<float>(outputHeight)),"secondary clip bottom");
        HWND shell=GetShellWindow();
        RECT wallpaper{};
        if(!shell||!GetWindowRect(shell,&wallpaper))throw std::runtime_error("wallpaper unavailable");
        std::vector<Thumbnail> registrations;
        for(int i=0;i<2;++i){
            ComPtr<IDCompositionVisual2> page;
            Check(device->CreateVisual(&page),"create secondary page");
            Check(page->SetClip(clip.Get()),"clip secondary page");
            Check(page->SetOffsetX(static_cast<float>(i*outputWidth)),"position secondary page");
            AddThumbnail(shell,wallpaper,page.Get(),registrations,false,false,nullptr,host.hwnd,&area);
            Check(strip->AddVisual(page.Get(),FALSE,nullptr),"stage secondary page");upperPages.push_back(page);
        }
        Check(secondaryTarget->SetRoot(strip.Get()),"attach secondary strip");
        const double now=Now();
        CompositorTimeline track(now,0);
        if(!track.Retarget(now,now+.02,-width,.25))throw std::runtime_error("test trajectory declined");
        auto primaryMotion=CreateTrajectory(track);
        auto secondaryMotion=CreateTrajectory(track,static_cast<double>(outputWidth)/width);
        Check(root->SetOffsetX(primaryMotion.Get()),"stage primary motion");
        Check(strip->SetOffsetX(secondaryMotion.Get()),"stage secondary motion");
        Check(device->Commit(),"submit both display trajectories");
        Check(device->WaitForCommitCompletion(),"latch both display targets");
        Check(secondaryTarget->SetRoot(nullptr),"detach secondary test target");
        Check(device->Commit(),"retire secondary test target");
        Check(device->WaitForCommitCompletion(),"retire secondary test resources");
        std::fprintf(logFile,"DISPLAY TARGETS PASS primary=%dx%d secondary=%ldx%ld origin=%ld,%ld hidden=1\n",
            width,height,outputWidth,outputHeight,area.left,area.top);
    }
    void DualDesktopCheck(bool placementCheck=false){
        if(!secondaryWindow)throw std::runtime_error("dual desktop check requires two active monitors");
        if(placementCheck){
        HWND test=CreateWindowExW(WS_EX_NOACTIVATE,L"Static",L"Flow maximized check",WS_OVERLAPPEDWINDOW,
            work.left+150,work.top+120,710,440,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
        if(!test)throw std::runtime_error("placement check failed to start");
        ShowWindow(test,SW_MAXIMIZE);
        auto other=std::find_if(displayLayout.begin(),displayLayout.end(),[](auto& d){return !d.primary;});
        bool passed=IsZoomed(test)&&other!=displayLayout.end()&&MoveOverviewWindowToMonitor(test,{other->work.left+350,other->work.top+350})&&
            IsZoomed(test)&&MonitorFromWindow(test,0)==other->monitor&&MoveOverviewWindowToMonitor(test,{work.left+350,work.top+350})&&
            IsZoomed(test)&&MonitorFromWindow(test,0)==currentDisplay.monitor;
        ShowWindow(test,SW_RESTORE);
        passed=passed&&MonitorFromWindow(test,0)==currentDisplay.monitor&&!IsZoomed(test);
        DestroyWindow(test);
        if(!passed)throw std::runtime_error("maximized monitor placement failed");
        std::fputs("MAXIMIZED BOTH DIRECTIONS AND RESTORE PASS\n",logFile);
        return;}
        const int original=desktops.Current();
        if(original<0||desktops.ids.size()<2)throw std::runtime_error("dual desktop check requires two desktops");
        const int neighbor=original==0?1:original-1;
#ifndef FLOW_SPLIT_TEST
        try{
            RECT secondaryArea{};
            if(!GetWindowRect(secondaryWindow,&secondaryArea))throw std::runtime_error("secondary overlay bounds unavailable");
            const auto brightness=[&]{
                auto pixels=Sample(secondaryArea.left,secondaryArea.top,secondaryArea.right-secondaryArea.left,
                    secondaryArea.bottom-secondaryArea.top,64,36);
                double sum=0;
                for(DWORD pixel:pixels)sum+=(pixel&255)+((pixel>>8)&255)+((pixel>>16)&255);
                return sum/(3*pixels.size());
            };
#ifdef FLOW_ALIGN
            auto grab=[&](RECT r){return Sample(r.left,r.top,r.right-r.left,r.bottom-r.top,480,r.bottom-r.top);};
            DwmFlush();auto up=grab(secondaryArea),lo=grab(work);
            auto compare=[&](const char* name,auto& a,RECT area){
                auto b=grab(area);
                for(int block=0;block<4;block++){
                    double best=1e15,zero=0;int shift=0;
                    for(int d=-64;d<=64;d++){
                        double err=0;
                        for(int y=70;y<area.bottom-area.top-70;y+=2)for(int x=block*120;x<(block+1)*120;x+=3)
                            err+=abs(int((a[y*480+x]>>8)&255)-int((b[(y+d)*480+x]>>8)&255));
                        if(!d)zero=err;
                        if(err<best){best=err;shift=d;}
                    }
                    std::fprintf(logFile,"%s block=%d vertical=%d err=%.0f original=%.0f\n",name,block,shift,best,zero);
                }
            };
#endif
            const double nativeBrightness=brightness();
            Show();
#ifdef FLOW_ALIGN
            DwmFlush();compare("upper",up,secondaryArea);compare("lower",lo,work);
            auto report=[&](Renderer& v){
                RECT r{};HWND t=v.DisplayTray();GetWindowRect(t,&r);
                std::fprintf(logFile,"DISPLAY primary=%d bottom=%ld tray=%ld,%ld cover=%d from=%d to=%d slides=%zu\n",
                  v.currentDisplay.primary,v.work.bottom,r.top,r.bottom,v.fullscreenBottom,v.TopFullscreen(original)!=nullptr,v.TopFullscreen(neighbor)!=nullptr,v.traySlide.size());
            };
            SlideTray(neighbor,.38);device->Commit();report(*this);report(*upper);
            Sleep(150);SlideTray(original,.38);device->Commit();report(*this);report(*upper);Sleep(120);
            ShowWindow(window,SW_HIDE);ShowWindow(secondaryWindow,SW_HIDE);active=false;return;
#endif
            const double flowBrightness=brightness();
            std::fprintf(logFile,"SECONDARY VISIBLE native=%.1f overlay=%.1f\n",nativeBrightness,flowBrightness);
            if(nativeBrightness>20.&&flowBrightness<5.)throw std::runtime_error("secondary desktop overlay presented black");
            if(HWND app=FindWindowW(L"Flow.CrowdFixture",L"Flow stress window 1");app&&
               MonitorFromWindow(app,MONITOR_DEFAULTTONULL)==MonitorFromWindow(secondaryWindow,MONITOR_DEFAULTTONULL)){
                const auto preview=std::find_if(secondaryThumbnails.begin(),secondaryThumbnails.end(),
                    [&](const auto& thumbnail){return thumbnail.source==app;});
                if(preview==secondaryThumbnails.end())throw std::runtime_error("secondary fixture did not join the desktop scene");
                RECT bounds{};
                if(!GetWindowRect(app,&bounds))throw std::runtime_error("secondary fixture has no geometry");
                const int x=(bounds.left+bounds.right)/2,y=(bounds.top+bounds.bottom)/2;
                const int shift=secondaryWidth/5;
                const auto patch=[&](int left){
                    auto pixels=Sample(left-12,y-12,24,24,4,4);
                    double sum=0;
                    for(DWORD pixel:pixels)sum+=(pixel&255)+((pixel>>8)&255)+((pixel>>16)&255);
                    return sum/(3*pixels.size());
                };
                const double stationary=patch(x-shift);
                const double start=patch(x);
                Animate(-original*width-width/5.,.12,.016);
                Sleep(200);
                Check(DwmFlush(),"present moving secondary fixture");
                const double moved=patch(x-shift);
                std::fprintf(logFile,"SECONDARY APP MOTION start=%.1f uncovered=%.1f shifted=%.1f\n",start,stationary,moved);
                if(moved<160.||moved<stationary+30.||std::abs(moved-start)>35.)
                    throw std::runtime_error("secondary app did not visibly move with the strip");
                std::fputs("SECONDARY APP MOTION PASS\n",logFile);
            }
            Select(neighbor);
            const double deadline=Now()+1.5;
            while((active||desktops.Current()!=neighbor)&&Now()<deadline){
                Tick();
                Sleep(15);
            }
            if(active||desktops.Current()!=neighbor||IsWindowVisible(window)||IsWindowVisible(secondaryWindow))
                throw std::runtime_error("dual desktop switch did not settle");
        }catch(...){
            ShowWindow(window,SW_HIDE);
            ShowWindow(secondaryWindow,SW_HIDE);
            desktops.Select(original);
            throw;
        }
        Check(desktops.Select(original),"restore original desktop after dual-display check");
        const double deadline=Now()+1.5;
        while(desktops.Current()!=original&&Now()<deadline)Sleep(15);
        if(desktops.Current()!=original)throw std::runtime_error("could not confirm original desktop after check");
        std::fputs("DUAL DESKTOP PASS; real switch settled, overlays hidden, original desktop restored\n",logFile);
#endif
        acceptInputs=true;
        overviewEnabled=true;
        ready=true;
        BeginOverview(-1,false,true);
        if(!overviewVisible)throw std::runtime_error("dual Overview did not open");
        RenderOverview(1.);
        if(!upper||!supportBadge||upper->supportBadge||!upper->versionBadge||!upper->desktopDock||upper->desktopTiles.size()!=desktopTiles.size()||
            upper->overviewPages.size()!=overviewPages.size()||!upper->overviewStrip)throw std::runtime_error("upper scene parity failed");
        if(!SupportHit({185,17})||upper->SupportHit({185,17}))throw std::runtime_error("project button on wrong monitor");
        std::fprintf(logFile,"PAIRED OVERVIEW support=primary badge=1 pages=%zu tiles=%zu primary=%zu upper=%zu\n",
            upper->overviewPages.size(),upper->desktopTiles.size(),overviewCards.size(),upper->overviewCards.size());
        if(!secondaryOverviewRoot||!IsWindowVisible(secondaryWindow))
            throw std::runtime_error("secondary Overview did not present");
        overviewGoal=overviewProgress=1.;overviewDragging=false;
#ifdef FLOW_SPLIT_TEST
        if(HWND sample=FindWindowW(nullptr,L"Flow-Dual-Disposable-7F93")){
            auto bottom=std::find_if(overviewCards.begin(),overviewCards.end(),[&](const auto& c){return c.desktop==selected&&!c.minimized;});
            if(bottom==overviewCards.end())throw std::runtime_error("lower grid empty");
            const POINT pos{(bottom->to.left+bottom->to.right)/2-work.left,(bottom->to.top+bottom->to.bottom)/2-work.top};
            HoverAt(pos);
            if(!glowPointer||glowFade.end<=0)throw std::runtime_error("lower hover failed");
            pressedApp=int(bottom-overviewCards.begin());appPress=appPointer=pos;
            TrackAppDrag({pos.x,-240});
            for(int i=0;i<14;i++)TickAppDrag();
            if(!continuation||dragClones.size()!=1||appDragFactor<1.04||appDragBounds.y>=0)
                throw std::runtime_error("upward seam scale lost");
            std::fprintf(logFile,"UPWARD SEAM PASS scale=%.3f width=%.0f source=%ld\n",appDragFactor,appDragBounds.scale*(bottom->from.right-bottom->from.left),bottom->from.right-bottom->from.left);
            CancelAppDrag();

            auto& u=*upper;
            auto hit=std::find_if(u.overviewCards.begin(),u.overviewCards.end(),[&](const auto& c){return c.source==sample&&c.desktop==original;});
            if(hit==u.overviewCards.end())throw std::runtime_error("fixture missing from upper grid");
            const POINT center{(hit->to.left+hit->to.right)/2-u.work.left,(hit->to.top+hit->to.bottom)/2-u.work.top};
            auto msg=[&](UINT m,POINT pt){SendMessageW(secondaryWindow,m,m==WM_LBUTTONUP?0:MK_LBUTTON,MAKELPARAM(pt.x,pt.y));};
            msg(WM_MOUSEMOVE,center);
            if(!u.glowPointer||u.glowFade.end<=0)throw std::runtime_error("upper glow not active");
            const auto tile=u.desktopTiles[neighbor];
            POINT dest{(tile.left+tile.right)/2-LONG(u.dockScroll),tile.top+50};
            msg(WM_LBUTTONDOWN,dest);msg(WM_MOUSEMOVE,{dest.x+116,dest.y});
            if(!u.desktopDragging)throw std::runtime_error("upper tile drag failed");
            u.TickDesktopDrag();u.CancelDesktopDrag();
            std::fputs("UPPER HOVER AND TILE LIFT PASS\n",logFile);
            msg(WM_LBUTTONDOWN,center);
            if(u.pressedApp<0||u.overviewCards[u.pressedApp].source!=sample)throw std::runtime_error("upper pickup failed");
            msg(WM_MOUSEMOVE,{center.x,work.top-u.work.top+250});
            for(int i=0;i<10;i++)u.TickAppDrag();
            if(!u.continuation||u.appDragFactor<1.01)throw std::runtime_error("continuous drag failed");
            std::fprintf(logFile,"SEAM PASS factor=%.3f clones=%zu\n",u.appDragFactor,u.dragClones.size());
            msg(WM_MOUSEMOVE,dest);u.TickAppDrag();msg(WM_LBUTTONUP,dest);
            if(!u.appDropStarted||u.appDropDesktop!=neighbor)throw std::runtime_error("upper assignment not armed");
            u.appDropStarted=Now()-.31;u.TickAppDrag();
            Sleep(150);GUID actual{};
            if(FAILED(publicManager->GetWindowDesktopId(sample,&actual))||!IsEqualGUID(actual,desktops.ids[neighbor]))throw std::runtime_error("upper drop did not reach desktop");
            if(!MoveOverviewWindow(sample,original))throw std::runtime_error("fixture return failed");
            std::fputs("UPPER DESKTOP ASSIGNMENT PASS\n",logFile);
        }
        else throw std::runtime_error("test fixture absent");
#endif
        for(int direction:{-1,1}){
            Begin(10000,width);Move(1500*direction,GetTickCount());
            if(!overviewBrowsing||!IsWindowVisible(secondaryWindow))throw std::runtime_error("dual swipe did not begin");
            Finish(GetTickCount(),true);
            if(!upper->desktopDock||!upper->versionBadge||!upper->overviewStrip||!IsWindowVisible(secondaryWindow))throw std::runtime_error("dual swipe lost dock");
        }
        std::fputs("PAIRED SWIPE PASS both directions with cancelled release and dock retained\n",logFile);
        CloseOverview();
        if(IsWindowVisible(secondaryWindow))throw std::runtime_error("secondary Overview did not hide");
#ifdef FLOW_SPLIT_TEST
        return;
#endif
        acceptInputs=false;
        const auto secondary=std::find_if(displayLayout.begin(),displayLayout.end(),[](const auto& d){return !d.primary;});
        HWND fixture=CreateWindowExW(WS_EX_NOACTIVATE,L"Static",L"Flow placement check",WS_POPUP,
            work.left+40,work.top+40,320,180,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
        if(!fixture)throw std::runtime_error("could not create placement fixture");
        const bool moved=MoveOverviewWindowToMonitor(fixture,{secondary->work.left+100,secondary->work.top+100})&&
            MonitorFromWindow(fixture,MONITOR_DEFAULTTONULL)==secondary->monitor;
        const bool returned=moved&&MoveOverviewWindowToMonitor(fixture,{work.left+100,work.top+100})&&
            MonitorFromWindow(fixture,MONITOR_DEFAULTTONULL)==currentDisplay.monitor;
        DestroyWindow(fixture);
        if(!returned)throw std::runtime_error("cross-monitor placement failed");
        std::fputs("DUAL OVERVIEW PASS; second overlay opened and closed, disposable window moved in both directions\n",logFile);
    }
    void TraceSwitchPhase(const char* phase,int from,int to,double started) const {
        const double elapsedMs=(Now()-started)*1000.;
        if(intensiveLogging||elapsedMs>=30.)
            std::fprintf(logFile,"DESKTOP PHASE tick=%llu swipe=%u phase=%s from=%d to=%d ms=%.1f\n",
                static_cast<unsigned long long>(GetTickCount64()),swipeId,phase,from,to,elapsedMs);
    }
    bool CanReuseDesktopScenes() const {
        return acceptInputs&&!secondaryWindow&&root&&sceneRoot&&
            desktopScenes.size()==sceneDesktopIds.size()&&
            std::equal(sceneDesktopIds.begin(),sceneDesktopIds.end(),desktops.ids.begin(),desktops.ids.end(),
                [](const GUID& a,const GUID& b){return IsEqualGUID(a,b)!=FALSE;});
    }
    bool DesktopFrameReady(double since,double now,double limit) const {
        if(!since||now-since>=limit)return true;
        if(now-since<.016)return false;
        DCOMPOSITION_FRAME_STATISTICS frame{};
        return SUCCEEDED(device->GetFrameStatistics(&frame))&&
            static_cast<double>(frame.lastFrameTime.QuadPart)/frequency>=since;
    }
    static bool CompositedShellOrBrowser(HWND hwnd){
        wchar_t name[64]{};
        return GetClassNameW(hwnd,name,64)>0&&
            (!wcscmp(name,L"Chrome_WidgetWin_1")||!wcscmp(name,L"MozillaWindowClass")||
             !wcscmp(name,L"CabinetWClass")||!wcscmp(name,L"ExploreWClass"));
    }
    // A validated DWM clone can follow the same compositor strip as the
    // other apps. Keep native handling for unsupported or protected surfaces.
    bool CanSlideFullscreen(HWND hwnd,int origin) const {
        const bool pair=secondaryWindow&&secondaryStrip&&sceneRoot&&acceptInputs&&displayLayout.size()==2;
        if(fullscreenPreview||origin<0||origin>=static_cast<int>(desktops.ids.size()))return false;
        if(pair){
            QUERY_USER_NOTIFICATION_STATE state{};
            if(FAILED(SHQueryUserNotificationState(&state))||state==QUNS_RUNNING_D3D_FULL_SCREEN||
               displaySuspended||sceneLayoutStale||origin!=selected)return false;
        }else if(!animationFirst||displayLayout.size()!=1||!CanReuseDesktopScenes())return false;
        DWORD affinity=0,pid=0;
        if(GetWindowDisplayAffinity(hwnd,&affinity)&&affinity!=WDA_NONE)return false;
        const DWORD tid=GetWindowThreadProcessId(hwnd,&pid);
        if(!tid||!RestorePresented(hwnd)||!std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& s){
            return s.desktop==origin&&s.window==hwnd&&!s.minimized&&s.thread==tid&&s.process==pid&&
                CoversDisplay(s.bounds,currentDisplay.bounds);
        }))return false;
        return std::any_of(thumbnails.begin(),thumbnails.end(),[&](const Thumbnail& t){
            SIZE size{};
            return t.source==hwnd&&t.handle&&SUCCEEDED(DwmQueryThumbnailSourceSize(t.handle,&size))&&
                size.cx>=width*3/4&&size.cy>=height*3/4;
        });
    }
    bool FullOnOutput(HWND h)const{
        if(!h||h==window||h==secondaryWindow||IsIconic(h)||!IsWindowVisible(h)||IsShellFocus(h)||
           (GetWindowLongPtrW(h,GWL_EXSTYLE)&WS_EX_TOOLWINDOW))return false;
        RECT b{};MONITORINFO info{sizeof(info)};
        if(!GetMonitorInfoW(MonitorFromWindow(h,MONITOR_DEFAULTTONULL),&info)||!GetWindowRect(h,&b))return false;
        if(IsZoomed(h)){
            RECT frame{};
            if(FAILED(DwmGetWindowAttribute(h,DWMWA_EXTENDED_FRAME_BOUNDS,&frame,sizeof(frame))))return false;
            b=frame;
        }
        return CoversDisplay(b,info.rcMonitor);
    }
    bool UseNativeFullscreen(HWND hwnd,int origin){
        if(!IsFullscreenWindow(hwnd)&&FullOnOutput(hwnd))return true;
        if(origin<0||origin>=static_cast<int>(desktops.ids.size())||!PreviewDesktopMatches(hwnd,origin))return false;
        // A newly restored game can still be marked minimized in the previous scan.
        if(((animationFirst&&!secondaryWindow&&displayLayout.size()==1)||secondaryWindow)&&!fullscreenPreview&&
           !CanSlideFullscreen(hwnd,origin)&&RestorePresented(hwnd)&&
           (dirty||sceneLayoutStale||origin!=selected))Rebuild();
        if(!CanSlideFullscreen(hwnd,origin))return true;
        if(intensiveLogging)std::fprintf(logFile,"FULLSCREEN live-strip origin=%d\n",origin);
        return false;
    }
    int gameStripOrigin=-1;
    bool IsFullscreenWindow(HWND candidate) const {
        if(!candidate||candidate==window||candidate==GetShellWindow()||IsIconic(candidate)||
           !IsWindowVisible(candidate)||GetAncestor(candidate,GA_ROOT)!=candidate)return false;
        if(GetWindowLongPtrW(candidate,GWL_EXSTYLE)&WS_EX_TOOLWINDOW)return false;
        RECT bounds{};
        if(!GetWindowRect(candidate,&bounds)||!CoversDisplay(bounds,currentDisplay.bounds))return false;
        if(IsZoomed(candidate)){
            // GetWindowRect can include the invisible resize borders of a
            // maximized work-area window on displays with a narrow taskbar.
            RECT frame{};
            if(SUCCEEDED(DwmGetWindowAttribute(candidate,DWMWA_EXTENDED_FRAME_BOUNDS,&frame,sizeof(frame)))&&
               !CoversDisplay(frame,currentDisplay.bounds))return false;
        }
        wchar_t className[32]{};
        GetClassNameW(candidate,className,static_cast<int>(std::size(className)));
        return wcscmp(className,L"WorkerW")!=0&&wcscmp(className,L"Progman")!=0;
    }
    void StartFullscreenCapture(HWND source){
        if(!fullscreenPreview||fullscreenSlide||displayLayout.size()!=1)return;
        if(fullscreenCapture.valid()){
            if(fullscreenCapture.wait_for(std::chrono::seconds(0))!=std::future_status::ready){
                return;
            }
            if(fullscreenCaptureSource==source)return;
            fullscreenCapture={};
        }
        fullscreenCaptureSource=nullptr;
        DWORD affinity=0;
        if(GetWindowDisplayAffinity(source,&affinity)&&affinity!=WDA_NONE)return;
        std::packaged_task<FlowFullscreen::Frame()> capture([source, display=currentDisplay]{
            try {
                auto frame=FlowFullscreen::ReadFrame(display.monitor,display.bounds,source);
                if(!frame.pixels.empty())return frame;

                // Composed fullscreen windows can remain readable when output
                // duplication is unavailable. Sample only the outgoing desktop.
                if(GetForegroundWindow()!=source||!RestorePresented(source))return FlowFullscreen::Frame{};
                const auto& bounds=display.bounds;
                RECT windowBounds{};
                if(!GetWindowRect(source,&windowBounds)||!CoversDisplay(windowBounds,bounds))
                    return FlowFullscreen::Frame{};
                const int width=bounds.right-bounds.left,height=bounds.bottom-bounds.top;
                frame.width=std::min(width,768);
                frame.height=std::max(1,height*frame.width/width);
                frame.pixels=Sample(bounds.left,bounds.top,width,height,frame.width,frame.height);
                if(GetForegroundWindow()!=source||!RestorePresented(source)||
                   std::none_of(frame.pixels.begin(),frame.pixels.end(),[](DWORD pixel){return pixel&0xffffffu;}))
                    return FlowFullscreen::Frame{};
                for(auto& pixel:frame.pixels)pixel|=0xff000000u;
                return frame;
            }catch(const std::exception&) { return FlowFullscreen::Frame{}; }
        });
        auto result=capture.get_future();
        try { std::thread(std::move(capture)).detach(); }
        catch(const std::system_error&) { return; }
        fullscreenCapture=std::move(result);
        fullscreenCaptureSource=source;
    }
    void StopFullscreenSlide(){
        fullscreenSlide.reset();
        fullscreenDeparture.reset();
        fullscreenCaptureSource=nullptr;
        if(!std::exchange(fullscreenSlideUntil,0.))return;
        ShowWindow(window,SW_HIDE);
        Check(target->SetRoot(sceneRoot.Get()),"restore desktop scene after fullscreen slide");
        Check(device->Commit(),"restore hidden desktop scene");
    }
    void TickFullscreenSlide(double now,const RECT* settledWork=nullptr){
        if(fullscreenSlideUntil){
            if(now>=fullscreenSlideUntil||!SwitchingEnabled()){
                StopFullscreenSlide();
                if(!displaySuspended&&SwitchingEnabled())AllowPostMotionCapture();
            }
            else if(displaySuspended){
                const int current=desktops.Current();
                if(current<0||current>=static_cast<int>(desktops.ids.size())||
                   !IsEqualGUID(desktops.ids[current],fullscreenSlideDesktop))StopFullscreenSlide();
            }
            return;
        }
        if(!fullscreenSlide)return;
        const auto request=*fullscreenSlide;
        const double age=now-request.committedAt;
        if(age>.48||active||overviewVisible||!SwitchingEnabled()||displayLayout.size()!=1||
           currentDisplay.monitor!=request.monitor){
            std::fprintf(logFile,"FULLSCREEN slide skipped age_ms=%.0f\n",age*1000.);
            StopFullscreenSlide();
            return;
        }
        if(!request.confirmed||NativeSwitchPending()||(displaySuspended&&!settledWork)||age<.075)return;
        if(!fullscreenCapture.valid()||fullscreenCaptureSource!=request.source)return StopFullscreenSlide();
        if(fullscreenCapture.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        auto frame=fullscreenCapture.get();
        StopFullscreenSlide();
        const int current=desktops.Current();
        if(frame.pixels.empty()){
            std::fputs("FULLSCREEN slide skipped: no usable frame\n",logFile);
            return;
        }
        if(current<0||current>=static_cast<int>(desktops.ids.size())||
           !IsEqualGUID(desktops.ids[current],request.destination)){
            std::fputs("FULLSCREEN slide skipped: destination changed\n",logFile);
            return;
        }
        const HWND foreground=GetForegroundWindow();
        GUID foregroundDesktop{};
        if(foreground!=request.source&&IsFullscreenWindow(foreground)&&RestorePresented(foreground)&&
           SUCCEEDED(publicManager->GetWindowDesktopId(foreground,&foregroundDesktop))&&
           IsEqualGUID(foregroundDesktop,request.destination)){
            std::fputs("FULLSCREEN slide skipped: destination already presenting fullscreen\n",logFile);
            return;
        }
        // Reveal the actual destination underneath the retained source. Start
        // partway across so we never re-cover the entire desktop after landing.
        try {
            CancelSourceScan();
            const RECT area=settledWork?*settledWork:work;
            const int slideWidth=area.right-area.left,slideHeight=area.bottom-area.top;
            auto surface=UploadUiSurface(frame.width,frame.height,frame.pixels.data());
            ComPtr<IDCompositionVisual2> outgoing;
            ComPtr<IDCompositionEffectGroup> opacity;
            Check(device->CreateVisual(&outgoing),"create fullscreen departure visual");
            Check(outgoing->SetContent(surface.Get()),"attach fullscreen departure frame");
            const auto& bounds=currentDisplay.bounds;
            const D2D_MATRIX_3X2_F scale{
                float(bounds.right-bounds.left)/frame.width,0.f,0.f,
                float(bounds.bottom-bounds.top)/frame.height,float(bounds.left-area.left),float(bounds.top-area.top)};
            Check(outgoing->SetTransform(scale),"fit retained frame without stretching it into the work area");
            constexpr double duration=.17;
            const float distance=static_cast<float>(-request.direction*slideWidth);
            auto slide=UiCurve(distance*std::clamp(float(age*2.),.24f,.65f),distance,duration);
            auto fade=UiCurve(.92f,0.f,duration);
            Check(outgoing->SetOffsetX(slide.Get()),"slide fullscreen frame out");
            Check(device->CreateEffectGroup(&opacity),"create fullscreen frame fade");
            Check(opacity->SetOpacity(fade.Get()),"fade outgoing fullscreen frame");
            Check(outgoing->SetEffect(opacity.Get()),"attach fullscreen frame fade");
            Check(target->SetRoot(outgoing.Get()),"attach fullscreen departure slide");
            fullscreenSlideUntil=Now()+duration+.04;
            fullscreenSlideDesktop=request.destination;
            Check(device->Commit(),"submit fullscreen departure slide");
            if(!SetWindowPos(window,HWND_TOPMOST,area.left,area.top,slideWidth,slideHeight,
               SWP_NOACTIVATE|SWP_SHOWWINDOW))
                throw std::runtime_error("fullscreen departure overlay unavailable");
            std::fprintf(logFile,"FULLSCREEN slide shown age_ms=%.0f\n",age*1000.);
        }catch(const std::exception&){
            if(fullscreenSlideUntil)StopFullscreenSlide();
            std::fputs("FULLSCREEN slide skipped: presentation failed\n",logFile);
        }
    }
    bool SwitchFromFullscreen(int origin,int destination,bool allowCaptureGrace=true){
        if(origin<0||destination<0||origin==destination||
           destination>=static_cast<int>(desktops.ids.size()))return false;
        const HWND foreground=GetForegroundWindow();
        if(!FullOnOutput(foreground)&&!(mode.frozen&&foreground==mode.game&&GameIdentity()))return false;
        GUID desktop{};
        DWORD process=0;
        const DWORD thread=GetWindowThreadProcessId(foreground,&process);
        if(!thread||FAILED(publicManager->GetWindowDesktopId(foreground,&desktop))||
           !IsEqualGUID(desktop,desktops.ids[origin]))return false;
        if(allowCaptureGrace){
            StartFullscreenCapture(foreground);
            if(fullscreenCaptureSource==foreground&&fullscreenCapture.valid()&&
               fullscreenCapture.wait_for(std::chrono::seconds(0))!=std::future_status::ready){
                fullscreenDeparture=FullscreenDeparture{desktop,desktops.ids[destination],foreground,Now()+.12};
                return true;
            }
        }
        fullscreenReturn=FullscreenReturn{foreground,thread,process,desktop,Now()};
        // A cloaked exclusive app can keep the output in its low mode on an empty desktop.
        const bool yielding=mode.frozen&&foreground==mode.game&&GameIdentity()&&!IsIconic(foreground);
        if(yielding)ShowWindowAsync(foreground,SW_MINIMIZE);
        if(fullscreenCaptureSource==foreground&&fullscreenCapture.valid()){
            fullscreenSlide=FullscreenSlide{desktops.ids[destination],foreground,currentDisplay.monitor,
                destination>origin?1:-1,Now()};
        }
        selected=origin;
        if(!RequestNativeDesktop(destination)){
            if(yielding&&GameIdentity()&&IsIconic(foreground))ShowWindowAsync(foreground,SW_RESTORE);
            fullscreenReturn.reset();
            StopFullscreenSlide();
            return false;
        }
        std::fprintf(logFile,"FULLSCREEN native departure from=%d to=%d\n",origin,destination);
        return true;
    }
    void DispatchFullscreenDeparture(double now){
        if(!fullscreenDeparture)return;
        const auto request=*fullscreenDeparture;
        if(GetForegroundWindow()!=request.source||!SwitchingEnabled()||displaySuspended||overviewVisible){
            StopFullscreenSlide();
            return;
        }
        if(now<request.deadline&&fullscreenCapture.valid()&&
           fullscreenCapture.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        fullscreenDeparture.reset();
        const int origin=desktops.Current();
        if(origin<0||!IsEqualGUID(desktops.ids[origin],request.origin))return;
        const auto target=std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& desktop){
            return IsEqualGUID(desktop,request.destination)!=FALSE;
        });
        if(target!=desktops.ids.end())
            SwitchFromFullscreen(origin,static_cast<int>(target-desktops.ids.begin()),false);
    }
    void RememberFullscreenGame(HWND source,int index,bool overview){
        if(!acceptInputs||index<0||index>=static_cast<int>(desktops.ids.size())||
           !FullOnOutput(source)||CompositedShellOrBrowser(source))return;
        DWORD pid=0;
        const DWORD tid=GetWindowThreadProcessId(source,&pid);
        GUID id{};
        if(!tid||FAILED(publicManager->GetWindowDesktopId(source,&id))||
           !IsEqualGUID(id,desktops.ids[index]))return;
        fullscreenReturn=FullscreenReturn{source,tid,pid,id,Now(),overview};
        nextFullscreenCheck=0.;
        if(intensiveLogging)std::fprintf(logFile,"FULLSCREEN arm index=%d pid=%lu overview=%d\n",index,pid,overview);
    }
    void MarkFullscreenAway(){
        auto& e=*fullscreenReturn;
        e.departed=true;
        e.landedAt=e.lastAttempt=e.presentedAt=0.;
        e.attempts=0;e.focusRequested=false;
    }
    void CheckFullscreenReturn(double now){
        // Never restore on an intermediate page, behind Overview or over a new selection.
        if(!fullscreenReturn||active||dragging||overviewVisible||displaySuspended||NativeSwitchPending()||
           fullscreenSwipeScale||fullscreenDeparture||fullscreenSlide||deferredOverview.waiting||
           now<nextFullscreenCheck)return;
        auto& e=*fullscreenReturn;
        nextFullscreenCheck=now+.25;
        DWORD pid=0;
        if(GetWindowThreadProcessId(e.window,&pid)!=e.thread||pid!=e.process){
            fullscreenReturn.reset();return;
        }
        const int current=desktops.Current();
        if(current<0||current>=static_cast<int>(desktops.ids.size()))return;
        if(!IsEqualGUID(desktops.ids[current],e.desktop)){
            MarkFullscreenAway();return;
        }
        if(!e.departed){
            if(now-e.requestedAt>2.)fullscreenReturn.reset();
            return;
        }
        auto finish=[&](const char* reason){
            if(intensiveLogging)std::fprintf(logFile,"FULLSCREEN return index=%d pid=%lu result=%s attempts=%u ms=%.0f\n",
                current,pid,reason,e.attempts,(now-e.landedAt)*1000.);
            fullscreenReturn.reset();
        };
        if(!e.landedAt){e.landedAt=now;nextFullscreenCheck=now+.16;return;}
        if(e.presentedAt&&IsIconic(e.window)){
            LASTINPUTINFO input{sizeof(input)};
            if(GetLastInputInfo(&input)&&static_cast<DWORD>(GetTickCount()-input.dwTime)<(now-e.presentedAt)*1000.)
                return finish("input-after-restore");
        }
        nextFullscreenCheck=now+.045;
        if(now-e.landedAt>1.6)return finish("timeout");
        if((externalLandingWindow&&externalLandingWindow!=e.window)||
           (restoringWindow&&restoringWindow!=e.window)||
           (GetAsyncKeyState(VK_LBUTTON)&0x8000)||(GetAsyncKeyState(VK_RBUTTON)&0x8000)||
           (GetAsyncKeyState(VK_MENU)&0x8000))return finish("user-selection");
        GUID actual{};
        if(FAILED(publicManager->GetWindowDesktopId(e.window,&actual)))return;
        if(!IsEqualGUID(actual,e.desktop))return finish("moved");
        if(!OverviewAppOnCurrentDesktop(e.window)||!IsWindowVisible(e.window))return;
        if(IsIconic(e.window)){
            e.presentedAt=0.;
            if(e.attempts>=1||now-e.lastAttempt<.32)return;
            e.lastAttempt=now;++e.attempts;
            const bool submitted=ShowWindowAsync(e.window,SW_RESTORE)!=FALSE;
            std::fprintf(logFile,"FULLSCREEN restore index=%d pid=%lu attempt=%u queued=%d\n",
                current,pid,e.attempts,submitted);
            return;
        }
        if(!RestorePresented(e.window))return;
        if(!e.presentedAt)e.presentedAt=now;
        const HWND fg=GetForegroundWindow();
        if(!OverviewAppFocused(e.window)&&!e.focusRequested&&(!fg||fg==window||IsShellFocus(fg))){
            e.focusRequested=true;
            SetForegroundWindow(e.window);
        }
        // Some games acknowledge restore and then minimize again as the shell hands off focus.
        if(now-e.presentedAt>=.25)return finish(OverviewAppFocused(e.window)?"focused":"visible");
    }
    bool ExtendFullscreenBottom(int index,bool includeForeground=false,bool foregroundOnly=false){
        if(overviewPilot)return false;
        const int extra=FullscreenBottomInset(currentDisplay);
        if(!extra&&!includeForeground)return false;
        HWND fg=includeForeground?GetForegroundWindow():nullptr;
        const bool known=fg&&fg!=window&&MonitorFromWindow(fg,MONITOR_DEFAULTTONEAREST)==currentDisplay.monitor&&!IsShellFocus(fg)&&!NativeSwitchPending()&&PreviewDesktopMatches(fg,index);
        const bool fullscreen=known?IsFullscreenWindow(fg):(!foregroundOnly&&TopFullscreen(index));
        if(fullscreen&&extra&&!fullscreenBottom)SetBottomCover(extra);
        return fullscreen;
    }
    void SetBottomCover(int extra){
        if(extra&&SetWindowPos(window,nullptr,0,0,width,height+extra,SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOMOVE))
            fullscreenBottom=extra;
    }
    void ResetFullscreenBottom(){
        ClearTraySlide();
        if(!fullscreenBottom)return;
        if(SetWindowPos(window,nullptr,0,0,width,height+revealBottom,SWP_NOACTIVATE|SWP_NOZORDER|SWP_NOMOVE))
            fullscreenBottom=0;
    }
    bool SceneNeedsRefresh() const {
        return sceneLayoutStale||lastWindowSetChange>lastRefresh||lastGeometryChange>lastRefresh;
    }
    bool CanReuseDirtySwipeScene(int current) const {
        if(SceneNeedsRefresh()||current<0||current!=selected)return false;
        if(secondaryWindow){
            if(!secondaryDesktopRoot||!secondaryStrip||!acceptInputs||!root||!sceneRoot||
               !std::equal(sceneDesktopIds.begin(),sceneDesktopIds.end(),desktops.ids.begin(),desktops.ids.end(),
                  [](const GUID& a,const GUID& b){return IsEqualGUID(a,b)!=FALSE;}))return false;
        }else if(!animationFirst||!CanReuseDesktopScenes())return false;
        const HWND foreground=GetForegroundWindow();
        if(IsShellFocus(foreground))return true;
        const auto source=std::find_if(overviewSources.begin(),overviewSources.end(),[&](const Source& item){
            return item.window==foreground&&(item.desktop==current||item.desktop==-2)&&!item.minimized;
        });
        DWORD process=0;
        RECT bounds{};
        return source!=overviewSources.end()&&
            GetWindowThreadProcessId(foreground,&process)==source->thread&&process==source->process&&
            RestorePresented(foreground)&&GetWindowRect(foreground,&bounds)&&EqualRect(&bounds,&source->bounds);
    }
    struct FloatLayer{
        ComPtr<IDCompositionVisual2> host,layer;
        std::vector<Thumbnail> clones;
        RECT area{};
    };
    HWND floatSource{};
    RECT floatBox{},moveInitial{};
    DWORD floatPID=0,floatThread=0;
    int floatOrigin=-1;
    double floatStart=0,floatEnd=0,floatAtRelease=1;
    bool titleHeld=false,stationaryTitle=false,wasPressed=false;
    void CheckTitleHold(){
        const bool down=(GetAsyncKeyState(VK_LBUTTON)&0x8000)!=0;
        const bool beginning=down&&!wasPressed;wasPressed=down;
        if(!down&&stationaryTitle){
            stationaryTitle=titleHeld=false;movingWindow=nullptr;
            RemovePropW(window,L"Flow.CardHeld");
        }
        if(!beginning||movingWindow||overviewVisible||active||floatSource||!acceptInputs||displaySuspended)return;
        POINT pt{};if(!GetCursorPos(&pt))return;
        HWND h=GetAncestor(WindowFromPoint(pt),GA_ROOT);
        if(!h||h!=GetForegroundWindow()||h==window||h==secondaryWindow||IsZoomed(h)||IsIconic(h)||
           !GetWindowRect(h,&moveInitial)||pt.y<moveInitial.top||pt.y>=moveInitial.top+96)return;
        DWORD_PTR hit=0;
        if(!SendMessageTimeoutW(h,WM_NCHITTEST,0,MAKELPARAM(pt.x,pt.y),SMTO_ABORTIFHUNG|SMTO_BLOCK,12,&hit)||hit!=HTCAPTION)return;
        movingWindow=h;stationaryTitle=titleHeld=true;
        SetPropW(window,L"Flow.CardHeld",HANDLE(1));
    }
    FloatLayer floatLayers[2];
    void ClearFloat(){
        if(!floatSource)return;
        KillTimer(window,31);
        for(auto& f:floatLayers){
            if(f.host&&f.layer)f.host->RemoveVisual(f.layer.Get());
            f.layer.Reset();f.host.Reset();f.clones.clear();
        }
        floatSource=nullptr;floatEnd=0;floatOrigin=-1;
        dirty=sceneLayoutStale=true;
    }
    void TickFloat(){
        if(!floatSource)return;
        if(titleHeld&&movingWindow==floatSource&&!stationaryTitle&&Now()-floatStart>.50&&
           !(GetAsyncKeyState(VK_LBUTTON)&0x8000)){
            titleHeld=false;movingWindow=nullptr;RemovePropW(window,L"Flow.CardHeld");
        }
        DWORD pid=0;bool valid=GetWindowThreadProcessId(floatSource,&pid)==floatThread&&pid==floatPID;
        const double now=Now();
        if(valid)GetWindowRect(floatSource,&floatBox);
        const double lift=std::clamp((now-floatStart)/.16,0.,1.);
        double scale=1.-.05*lift*lift*(3.-2.*lift);
        if(!floatEnd&&(!valid||movingWindow!=floatSource||!titleHeld)){
            if(dragging&&valid&&now-lastInput<.18)return;
            if(dragging)Finish(GetTickCount(),!valid);
            floatAtRelease=scale;floatEnd=now;
            int dest=selected;selected=floatOrigin;
            bool ok=valid&&dest!=floatOrigin&&PreviewDesktopMatches(floatSource,floatOrigin)&&
                desktops.Current()==floatOrigin&&MoveOverviewWindow(floatSource,dest);
            if(ok){
                ok=RequestNativeDesktop(dest);
                if(!ok)MoveOverviewWindow(floatSource,floatOrigin);
            }
            if(!ok&&dest!=floatOrigin)Animate(-floatOrigin*width,.22,.01,true);
            std::fprintf(logFile,"TITLE RELEASE from=%d to=%d moved=%d scale=%.3f\n",floatOrigin,dest,ok,scale);std::fflush(logFile);
        }
        if(floatEnd){
            double t=std::clamp((now-floatEnd)/.16,0.,1.);
            scale=floatAtRelease+(1.-floatAtRelease)*t*t*(3.-2.*t);
            if(t==1.)KillTimer(window,31);
        }
        POINT pt{};GetCursorPos(&pt);
        double ax=std::clamp(double(pt.x-floatBox.left),0.,double(std::max(0L,floatBox.right-floatBox.left)));
        for(auto& f:floatLayers)if(f.layer){
            D2D_MATRIX_3X2_F pose{float(scale),0,0,float(scale),float(floatBox.left-f.area.left+ax*(1.-scale)),float(floatBox.top-f.area.top+18*(1.-scale))};
            Check(f.layer->SetTransform(pose),"position held window");
        }
        Check(device->Commit(),"update held window");
    }
    void LiftTitle(){
        HWND h=movingWindow;
        if(!titleHeld||!h||!IsWindow(h)||IsIconic(h)||IsZoomed(h)||!PreviewDesktopMatches(h,selected)||desktops.IsPinned(h))return;
        RECT rect{};
        if(!GetWindowRect(h,&rect))return;
        if(moveInitial.right>moveInitial.left&&
           (abs((rect.right-rect.left)-(moveInitial.right-moveInitial.left))>4||
            abs((rect.bottom-rect.top)-(moveInitial.bottom-moveInitial.top))>4))return;
        if(!GetWindowRect(h,&floatBox)||floatBox.right<=floatBox.left||floatBox.bottom<=floatBox.top)return;
        if(std::none_of(overviewSources.begin(),overviewSources.end(),[&](const Source& q){return q.window==h&&q.desktop==selected;}))return;
        floatSource=h;floatOrigin=selected;floatThread=GetWindowThreadProcessId(h,&floatPID);
        floatStart=Now();floatEnd=0;
        for(int i=0;i<(secondaryWindow?2:1);++i){
            auto& f=floatLayers[i];f.host=i?secondaryDesktopRoot:sceneRoot;
            f.area=i?upper->work:work;
            Check(device->CreateVisual(&f.layer),"create held window layer");
            RECT local{0,0,floatBox.right-floatBox.left,floatBox.bottom-floatBox.top};
            if(!AddThumbnail(h,floatBox,f.layer.Get(),f.clones,true,false,nullptr,i?secondaryWindow:window,&f.area,nullptr,&local)){
                ClearFloat();return;
            }
            Check(f.host->AddVisual(f.layer.Get(),FALSE,nullptr),"lift window above desktop pages");
        }
        for(auto* list:{&thumbnails,&secondaryThumbnails})for(auto& t:*list)
            if(t.source==h)t.visual->SetOffsetY(-100000.f);
        SetTimer(window,31,12,nullptr);
        TickFloat();
        std::fputs("TITLE LIFT\n",logFile);std::fflush(logFile);
    }
    void Show(){
        if(active)return;
        keyboardRecoveryUntil=0.;recentKeyboardOrigin=-1;
        ++captureSession;
        RestoreExpiredSwitchPreviews(Now());
        int current=desktops.Current();
        if(sceneLayoutStale||current!=selected||(dirty&&!CanReuseDirtySwipeScene(current))){
            const double started=Now();
            Rebuild();
            TraceSwitchPhase("rebuild-before-reveal",selected,selected,started);
            current=selected;
        }else if(dirty&&intensiveLogging){
            std::fputs("SWIPE SCENE reused pending post-motion refresh\n",logFile);
        }
        UpdateRenderPriority(acceptInputs);
        gpuHeadroom.Update(acceptInputs&&!secondaryWindow);
        if(current<0)throw std::runtime_error("current desktop unavailable");
        // The shell can retain the previous (cloaked) fullscreen foreground
        // on an empty desktop. Use the actual bottom surface before covering it.
        ResetFullscreenBottom();
        const HWND bar=DisplayTray();
        const int inset=FullscreenBottomInset(currentDisplay);
        const bool trayExposed=inset&&bar&&GetAncestor(WindowFromPoint(
            {work.left+width/2,work.bottom+inset/2}),GA_ROOT)==bar;
        const HWND foreground=GetForegroundWindow();
        const bool ownFullscreen=IsFullscreenWindow(foreground)&&std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& s){
            return s.window==foreground&&(s.desktop==current||s.desktop==-2);
        });
        // A shell focus handoff can outlive the completed switch. Confirm the
        // visible page directly before treating an exposed tray as a windowed page.
        const HWND front=!ownFullscreen&&trayExposed?TopFullscreen(current):nullptr;
        const bool visibleFull=front&&CompositedShellOrBrowser(front)&&
            GetAncestor(WindowFromPoint({work.left+width/2,work.top+height/2}),GA_ROOT)==front;
        if(visibleFull)SetBottomCover(inset);
        const bool fullscreen=visibleFull||((ownFullscreen||!trayExposed)&&ExtendFullscreenBottom(current,true));
        gameStripOrigin=-1;
        if(ownFullscreen&&!CompositedShellOrBrowser(foreground)&&CanSlideFullscreen(foreground,current)){
            DWORD process=0;
            const DWORD thread=GetWindowThreadProcessId(foreground,&process);
            if(thread){
                gameStripOrigin=current;
                fullscreenReturn=FullscreenReturn{foreground,thread,process,desktops.ids[current],Now()};
            }
        }
        selected=current;timeline=std::make_unique<CompositorTimeline>(Now(),-selected*width);
        RemoveDepartureCover();
        if(animationFirst&&gpuHeadroom.UnderPressure()){
            const bool cached=StageDepartureCover(current);
            if(fullscreen||!cached)
                std::fprintf(logFile,"DEPARTURE COVER origin=%d fullscreen=%d cached=%d\n",current,fullscreen,cached);
        }
        StageDesktopTrajectory(*timeline);
        Check(root->SetOffsetX(static_cast<float>(-selected*width)),"align before reveal");
        if(secondaryStrip){
            auto out=std::find_if(displayLayout.begin(),displayLayout.end(),[](auto& d){return !d.primary;});
            if(out!=displayLayout.end()){
                if(!upper){upper=std::make_unique<Renderer>();upper->companionView=true;upperRebuild=true;}
                auto& u=*upper;
                u.coordinator=this;u.window=secondaryWindow;u.currentDisplay=*out;u.work=out->work;
                u.width=secondaryWidth;u.height=u.work.bottom-u.work.top;
                u.device=device;u.d3d=d3d;u.createShared=createShared;u.sceneRoot=secondaryDesktopRoot;
                u.desktops=desktops;u.selected=selected;u.overviewVisible=false;
                u.overviewSources.clear();
                for(const auto& item:overviewSources){
                    RECT area{};
                    if(IntersectRect(&area,&item.bounds,&u.work))u.overviewSources.push_back(item);
                }
                u.ResetFullscreenBottom();
                HWND activeUpper=u.TopFullscreen(current);
                const int upperInset=FullscreenBottomInset(*out);
                if(activeUpper&&upperInset){
                    HWND visible=GetAncestor(WindowFromPoint({u.work.left+u.width/2,u.work.bottom+upperInset/2}),GA_ROOT);
                    if(visible!=u.DisplayTray())u.SetBottomCover(upperInset);
                }
            }
            Check(secondaryTarget->SetRoot(secondaryDesktopRoot.Get()),"attach secondary desktop root");
            secondaryOverviewDesktop=-1;
            Check(secondaryStrip->SetOffsetX(static_cast<float>(-selected*secondaryWidth)),"align secondary reveal");
        }
        if(titleHeld&&movingWindow)LiftTitle();
        double started=Now();
        const bool asyncOverlay=acceptInputs&&shellSwitch.Started();
        Check(device->Commit(),"prepare reveal");
        if(!asyncOverlay)Check(device->WaitForCommitCompletion(),"finish reveal preparation");
        TraceSwitchPhase("reveal-commit-wait",selected,selected,started);
        started=Now();
        if(!SetWindowPos(window,HWND_TOPMOST,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW))
            throw std::runtime_error("could not show desktop overlay");
        desktopOverlayShownAt=asyncOverlay?Now():0.;
        if(secondaryWindow)ShowWindow(secondaryWindow,SW_SHOWNOACTIVATE);
        if(!asyncOverlay)Check(DwmFlush(),"present overlay before changing real desktop");
        TraceSwitchPhase("reveal-present-wait",selected,selected,started);
        active=true;PublishOverview();
    }
    void RestoreExternalLayout(){
        if(!active&&deferredNative<0&&nativeRequest<0)RemoveLandingCover();
        if(std::exchange(externalCoverVisible,false)){
            ShowWindow(window,SW_HIDE);
            ResetFullscreenBottom();
        }
        externalPrestageId=0;
        externalPrestageDesktop=-1;
        if(externalScene<0&&externalSlots.empty()&&!externalLandingWindow)return;
        if(!externalSlots.empty()){
            for(size_t i=0;i<externalSlots.size();++i)
                if(externalSlots[i]!=static_cast<int>(i))
                    Check(desktopScenes[i]->SetOffsetX(static_cast<float>(i*width)),"restore retargeted desktop slot");
            externalSlots.clear();
        }else if(externalScene>=0){
            Check(desktopScenes[externalScene]->SetOffsetX(static_cast<float>(externalScene*width)),"restore external destination slot");
            Check(desktopScenes[externalSlot]->SetOffsetX(static_cast<float>(externalSlot*width)),"restore external neighbor slot");
        }
        Check(root->SetOffsetX(static_cast<float>(-selected*width)),"align actual desktop");
        timeline=std::make_unique<CompositorTimeline>(Now(),-selected*width);
        Check(device->Commit(),"restore desktop strip order");
        externalScene=externalSlot=-1;
        externalPrestageId=0;
        externalPrestageDesktop=-1;
        externalLandingWindow=nullptr;
        externalOrigin=externalDestination=-1;
        externalSwitchObservedAt=0.;
    }
    enum class LandingPreview { Missing, Reused, Stale };
    LandingPreview RaiseCachedThumbnail(HWND source,IDCompositionVisual* parent){
        const auto cached=std::find_if(thumbnails.begin(),thumbnails.end(),[&](const Thumbnail& item){
            return item.source==source;
        });
        if(cached==thumbnails.end())return LandingPreview::Missing;
        if(cached->parent!=parent)return LandingPreview::Stale;
        if(cached->cachedBounds&&!RestoreLiveSwitchPreview(*cached))return LandingPreview::Missing;
        Check(parent->RemoveVisual(cached->visual.Get()),"detach existing landing preview before raising");
        Check(parent->AddVisual(cached->visual.Get(),FALSE,nullptr),"raise existing landing preview");
        dirty=true;
        return LandingPreview::Reused;
    }
    static bool IsShellFocus(HWND source){
        return source&&(source==GetShellWindow()||source==GetDesktopWindow()||
            source==FindWindowW(L"Shell_TrayWnd",nullptr)||source==FindWindowW(L"Shell_SecondaryTrayWnd",nullptr));
    }
    void TraceExternal(unsigned long long id,const char* stage,int actual=-1,double elapsed=-1.,DWORD process=0) const {
        if(intensiveLogging)
            std::fprintf(logFile,"EXTERNAL TRACE tick=%llu id=%llu stage=%s selected=%d actual=%d elapsed_ms=%.1f pid=%lu\n",
                static_cast<unsigned long long>(GetTickCount64()),id,stage,selected,actual,elapsed,static_cast<unsigned long>(process));
    }
    bool FinishExternalAttempt(const char* reason,int actual=-1){
        TraceExternal(externalPendingId,reason,actual,(Now()-externalEventAt)*1000.);
        if(intensiveLogging&&externalBlocker)
            std::fprintf(logFile,"EXTERNAL OUTCOME id=%llu result=%s last_blocker=%s\n",
                externalPendingId,reason,externalBlocker);
        externalBlocker=nullptr;
        if(!externalLandingWindow&&(externalCoverVisible||externalPrestageId)&&std::string_view(reason)!="accepted")
            RestoreExternalLayout();
        externalPrestageId=0;
        externalPrestageDesktop=-1;
        externalForeground=nullptr;
        KillTimer(window,ExternalRetryTimer);
        return false;
    }
    bool RetryExternalAttempt(const char* reason,int actual=-1){
        if(!externalBlocker||std::string_view(externalBlocker)!=reason)
            TraceExternal(externalPendingId,reason,actual,(Now()-externalEventAt)*1000.);
        externalBlocker=reason;
        SetTimer(window,ExternalRetryTimer,10,nullptr);
        return false;
    }
    static bool ExternalDesktopChanged(int actual,int target){return actual>=0&&actual!=target;}
    void InterruptExternalSlide(int actual){
        std::fprintf(logFile,"EXTERNAL ACTIVATION superseded id=%llu actual=%d target=%d\n",externalSlideId,actual,selected);
        TraceExternal(externalSlideId,"superseded-desktop",actual);
        ShowWindow(window,SW_HIDE);
        ResetFullscreenBottom();
        active=false;
        RestoreExternalLayout();
        dirty=true;
        selected=actual;
        if(externalForeground)FinishExternalAttempt("superseded-native",actual);
        else KillTimer(window,ExternalRetryTimer);
        PublishOverview();
        if(deferredOverview.waiting)StartDeferredOverview();
    }
    static int ExternalRenderedSlot(int desktop,int destination,int swappedSlot){
        if(swappedSlot<0)return desktop;
        if(desktop==destination)return swappedSlot;
        if(desktop==swappedSlot)return destination;
        return desktop;
    }
    int RetargetExternalSlot(int actual,double now){
        if(externalSlots.empty()){
            for(int i=0;i<static_cast<int>(desktopScenes.size());++i)
                externalSlots.push_back(ExternalRenderedSlot(i,externalScene,externalSlot));
        }
        const double page=-timeline->At(now).x/width;
        const double splicePage=-timeline->At(now+.008).x/width;
        const int left=static_cast<int>(std::floor(std::min(page,splicePage)));
        const int right=static_cast<int>(std::ceil(std::max(page,splicePage)));
        const int oldSlot=externalSlots[actual];
        if(oldSlot>=left&&oldSlot<=right)return oldSlot;
        const int slot=actual>selected?right+1:left-1;
        if(slot==oldSlot)return slot;
        const auto occupant=std::find(externalSlots.begin(),externalSlots.end(),slot);
        if(occupant!=externalSlots.end()){
            const auto desktop=static_cast<size_t>(occupant-externalSlots.begin());
            Check(desktopScenes[desktop]->SetOffsetX(static_cast<float>(oldSlot*width)),"move offscreen desktop aside");
            *occupant=oldSlot;
        }
        Check(desktopScenes[actual]->SetOffsetX(static_cast<float>(slot*width)),"stage new taskbar destination");
        externalSlots[actual]=slot;
        return slot;
    }
    void ResolveExternalDesktopChange(int actual){
        if(!ExternalDesktopChanged(actual,selected)){
            externalSwitchObservedAt=0.;
            if(!externalForeground)KillTimer(window,ExternalRetryTimer);
            return;
        }
        const double now=Now();
        if(!externalSwitchObservedAt)externalSwitchObservedAt=now;
        const bool samePair=actual==externalOrigin||actual==externalDestination;
        if(!deferredOverview.waiting&&SwitchingEnabled()&&!sceneLayoutStale){
            GUID id{};
            const HWND landing=externalForeground;
            if(landing&&now-externalEventAt<ExternalRetargetBudget&&GetForegroundWindow()==landing&&
               RestorePresented(landing)&&actual<static_cast<int>(desktopScenes.size())&&
               SUCCEEDED(publicManager->GetWindowDesktopId(landing,&id))&&IsEqualGUID(id,desktops.ids[actual])&&
               RaiseCachedThumbnail(landing,desktopSceneContents[actual].Get())==LandingPreview::Reused){
                const auto attempt=externalPendingId;
                TraceExternal(externalSlideId,"retargeted",actual);
                const int slot=samePair&&externalSlots.empty()
                    ?ExternalRenderedSlot(actual,externalScene,externalSlot):RetargetExternalSlot(actual,now);
                FinishExternalAttempt(samePair?"continuous-reversal":"continuous-retarget",actual);
                externalSlideId=attempt;
                externalLandingWindow=landing;
                externalSwitchObservedAt=0.;
                selected=actual;
                SlideTray(actual,.36,landing);
                Animate(-slot*width,.36,.008,true);
                PublishOverview();
                std::fprintf(logFile,"EXTERNAL ACTIVATION RETARGET id=%llu to=%d\n",attempt,actual);
                return;
            }
            // Explorer can report the desktop before it reports the activated
            // foreground window. Keep the current cover through that gap.
            if(now-externalSwitchObservedAt<.090){
                SetTimer(window,ExternalRetryTimer,10,nullptr);
                return;
            }
        }
        InterruptExternalSlide(actual);
    }
    bool PlayExternalActivation(){
        if(fullscreenSlide||fullscreenSlideUntil){
            if(externalForeground)FinishExternalAttempt("fullscreen-slide");
            return false;
        }
        if(active&&externalLandingWindow){
            const int actual=desktops.Current();
            if(ExternalDesktopChanged(actual,selected)){
                ResolveExternalDesktopChange(actual);
                return true;
            }
            externalSwitchObservedAt=0.;
            if(!externalForeground)KillTimer(window,ExternalRetryTimer);
        }
        if(!externalForeground)return false;
        if(!SwitchingEnabled()||displaySuspended||secondaryWindow)return FinishExternalAttempt("unavailable");
        if(overviewVisible||(active&&!externalLandingWindow))return FinishExternalAttempt("other-route");
        const double budget=active&&externalLandingWindow?ExternalRetargetBudget:
            externalCoverVisible?ExternalCoveredBudget:ExternalStartBudget;
        if(Now()-externalEventAt>=budget){
            // A missed activation must not leave the next click on the wrong origin.
            if(!active&&!externalCoverVisible&&!externalPrestageId&&!NativeSwitchPending()&&
               GetForegroundWindow()==externalForeground&&RestorePresented(externalForeground)){
                const int confirmed=desktops.Current();
                if(confirmed>=0&&confirmed!=selected&&PreviewDesktopMatches(externalForeground,confirmed)){
                    selected=nativeConfirmed=confirmed;
                    dirty=sceneLayoutStale=true;
                    overviewCacheDesktop=-1;
                }
            }
            return FinishExternalAttempt("expired");
        }
        if(active)return RetryExternalAttempt("external-in-flight",selected);
        if(sceneLayoutStale)return RetryExternalAttempt("scene-stale");
        const HWND foreground=GetForegroundWindow();
        if(foreground!=externalForeground){
            if(IsShellFocus(foreground))return RetryExternalAttempt("shell-focus");
            return FinishExternalAttempt("foreground-replaced");
        }
        const int current=desktops.Current();
        if(current<0||selected<0||desktopScenes.size()!=desktops.ids.size())
            return FinishExternalAttempt("desktop-layout-unavailable",current);
        GUID id{};
        const HRESULT identified=publicManager->GetWindowDesktopId(externalForeground,&id);
        if(current==selected){
            if(SUCCEEDED(identified)&&externalPrestageId!=externalPendingId){
                for(size_t i=0;i<desktops.ids.size();++i){
                    if(static_cast<int>(i)==selected||!IsEqualGUID(id,desktops.ids[i]))continue;
                    if(RaiseCachedThumbnail(externalForeground,desktopSceneContents[i].Get())==LandingPreview::Reused){
                        if(limitDesktopScenes&&!secondaryWindow)
                            AttachDesktopSceneRange(0,static_cast<int>(desktopScenes.size())-1);
                        const int destination=static_cast<int>(i);
                        const int slot=selected+(destination>selected?1:-1);
                        if(slot!=destination){
                            Check(desktopScenes[i]->SetOffsetX(static_cast<float>(slot*width)),"prestage external destination slot");
                            Check(desktopScenes[slot]->SetOffsetX(static_cast<float>(destination*width)),"prestage external neighbor slot");
                            externalScene=destination;
                            externalSlot=slot;
                        }
                        Check(root->SetOffsetX(static_cast<float>(-selected*width)),"prestage external origin");
                        if(SUCCEEDED(device->Commit())){
                            externalPrestageId=externalPendingId;
                            externalPrestageDesktop=static_cast<int>(i);
                            if(desktops.Current()==selected&&GetForegroundWindow()==externalForeground&&
                               Now()-externalEventAt<ExternalStartBudget){
                                ExtendFullscreenBottom(selected);
                                ShowWindow(window,SW_SHOWNOACTIVATE);
                                externalCoverVisible=true;
                                TraceExternal(externalPendingId,"cover-armed",selected);
                            }
                            TraceExternal(externalPendingId,"preview-prestaged",externalPrestageDesktop,
                                (Now()-externalEventAt)*1000.);
                        }else RestoreExternalLayout();
                    }
                    break;
                }
            }
            return RetryExternalAttempt("desktop-unchanged",current);
        }
        if(FAILED(identified)||
           !IsEqualGUID(id,desktops.ids[current]))return RetryExternalAttempt("desktop-mismatch",current);
        const int origin=selected;
        const int slot=origin+(current>origin?1:-1);
        const HWND landing=externalForeground;
        const double eventAt=externalEventAt;
        const auto attempt=externalPendingId;
        if(!RestorePresented(landing)){
            if(intensiveLogging&&(!externalBlocker||std::string_view(externalBlocker)!="target-not-ready")){
                DWORD cloak=0;
                const HRESULT result=DwmGetWindowAttribute(landing,DWMWA_CLOAKED,&cloak,sizeof(cloak));
                std::fprintf(logFile,"EXTERNAL TARGET id=%llu iconic=%d visible=%d cloak=%ld\n",
                    attempt,IsIconic(landing)!=FALSE,IsWindowVisible(landing)!=FALSE,
                    SUCCEEDED(result)?static_cast<long>(cloak):-1L);
            }
            return RetryExternalAttempt("target-not-ready",current);
        }
        TraceExternal(attempt,"eligible",current,(Now()-eventAt)*1000.);
        auto* destination=desktopSceneContents[current].Get();
        // Revalidate the cached visual after the desktop becomes current.
        const bool prestaged=externalPrestageId==attempt&&externalPrestageDesktop==current&&
            std::any_of(thumbnails.begin(),thumbnails.end(),[&](const Thumbnail& item){
                return item.source==landing&&item.parent==destination;
            });
        const bool covered=prestaged&&externalCoverVisible&&IsWindowVisible(window);
        bool added=false;
        if(!covered){
            // Explorer may publish the desktop before the focus event. Avoid
            // replaying the old page full size once the user has seen the new one.
            if(current>=static_cast<int>(desktopSceneContents.size())||NativeSwitchPending()||
               !root||secondaryWindow||externalScene>=0||!externalSlots.empty())
                return FinishExternalAttempt("late-layout-unavailable",current);
            const auto preview=RaiseCachedThumbnail(landing,destination);
            if(preview==LandingPreview::Stale)return FinishExternalAttempt("stale-landing",current);
            if(preview==LandingPreview::Missing){
                RECT bounds{};
                if(!GetWindowRect(landing,&bounds)||IsRectEmpty(&bounds)||
                   !AddThumbnail(landing,bounds,destination,thumbnails,true))
                    return FinishExternalAttempt("missing-landing",current);
                added=dirty=true;
            }
            if(limitDesktopScenes)AttachDesktopSceneRange(0,static_cast<int>(desktopScenes.size())-1);
            if(slot!=current){
                Check(desktopScenes[current]->SetOffsetX(float(slot*width)),"position confirmed target");
                Check(desktopScenes[slot]->SetOffsetX(float(current*width)),"park skipped desktop");
                externalScene=current;externalSlot=slot;
            }
            externalPrestageId=attempt;externalPrestageDesktop=current;
            const double remaining=std::clamp(.78-(Now()-eventAt)*4.,.23,.78);
            const double start=(-slot+(slot-origin)*remaining)*width;
            timeline=std::make_unique<CompositorTimeline>(Now(),start);
            Check(root->SetOffsetX(float(start)),"align confirmed activation");
            TraceExternal(attempt,"confirmed-slide",current,(Now()-eventAt)*1000.);
        }
        if(slot!=current&&(externalScene!=current||externalSlot!=slot))
            return FinishExternalAttempt("cover-layout-changed",current);
        if(desktops.Current()!=current||GetForegroundWindow()!=landing||!RestorePresented(landing))
            return FinishExternalAttempt("cover-target-changed",current);
        if(Now()-eventAt>=(covered?ExternalCoveredBudget:ExternalStartBudget))
            return FinishExternalAttempt("cover-confirmation-budget",current);
        externalCoverVisible=false;
        FinishExternalAttempt("accepted",current);
        selected=current;active=true;dragging=false;
        externalLandingWindow=landing;
        if(!fullscreenBottom)ExtendFullscreenBottom(origin);
        const double seconds=covered?.42:.31;
        SlideTray(current,seconds,landing);
        Animate(-slot*width,seconds,.008,true);
        ShowWindow(window,SW_SHOWNOACTIVATE);
        externalSlideId=attempt;
        externalOrigin=origin;externalDestination=current;
        externalSwitchObservedAt=0.;
        PublishOverview();
        std::fprintf(logFile,"EXTERNAL ACTIVATION SLIDE id=%llu from=%d to=%d visual_steps=1 event_to_overlay_ms=%.1f preview_reused=%d preview_added=%d\n",
            attempt,origin,current,(Now()-eventAt)*1000,!added,added);std::fflush(logFile);
        return true;
    }
    bool NativeSwitchPending() const {return nativeRequest>=0||queuedSwipeSince>=0.||deferredNative>=0;}
    void RemoveDepartureCover(){
        if(departureLive)departureLive->SetEffect(nullptr);
        for(auto& item:departureCover)if(item.parent&&item.visual)item.parent->RemoveVisual(item.visual.Get());
        departureCover.clear();
        departureLive.Reset();
        departureLiveOpacity.Reset();
        departureDesktop=-1;
    }
    bool StageDepartureCover(int origin){
        const auto* preview=LandingCoverFor(origin);
        if(!preview||!preview->wholeDesktop||Now()-preview->captured>VisitRefreshSpacing||
           GetForegroundWindow()!=preview->image.window)return false;
        if(fullscreenBottom&&(preview->crop.bottom!=currentDisplay.bounds.bottom||Now()-preview->captured>1.5))return false;
        UseDepartureCover(origin,*preview);
        return true;
    }
    void UseDepartureCover(int origin,const SwitchPreview& preview){
        RemoveDepartureCover();
        departureLive=desktopSceneContents.at(origin);
        departureDesktop=origin;
        AddCachedSwitchPreview(preview,desktopScenes.at(origin).Get(),departureCover);
        Check(device->CreateEffectGroup(&departureLiveOpacity),"create departure live layer opacity");
        Check(departureLiveOpacity->SetOpacity(0.f),"hide live windows during loaded departure");
        Check(departureLive->SetEffect(departureLiveOpacity.Get()),"use departure snapshot in place of live composition");
        std::fprintf(logFile,"GPU DEPARTURE cached origin=%d age_ms=%.0f live_hidden=1\n",origin,(Now()-preview.captured)*1000.);
    }
    void RemoveLandingCover(){
        if(window){UnregisterHotKey(window,2);KillTimer(window,LandingTimer);}
        coverConfirmedAt=coverBlendUntil=coverBlendSeconds=0.;landingCoverOpacity.Reset();
        for(auto& item:landingCover)if(item.parent&&item.visual)item.parent->RemoveVisual(item.visual.Get());
        landingCover.clear();
    }
    bool CompleteCrop(const SwitchPreview& item) const {
        if(EqualRect(&item.crop,&work))return true;
        RECT full=work;full.bottom=currentDisplay.bounds.bottom;
        return item.wholeDesktop&&EqualRect(&item.crop,&full)&&
            CoversDisplay(item.image.bounds,currentDisplay.bounds);
    }
    const SwitchPreview* LandingCoverFor(int index) const {
        if(index<0||index>=static_cast<int>(desktopScenes.size())||index>=static_cast<int>(desktops.ids.size()))return nullptr;
        const auto found=std::find_if(switchPreviews.begin(),switchPreviews.end(),[&](const SwitchPreview& preview){
            return !preview.invalidated&&IsEqualGUID(preview.desktop,desktops.ids[index])&&
                CompleteCrop(preview)&&EqualRect(&preview.workArea,&work)&&
                (preview.wholeDesktop?
                    (preview.image.surface&&FreshWholeFrame(preview,index,overviewSources,Now())&&SwitchPreviewIdentity(preview)):
                    (Now()-preview.captured<SwitchPreviewLifetime&&SwitchPreviewIdentity(preview)));
        });
        return found==switchPreviews.end()?nullptr:&*found;
    }
    bool StageLandingCover(int index){
        const auto* preview=LandingCoverFor(index);
        if(!preview)return false;
        if(preview->wholeDesktop&&CoversDisplay(preview->image.bounds,currentDisplay.bounds)&&
           (preview->crop.bottom!=currentDisplay.bounds.bottom||Now()-preview->captured>3.))return false;
        RemoveLandingCover();
        if(index==departureDesktop)RemoveDepartureCover();
        AddCachedSwitchPreview(*preview,desktopScenes[index].Get(),landingCover);
        Check(device->CreateEffectGroup(&landingCoverOpacity),"create cover quality blend");
        Check(landingCoverOpacity->SetOpacity(1.f),"show opaque landing cover");
        Check(landingCover.front().visual->SetEffect(landingCoverOpacity.Get()),"attach cover blend");
        if(!RegisterHotKey(window,2,MOD_NOREPEAT,VK_ESCAPE))
            std::fputs("ANIMATION FIRST Escape unavailable; emergency stop remains available\n",logFile);
        Check(device->Commit(),"stage opaque animation-first cover");
        return true;
    }
    void PumpDeferredNative(){
        if(deferredNative<0||nativeRequest>=0||dragging||(overviewVisible&&!overviewOverPendingDesktop)||Now()<animationEnd)return;
        if(deferredNative>=static_cast<int>(desktops.ids.size())||
           !IsEqualGUID(deferredNativeId,desktops.ids[deferredNative])){
            CancelNativeSwitch();
            Fail("animation-first desktop layout changed");
            return;
        }
        const bool liveGame=gameStripOrigin>=0&&!landingCoverOpacity;
        if(!DesktopFrameReady(animationEnd,Now(),liveGame?.050:.18))return;
        const int target=std::exchange(deferredNative,-1);
        if(target!=nativeConfirmed)SubmitNativeSwitch(nativeConfirmed,target);
        else RemoveLandingCover();
    }
    void CancelNativeSwitch(){
        deferredNative=-1;
        RemoveLandingCover();
        if(queuedSwipeSince>=0.){
            queuedSwipeSince=-1.;
            if(nativeRequest<0)selected=nativeConfirmed;
        }
        if(nativeRequest<0)return;
        if(!nativeRequestedAt){
            nativeRequest=-1;
            selected=nativeConfirmed;
            return;
        }
        nativeDiscarded=true;
        shellSwitch.CancelQueued();
    }
    int recentKeyboardOrigin=-1;
    double keyboardRecoveryUntil=0.;
    DWORD keyboardRecoveryInput=0;
    void SubmitNativeSwitch(int origin,int destination){
        nativeConfirmed=origin;
        nativeRequest=destination;
        nativeRequestId=desktops.ids[destination];
        nativeRequestedAt=0.;
        nativeDiscarded=false;
        DispatchNativeSwitch();
    }
    void DispatchNativeSwitch(){
        if(nativeRequest<0||nativeRequestedAt||dragging||!DesktopFrameReady(desktopOverlayShownAt,Now(),.12))return;
        // Re-grabbing a landing can bypass Show() entirely.
        if(!overviewVisible)RememberFullscreenGame(GetForegroundWindow(),nativeConfirmed,false);
        nativeRequestedAt=lastNativeSubmitAt=Now();
        if(intensiveLogging)std::fprintf(logFile,"NATIVE SWITCH submit tick=%llu from=%d to=%d\n",
            static_cast<unsigned long long>(GetTickCount64()),nativeConfirmed,nativeRequest);
        shellSwitch.Submit({desktops.ids[nativeConfirmed],nativeRequestId});
    }
    void PumpQueuedSwipe(){
        if(queuedSwipeSince<0.||nativeRequest>=0)return;
        if(selected==nativeConfirmed){
            queuedSwipeSince=-1.;
            return;
        }
        const double now=Now();
        if(active&&!overviewVisible&&limitDesktopScenes&&now-queuedSwipeSince<.54&&
           (dragging||now<animationEnd-.055))return;
        if(now<SwipeNativeDue(lastNativeSubmitAt,lastCadenceInput,queuedSwipeSince))return;
        std::fprintf(logFile,"SWIPE NATIVE dispatch tick=%llu from=%d to=%d queue_ms=%.1f\n",
            static_cast<unsigned long long>(GetTickCount64()),nativeConfirmed,selected,(now-queuedSwipeSince)*1000.);
        queuedSwipeSince=-1.;
        SubmitNativeSwitch(nativeConfirmed,selected);
    }
    void TickLandingQuality(double now){
        if(!coverConfirmedAt)return;
        DCOMPOSITION_FRAME_STATISTICS frame{};
        const auto age=now-coverConfirmedAt;
        // The compositor clock is a readiness hint, not proof of app paint.
        // Allow one extra frame and a bounded fallback for static scenes.
        const bool frameAdvanced=SUCCEEDED(device->GetFrameStatistics(&frame))&&
            static_cast<double>(frame.lastFrameTime.QuadPart)/frequency>=coverConfirmedAt;
        if(age<.016||(!frameAdvanced&&age<.065))return;
        const HWND foreground=GetForegroundWindow();
        if(!landingCover.empty()&&foreground!=landingCover.front().source&&
           std::any_of(overviewSources.begin(),overviewSources.end(),[&](const Source& source){
               return source.desktop==selected&&source.window==foreground;
           })){
            // Blending into the old stacking order would expose a second, stale frame.
            ObserveDesktopForeground(foreground);
            coverConfirmedAt=0.;
            if(intensiveLogging)std::fputs("SWITCH CACHE skipped blend reason=foreground-changed\n",logFile);
            return;
        }
        if(!landingCover.empty()&&!RestorePresented(landingCover.front().source)){
            if(age<.18)return;
            // Keep the opaque cover through the handoff when a live clone is still cloaked.
            coverConfirmedAt=0.;
            if(intensiveLogging)std::fputs("SWITCH CACHE live clone unavailable; kept cover through handoff\n",logFile);
            return;
        }
        coverConfirmedAt=0.;
        if(!landingCoverOpacity||selected!=nativeConfirmed)return;
        auto blend=UiCurve(1.f,0.f,coverBlendSeconds);
        Check(landingCoverOpacity->SetOpacity(blend.Get()),"blend preview into live desktop");
        Check(device->Commit(),"submit live quality handoff");
        coverBlendUntil=now+coverBlendSeconds+.016;
        if(intensiveLogging)std::fprintf(logFile,"SWITCH CACHE handoff wait_ms=%.1f blend_ms=%.1f frame=%d\n",
            age*1000.,coverBlendSeconds*1000.,frameAdvanced);
    }
    void PollNativeSwitch(){
        PumpDeferredNative();
        if(nativeRequest<0){PumpQueuedSwipe();return;}
        if(!nativeRequestedAt){DispatchNativeSwitch();return;}
        const auto result=shellSwitch.TakeResult();
        if(!result){
            if(!nativeDiscarded&&Now()-nativeRequestedAt>.85){
                CancelNativeSwitch();
                Fail("Windows desktop switch timed out");
            }
            return;
        }
        const int requested=std::exchange(nativeRequest,-1);
        std::fprintf(logFile,"NATIVE SWITCH tick=%llu from=%d requested=%d visual=%d worker_ms=%.1f request_to_result_ms=%.1f hr=%08lx confirmed=%d\n",
            static_cast<unsigned long long>(GetTickCount64()),nativeConfirmed,requested,selected,result->elapsedMs,(Now()-nativeRequestedAt)*1000.,
            static_cast<unsigned long>(result->status),IsEqualGUID(result->actual,nativeRequestId));
        const bool discarded=std::exchange(nativeDiscarded,false);
        if(fullscreenSlide&&SUCCEEDED(result->status)&&
           IsEqualGUID(result->actual,fullscreenSlide->destination))
            fullscreenSlide->confirmed=true;
        if(fullscreenReturn&&SUCCEEDED(result->status)){
            if(!IsEqualGUID(result->actual,fullscreenReturn->desktop))MarkFullscreenAway();
            else nextFullscreenCheck=0.;
        }
        if(failed||displaySuspended){
            dirty=sceneLayoutStale=true;
            return;
        }
        const auto actualId=std::find_if(desktops.ids.begin(),desktops.ids.end(),[&](const GUID& id){
            return IsEqualGUID(id,result->actual)!=FALSE;
        });
        if(actualId==desktops.ids.end()&&!discarded){Fail("Windows desktop could not be confirmed");return;}
        const int actual=actualId==desktops.ids.end()?nativeConfirmed:static_cast<int>(actualId-desktops.ids.begin());
        // A rapid reversal can briefly report the just-departed page again.
        // Retry only once and only for the same unmodified keyboard intent.
        if(!discarded&&result->status==E_ABORT&&active&&!overviewVisible&&!dragging&&
           selected==requested&&actual==recentKeyboardOrigin&&actual!=requested&&
           Now()<keyboardRecoveryUntil&&!externalLandingWindow&&deferredNative<0&&queuedSwipeSince<0.){
            LASTINPUTINFO input{sizeof(input)};
            if(GetLastInputInfo(&input)&&input.dwTime==keyboardRecoveryInput&&desktops.Current()==actual){
                keyboardRecoveryUntil=0.;
                std::fprintf(logFile,"KEYBOARD retry previous origin=%d target=%d\n",actual,requested);
                SubmitNativeSwitch(actual,requested);
                return;
            }
        }
        if(!discarded&&SUCCEEDED(result->status)&&IsEqualGUID(result->actual,nativeRequestId)){
            if(active&&!overviewVisible&&!dragging&&keyboard.target>=0)
                recentKeyboardOrigin=nativeConfirmed;
            RememberDesktopForLaunch(actual);
            nativeConfirmed=actual;
            // Explorer may lower its taskbar after the request, while committing
            // the new desktop. Apply the Overview hint only to the final page.
            if(overviewVisible&&selected==actual&&desktopReveal==DesktopReveal::None&&
               !OverviewIsClosing()&&!openingWindow){
                overviewFullscreen=TopFullscreen(actual);
                RefreshOverviewTray(overviewFullscreen);
            }
            if(overviewOverPendingDesktop){
                overviewOverPendingDesktop=false;
                RemoveLandingCover();
            }
            if(animationFirst&&deferredNative<0&&selected==actual&&landingCoverOpacity){
                coverConfirmedAt=Now();
                coverBlendSeconds=LandingBlendDuration(coverConfirmedAt-nativeRequestedAt);
                SetTimer(window,LandingTimer,16,nullptr);
            }
            if(queuedSwipeSince>=0.)PumpQueuedSwipe();
            else if(deferredNative<0&&selected!=actual)SubmitNativeSwitch(actual,selected);
            else if(!active&&deferredOverview.waiting)StartDeferredOverview();
            else if(!active&&!overviewVisible)AllowPostMotionCapture();
            return;
        }
        queuedSwipeSince=-1.;
        deferredNative=-1;
        overviewOverPendingDesktop=false;
        RemoveLandingCover();
        ResetKeyboardSwitch("native-switch-reconciled");
        selected=actual;
        dirty=sceneLayoutStale=true;
        if(overviewVisible&&desktopReveal==DesktopReveal::None){
            overviewExitAfterSlide=pendingOpenWindow!=nullptr;
            RestoreCompactPages();
            KeepDesktopInView(true);
            Animate(-selected*width,.24,.008,true,true);
            if(overviewExitAfterSlide)SetTimer(window,2,12,nullptr);
        }else if(active){
            dragging=false;
            Animate(-selected*width,.24,.008,true);
        }
    }
    bool RequestNativeDesktop(int index,bool touchpad=false){
        if(active&&!overviewVisible)ExtendFullscreenBottom(index);
        if(acceptInputs&&shellSwitch.Started()){
            if(nativeDiscarded)return false;
            // An overlay still waiting to present can keep only the latest intent.
            if(nativeRequest>=0&&!nativeRequestedAt){
                nativeRequest=-1;
                selected=nativeConfirmed;
            }
            // A deferred visual target has not changed Windows yet.
            const int actualAnchor=NativeSwitchPending()?nativeConfirmed:selected;
            const bool paceTouchpad=touchpad&&(coalesceSwipeSwitches||(animationFirst&&active&&!overviewVisible));
            const double release=Now();
            const bool burst=paceTouchpad&&release-lastCadenceRelease<SwipeNativeBurstGap;
            if(paceTouchpad)lastCadenceRelease=lastCadenceInput=release;
            if(animationFirst&&!overviewVisible&&active){
                const int confirmed=NativeSwitchPending()?nativeConfirmed:selected;
                if(index==confirmed&&nativeRequest<0){
                    deferredNative=-1;
                    queuedSwipeSince=-1.;
                    RemoveLandingCover();
                    selected=index;
                    return true;
                }
                if(StageLandingCover(index)){
                    queuedSwipeSince=-1.;
                    nativeConfirmed=confirmed;
                    deferredNative=index;
                    deferredNativeId=desktops.ids[index];
                    selected=index;
                    std::fprintf(logFile,"ANIMATION FIRST covered target=%d confirmed=%d cover_hwnd=%llu\n",
                        index,confirmed,static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(landingCover.front().source)));
                    return true;
                }
                // Leave focus on the game through the slide. A mid-slide
                // minimize would otherwise tear down the outgoing clone.
                if(confirmed==gameStripOrigin&&confirmed>=0&&nativeRequest<0&&CanReuseDesktopScenes()){
                    RemoveLandingCover();
                    queuedSwipeSince=-1.;
                    nativeConfirmed=confirmed;
                    deferredNative=index;
                    deferredNativeId=desktops.ids[index];
                    selected=index;
                    // The ordinary 50 ms maintenance tick can miss both the last
                    // animation frame and the native result. Only wake near landing.
                    SetTimer(window,LandingTimer,static_cast<UINT>(std::clamp((animationEnd-Now())*1000.,16.,500.)),nullptr);
                    std::fprintf(logFile,"FULLSCREEN deferred live target=%d origin=%d\n",index,confirmed);
                    return true;
                }
                deferredNative=-1;
                RemoveLandingCover();
                std::fprintf(logFile,"ANIMATION FIRST bypass target=%d reason=no-valid-full-cover\n",index);
            }
            if(paceTouchpad){
                if(!NativeSwitchPending()){
                    nativeConfirmed=actualAnchor;
                    if(actualAnchor==index){
                        selected=index;
                        return true;
                    }
                    if(!limitDesktopScenes&&!burst&&release-lastNativeSubmitAt>=.150){
                        SubmitNativeSwitch(actualAnchor,index);
                        selected=index;
                        return true;
                    }
                }
                if(queuedSwipeSince<0.)queuedSwipeSince=release;
                selected=index;
                if(nativeRequest<0&&selected==nativeConfirmed){
                    queuedSwipeSince=-1.;
                    std::fprintf(logFile,"SWIPE NATIVE cancel tick=%llu desktop=%d\n",
                        static_cast<unsigned long long>(GetTickCount64()),selected);
                }else{
                    std::fprintf(logFile,"SWIPE NATIVE queue tick=%llu target=%d inflight=%d\n",
                        static_cast<unsigned long long>(GetTickCount64()),selected,nativeRequest);
                    PumpQueuedSwipe();
                }
                return true;
            }
            if(nativeRequest<0){
                const int origin=actualAnchor;
                if(origin!=index)SubmitNativeSwitch(origin,index);
            }
            queuedSwipeSince=-1.;
            selected=index;
            return true;
        }
        if(NativeSwitchPending())return false;
        const int origin=selected;
        const double started=Now();
        const HRESULT result=desktops.Select(index);
        TraceSwitchPhase("shell-switch",origin,index,started);
        if(SUCCEEDED(result)){selected=index;return true;}
        std::fprintf(logFile,"DESKTOP SWITCH DECLINED to=%d hr=%08lx\n",index,static_cast<unsigned long>(result));
        dirty=true;
        return false;
    }
    void TraceKeyboard(const char* phase,DWORD inputTick=0) const {
        if(intensiveLogging)
            std::fprintf(logFile,"KEYBOARD BURST tick=%llu input_tick=%lu phase=%s visual=%d native=%d confirmed=%d keys=%u native_calls=%u last_key_ms=%.1f\n",
                static_cast<unsigned long long>(GetTickCount64()),static_cast<unsigned long>(inputTick),
                phase,keyboard.target,selected,keyboard.confirmed,keyboard.keys,keyboard.calls,
                (Now()-keyboard.lastKey)*1000.);
    }
    void ResetKeyboardSwitch(const char* reason){
        if(keyboard.target<0)return;
        TraceKeyboard(reason);
        KillTimer(window,KeyboardSwitchTimer);
        keyboard={};
    }
    void RebaseKeyboardSwitch(const char* reason,int actual){
        ResetKeyboardSwitch(reason);
        if(actual<0){Fail("keyboard desktop state unavailable");return;}
        selected=actual;
        dirty=true;
        if(active)Animate(-selected*width,.24,.008,true);
    }
    void StopKeyboardTimer(){
        KillTimer(window,KeyboardSwitchTimer);
        keyboard.timerArmed=false;
    }
    void PumpKeyboardSwitch(bool force=false){
        if(keyboard.target<0||keyboard.callingShell||NativeSwitchPending())return;
        if(!ready||failed||displaySuspended||!SwitchingEnabled()||!desktopBridgeConnected){
            RebaseKeyboardSwitch("route-unavailable",desktops.Current());
            return;
        }
        const double now=Now();
        const bool pending=keyboard.target!=selected;
        if(!pending&&!keyboard.confirmUntil){StopKeyboardTimer();return;}
        const double due=KeyboardNativeDue(keyboard.lastNative,keyboard.lastKey,keyboard.pendingSince);
        if(!force&&!keyboard.confirmUntil&&now<due)return;

        const int actual=desktops.Current();
        if(actual==selected){
            if(keyboard.confirmUntil){
                keyboard.confirmed=actual;
                keyboard.confirmUntil=0.;
                TraceKeyboard("confirmed");
            }
        }else if(keyboard.confirmUntil&&actual==keyboard.confirmed&&now<keyboard.confirmUntil){
            return;
        }else{
            if(!keyboard.confirmUntil&&actual>=0){
                ResetKeyboardSwitch("external-switch");
                ShowWindow(window,SW_HIDE);
                ResetFullscreenBottom();
                active=false;
                selected=actual;
                dirty=sceneLayoutStale=true;
                PublishOverview();
            }else RebaseKeyboardSwitch("confirmation-ended",actual);
            return;
        }
        if(!pending){StopKeyboardTimer();return;}
        if(!force&&now<due)return;
        const int next=keyboard.target;
        if(next>=static_cast<int>(desktops.ids.size())||!IsEqualGUID(desktops.ids[next],keyboard.destination)){
            RebaseKeyboardSwitch("destination-changed",actual);
            return;
        }
        keyboard.lastNative=now;
        keyboard.callingShell=true;
        ++keyboard.calls;
        TraceKeyboard("native-request");
        const bool submitted=RequestNativeDesktop(next);
        keyboard.callingShell=false;
        if(!submitted){RebaseKeyboardSwitch("rejected",desktops.Current());return;}
        keyboard.confirmUntil=Now()+.28;
        keyboard.pendingSince=keyboard.target==selected?0.:keyboard.lastKey;
        std::fprintf(logFile,"TARGET index=%d\n",selected);
    }
    void TransferKeyboardSwitch(){
        if(keyboard.target<0)return;
        PumpKeyboardSwitch(true);
        if(keyboard.target<0)return;
        if(keyboard.target!=selected){
            // One shell switch is already in flight. Give the new route the
            // last accepted anchor and discard the unsent keyboard target.
            ResetKeyboardSwitch("transfer-pending-superseded");
            if(active)Animate(-selected*width,.24,.008,true);
        }else ResetKeyboardSwitch("transfer");
    }
    void HandleDesktopKey(int step,DWORD inputTick){ResetVerticalQueue();if(floatSource)return;
        if(!ready||failed||!SwitchingEnabled()||keyboard.callingShell||(step!=-1&&step!=1))return;
        StopFullscreenSlide();
        RestoreExternalLayout();
        if(OverviewIsClosing()||desktopReveal!=DesktopReveal::None){
            deferredOverview={};
            CloseOverview();
        }
        if(overviewVisible){BrowseOverview(step);return;}
        CancelSourceScan();
        if(!active&&!NativeSwitchPending()&&FullOnOutput(GetForegroundWindow())&&!CompositedShellOrBrowser(GetForegroundWindow())){
            const int origin=desktops.Current();
            if(origin>=0&&UseNativeFullscreen(GetForegroundWindow(),origin)){
                const int next=std::clamp(origin+step,0,static_cast<int>(desktops.ids.size())-1);
                if(next==origin||SwitchFromFullscreen(origin,next))return;
            }
        }
        if(secondaryWindow){
            Show();
            dragging=false;
            Select(selected+step,.38,.016,true);
            PublishOverview();
            return;
        }
        Show();
        dragging=false;
        const int logicalKeyboardTarget=keyboard.target>=0?keyboard.target:selected;
        const int nextCoveredTarget=std::clamp(logicalKeyboardTarget+step,0,static_cast<int>(desktops.ids.size())-1);
        if(animationFirst&&(gameStripOrigin>=0||deferredNative>=0||LandingCoverFor(nextCoveredTarget))){
            LASTINPUTINFO input{sizeof(input)};
            if(keyboard.keys>1&&Now()-keyboard.lastKey<.40&&GetLastInputInfo(&input)){
                keyboardRecoveryUntil=Now()+.72;
                keyboardRecoveryInput=input.dwTime;
            }
            ResetKeyboardSwitch("animation-first-transfer");
            Select(nextCoveredTarget,.38,.016,true);
            PublishOverview();
            return;
        }
        if(keyboard.target<0){
            const int actual=NativeSwitchPending()?nativeConfirmed:desktops.Current();
            if(actual<0){Fail("keyboard desktop state unavailable");return;}
            keyboard.confirmed=actual;
            if(!NativeSwitchPending())selected=actual;
            keyboard.target=selected;
        }
        const int next=std::clamp(keyboard.target+step,0,static_cast<int>(desktops.ids.size())-1);
        if(next==keyboard.target){PublishOverview();return;}
        const double now=Now();
        const bool immediate=!keyboard.confirmUntil&&keyboard.target==selected&&
            now-keyboard.lastNative>=KeyboardNativeSpacing&&now-keyboard.lastKey>=KeyboardIdleGap;
        if(next==selected)keyboard.pendingSince=0.;
        else if(keyboard.target==selected)keyboard.pendingSince=now;
        keyboard.target=next;
        keyboard.destination=desktops.ids[next];
        keyboard.lastKey=now;
        ++keyboard.keys;
        const double started=Now();
        SlideTray(next,.38);
        Animate(-next*width,.38,.016,true);
        TraceSwitchPhase("landing-submit",selected,next,started);
        TraceKeyboard(next==selected?"reversed-to-native":"key",inputTick);
        if(!keyboard.timerArmed){
            keyboard.timerArmed=SetTimer(window,KeyboardSwitchTimer,16,nullptr)!=0;
            if(!keyboard.timerArmed){
                RebaseKeyboardSwitch("timer-unavailable",desktops.Current());
                return;
            }
        }
        PumpKeyboardSwitch(immediate);
        PublishOverview();
    }
    void Select(int index,double duration=.48,double lead=.04,bool softLanding=false,bool touchpad=false){
        index=std::clamp(index,0,static_cast<int>(desktops.ids.size())-1);
        const int origin=selected;
        if(animationFirst&&index!=origin){
            acceptedIntentAt=Now();
            const double distance=(-index*width-timeline->At(acceptedIntentAt+lead).x)/width;
            const auto budget=FlowPerformance::PlanCatchUp(acceptedIntentAt,acceptedIntentAt,distance,duration,lead);
            if(budget)duration=budget->duration;
        }
        const bool submitBeforeSwitch=index!=origin&&active;
        if(submitBeforeSwitch){
            UpdateRenderPriority(acceptInputs);
            const double started=Now();
            // The strip is already visible. Its compositor animation can run
            // while the shell switches desktops and the destination app wakes.
            SlideTray(index,duration);
            Animate(-index*width,duration,lead,softLanding);
            TraceSwitchPhase("landing-submit",origin,index,started);
        }
        if(index!=origin)RequestNativeDesktop(index,touchpad);
        if(!submitBeforeSwitch||selected!=index)Animate(-selected*width,duration,lead,softLanding);
        lastInput=Now();
        std::fprintf(logFile,"TARGET index=%d\n",selected);std::fflush(logFile);
    }
    void Begin(WPARAM packed,LPARAM display){ResetVerticalQueue();
        if(intensiveLogging)std::fprintf(logFile,"HORIZONTAL gesture ready=%d suspended=%d locked=%d\\n",ready,displaySuspended,mode.frozen);
        if(floatSource&&floatEnd)return;
        if(!ready||failed||display<=0)return;
        StopFullscreenSlide();
        CancelSourceScan();
        restoringWindow=nullptr;
        unsigned raw=static_cast<unsigned>(packed);unsigned deviceWidth=raw&0x7fffffffu;if(!deviceWidth)return;
        TransferKeyboardSwitch();
        if(failed)return;
        if(!deferredOverview.keyboard)deferredOverview={};
        RestoreExternalLayout();
        if(desktopReveal!=DesktopReveal::None)CloseOverview(overviewTimeline&&Now()<overviewSlideEnd);
        if(OverviewIsClosing()){
            const bool resumeHorizontal=overviewSlideWallpaper&&overviewTimeline&&Now()<overviewSlideEnd&&
                compactPage<0&&!openingWindow&&!interruptedOpeningWindow;
            std::fprintf(logFile,"OVERVIEW closing handed off to desktop swipe inherited=%d\n",resumeHorizontal);
            std::fflush(logFile);
            CloseOverview(resumeHorizontal);
        }
        if(overviewVisible){
            BeginOverviewTaskbarGesture();
            RestoreCompactPages();
            overviewExitAfterSlide=false;pendingOpenWindow=nullptr;
            StartCarry();if(upper)upper->StartCarry();
            overviewBrowsing=true;dragDelta=0;
            factor=static_cast<double>(display)/deviceWidth;
            invert=(raw&0x80000000u)!=0;
            return;
        }
        fullscreenSwipeScale=0.;
        const HWND foreground=GetForegroundWindow();
        if(!active&&!NativeSwitchPending()&&FullOnOutput(foreground)&&!CompositedShellOrBrowser(foreground)){
            const int origin=desktops.Current();
            if(origin>=0&&UseNativeFullscreen(foreground,origin)){
                fullscreenSwipeOrigin=desktops.ids[origin];
                fullscreenSwipeScale=static_cast<double>(display)/deviceWidth;
                if(raw&0x80000000u)fullscreenSwipeScale=-fullscreenSwipeScale;
                fullscreenSwipeDelta=0.;
                lastInput=Now();
                StartFullscreenCapture(foreground);
                return;
            }
        }
        ++swipeId;
        Show();
        overlappingSwipe=std::abs(timeline->At(Now()).x+selected*width)>width*.04||Now()-lastSwipeCommit<.30;
        if(coalesceSwipeSwitches||animationFirst)lastCadenceInput=Now();
        dragging=true;previewMoved=false;anchor=selected;factor=static_cast<double>(display)/deviceWidth;invert=(raw&0x80000000u)!=0;
        PublishOverview();
        dragDelta=0;gestureSpeed=0;velocity.clear();gestureTimestamp=GetTickCount();velocity.push_back({gestureTimestamp,0});lastInput=Now();
        swipeSamples=swipePreviewSubmissions=0;swipeMaxDeliveryAge=0;swipeStarted=lastTrace=lastInput;peakSwipeSpeed=0;
        TraceSwipe("BEGIN",-anchor*width);
        std::fprintf(logFile,"BEGIN anchor=%d deviceWidth=%u displayWidth=%lld inverted=%d\n",anchor,deviceWidth,(long long)display,invert);std::fflush(logFile);
    }
    void Move(int delta,DWORD timestamp){
        if(fullscreenSwipeScale){
            fullscreenSwipeDelta+=delta*fullscreenSwipeScale;
            lastInput=Now();
            return;
        }
        if(overviewBrowsing){
            dragDelta+=(invert?-1.0:1.0)*delta*factor;
            const double limit=(desktops.ids.size()-1)*static_cast<double>(width);
            const double preview=std::clamp(-selected*width+std::clamp(dragDelta,-width*.92,width*.92),-limit,0.);
            Animate(preview,.145,.022,false,true);
            return;
        }
        if(!dragging)return;
        dragDelta+=(invert?-1.0:1.0)*delta*factor;gestureTimestamp=timestamp;lastInput=Now();
        if(coalesceSwipeSwitches||animationFirst)lastCadenceInput=lastInput;
        velocity.push_back({timestamp,dragDelta});
        while(velocity.size()>2&&static_cast<DWORD>(timestamp-velocity[1].time)>80)velocity.erase(velocity.begin());
        while(velocity.size()>64)velocity.erase(velocity.begin());
        gestureSpeed=0;
        if(!velocity.empty()){DWORD dt=timestamp-velocity.front().time;if(dt>=8&&dt<=150)gestureSpeed=(dragDelta-velocity.front().x)/(dt*.001);}
        double limit=(desktops.ids.size()-1)*static_cast<double>(width);
        const double rawDestination=-anchor*width+std::clamp(dragDelta,-width*.92,width*.92);
        const double edge=std::clamp(rawDestination,-limit,0.);
        const double excess=rawDestination-edge;
        const double stretch=width*.13;
        const double destination=edge+std::copysign(stretch*(1.-std::exp(-std::abs(excess)/(width*.28))),excess);
        if(timestamp){
            const DWORD age=GetTickCount()-timestamp;
            if(age<0x80000000u)swipeMaxDeliveryAge=std::max(swipeMaxDeliveryAge,age);
        }
        ++swipeSamples;peakSwipeSpeed=std::max(peakSwipeSpeed,std::abs(gestureSpeed));
        if(intensiveLogging&&lastInput-lastTrace>=.033){TraceSwipe("MOVE",destination);lastTrace=lastInput;}
        if(previewMoved||std::abs(dragDelta)>width*.012){
            previewMoved=true;
            ++swipePreviewSubmissions;
            Animate(destination,overlappingSwipe?.21:.145,limitDesktopScenes?.024:.016);
        }
    }
    void Finish(DWORD timestamp,bool cancel){
        if(std::exchange(fullscreenSwipeScale,0.)!=0.){
            const int origin=desktops.Current();
            if(!cancel&&origin>=0&&IsEqualGUID(desktops.ids[origin],fullscreenSwipeOrigin)&&
               std::abs(fullscreenSwipeDelta)>width*.045){
                const int next=std::clamp(origin+(fullscreenSwipeDelta>0?-1:1),0,
                    static_cast<int>(desktops.ids.size())-1);
                SwitchFromFullscreen(origin,next);
            }
            if(!fullscreenSlide&&!fullscreenDeparture)fullscreenCaptureSource=nullptr;
            return;
        }
        if(overviewBrowsing){
            overviewBrowsing=false;
            const int step=!cancel&&std::abs(dragDelta)>width*.045?(dragDelta>0?-1:1):0;
            if(step&&selected+step>=0&&selected+step<static_cast<int>(desktops.ids.size()))BrowseOverview(step);
            else Animate(-selected*width,.24,.016,true,true);
            return;
        }
        if(!active||!dragging)return;
        dragging=false;
        PublishOverview();
        if(static_cast<DWORD>(timestamp-gestureTimestamp)>80)gestureSpeed=0;
        int targetIndex=anchor;
        if(!cancel&&std::abs(dragDelta)>width*.045)
            targetIndex=std::clamp(anchor+(dragDelta>0?-1:1),0,static_cast<int>(desktops.ids.size())-1);
        int step=targetIndex-anchor;
        std::fprintf(logFile,"FINISH cancelled=%d dx=%.1f velocity=%.1f step=%d\n",cancel,dragDelta,gestureSpeed,step);std::fflush(logFile);
        const bool carry=step!=0&&overlappingSwipe&&lastSwipeStep==step;
        if(step!=0){lastSwipeStep=step;lastSwipeCommit=Now();}
        // Short gestures can have only a few samples. Blend the signed tail
        // with whole-gesture speed instead of letting a peak pick the curve.
        const double averageSpeed=std::abs(dragDelta)/width/std::max(.035,Now()-swipeStarted);
        const double tailSpeed=step==0?0.:std::max(0.,-gestureSpeed*step/width);
        const double pace=.70*std::min(averageSpeed,18.)+.30*std::min(tailSpeed,18.);
        const double fastBlend=std::clamp((pace-2.)/14.,0.,1.);
        const double isolatedDuration=.40-.19*fastBlend;
        const double duration=carry?.38:step==0?.24:
            overlappingSwipe?.36-.15*fastBlend:isolatedDuration;
        TraceSwipe("RELEASE",-targetIndex*width,cancel,duration);
        if(intensiveLogging||swipeMaxDeliveryAge>=32)std::fprintf(logFile,
            "SWIPE PERFORMANCE tick=%llu swipe=%u inputs=%u previews=%u max_move_age_ms=%lu\n",
            static_cast<unsigned long long>(GetTickCount64()),
            swipeId,swipeSamples,swipePreviewSubmissions,static_cast<unsigned long>(swipeMaxDeliveryAge));
        if(floatSource&&!floatEnd){
            selected=targetIndex;
            Animate(-selected*width,duration,.012,true);
            std::fprintf(logFile,"TITLE PREVIEW desktop=%d\n",selected);std::fflush(logFile);
            return;
        }
        if(step!=0||previewMoved)Select(targetIndex,duration,.016,true,true);
        if(deferredOverview.waiting)StartDeferredOverview();
    }
    void UpdateRenderPriority(bool motion){
        if(motion&&!timerRaised)timerRaised=timeBeginPeriod(1)==TIMERR_NOERROR;
        if(!motion&&timerRaised){timeEndPeriod(1);timerRaised=false;}
        const HANDLE thread=GetCurrentThread();
        if(motion&&savedRenderPriority==THREAD_PRIORITY_ERROR_RETURN){
            const int baseline=GetThreadPriority(thread);
            if(baseline!=THREAD_PRIORITY_ERROR_RETURN&&baseline<THREAD_PRIORITY_ABOVE_NORMAL){
                if(SetThreadPriority(thread,THREAD_PRIORITY_ABOVE_NORMAL)){
                    savedRenderPriority=baseline;
                    if(intensiveLogging)std::fprintf(logFile,"RENDER PRIORITY tick=%llu boost from=%d\n",
                        static_cast<unsigned long long>(GetTickCount64()),baseline);
                }
                else if(!priorityFailureLogged){
                    const DWORD error=GetLastError();
                    priorityFailureLogged=true;
                    std::fprintf(logFile,"RENDER PRIORITY boost_failed error=%lu\n",static_cast<unsigned long>(error));
                }
            }
        }else if(!motion&&savedRenderPriority!=THREAD_PRIORITY_ERROR_RETURN){
            if(SetThreadPriority(thread,savedRenderPriority)){
                if(intensiveLogging)std::fprintf(logFile,"RENDER PRIORITY tick=%llu restore to=%d\n",
                    static_cast<unsigned long long>(GetTickCount64()),savedRenderPriority);
                savedRenderPriority=THREAD_PRIORITY_ERROR_RETURN;
            }
        }
    }
    void Tick(){
        if(std::ftell(logFile)>128*1024){std::fflush(logFile);_chsize_s(_fileno(logFile),0);std::rewind(logFile);std::fputs("WinFlow V2 Beta - bounded log restarted\n",logFile);}
        SetPropW(window,MotionProtocol::HeartbeatProperty,reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(GetTickCount())));
        PollNativeSwitch();
        double now=Now();if(failed)return;
        if(layoutBusy)return;
        CheckTitleHold();
        const bool motion=!displaySuspended&&(active||dragging||overviewDragging||
            (overviewVisible&&(appDragging||desktopDragging||overviewProgress<1.||
             openingWindow||now<std::max({overviewSlideEnd,appReflowUntil,dockSlideUntil}))));
        UpdateRenderPriority(acceptInputs&&motion);
        gpuHeadroom.Update(acceptInputs&&!displaySuspended&&!secondaryWindow&&(active||dragging));
        RefreshShellRoutes(now);
        ReadFeatureFlags();
        if(workAreaUpdatePending&&!overviewVisible&&!active&&!NativeSwitchPending()&&!displaySuspended){
            workAreaUpdatePending=false;
            const auto displays=ReadFlowDisplays();
            if(!std::is_permutation(displays.begin(),displays.end(),displayLayout.begin(),displayLayout.end(),SameFlowDisplay))
                SuspendForDisplayChange();
        }
        if(!motion&&(!retiredUpper.empty()||!retiringOverviewThumbnails.empty()||(upper&&!upper->retiringOverviewThumbnails.empty()))&&SUCCEEDED(device->WaitForCommitCompletion())){
            retiredUpper.clear();retiringOverviewThumbnails.clear();if(upper)upper->retiringOverviewThumbnails.clear();
        }
        if(displaySuspended){
            if(layoutBusy||now<mode.quiet)return;
            if(mode.frozen&&SameBounds(mode.home,pendingLayout)&&mode.departAt&&now-mode.departAt<.50)return;
            if(!mode.frozen&&pendingDisplayValid)RememberMode(pendingLayout);
            if(mode.frozen&&SameBounds(mode.home,pendingLayout)&&!SameGeometry(mode.home,pendingLayout)){
                if(!mode.departAt)mode.departAt=now;
                if(now-mode.departAt<.68){
                    if(now>=nextDisplayCheck){
                        nextDisplayCheck=now+.085;
                        auto stable=ReadFlowDisplays();
                        if(!SameGeometry(stable,pendingLayout))NoteDisplayLayout(stable);
                    }
                    return;
                }
            }
            if(mode.frozen&&!SameBounds(mode.home,pendingLayout)){
                const bool playing=GameIdentity()&&GetForegroundWindow()==mode.game&&!IsIconic(mode.game);
                if(playing&&!mode.action)mode.departAt=0.;
                else if(!mode.departAt)mode.departAt=now;
                if(!mode.departAt||now-mode.departAt<2.){
                    if(now<nextDisplayCheck)return;
                    nextDisplayCheck=now+(playing?.7:.115);
                    auto actual=ReadFlowDisplays();
                    if(!SameGeometry(actual,pendingLayout))NoteDisplayLayout(actual);
                    else if(!mode.departAt&&now-mode.since<.8)CheckClampedWindows();
                    return;
                }
                mode.action=0;
            }
            if(fullscreenSlideUntil){
                TickFullscreenSlide(now);
                if(fullscreenSlideUntil)return;
                nextDisplayCheck=now;
            }
            if(now>=nextDisplayCheck){
                nextDisplayCheck=now+(fullscreenSlide?.035:.065);
                const auto displays=ReadFlowDisplays();
                const auto primary=std::find_if(displays.begin(),displays.end(),[](const auto& display){return display.primary;});
                if(displays.size()>2||primary==displays.end()){
                    pendingDisplayValid=false;
                }else{
                    const auto& display=*primary;
                    const auto& area=display.work;
                    if(pendingDisplayValid&&std::is_permutation(displays.begin(),displays.end(),pendingLayout.begin(),pendingLayout.end(),SameFlowDisplay)&&
                       area.right-area.left>=320&&area.bottom-area.top>=200){
                        const auto previousUpper=std::find_if(displayLayout.begin(),displayLayout.end(),[](auto& d){return !d.primary;});
                        const auto nextUpper=std::find_if(displays.begin(),displays.end(),[](auto& d){return !d.primary;});
                        const bool reuse=previousUpper!=displayLayout.end()&&nextUpper!=displays.end()&&
                            SameFlowDisplay(*previousUpper,*nextUpper)&&secondaryWindow;
                        if(!reuse)ResetSecondary();
                        displayLayout=displays;
                        currentDisplay=display;
                        if(fullscreenSlide){
                            TickFullscreenSlide(now,&area);
                            if(fullscreenSlide||fullscreenSlideUntil)return;
                        }
                        if(mode.frozen)mode.restoreAfter=Now()+.055;
                        layoutBusy=true;layoutAgain=false;
                        ResumeForWorkArea(area);
                        layoutBusy=false;
                        if(layoutAgain){
                            auto check=ReadFlowDisplays();
                            if(!std::is_permutation(check.begin(),check.end(),displayLayout.begin(),displayLayout.end(),SameFlowDisplay))
                                NoteDisplayLayout(check);
                        }
                    }else{
                        pendingLayout=displays;
                        pendingDisplayValid=true;
                    }
                }
            }
            if(displaySuspended)return;
        }
        if(!mode.frozen&&stroke.at)DrainVertical();
        if(mode.frozen){RecoverMode();if(displaySuspended||mode.frozen||overviewVisible)return;}
        if(fullscreenSwipeScale&&now-lastInput>1.5)fullscreenSwipeScale=0.;
        DispatchFullscreenDeparture(now);
        TickFullscreenSlide(now);
        if(!fullscreenSlide&&!fullscreenDeparture&&!fullscreenSwipeScale&&fullscreenCapture.valid()&&
           fullscreenCapture.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            fullscreenCapture={};
            fullscreenCaptureSource=nullptr;
        }
        if(fullscreenSlideUntil)return;
        CheckFullscreenReturn(now);
        if(overviewRestore.window&&(!overviewVisible||openingWindow!=overviewRestore.window)&&
           (now>=overviewRestoreUntil||RestorePresented(overviewRestore.window)))
            ReleaseWindowTransitions(overviewRestore);
        if(restoringWindow){
            DWORD process=0;GetWindowThreadProcessId(restoringWindow,&process);
            const HWND foreground=GetForegroundWindow();
            LASTINPUTINFO input{sizeof(input)};
            if(OverviewAppFocused(restoringWindow)){
                TraceOverviewOpen("foreground-confirmed");
                restoringWindow=nullptr;
            }else if(process!=restoringProcess||!MatchesOverviewOpen(restoringWindow,selected)||now>=restoreDeadline||
               foreground!=restoreForeground||!GetLastInputInfo(&input)||input.dwTime!=restoreInputTick){
                TraceOverviewOpen("foreground-retry-cancelled");
                restoringWindow=nullptr;
            }else if(RestorePresented(restoringWindow)){
                const HWND requested=std::exchange(restoringWindow,nullptr);
                if(desktops.Current()==selected&&OverviewAppOnCurrentDesktop(requested))SetForegroundWindow(requested);
                std::fprintf(logFile,"OVERVIEW OPEN WINDOW retry=1 focused=%d\n",GetForegroundWindow()==requested);
                std::fflush(logFile);
            }
        }
        if(!overviewVisible&&!active){
            if(pendingGame&&(now-pendingGame->requestedAt>12.||!IsWindow(pendingGame->window)||!IsIconic(pendingGame->window)))pendingGame.reset();
            if(std::erase_if(gestureMinimized,[now](const auto& item){return now>=item.second.at+10.;}))
                PublishOverview();
            if(PlayExternalActivation())return;
        }
        TickSwitchPreviews(now);
        if(upper&&upper->closingApp){
            upper->UpdateClosingApp(now);
            if(!upper->closingApp)dirty=true;
        }
        UpdateClosingApp(now);
        if(overviewVisible){
            CheckOverviewTray(now);
            TrackOverviewTaskbar(now);
            if(dirty&&CanRefreshOpenOverview()&&
               now>std::max({lastRefresh+.40,lastGeometryChange+.20,lastWindowSetChange+.28}))QueueSourceScan();
            if(!WarmDockPreview())WarmVisibleOverviewPreviews();
            return;
        }
        if(overviewScene&&now>=overviewCacheUntil)ReleaseOverviewCache();
        if(active){
            if(floatSource&&(!floatEnd||now<floatEnd+.17)){
                if(dragging&&now-lastInput>1.5)Finish(GetTickCount(),true);
                return;
            }
            if(externalLandingWindow){
                const int actual=desktops.Current();
                if(ExternalDesktopChanged(actual,selected)){
                    ResolveExternalDesktopChange(actual);
                    return;
                }
            }
            if(dragging&&now-lastInput>1.5)Finish(GetTickCount(),true);
            if(NativeSwitchPending())return;
            TickLandingQuality(now);
            if(coverConfirmedAt||coverBlendUntil>now)return;
            if(keyboard.target>=0&&(keyboard.target!=selected||keyboard.confirmUntil))return;
            if(!dragging&&deferredOverview.waiting&&
               now>=animationEnd&&desktops.Current()==selected){
                StartDeferredOverview();
                return;
            }
            const bool useEarlyLanding=!secondaryWindow&&(earlyLanding||
                (animationFirst&&desktopOverlayShownAt&&!externalLandingWindow));
            if(!dragging&&now>animationEnd+(useEarlyLanding?0.:.10)){
                const int current=desktops.Current();
                if(current<0)throw std::runtime_error("current desktop unavailable at handover");
                if(current!=selected){
                    if(now<animationEnd+.35)return;
                    std::fprintf(logFile,"RESYNC actual=%d target=%d\n",current,selected);
                    selected=current;
                }
                if(useEarlyLanding){
                    DCOMPOSITION_FRAME_STATISTICS frame{};
                    const bool frameAdvanced=SUCCEEDED(device->GetFrameStatistics(&frame))&&
                        static_cast<double>(frame.lastFrameTime.QuadPart)/frequency>=animationEnd;
                    // Desktop identity is checked above. The compositor clock is
                    // a separate hint, and may stop advancing on a static scene.
                    if(!frameAdvanced&&now<animationEnd+.050)return;
                    if(intensiveLogging)std::fprintf(logFile,
                        "LANDING tick=%llu desktop=%d frame_advanced=%d after_curve_ms=%.1f\n",
                        static_cast<unsigned long long>(GetTickCount64()),current,frameAdvanced,(now-animationEnd)*1000.);
                // A taskbar landing was already visible before this timeline started.
                }else if(desktopOverlayShownAt){
                    if(!DesktopFrameReady(animationEnd,now,.18))return;
                }else if(!externalLandingWindow){
                    const double started=Now();
                    Check(DwmFlush(),"finish handover");
                    TraceSwitchPhase("landing-present-wait",current,selected,started);
                }
                // Give the shell a short, bounded handoff if its taskbar still
                // intersects a confirmed fullscreen landing. Input remains live.
                if(fullscreenBottom&&now<animationEnd+.095&&!overviewVisible){
                    HWND fg=GetForegroundWindow();
                    if(CompositedShellOrBrowser(fg)&&IsFullscreenWindow(fg)){
                        const HWND tray=FindWindowW(L"Shell_TrayWnd",nullptr);
                        if(tray&&(GetWindowLongPtrW(tray,GWL_EXSTYLE)&WS_EX_TOPMOST))return;
                    }
                }
                ShowWindow(window,SW_HIDE);
                ClearFloat();
                ResetFullscreenBottom();
                desktopOverlayShownAt=0.;
                // Even a cancelled preview can cause exclusive fullscreen to lose activation.
                // Keep the original game eligible for the same verified return as a real switch.
                if(gameStripOrigin>=0&&fullscreenReturn&&current==gameStripOrigin&&
                   IsEqualGUID(fullscreenReturn->desktop,desktops.ids[current]))
                    fullscreenReturn->departed=true;
                gameStripOrigin=-1;
                RemoveDepartureCover();
                if(secondaryWindow){ShowWindow(secondaryWindow,SW_HIDE);if(upper)upper->ResetFullscreenBottom();}
                active=false;
                nextFullscreenCheck=0.;
                gpuHeadroom.Update(false);
                if(animationFirst)RemoveLandingCover();
                if(externalLandingWindow){
                    if(fullscreenReturn&&externalLandingWindow!=fullscreenReturn->window&&
                       IsEqualGUID(desktops.ids[current],fullscreenReturn->desktop))fullscreenReturn.reset();
                    DWORD cloak=0;
                    const HRESULT result=DwmGetWindowAttribute(externalLandingWindow,DWMWA_CLOAKED,&cloak,sizeof(cloak));
                    TraceExternal(externalSlideId,"handoff",current);
                    std::fprintf(logFile,"EXTERNAL ACTIVATION HANDOFF foreground=%d visible=%d iconic=%d cloak=%ld\n",
                        GetForegroundWindow()==externalLandingWindow,IsWindowVisible(externalLandingWindow)!=FALSE,
                        IsIconic(externalLandingWindow)!=FALSE,SUCCEEDED(result)?static_cast<long>(cloak):-1L);
                }
                RestoreExternalLayout();PublishOverview();
                ResetKeyboardSwitch("settled");
                if(intensiveLogging)std::fprintf(logFile,"LANDING COMPLETE tick=%llu from_input_ms=%.1f\n",
                    static_cast<unsigned long long>(GetTickCount64()),(now-lastInput)*1000.);
                std::fputs("SETTLED overlay-hidden=1\n",logFile);std::fflush(logFile);
                if(deferredOverview.waiting)StartDeferredOverview();
                else AllowPostMotionCapture();
            }
        }else if(dirty&&!movingWindow&&!NativeSwitchPending()&&!sourceScan.started&&
                 now>std::max({nextWarmAttempt,lastRefresh+.16,lastGeometryChange+.13,lastWindowSetChange+.14})&&
                 (now<std::max(captureUntil,upperRefreshUntil)||(limitDesktopScenes&&acceptInputs&&
                   !FullOnOutput(GetForegroundWindow())&&!fullscreenSwipeScale))){
            nextWarmAttempt=now+.34;
            upperRefreshUntil=std::max(upperRefreshUntil,now+.65);
            QueueSourceScan();
        }
    }
    void SuspendForDisplayChange(){ResetVerticalQueue();ClearFloat();
        gpuHeadroom.Update(false);
        RemoveDepartureCover();
        ResetKeyboardSwitch("display-change");
        if(fullscreenSlideUntil||fullscreenDeparture)StopFullscreenSlide();
        pendingDisplayValid=false;
        if(displaySuspended)return;
        CancelNativeSwitch();
        desktopOverlayShownAt=0.;
        UpdateRenderPriority(false);
        CancelSourceScan();
        displaySuspended=true;pendingDisplayValid=false;pausedAt=Now();displayEvents=0;
        nextDisplayCheck=pausedAt+(fullscreenSlide?.025:.045);
        RemovePropW(window,L"Flow.CardHeld");titleHeld=stationaryTitle=false;movingWindow=nullptr;
        if(upper){upper->CancelAppDrag(false);upper->CancelDesktopDrag();}
        ClearTraySlide();
        fullscreenSwipeScale=0.;
        StopOverviewTaskbarMouse();
        overviewVisible=overviewDragging=overviewBrowsing=false;
        active=dragging=false;
        pressedApp=pressedDesktop=selectedCard=-1;
        appDragging=desktopDragging=false;
        appDropStarted=appReturnStarted=0.;
        deferredOverview={};
        restoringWindow=openingWindow=interruptedOpeningWindow=pendingOpenWindow=nullptr;
        ReleaseWindowTransitions(overviewRestore);
        reversingExclusive=false;settleAt=0.;revealCoverUntil=revealSettledAt=revealDissolveEnd=0.;
        verticalVelocity=verticalResidual=overviewProgress=overviewGoal=0.;
        overviewSlideEnd=0.;verticalFrameAt=0.;renderedRevealProgress=-1.;
        desktopReveal=DesktopReveal::None;revealCommitted=overviewExitAfterSlide=false;
        FinishRevealHandoff();
        ClearRevealEffects();
        revealBottom=0;
        fullscreenBottom=0;
        for(UINT_PTR timer=2;timer<=10;++timer)if(timer!=9)KillTimer(window,timer);
        if(GetCapture()==window||(secondaryWindow&&GetCapture()==secondaryWindow))ReleaseCapture();
        FinishRename(false);
        Ready(false);
        ShowWindow(window,SW_HIDE);
        if(secondaryWindow){ShowWindow(secondaryWindow,SW_HIDE);if(upper)upper->ResetFullscreenBottom();}
        SetWindowLongPtrW(window,GWL_EXSTYLE,GetWindowLongPtrW(window,GWL_EXSTYLE)|WS_EX_NOACTIVATE);
        std::fputs("DISPLAY paused; Windows handles input while the desktop area changes\n",logFile);
        std::fflush(logFile);
    }
    void ResumeForWorkArea(const RECT& area){
        ReleaseRetiringDockTile();
        ReleaseOverviewCache();
        work=area;width=work.right-work.left;height=work.bottom-work.top;
        revealSnapshots.clear();
        switchPreviews.clear();
        ++captureSession;
        captureAttemptedForForeground=false;
        captureUntil=0.;
        captureForegroundSince=Now();
        nextSwitchCapture=captureForegroundSince+DesktopCaptureSpacing;
        modeResize=true;
        const bool resized=SetWindowPos(window,nullptr,work.left,work.top,width,height,SWP_NOACTIVATE|SWP_NOZORDER)!=FALSE;
        modeResize=false;
        if(!resized)throw std::runtime_error("could not resize the desktop renderer");
        const float black[]{0,0,0,1};
        edgeBackdrop=SolidSurface(width,height+(overviewPilot?0:FullscreenBottomInset(currentDisplay)),black);
        sceneLayoutStale=dirty=true;
        displaySuspended=false;
        if(mode.frozen&&SameGeometry(mode.home,displayLayout)&&sceneRoot&&
            (displayLayout.size()==1||secondaryWindow)){
            // Keep the hidden scene parked until requested, then reconcile in the background.
            Check(target->SetRoot(sceneRoot.Get()),"restore parked scene");
            Check(device->Commit(),"park desktop overlays");
            upperRefreshUntil=Now()+1.8;
            nextWarmAttempt=Now()+.48;
            Ready(acceptInputs&&!failed);
        }else Rebuild();
        std::fprintf(logFile,"DISPLAY resumed work_area=%dx%d pause_ms=%.1f events=%u\n",width,height,(Now()-pausedAt)*1000,displayEvents);
        std::fflush(logFile);
    }
    void Fail(const char* why){ClearFloat();
        fullscreenSlide.reset();
        fullscreenSlideUntil=0.;
        gpuHeadroom.Update(false);
        RemoveDepartureCover();
        ResetKeyboardSwitch("failure");
        UpdateRenderPriority(false);
        ReleaseWindowTransitions(overviewRestore);
        CancelSourceScan();
        FinishRevealHandoff();
        failed=true;overviewVisible=overviewDragging=overviewBrowsing=false;
        for(UINT_PTR timer=2;timer<=10;++timer)KillTimer(window,timer);
        pressedApp=pressedDesktop=-1;
        dragging=active=false;
        if(GetCapture()==window)ReleaseCapture();
        Ready(false);ShowWindow(window,SW_HIDE);
        ResetFullscreenBottom();
        if(secondaryWindow){ShowWindow(secondaryWindow,SW_HIDE);if(upper)upper->ResetFullscreenBottom();}
        std::fprintf(logFile,"DISABLED: %s. Native input fallback is available.\n",why);std::fflush(logFile);
    }
    static void CALLBACK WinEvent(HWINEVENTHOOK,DWORD event,HWND source,LONG object,LONG child,DWORD,DWORD){
        if(!source||object!=OBJID_WINDOW||child!=0)return;
        if(event!=EVENT_OBJECT_CREATE&&event!=EVENT_OBJECT_SHOW&&event!=EVENT_OBJECT_HIDE&&
           event!=EVENT_OBJECT_DESTROY&&event!=EVENT_OBJECT_LOCATIONCHANGE)return;
        auto* self=instance;
        if(!self||source==self->window||source==self->secondaryWindow)return;
        if(event!=EVENT_OBJECT_DESTROY&&GetAncestor(source,GA_ROOT)!=source)return;
        if(event==EVENT_OBJECT_CREATE||event==EVENT_OBJECT_SHOW)
            self->ObserveWordLaunch(source,event==EVENT_OBJECT_SHOW);
        if(event==EVENT_OBJECT_CREATE||
           (event!=EVENT_OBJECT_DESTROY&&(GetWindowLongPtrW(source,GWL_EXSTYLE)&WS_EX_TOOLWINDOW)))return;
        const auto known=std::find_if(self->overviewSources.begin(),self->overviewSources.end(),
            [&](const Source& item){return item.window==source;});
        const bool tracked=known!=self->overviewSources.end();
        const bool minimized=IsIconic(source)!=FALSE;
        if(event==EVENT_OBJECT_DESTROY){
            self->pinCache.erase(source);
            self->gestureMinimized.erase(source);
            if(!tracked)return;
            self->InvalidateSwitchCover(source);
        }else if(!tracked){
            // Creation is followed by a show event. Hidden windows and system surfaces cannot join the grid.
            DWORD cloak=0;
            if(event==EVENT_OBJECT_HIDE||source==GetShellWindow()||!IsWindowVisible(source)||minimized||
               FAILED(DwmGetWindowAttribute(source,DWMWA_CLOAKED,&cloak,sizeof(cloak)))||(cloak&~2u))return;
            RECT bounds{},overlap{};
            if(!GetWindowRect(source,&bounds)||!std::any_of(self->displayLayout.begin(),self->displayLayout.end(),
                [&](const auto& display){return IntersectRect(&overlap,&bounds,&display.work)!=FALSE;}))return;
        }
        if(event==EVENT_OBJECT_LOCATIONCHANGE){
            if(source==self->movingWindow){self->lastGeometryChange=Now();return;}
            if(tracked&&minimized&&known->minimized)return;
            RECT actual{};
            if(!GetWindowRect(source,&actual))return;
            if(tracked&&EqualRect(&actual,&known->bounds))return;
            self->InvalidateSwitchCover(source);
            self->lastGeometryChange=Now();
        }else {
            if(event==EVENT_OBJECT_HIDE&&(!IsWindowVisible(source)||IsIconic(source)))self->InvalidateSwitchCover(source);
            self->lastWindowSetChange=Now();
        }
        self->dirty=true;
    }
    static void CALLBACK WindowActivityEvent(HWINEVENTHOOK,DWORD event,HWND source,LONG,LONG,DWORD,DWORD){
        auto* self=instance;
        if(!self||!source)return;
        if(event==EVENT_SYSTEM_MOVESIZESTART){
            std::erase_if(self->mode.saved,[&](auto& it){return it.h==source;});
            if(self->floatSource==source&&self->titleHeld){self->stationaryTitle=false;return;}
            if(self->stationaryTitle)RemovePropW(self->window,L"Flow.CardHeld");
            self->stationaryTitle=false;self->movingWindow=source;
            POINT cursor{};GetCursorPos(&cursor);
            self->titleHeld=!self->overviewVisible&&!self->active&&GetWindowRect(source,&self->moveInitial)&&
                (GetAsyncKeyState(VK_LBUTTON)&0x8000)&&cursor.y>=self->moveInitial.top&&cursor.y<self->moveInitial.top+96&&
                cursor.x>self->moveInitial.left+5&&cursor.x<self->moveInitial.right-5;
            if(self->titleHeld)SetPropW(self->window,L"Flow.CardHeld",HANDLE(1));
            self->lastGeometryChange=Now();
            std::fprintf(logFile,"WINDOW MOVE BEGIN hwnd=%p\n",static_cast<void*>(source));
        }else if(event==EVENT_SYSTEM_MOVESIZEEND&&source==self->movingWindow){
            if(self->titleHeld)RemovePropW(self->window,L"Flow.CardHeld");
            self->stationaryTitle=self->titleHeld=false;
            self->movingWindow=nullptr;
            const auto known=std::find_if(self->overviewSources.begin(),self->overviewSources.end(),
                [&](const Source& item){return item.window==source;});
            RECT actual{};
            if(known!=self->overviewSources.end()&&
               GetWindowRect(source,&actual)&&!EqualRect(&known->bounds,&actual))
                self->InvalidateSwitchCover(source);
            self->lastGeometryChange=Now();
            self->dirty=true;
            std::fprintf(logFile,"WINDOW MOVE END hwnd=%p\n",static_cast<void*>(source));
        }else if(event==EVENT_SYSTEM_MINIMIZESTART||event==EVENT_SYSTEM_MINIMIZEEND){
            if(event==EVENT_SYSTEM_MINIMIZESTART&&self->overviewVisible&&source==self->overviewEntryForeground&&
               !self->overviewTaskbarPreviewClick&&!self->HoveringOverviewTaskbarPreview()&&
               self->RecentOverviewTaskbarInput()&&self->AwaitOverviewTaskbar())
                self->overviewTaskbarMinimizing=source;
            self->InvalidateSwitchCover(source);
            if(!IsIconic(source)&&!self->revealCommitted)self->gestureMinimized.erase(source);
            self->lastWindowSetChange=Now();
            self->dirty=true;
        }
    }
    static void CALLBACK ForegroundEvent(HWINEVENTHOOK,DWORD,HWND source,LONG,LONG,DWORD,DWORD eventTick){
        if(auto* self=instance;self&&self->ready&&source){
            const auto id=++self->externalSequence;
            const DWORD deliveryAge=GetTickCount()-eventTick;
            const bool shellTaskbar=self->overviewVisible&&IsOverviewTaskbarWindow(source);
            if(IsShellFocus(source)||shellTaskbar){
                if(shellTaskbar&&self->RecentOverviewTaskbarInput())self->AwaitOverviewTaskbar();
                self->TraceExternal(id,"shell-event",-1,deliveryAge);
                return;
            }
            if(GetForegroundWindow()==source&&RestorePresented(source))self->ObserveDesktopForeground(source);
            if(self->overviewVisible||(self->active&&!self->externalLandingWindow)){
                if(self->overviewVisible&&GetForegroundWindow()==source&&self->RecentOverviewTaskbarInput()){
                    self->AwaitOverviewTaskbar();
                    if(self->ObserveOverviewTaskbarActivation(source))return;
                }
                self->TraceExternal(id,"event-other-route",-1,deliveryAge);
                return;
            }
            if(self->externalForeground==source){
                // Duplicate focus notifications must not dismantle a cover that
                // already belongs to this activation.
                PostMessageW(self->window,WM_APP+120,0,0);
                return;
            }
            if(self->externalForeground)self->FinishExternalAttempt("newer-event");
            self->externalForeground=source;
            self->externalPendingId=id;
            self->externalEventAt=Now()-deliveryAge*.001;
            DWORD process=0;
            if(self->intensiveLogging)GetWindowThreadProcessId(source,&process);
            self->TraceExternal(id,"event",-1,deliveryAge,process);
            PostMessageW(self->window,WM_APP+120,0,0);
        }
    }
    inline static Renderer* instance=nullptr;
    static LRESULT CALLBACK WindowProc(HWND h,UINT message,WPARAM w,LPARAM l){
        
        Renderer* self=reinterpret_cast<Renderer*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if(message==WM_NCCREATE){self=static_cast<Renderer*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));self->window=h;}
        if(!self)return DefWindowProcW(h,message,w,l);
        try{
            if(message==WM_TIMER){
                if(w==31){self->TickFloat();return 0;}
                if(w==ExternalRetryTimer){if(!self->failed)self->PlayExternalActivation();else KillTimer(h,w);}
                else if(w==KeyboardSwitchTimer){self->PumpKeyboardSwitch();}
                else if(w==WordPlacementTimer){self->RoutePendingWordLaunches(Now());}
                else if(w==LandingTimer){
                    const double now=Now();
                    if(self->gameStripOrigin>=0&&self->active&&!self->dragging&&!self->failed&&
                       !self->overviewVisible&&!self->landingCoverOpacity&&now<self->animationEnd+.35){
                        SetTimer(h,LandingTimer,16,nullptr);
                        self->Tick();
                    }else if(!self->active||self->dragging||self->failed||!self->landingCoverOpacity){
                        KillTimer(h,LandingTimer);
                    }else if(!self->NativeSwitchPending()){
                        self->TickLandingQuality(now);
                        if(!self->coverConfirmedAt&&now>=self->coverBlendUntil){
                            KillTimer(h,LandingTimer);
                            self->Tick();
                        }
                    }
                }
                else if(w==11){self->TickSourceScan();}
                else if(w==10){self->TickGlassGlow();}
                else if(w==9){self->SendAppClose();}
                else if(w==8){self->TickAppDrag();}
                else if(w==7){self->ReleaseRetiringDockTile();Check(self->device->Commit(),"finish desktop tile exit");}
                else if(w==6){self->TickGridScroll();}
                else if(w==5){self->TickDockScroll();}
                else if(w==4){self->TickDesktopDrag();}
                else if(w==3){self->TickSelection();}
                else if(w==2&&self->overviewVisible){self->TickOverview();}
                else if(self->overviewPilot){
                    const double p=std::clamp((Now()-self->overviewStarted)/.32,0.,1.);
                    self->overviewProgress=self->overviewClosing?self->overviewCloseFrom*(1.-p):p;
                    self->RenderOverview(self->overviewProgress);
                    if(p>=1.){
                        KillTimer(h,2);
                        if(self->overviewClosing)PostMessageW(h,WM_CLOSE,0,0);
                    }
                }else self->Tick();
                return 0;
            }
            if(message==WM_NCHITTEST&&self->fullscreenSlideUntil)return HTTRANSPARENT;
            if(message==WM_NCHITTEST&&(self->revealBottom||self->fullscreenBottom)){
                const int screenY=static_cast<short>(HIWORD(l));
                if(screenY>=self->work.bottom)return HTTRANSPARENT;
            }
            if(message==DesktopSwitchWorker::CompletionMessage){self->PollNativeSwitch();return 0;}
            if(message==WordPlacementEvent){
                self->ObserveWordLaunch(reinterpret_cast<HWND>(l),w!=0);
                return 0;
            }
            if(self->ModeInput(message,w,l))return 0;
            if(self->displaySuspended&&((message>=MotionProtocol::Begin&&message<=MotionProtocol::Keyboard)||
               (message>=MotionProtocol::OverviewBegin&&message<=MotionProtocol::OverviewToggle)))return 0;
            if(message==WM_APP+121){self->RequestRevealButton(w!=0);return 0;}
            if(message==MotionProtocol::OverviewBegin){self->VerticalBegin(static_cast<int>(w));return 0;}
            if(message==WM_APP+120){if(!self->failed)self->PlayExternalActivation();return 0;}
            if(message==MotionProtocol::OverviewMove){self->VerticalMove(static_cast<int>(w));return 0;}
            if(message==MotionProtocol::OverviewEnd){self->VerticalEnd(w!=0);return 0;}
            if(self->desktopReveal!=DesktopReveal::None){
                if(message==WM_KEYDOWN&&w==VK_ESCAPE){self->CloseOverview();return 0;}
                if(message==WM_LBUTTONDOWN||message==WM_RBUTTONDOWN||message==WM_MOUSEWHEEL||
                   message==WM_MOUSEHWHEEL||message==WM_MOUSEMOVE||message==WM_KEYDOWN)return 0;
            }
            if(message==WM_APP+119){
                if(self->renameHost==reinterpret_cast<HWND>(w)&&(l!=2||GetForegroundWindow()!=self->renameHost))
                    self->FinishRename(l!=0);
                return 0;
            }
            if(self->overviewVisible&&(message==WM_MOUSEWHEEL||message==WM_MOUSEHWHEEL)){
                if(self->BlockDragScroll())return 0;
                POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                ScreenToClient(h,&p);
                self->glowPointer=p;
                if(!self->desktopTiles.empty()&&p.y>=self->desktopTiles.front().top-30){
                    self->FinishRename(true);
                    const double direction=message==WM_MOUSEHWHEEL?1.:-1.;
                    const auto& tile=self->desktopTiles.front();
                    const double step=(tile.right-tile.left+12)*.8;
                    self->dockScrollGoal=std::clamp(self->dockScrollGoal+
                        direction*static_cast<short>(HIWORD(w))/WHEEL_DELTA*step,0.,self->dockScrollMax);
                    self->SetDockHover(-1);self->ArmScroll(5);
                    return 0;
                }
                if(message==WM_MOUSEWHEEL&&self->overviewProgress>=.98&&p.y<self->GridBottom()&&
                   self->gridScrollMax[self->selected]>0){
                    self->SetAppHover(-1);
                    const double ticks=static_cast<short>(HIWORD(w))/static_cast<double>(WHEEL_DELTA);
                    self->gridScrollGoal=std::clamp(self->gridScrollGoal-ticks*self->height*.19,0.,self->gridScrollMax[self->selected]);
                    self->selectedCard=-1;KillTimer(h,3);
                    if(self->selectionFrame)Check(self->selectionFrame->SetOffsetX(static_cast<float>(-2*self->width)),"hide selection during grid scroll");
                    self->ArmScroll(6);
                    return 0;
                }
            }
            if(message==MotionProtocol::OverviewToggle){
                if(PendingOverviewToggleIsOdd(h))self->ToggleOverviewKeyboard();
                return 0;
            }
            if(self->overviewVisible&&message==WM_KEYDOWN){
                if(w==VK_LEFT||w==VK_RIGHT||w==VK_UP||w==VK_DOWN){self->NavigateCards(w);return 0;}
                if(w==VK_TAB){self->CycleCard((GetKeyState(VK_SHIFT)&0x8000)!=0);return 0;}
                if(w==VK_RETURN){self->OpenCard(self->selectedCard);return 0;}
                if(w==VK_F2){
                    if(!(l&(1LL<<30)))self->BeginRename(self->dockHover>=0?self->dockHover:self->selected);
                    return 0;
                }
                if(w!=VK_ESCAPE)return 0;
                self->RequestOverviewClose();return 0;
            }
            if(self->overviewVisible&&message==WM_CAPTURECHANGED){
                if(self->Carrying()&&!self->carryRelease){if(GetAsyncKeyState(VK_LBUTTON)&0x8000)self->ReturnAppDrag();else self->FinishAppDrag(self->appPointer);}
                if(self->pressedDesktop>=0)self->CancelDesktopDrag();
                return 0;
            }
            if(self->overviewVisible&&message==WM_MOUSEMOVE&&self->pressedApp>=0){
                self->TrackAppDrag({static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))});return 0;
            }
            if(self->overviewVisible&&message==WM_LBUTTONUP&&self->pressedApp>=0){
                self->FinishAppDrag({static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))});return 0;
            }
            if(self->overviewVisible&&message==WM_MOUSEMOVE&&self->pressedDesktop>=0){
                self->MoveDesktopDrag({static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))});
                return 0;
            }
            if(self->overviewVisible&&message==WM_MOUSEMOVE){
                const POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                self->HoverAt(p);
                return 0;
            }
            if(self->overviewVisible&&message==WM_MOUSELEAVE){
                self->UpdateGlassGlow({});
                self->SetDockHover(-1);
                self->SetAppHover(-1);
                return 0;
            }
            if(self->overviewVisible&&message==WM_LBUTTONUP&&self->pressedDesktop>=0){
                const POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                const int from=self->pressedDesktop;
                if(!self->desktopDragging)self->MoveDesktopDrag(p);
                const int to=self->desktopDragging?self->DragSlotAt(p):self->DesktopTileAt(p);
                self->pressedDesktop=-1;
                KillTimer(h,4);
                ReleaseCapture();
                if(self->desktopDragging){
                    std::fprintf(logFile,"OVERVIEW DRAG DROP from=%d to=%d x=%ld y=%ld\n",from,to,self->desktopDragOffset,self->desktopDragY);
                    std::fflush(logFile);
                }
                if(self->desktopDragging&&to>=0&&to!=from&&!self->NativeSwitchPending())self->ReorderOverview(from,to);
                else if(self->desktopDragging){
                    self->RestoreDesktopDragSlots(from);
                    self->SlideDockTile(from,self->desktopTiles[from].left+self->desktopDragOffset,self->desktopDragY);
                    self->ShowDockDrop(-1);
                    Check(self->device->Commit(),"settle dropped desktop tile");
                }else if(std::abs(p.x-self->desktopPress.x)<=8&&std::abs(p.y-self->desktopPress.y)<=8){
                    // The strip can be moving underneath an otherwise stationary click.
                    if(IsWindow(self->dockPressedApp)){
                        std::fprintf(logFile,"OVERVIEW DOCK APP click desktop=%d\n",from);
                        self->OpenOverviewApp(self->dockPressedApp,from);
                    }else self->BrowseOverview(from-self->selected,true);
                }
                self->dockPressedApp=nullptr;
                self->desktopDragging=false;
                return 0;
            }
            if(self->overviewVisible&&(message==WM_LBUTTONDOWN||message==WM_LBUTTONDBLCLK)){
                if(self->supportBadge&&self->desktopReveal==DesktopReveal::None&&!self->OverviewIsClosing()&&!self->overviewBrowsing){
                    const POINT pt{short(LOWORD(l)),short(HIWORD(l))};
                    if(self->SupportHit(pt)){
                        if(message==WM_LBUTTONDOWN){
                            self->RequestOverviewClose();
                            if(reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr,L"open",ProjectUrl,nullptr,nullptr,SW_SHOWNORMAL))<=32)
                                std::fputs("Could not open Flow project page\\n",logFile);
                        }
                        return 0;
                    }
                }
                if(self->OverviewIsClosing()||self->overviewBrowsing)return 0;
                self->overviewTaskbarUntil=self->overviewTaskbarHoverAt=self->overviewTaskbarPreviewAt=0.;
                self->overviewTaskbarMinimizing=self->overviewTaskbarPressedPopup=nullptr;
                self->overviewTaskbarPreviewClick=false;
                self->SetOverviewUnderTaskbar(false);
                if(self->renameHost&&self->renameTile>=0&&self->renameTile<static_cast<int>(self->desktopTiles.size())){
                    const POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                    RECT label=self->desktopTiles[self->renameTile];label.bottom=label.top;label.top-=DockTitleHeight;
                    if(PtInRect(&label,self->DockPoint(p))){
                        SetForegroundWindow(self->renameHost);
                        SetFocus(self->renameEdit);
                        return 0;
                    }
                }
                if(self->renameHost)self->FinishRename(true);
                if(self->appReturnStarted>0.){
                    POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                    if(self->AppCardAt(p)==self->pressedApp){
                        self->GrabReturningApp(p);
                        return 0;
                    }
                    self->CancelAppDrag();
                }
                if(self->appDropStarted>0.)return 0;
                if(self->overviewProgress>=.98){
                    POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                    const POINT dockPoint=self->DockPoint(p);
                    if(p.x>=self->dockLeft&&p.x<self->dockRight&&PtInRect(&self->newDesktopTile,dockPoint)){
                        if(Now()<self->dockSlideUntil)return 0;
                        self->FinishRename(false);self->AddOverviewDesktop();return 0;
                    }
                    if(p.x>=self->dockLeft&&p.x<self->dockRight){
                        for(int i=0;i<static_cast<int>(self->desktopTiles.size());++i){
                            RECT label=self->desktopTiles[i];label.bottom=label.top;label.top-=DockTitleHeight;
                            if(!PtInRect(&label,dockPoint))continue;
                            if(message==WM_LBUTTONDBLCLK&&Now()>=self->dockSlideUntil)self->BeginRename(i);
                            return 0;
                        }
                    }
                    const int tile=self->DesktopTileAt(p);
                    if(tile>=0){
                        const double now=Now();
                        const auto offset=self->DockTileOffset(tile,now);
                        if(now>=self->dockSlideUntil&&self->CloseDesktopButtonAt(p,tile)){
                            self->RemoveOverviewDesktop(tile);return 0;
                        }
                        self->PressTile(tile,p);return 0;
                    }
                    if(p.y>=self->GridBottom())return 0;
                }
                if(self->overviewProgress>=.18){
                    const POINT p{static_cast<short>(LOWORD(l)),static_cast<short>(HIWORD(l))};
                    const bool reflowing=Now()<self->appReflowUntil;
                    if(!reflowing&&self->hoveredApp>=0&&Now()>=self->overviewSlideEnd&&PtInRect(&self->appCloseBounds,p)){
                        self->BeginAppClose(self->hoveredApp);
                        return 0;
                    }
                    const int card=self->AppCardAt(p);
                    if(card>=0){
                        if(!reflowing&&self->overviewProgress>=.98&&Now()>=self->overviewSlideEnd){
                            self->pressedApp=card;self->appPress=p;self->appPointer=p;
                            self->appClickStarted=Now();SetPropW(self->window,L"Flow.CardHeld",HANDLE(1));
                            SetCapture(h);
                            SetTimer(h,8,12,nullptr);
                        }else self->OpenCard(card);
                        return 0;
                    }
                    if(reflowing||self->overviewProgress<.98||Now()<self->overviewSlideEnd)return 0;
                }
                if(self->overviewProgress<.98)return 0;
                self->RequestOverviewClose();return 0;
            }
            if(message==WM_ACTIVATE&&LOWORD(w)==WA_INACTIVE){
                if(self->renameHost&&reinterpret_cast<HWND>(l)==self->renameHost)return 0;
                if(self->overviewPilot&&!self->OverviewIsClosing()){ShowWindow(h,SW_HIDE);PostMessageW(h,WM_CLOSE,0,0);}
                else self->OverviewLostFocus(reinterpret_cast<HWND>(l));
                return 0;
            }
            if(self->overviewPilot&&message==WM_KEYDOWN&&(w==VK_LEFT||w==VK_RIGHT)){
                const int next=std::clamp(self->selected+(w==VK_LEFT?-1:1),0,static_cast<int>(self->desktops.ids.size())-1);
                if(next!=self->selected){self->selected=next;self->overviewProgress=1.;KillTimer(h,2);self->BuildOverview();}
                return 0;
            }
            if(self->overviewPilot&&(message==WM_LBUTTONDOWN||message==WM_RBUTTONDOWN||
                (message==WM_KEYDOWN&&w==VK_ESCAPE))){
                if(!self->overviewClosing){self->overviewClosing=true;self->overviewCloseFrom=self->overviewProgress;self->overviewStarted=Now();SetTimer(h,2,16,nullptr);}
                return 0;
            }
            if(((message==WM_KEYDOWN&&w==VK_ESCAPE)||(message==WM_HOTKEY&&w==2))&&
               self->animationFirst&&self->NativeSwitchPending()){
                self->CancelNativeSwitch();
                self->deferredOverview={};
                ShowWindow(h,SW_HIDE);
                self->active=self->dragging=false;
                self->RemoveDepartureCover();
                self->dirty=self->sceneLayoutStale=true;
                return 0;
            }
            if(message==WM_HOTKEY&&w==2)return 0;
            if(message==MotionProtocol::Begin){if(self->SwitchingEnabled())self->Begin(w,l);return 0;}
            if(message==MotionProtocol::Move){
                int delta=static_cast<int>(static_cast<LONG_PTR>(w));DWORD timestamp=static_cast<DWORD>(l);MSG next{};
                while(PeekMessageW(&next,h,0,0,PM_NOREMOVE)&&next.message==MotionProtocol::Move){PeekMessageW(&next,h,0,0,PM_REMOVE);delta+=static_cast<int>(static_cast<LONG_PTR>(next.wParam));timestamp=static_cast<DWORD>(next.lParam);}
                self->Move(delta,timestamp);return 0;
            }
            if(message==MotionProtocol::Finish||message==MotionProtocol::Cancel){self->Finish(static_cast<DWORD>(l),message==MotionProtocol::Cancel);return 0;}
            if(message==MotionProtocol::Keyboard){
                self->HandleDesktopKey(static_cast<int>(static_cast<LONG_PTR>(w)),static_cast<DWORD>(l));
                return 0;
            }
            if(message==WM_CLOSE||message==WM_HOTKEY){self->closing=true;self->Ready(false);ShowWindow(h,SW_HIDE);PostQuitMessage(0);return 0;}
            if(message==WM_APP+200&&(l==WM_RBUTTONUP||l==WM_CONTEXTMENU)){HMENU menu=CreatePopupMenu();AppendMenuW(menu,MF_STRING,1,L"Stop Desktop Motion Helper");POINT p;GetCursorPos(&p);SetForegroundWindow(h);int action=TrackPopupMenu(menu,TPM_RETURNCMD|TPM_NONOTIFY,p.x,p.y,0,h,nullptr);DestroyMenu(menu);if(action==1)PostMessageW(h,WM_CLOSE,0,0);return 0;}
            if(message==WM_DISPLAYCHANGE||message==WM_SETTINGCHANGE||message==WM_DPICHANGED){
                if(self->overviewPilot||!self->acceptInputs)return 0;
                if(self->layoutBusy){self->layoutAgain=true;return 0;}
                const auto displays=ReadFlowDisplays();
                const auto& layout=self->displayLayout;
                const bool changed=!std::is_permutation(displays.begin(),displays.end(),layout.begin(),layout.end(),SameFlowDisplay);
                if(!changed&&message!=WM_DPICHANGED&&!self->displaySuspended)return 0;
                if(self->modeResize)return 0;
                const bool workOnly=message==WM_SETTINGCHANGE&&
                    std::is_permutation(displays.begin(),displays.end(),layout.begin(),layout.end(),[](const auto& a,const auto& b){
                        return a.monitor==b.monitor&&a.primary==b.primary&&a.refresh==b.refresh&&EqualRect(&a.bounds,&b.bounds);
                    });
                if(workOnly&&!self->displaySuspended&&(self->overviewVisible||self->active)){
                    self->workAreaUpdatePending=true;
                    std::fputs("DISPLAY work-area update deferred through motion\n",logFile);
                }else self->NoteDisplayLayout(displays);
                return 0;
            }
        }catch(const std::exception& e){self->Fail(e.what());return 0;}
        return DefWindowProcW(h,message,w,l);
    }
};
void CheckWindowActions(Renderer& renderer){
    if(renderer.desktops.ids.size()<2)return;
    struct CaptionPilot {
        WPARAM pending{};
        unsigned minimizeCount{},closeCount{};
        bool enabled=false,replaying=false;
    } pilot;
    WNDCLASSW cls{};
    cls.hInstance=GetModuleHandleW(nullptr);
    cls.lpfnWndProc=[](HWND hwnd,UINT message,WPARAM w,LPARAM l)->LRESULT{
        auto* pilot=reinterpret_cast<CaptionPilot*>(GetWindowLongPtrW(hwnd,GWLP_USERDATA));
        constexpr UINT_PTR captionTimer=1;
        if(pilot&&pilot->enabled){
            const auto command=w&0xfff0;
            if(message==WM_SYSCOMMAND&&!pilot->replaying&&(command==SC_MINIMIZE||command==SC_CLOSE)){
                if(pilot->pending)return 0;
                if(SetTimer(hwnd,captionTimer,160,nullptr)){
                    pilot->pending=w;
                    return 0;
                }
            }
            if(message==WM_TIMER&&w==captionTimer){
                KillTimer(hwnd,captionTimer);
                const auto action=std::exchange(pilot->pending,0);
                if(action){
                    pilot->replaying=true;
                    if((action&0xfff0)==SC_MINIMIZE)++pilot->minimizeCount;
                    SendMessageW(hwnd,WM_SYSCOMMAND,action,0);
                    pilot->replaying=false;
                }
                return 0;
            }
            if(message==WM_CLOSE)++pilot->closeCount;
        }
        if(message==WM_CLOSE&&GetPropW(hwnd,L"FlowFixture.VetoClose"))return 0;
        return DefWindowProcW(hwnd,message,w,l);
    };
    cls.lpszClassName=L"DesktopMotion.ValidationWindow";
    if(!RegisterClassW(&cls)&&GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)
        throw std::runtime_error("could not register the disposable window");
    struct Fixture{
        HWND window{};
        ~Fixture(){if(IsWindow(window))DestroyWindow(window);}
    } fixture{CreateWindowExW(WS_EX_APPWINDOW,cls.lpszClassName,L"Flow validation window",WS_OVERLAPPEDWINDOW,
        renderer.work.left+30,renderer.work.top+30,400,270,nullptr,nullptr,cls.hInstance,nullptr)};
    if(!fixture.window)throw std::runtime_error("could not create the disposable window");
    ShowWindow(fixture.window,SW_SHOWNOACTIVATE);
    auto wait=[&](const auto& condition){
        const double deadline=Now()+1.8;
        do{
            MSG message;
            while(PeekMessageW(&message,fixture.window,0,0,PM_REMOVE)){
                TranslateMessage(&message);DispatchMessageW(&message);
            }
            if(condition())return true;
            Sleep(12);
        }while(Now()<deadline);
        return false;
    };
    const int original=renderer.selected;
    const int neighbor=original>0?original-1:original+1;
    auto onDesktop=[&](int index){
        GUID desktop{};
        return SUCCEEDED(renderer.publicManager->GetWindowDesktopId(fixture.window,&desktop))&&
            IsEqualGUID(renderer.desktops.ids[index],desktop);
    };
    if(!wait([&]{return onDesktop(original);}))throw std::runtime_error("disposable window not assigned to the current desktop");
    RECT bounds{};
    GetWindowRect(fixture.window,&bounds);
    {
        ComPtr<IDCompositionVisual2> scene;
        Check(renderer.device->CreateVisual(&scene),"create landing preview validation scene");
        const size_t previous=renderer.thumbnails.size();
        if(!renderer.AddThumbnail(fixture.window,bounds,scene.Get(),renderer.thumbnails,true)||
           !renderer.AddThumbnail(GetShellWindow(),bounds,scene.Get(),renderer.thumbnails,true))
            throw std::runtime_error("could not register disposable landing previews");
        if(renderer.RaiseCachedThumbnail(fixture.window,scene.Get())!=Renderer::LandingPreview::Reused||
           renderer.RaiseCachedThumbnail(fixture.window,renderer.sceneRoot.Get())!=Renderer::LandingPreview::Stale||
           renderer.thumbnails.size()!=previous+2)
            throw std::runtime_error("landing window was not raised in place");
        while(renderer.thumbnails.size()>previous)renderer.thumbnails.pop_back();
        std::fputs("EXTERNAL ACTIVATION REUSES EXISTING WINDOW PREVIEW PASS\n",logFile);
    }
    renderer.overviewSources.push_back({fixture.window,bounds,original,false});
    if(renderer.MoveOverviewWindow(fixture.window,-1)||renderer.MoveOverviewWindow(fixture.window,original))
        throw std::runtime_error("invalid window move was accepted");
    RECT drop=bounds;
    OffsetRect(&drop,56,42);
    if(!renderer.MoveOverviewWindow(fixture.window,neighbor,&drop)||!wait([&]{
        RECT actual{};
        return onDesktop(neighbor)&&GetWindowRect(fixture.window,&actual)&&EqualRect(&actual,&drop);
    }))throw std::runtime_error("disposable window did not move to the intended position on its neighbor desktop");
    renderer.dockLandingSource=fixture.window;
    renderer.BuildOverview();
    renderer.dockLandingSource=nullptr;
    renderer.overviewVisible=true;
    renderer.overviewProgress=renderer.overviewGoal=1.;
    const RECT remoteTile=renderer.desktopTiles[neighbor];
    renderer.dockScroll=renderer.dockScrollGoal=std::clamp(double(remoteTile.left-renderer.dockLeft-8),0.,renderer.dockScrollMax);
    renderer.PositionDockForScroll();
    renderer.RenderOverview(1.);
    const auto miniature=std::find_if(renderer.dockAppHits.begin(),renderer.dockAppHits.end(),
        [&](const Renderer::DockAppHit& hit){return hit.source==fixture.window&&hit.desktop==neighbor;});
    if(miniature==renderer.dockAppHits.end())throw std::runtime_error("cross-desktop app is missing from its miniature");
    const POINT remotePoint{remoteTile.left-std::lround(renderer.dockScroll)+(miniature->pixels.left+miniature->pixels.right)/2,
        remoteTile.top+(miniature->pixels.top+miniature->pixels.bottom)/2};
    if(renderer.DockAppAt(remotePoint,neighbor)!=fixture.window)
        throw std::runtime_error("foreground fixture was not picked in the desktop preview");
    try {
        SendMessageW(renderer.window,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(remotePoint.x,remotePoint.y));
        const double tileStep=remoteTile.right-remoteTile.left+12.;
        const double laterScroll=renderer.dockScroll+tileStep<=renderer.dockScrollMax
            ?renderer.dockScroll+tileStep:std::max(0.,renderer.dockScroll-tileStep);
        renderer.dockScroll=renderer.dockScrollGoal=laterScroll;
        renderer.PositionDockForScroll();
        SendMessageW(renderer.window,WM_LBUTTONUP,0,MAKELPARAM(remotePoint.x,remotePoint.y));
        if(renderer.pendingOpenWindow!=fixture.window||renderer.selected!=neighbor||renderer.overviewSlideEnd<=Now())
            throw std::runtime_error("clicking the app in a remote desktop preview did not start an app switch");
        if(!wait([&]{
            if(renderer.overviewVisible)renderer.TickOverview();
            return !renderer.overviewVisible&&renderer.desktops.Current()==neighbor&&Renderer::RestorePresented(fixture.window);
        }))throw std::runtime_error("the cross-desktop app click left Overview open or landed on the wrong desktop");
    } catch(...){
        renderer.CloseOverview();
        renderer.desktops.Select(original);
        wait([&]{return renderer.desktops.Current()==original;});
        throw;
    }
    // The test owns the activated HWND. Pump its pending activation messages
    // before issuing the independent cleanup switch. Keep the original assertion.
    {
        const double settle=Now()+.25;
        wait([&]{return Now()>=settle;});
        if(renderer.desktops.Current()!=neighbor)
            throw std::runtime_error("unexpected desktop during fixture handoff");
    }
    Check(renderer.desktops.Select(original),"restore desktop after preview app click");
    if(!wait([&]{return renderer.desktops.Current()==original;}))
        throw std::runtime_error("desktop did not return after preview app click");
    renderer.selected=original;
    std::fputs("OVERVIEW CROSS-DESKTOP PREVIEW APP CLICK SWITCHES AND CLOSES PASS\n",logFile);
    renderer.BuildOverview();
    renderer.overviewVisible=true;
    renderer.overviewProgress=renderer.overviewGoal=1.;
    try {
        if(renderer.ObserveOverviewTaskbarActivation(fixture.window))
            throw std::runtime_error("a hover without a click activated a taskbar window");
        renderer.overviewTaskbarBarClickUntil=Now()+.95;
        if(!renderer.AwaitOverviewTaskbar())
            throw std::runtime_error("overview did not wait for the taskbar app");
        renderer.TickOverview();
        if(!renderer.overviewTaskbarUntil)
            throw std::runtime_error("overview did not keep its pending taskbar activation");
        Check(renderer.desktops.Select(neighbor),"switch desktop as the shell does on taskbar activation");
        if(!wait([&]{return renderer.desktops.Current()==neighbor&&Renderer::RestorePresented(fixture.window);})||
           !renderer.ObserveOverviewTaskbarActivation(fixture.window)||
           renderer.pendingOpenWindow!=fixture.window||renderer.overviewSlideEnd<=Now())
            throw std::runtime_error("taskbar activation did not start an overview slide for its app");
        renderer.overviewSlideEnd=Now()+.14;
        renderer.TickOverview();
        if(renderer.openingWindow!=fixture.window||renderer.overviewGoal!=0.||
           !renderer.overviewVisible||renderer.overviewSlideEnd<=Now())
            throw std::runtime_error("Overview did not start lowering while the selected app was sliding");
        std::fputs("OVERVIEW TASKBAR APP EXIT OVERLAP PASS\n",logFile);
        if(!wait([&]{
            if(renderer.overviewVisible)renderer.TickOverview();
            return !renderer.overviewVisible&&renderer.desktops.Current()==neighbor;
        }))throw std::runtime_error("taskbar activation left Overview covering the selected desktop");
    } catch(...){
        renderer.CloseOverview();
        renderer.desktops.Select(original);
        wait([&]{return renderer.desktops.Current()==original;});
        throw;
    }
    // The test owns the activated HWND. Pump its pending activation messages
    // before issuing the independent cleanup switch. Keep the original assertion.
    {
        const double settle=Now()+.25;
        wait([&]{return Now()>=settle;});
        if(renderer.desktops.Current()!=neighbor)
            throw std::runtime_error("unexpected desktop during fixture handoff");
    }
    Check(renderer.desktops.Select(original),"restore desktop after taskbar activation");
    if(!wait([&]{return renderer.desktops.Current()==original;}))
        throw std::runtime_error("desktop did not return after taskbar activation");
    renderer.selected=original;
    std::fputs("OVERVIEW TASKBAR APP SLIDE AND HANDOFF PASS\n",logFile);
    if(!renderer.MoveOverviewWindow(fixture.window,original,&bounds)||!wait([&]{
        RECT actual{};
        return onDesktop(original)&&GetWindowRect(fixture.window,&actual)&&EqualRect(&actual,&bounds);
    }))throw std::runtime_error("disposable window did not move back to its original desktop and position");
    std::fputs("POSITIONED CROSS-DESKTOP WINDOW MOVE PASS\n",logFile);
    renderer.BuildOverview();
    renderer.overviewVisible=true;
    renderer.overviewProgress=renderer.overviewGoal=1.;
    const RECT tile=renderer.desktopTiles[neighbor];
    renderer.dockScroll=renderer.dockScrollGoal=std::clamp(double(tile.left-renderer.dockLeft-8),0.,renderer.dockScrollMax);
    renderer.PositionDockForScroll();
    renderer.RenderOverview(1.);
    const auto dragged=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
        [&](const Renderer::OverviewCard& item){return item.source==fixture.window&&item.desktop==original;});
    if(dragged==renderer.overviewCards.end())throw std::runtime_error("drop fixture is missing from the current grid");
    renderer.pressedApp=static_cast<int>(dragged-renderer.overviewCards.begin());
    renderer.appPress={(dragged->to.left+dragged->to.right)/2-renderer.work.left,
                       (dragged->to.top+dragged->to.bottom)/2-renderer.work.top};
    const POINT topDrop{(tile.left+tile.right)/2-std::lround(renderer.dockScroll),tile.top-6};
    renderer.TrackAppDrag(topDrop);
    renderer.FinishAppDrag(topDrop);
    if(renderer.appDropDesktop!=neighbor||renderer.appDropBounds.top!=renderer.work.top)
        throw std::runtime_error("drop on desktop name did not target the top edge of that desktop");
    renderer.appDropStarted=Now()-.30;
    renderer.TickAppDrag();
    if(!wait([&]{
        RECT actual{};
        return onDesktop(neighbor)&&GetWindowRect(fixture.window,&actual)&&actual.top==renderer.work.top;
    })||!renderer.dockLandingPreviewReady)
        throw std::runtime_error("top-edge drop did not move the window and stage its destination preview");
    renderer.CloseOverview();
    if(!renderer.MoveOverviewWindow(fixture.window,original,&bounds)||!wait([&]{return onDesktop(original);}))
        throw std::runtime_error("top-edge drop fixture could not return to its original desktop");
    std::fputs("OVERVIEW TOP DROP AND IMMEDIATE DESTINATION PREVIEW PASS\n",logFile);
    if(!renderer.SubmitRevealWindow(fixture.window,true)||!wait([&]{return IsIconic(fixture.window)!=FALSE;}))
        throw std::runtime_error("disposable window did not minimize");
    renderer.FinishRevealHandoff();
    if(!wait([&]{return IsIconic(fixture.window)&&onDesktop(original);}))
        throw std::runtime_error("minimized fixture desktop ownership did not settle");
    const double minimizedAt=Now();
    if(renderer.CanGestureRestore(fixture.window,minimizedAt))
        throw std::runtime_error("untracked minimize was eligible for gesture restore");
    DWORD fixtureProcess=0;
    const DWORD fixtureThread=GetWindowThreadProcessId(fixture.window,&fixtureProcess);
    renderer.gestureMinimized[fixture.window]={fixtureThread,fixtureProcess,renderer.desktops.ids[original],minimizedAt};
    if(!wait([&]{return renderer.CanGestureRestore(fixture.window,minimizedAt+9.99);})){
        std::fprintf(logFile,"GESTURE RESTORE FIXTURE state iconic=%d desktop=%d tracked=%d thread=%lu pid=%lu\n",
            IsIconic(fixture.window)!=FALSE,onDesktop(original),renderer.gestureMinimized.contains(fixture.window),
            fixtureThread,fixtureProcess);
        throw std::runtime_error("tracked minimized fixture was not eligible");
    }
    if(renderer.CanGestureRestore(fixture.window,minimizedAt+10.))
        throw std::runtime_error("gesture restore window did not expire at ten seconds");
    renderer.gestureMinimized.erase(fixture.window);
    std::fputs("GESTURE RESTORE ELIGIBILITY AND EXPIRY PASS\n",logFile);
    if(!renderer.SubmitRevealWindow(fixture.window,false)||!wait([&]{return IsIconic(fixture.window)==FALSE;}))
        throw std::runtime_error("disposable window did not restore");
    renderer.FinishRevealHandoff();
    if(!renderer.SubmitRevealWindow(fixture.window,true)||!wait([&]{return IsIconic(fixture.window)!=FALSE;}))
        throw std::runtime_error("could not minimize the Overview restore fixture");
    renderer.FinishRevealHandoff();
    renderer.overviewSources.back().minimized=true;
    renderer.BuildOverview();
    const auto originalCount=renderer.dockMinimizedCounts[original];
    const auto destinationCount=renderer.dockMinimizedCounts[neighbor];
    if(!renderer.MoveOverviewWindow(fixture.window,neighbor,&drop)||
       !wait([&]{return onDesktop(neighbor)&&IsIconic(fixture.window);}))
        throw std::runtime_error("desktop move did not preserve the fixture's minimized state");
    renderer.BuildOverview();
    const auto movedCard=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
        [&](const Renderer::OverviewCard& item){return item.source==fixture.window&&item.desktop==neighbor&&item.minimized;});
    if(movedCard==renderer.overviewCards.end()||renderer.dockMinimizedCounts[original]+1!=originalCount||
       renderer.dockMinimizedCounts[neighbor]!=destinationCount+1)
        throw std::runtime_error("minimized window did not appear on its destination card and tile");
    if(!renderer.MoveOverviewWindow(fixture.window,original)||!wait([&]{return onDesktop(original)&&IsIconic(fixture.window);}))
        throw std::runtime_error("minimized fixture did not return to the original desktop");
    renderer.BuildOverview();
    std::fputs("OVERVIEW MINIMIZED DESKTOP DROP PRESERVES CARD AND TILE COUNT PASS\n",logFile);
    const auto minimizedCard=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
        [&](const Renderer::OverviewCard& item){return item.source==fixture.window&&item.desktop==original;});
    if(minimizedCard==renderer.overviewCards.end()||!minimizedCard->minimized)
        throw std::runtime_error("minimized fixture card was not built");
    renderer.overviewVisible=true;
    renderer.overviewProgress=0.;
    renderer.OpenCard(static_cast<int>(minimizedCard-renderer.overviewCards.begin()));
    renderer.interruptedOpeningWindow=std::exchange(renderer.openingWindow,nullptr);
    renderer.CloseOverview();
    if(!IsIconic(fixture.window)||renderer.overviewRestore.window||renderer.restoringWindow)
        throw std::runtime_error("an interrupted Overview open restored a minimized fixture");
    std::fputs("OVERVIEW INTERRUPTED OPEN LEAVES WINDOW MINIMIZED PASS\n",logFile);
    renderer.overviewVisible=true;
    renderer.overviewProgress=0.; // Start at the closing animation's handoff point.
    renderer.OpenCard(static_cast<int>(minimizedCard-renderer.overviewCards.begin()));
    const bool originalInput=renderer.acceptInputs;
    const bool originalLogging=renderer.intensiveLogging;
    renderer.acceptInputs=renderer.intensiveLogging=true;
    renderer.TickOverview();
    const bool staged=renderer.overviewVisible&&renderer.overviewRestore.window==fixture.window;
    const bool restored=wait([&]{
        if(renderer.overviewVisible)renderer.TickOverview();
        return !renderer.overviewVisible&&Renderer::RestorePresented(fixture.window);
    });
    renderer.acceptInputs=originalInput;
    renderer.intensiveLogging=originalLogging;
    renderer.ReleaseWindowTransitions(renderer.overviewRestore);
    renderer.restoringWindow=nullptr;
    if(!staged||!restored||!renderer.overviewWindowReadyAt)
        throw std::runtime_error("Overview did not hold the staged restore through the fixture handoff");
    renderer.overviewSources.back().minimized=false;
    std::fputs("OVERVIEW MINIMIZED WINDOW HANDOFF PASS\n",logFile);
    renderer.BuildOverview();
    renderer.overviewVisible=true;
    renderer.overviewProgress=renderer.overviewGoal=1.;
    renderer.RenderOverview(1.);
    const auto visibleCard=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
        [&](const Renderer::OverviewCard& item){return item.source==fixture.window&&item.desktop==original;});
    if(visibleCard==renderer.overviewCards.end())throw std::runtime_error("visible app click fixture missing");
    visibleCard->reflowStarted=Now();
    visibleCard->reflowX=visibleCard->to.left-renderer.work.left;
    visibleCard->reflowY=visibleCard->to.top-renderer.work.top;
    visibleCard->reflowWidth=visibleCard->to.right-visibleCard->to.left;
    renderer.appReflowUntil=Now()+Renderer::OverviewReflowSeconds;
    const POINT visibleClick{static_cast<LONG>(visibleCard->reflowX+visibleCard->reflowWidth/2.),
        static_cast<LONG>(visibleCard->reflowY+(visibleCard->to.bottom-visibleCard->to.top)/2.)};
    ShowWindow(renderer.window,SW_SHOW);
    SetForegroundWindow(renderer.window);
    SendMessageW(renderer.window,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(visibleClick.x,visibleClick.y));
    if(renderer.openingWindow!=fixture.window||renderer.overviewGoal!=0.)
        throw std::runtime_error("Overview did not accept a click while the selected card was reflowing");
    renderer.acceptInputs=true;
    renderer.overviewProgress=renderer.verticalVelocity=renderer.verticalResidual=0.;
    renderer.TickOverview();
    const bool coveredWhileAsking=renderer.overviewFocusStarted&&renderer.overviewVisible;
    const bool openedVisible=wait([&]{
        if(renderer.overviewVisible)renderer.TickOverview();
        return !renderer.overviewVisible&&Renderer::RestorePresented(fixture.window);
    });
    renderer.acceptInputs=originalInput;
    renderer.appReflowUntil=0.;
    if(!coveredWhileAsking||!openedVisible)
        throw std::runtime_error("visible Overview app did not pass through the covered handoff");
    std::fputs("OVERVIEW VISIBLE APP CLICK DURING REFLOW AND COVERED HANDOFF PASS\n",logFile);
    renderer.BuildOverview();
    renderer.overviewVisible=true;
    renderer.overviewGoal=renderer.overviewProgress=1.;
    renderer.overviewSlideEnd=0.;
    renderer.RenderOverview(1.);
    SendMessageW(renderer.window,WM_LBUTTONDOWN,MK_LBUTTON,MAKELPARAM(visibleClick.x,visibleClick.y));
    if(renderer.pressedApp<0||renderer.overviewCards[renderer.pressedApp].source!=fixture.window)
        throw std::runtime_error("stable Overview card did not accept a press");
    SendMessageW(renderer.window,WM_CAPTURECHANGED,0,0);
    SendMessageW(renderer.window,WM_LBUTTONUP,0,MAKELPARAM(visibleClick.x,visibleClick.y));
    if(renderer.openingWindow!=fixture.window||renderer.overviewGoal!=0.)
        throw std::runtime_error("losing mouse capture swallowed the app click");
    renderer.CloseOverview(false,true);
    std::fputs("OVERVIEW APP CLICK SURVIVES EARLY MOUSE CAPTURE RELEASE PASS\n",logFile);
    if(!renderer.SubmitRevealWindow(fixture.window,true)||!wait([&]{return IsIconic(fixture.window)!=FALSE;}))
        throw std::runtime_error("could not minimize the desktop dissolve fixture");
    renderer.FinishRevealHandoff();
    auto originalSources=std::move(renderer.overviewSources);
    renderer.overviewSources={{fixture.window,bounds,original,true}};
    renderer.desktopReveal=Renderer::DesktopReveal::Restore;
    renderer.revealRestoreExplicit=true;
    renderer.overviewProgress=renderer.overviewGoal=0.;
    renderer.renderedRevealProgress=-1.;
    renderer.BuildRevealScene();
    renderer.RenderDesktopReveal(0.);
    renderer.overviewVisible=true;
    ShowWindow(renderer.window,SW_SHOWNOACTIVATE);
    renderer.TickOverview();
    bool dissolved=false;
    const bool completed=wait([&]{
        if(renderer.overviewVisible)renderer.TickOverview();
        dissolved=dissolved||renderer.revealDissolveEnd!=0.;
        return !renderer.overviewVisible&&Renderer::RestorePresented(fixture.window);
    });
    renderer.revealRestoreExplicit=false;
    renderer.overviewSources=std::move(originalSources);
    if(!completed||!dissolved||renderer.revealDissolve||IsWindowVisible(renderer.window))
        throw std::runtime_error("desktop restore did not complete and clear its dissolve");
    std::fputs("DESKTOP REVEAL DISSOLVE HANDOFF PASS\n",logFile);
    renderer.BuildOverview();
    const auto card=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),[&](const Renderer::OverviewCard& item){
        return item.source==fixture.window&&item.desktop==original;
    });
    if(card==renderer.overviewCards.end())throw std::runtime_error("disposable window preview unavailable after restore");
    const int cardIndex=static_cast<int>(card-renderer.overviewCards.begin());
    if(!SetPropW(fixture.window,L"FlowFixture.VetoClose",reinterpret_cast<HANDLE>(1)))
        throw std::runtime_error("could not set fixture close veto");
    renderer.BeginAppClose(cardIndex);
    renderer.SendAppClose();
    wait([&]{return renderer.closeRequestSent;});
    renderer.UpdateClosingApp(renderer.closingAppUntil);
    if(!renderer.closingAppReturnEnd||!IsWindow(fixture.window))
        throw std::runtime_error("declined close did not animate the card back");
    renderer.UpdateClosingApp(renderer.closingAppReturnEnd);
    if(renderer.closingApp)throw std::runtime_error("declined close state did not clear");
    RemovePropW(fixture.window,L"FlowFixture.VetoClose");
    std::fputs("OVERVIEW DECLINED CLOSE RETURN PASS\n",logFile);
    SetWindowLongPtrW(fixture.window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(&pilot));
    pilot.enabled=true;
    SendMessageW(fixture.window,WM_SYSCOMMAND,SC_MINIMIZE,0);
    SendMessageW(fixture.window,WM_SYSCOMMAND,SC_MINIMIZE,0);
    if(IsIconic(fixture.window)||!pilot.pending||
       !wait([&]{return IsIconic(fixture.window)!=FALSE;})||pilot.minimizeCount!=1)
        throw std::runtime_error("caption minimize did not commit exactly once");
    ShowWindow(fixture.window,SW_RESTORE);
    if(!SetPropW(fixture.window,L"FlowFixture.VetoClose",reinterpret_cast<HANDLE>(1)))
        throw std::runtime_error("could not set caption close veto");
    SendMessageW(fixture.window,WM_SYSCOMMAND,SC_CLOSE,0);
    SendMessageW(fixture.window,WM_SYSCOMMAND,SC_CLOSE,0);
    if(pilot.closeCount||!wait([&]{return pilot.closeCount==1;})||!IsWindow(fixture.window))
        throw std::runtime_error("caption close did not honor the fixture veto exactly once");
    RemovePropW(fixture.window,L"FlowFixture.VetoClose");
    pilot.enabled=false;
    std::fputs("CAPTION COMMAND DEFER AND VETO PASS (fixture only)\n",logFile);
    renderer.BeginAppClose(cardIndex);
    renderer.SendAppClose();
    if(!wait([&]{return !IsWindow(fixture.window);}))throw std::runtime_error("close command did not reach the disposable window");
    renderer.closingApp=nullptr;
    std::erase_if(renderer.overviewSources,[&](const Source& item){return item.window==fixture.window;});
    renderer.BuildOverview();
    std::fputs("OVERVIEW DISPOSABLE WINDOW MOVE, MINIMIZE, RESTORE AND CLOSE PASS\n",logFile);
}
int Run(const wchar_t* arguments){
    std::wstring args=arguments?arguments:L"";
    if(args.starts_with(L"--gpu-headroom-worker ")){
        unsigned long long mapping=0,wake=0,parent=0;
        if(swscanf(args.c_str(),L"--gpu-headroom-worker %llu %llu %llu",&mapping,&wake,&parent)!=3)return 2;
        wchar_t executable[32768]{};
        const DWORD length=GetModuleFileNameW(nullptr,executable,32768);
        if(!length||length>=32768)return 2;
        std::wstring workerLog(executable,length);
        workerLog.resize(workerLog.find_last_of(L"\\/"));
        workerLog+=L"\\gpu-headroom.log";
        return GpuSwipeHeadroom::Work(reinterpret_cast<HANDLE>(mapping),reinterpret_cast<HANDLE>(wake),
            reinterpret_cast<HANDLE>(parent),workerLog.c_str());
    }
#ifdef OVERVIEW_ENTRY
    if(args.empty())args=L"--overview";
#endif
    if(args.find(L"--stop")!=std::wstring::npos){
        if(HWND h=FindWindowW(MotionProtocol::ClassName,nullptr)){
            DWORD pid=0;GetWindowThreadProcessId(h,&pid);
            HANDLE process=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_TERMINATE,FALSE,pid);
            bool ownExecutable=false;
            if(process){wchar_t selfPath[32768],otherPath[32768];DWORD size=32768;GetModuleFileNameW(nullptr,selfPath,32768);if(QueryFullProcessImageNameW(process,0,otherPath,&size))ownExecutable=_wcsicmp(selfPath,otherPath)==0;}
            PostMessageW(h,WM_CLOSE,0,0);
            // A blocked helper can always be stopped without terminating Explorer
            // or applications. Force exit only after matching its full image path.
            if(process){if(ownExecutable&&WaitForSingleObject(process,1500)==WAIT_TIMEOUT)TerminateProcess(process,0);CloseHandle(process);}
        }
        return 0;
    }
    const bool desktopCheck=args==L"--overview-desktop-check";
    const bool overviewCheck=args==L"--overview-check"||desktopCheck;
    const bool staticDesktopCheck=args==L"--static-desktop-check";
    const bool animationFirstCheck=args==L"--animation-first-check";
    const bool switchCacheCheck=args==L"--switch-cache-check";
    const bool dockPixelCheck=args==L"--dock-pixel-check";
    const bool overviewOnly=args==L"--overview"||overviewCheck||staticDesktopCheck||switchCacheCheck||animationFirstCheck||dockPixelCheck;
    if(overviewOnly&&FindWindowW(L"DesktopMotion.OverviewPilot",nullptr))return 2;
    bool inputCheck=args.find(L"--input-check")!=std::wstring::npos;
    bool preview=inputCheck||args.find(L"--preview-check")!=std::wstring::npos;
    const bool displayCheck=args==L"--display-targets-check";
    const bool dualDesktopCheck=args==L"--dual-desktop-check"||args==L"--placement-check";
    bool preflight=preview||displayCheck||dualDesktopCheck||staticDesktopCheck||switchCacheCheck||animationFirstCheck||dockPixelCheck||args.find(L"--preflight")!=std::wstring::npos;
    if(!overviewOnly&&!preflight&&!args.empty()&&args.find(L"--run")==std::wstring::npos)return 2;
    if(!overviewOnly&&FindWindowW(MotionProtocol::ClassName,nullptr))return 0;
    struct SingleEngine{HANDLE handle{};~SingleEngine(){if(handle)CloseHandle(handle);}} gate;
    if(!overviewOnly&&!preflight){
        gate.handle=CreateMutexW(nullptr,FALSE,L"Local\\WinFlow.Engine.v2");
        if(!gate.handle||GetLastError()==ERROR_ALREADY_EXISTS)return 3;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t executable[32768];GetModuleFileNameW(nullptr,executable,32768);std::wstring directory(executable);directory.resize(directory.find_last_of(L"\\/"));
    std::wstring path=directory+(overviewOnly?L"\\desktop-overview.log":L"\\desktop-motion.log");logFile=_wfopen(path.c_str(),L"w");if(!logFile)return 1;
    std::fputs("WinFlow V2 Beta\n",logFile);std::fflush(logFile);
    LARGE_INTEGER f;QueryPerformanceFrequency(&f);frequency=static_cast<double>(f.QuadPart);
    HRESULT hr=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);int result=1;
    if(SUCCEEDED(hr)){
        try{Renderer renderer;Renderer::instance=&renderer;renderer.overviewEnabled=true;
            renderer.coalesceSwipeSwitches=true;
            renderer.earlyLanding=args.find(L"--early-landing")!=std::wstring::npos;
            renderer.animationFirst=false;
            renderer.fullscreenPreview=args.find(L"--fullscreen-preview")!=std::wstring::npos;
            std::fprintf(logFile,"ANIMATION FIRST enabled=%d\n",renderer.animationFirst);
            renderer.limitDesktopScenes=true;
            renderer.staticDesktopContent=staticDesktopCheck||args.find(L"--static-desktop-content")!=std::wstring::npos;
            renderer.cacheSwitchPreviews=!renderer.staticDesktopContent&&(renderer.animationFirst||args.find(L"--cache-switch-previews")!=std::wstring::npos);
            std::fprintf(logFile,"SWITCH CACHE mode=%s\n",renderer.cacheSwitchPreviews?"idle":"off");
            std::fprintf(logFile,"DESKTOP CONTENT mode=%s\n",renderer.staticDesktopContent?"static":"live");
            std::fprintf(logFile,"DESKTOP SCENES mode=%s\n",renderer.limitDesktopScenes?"visible":"all");
            std::fprintf(logFile,"LANDING mode=%s\n",renderer.earlyLanding?"early":"baseline");
            std::fprintf(logFile,"SWIPE NATIVE mode=%s\n",renderer.coalesceSwipeSwitches?"coalesced":
                renderer.animationFirst?"coalesced-on-cache-miss":"immediate");
            if(!preflight&&!overviewOnly)renderer.featureFlagsPath=directory+L"\\..\\feature-flags.txt";
            renderer.Initialize(preflight||overviewOnly,!displayCheck&&args.find(L"--run")==std::wstring::npos,overviewOnly,displayCheck);struct CleanupPad{~CleanupPad(){::detachPad();}} cleanupPad;
            if(!preflight&&!overviewOnly&&!displayCheck&&args.find(L"--run")!=std::wstring::npos){
                const int inputMask=::attachPad(renderer.window,args.find(L"--four-fingers")!=std::wstring::npos?4:3);
                SetPropW(renderer.window,L"WinFlow.InputMask",HANDLE(INT_PTR(inputMask+1)));
                if(inputMask&1){
                    renderer.integratedInput=true;
                    renderer.desktopBridgeConnected=renderer.overviewBridgeConnected=true;
                    renderer.PublishOverview();
                }
                std::fprintf(logFile,"Standalone input mask=%d\n",inputMask);std::fflush(logFile);
            }
            if(preview)renderer.PreviewCheck();if(inputCheck)renderer.InputCheck();
            if(!preflight&&!overviewOnly&&args.find(L"--gpu-headroom")!=std::wstring::npos){
                ComPtr<IDXGIDevice> dxgi;
                ComPtr<IDXGIAdapter> adapter;
                DXGI_ADAPTER_DESC description{};
                const bool started=SUCCEEDED(renderer.d3d.As(&dxgi))&&SUCCEEDED(dxgi->GetAdapter(&adapter))&&
                    SUCCEEDED(adapter->GetDesc(&description))&&renderer.gpuHeadroom.Start(description.AdapterLuid,executable);
                std::fprintf(logFile,"GPU HEADROOM experimental worker_started=%d target_percent=20\n",started);
                std::fflush(logFile);
            }
            if(args==L"--preflight-restore"){
    WNDCLASSW cls{};cls.hInstance=GetModuleHandleW(nullptr);cls.lpfnWndProc=DefWindowProcW;
    cls.lpszClassName=L"DesktopMotion.ValidationWindow";
    if(!RegisterClassW(&cls)&&GetLastError()!=ERROR_CLASS_ALREADY_EXISTS)
        throw std::runtime_error("could not register the disposable window");
    struct Fixture{
        HWND window{};
        ~Fixture(){if(IsWindow(window))DestroyWindow(window);}
    } fixture{CreateWindowExW(WS_EX_APPWINDOW,cls.lpszClassName,L"Flow validation window",WS_OVERLAPPEDWINDOW,
        renderer.work.left+30,renderer.work.top+30,400,270,nullptr,nullptr,cls.hInstance,nullptr)};
    if(!fixture.window)throw std::runtime_error("could not create the disposable window");
    ShowWindow(fixture.window,SW_SHOWNOACTIVATE);
    auto wait=[&](const auto& condition){
        const double deadline=Now()+1.8;
        do{
            MSG message;
            while(PeekMessageW(&message,fixture.window,0,0,PM_REMOVE)){
                TranslateMessage(&message);DispatchMessageW(&message);
            }
            if(condition())return true;
            Sleep(12);
        }while(Now()<deadline);
        return false;
    };
    const int original=renderer.selected;
    const int neighbor=original>0?original-1:original+1;
    auto onDesktop=[&](int index){
        GUID desktop{};
        return SUCCEEDED(renderer.publicManager->GetWindowDesktopId(fixture.window,&desktop))&&
            IsEqualGUID(renderer.desktops.ids[index],desktop);
    };
    if(!wait([&]{return onDesktop(original);}))throw std::runtime_error("disposable window not assigned to the current desktop");
    RECT bounds{};
    GetWindowRect(fixture.window,&bounds);
    if(!renderer.SubmitRevealWindow(fixture.window,true)||!wait([&]{return IsIconic(fixture.window)!=FALSE;}))
        throw std::runtime_error("disposable window did not minimize");
    renderer.FinishRevealHandoff();
    if(!wait([&]{return IsIconic(fixture.window)&&onDesktop(original);}))
        throw std::runtime_error("minimized fixture desktop ownership did not settle");
    const double minimizedAt=Now();
    if(renderer.CanGestureRestore(fixture.window,minimizedAt))
        throw std::runtime_error("untracked minimize was eligible for gesture restore");
    DWORD fixtureProcess=0;
    const DWORD fixtureThread=GetWindowThreadProcessId(fixture.window,&fixtureProcess);
    renderer.gestureMinimized[fixture.window]={fixtureThread,fixtureProcess,renderer.desktops.ids[original],minimizedAt};
    if(!wait([&]{return renderer.CanGestureRestore(fixture.window,minimizedAt+9.99);})){
        std::fprintf(logFile,"GESTURE RESTORE FIXTURE state iconic=%d desktop=%d tracked=%d thread=%lu pid=%lu\n",
            IsIconic(fixture.window)!=FALSE,onDesktop(original),renderer.gestureMinimized.contains(fixture.window),
            fixtureThread,fixtureProcess);
        throw std::runtime_error("tracked minimized fixture was not eligible");
    }
    if(renderer.CanGestureRestore(fixture.window,minimizedAt+10.))
        throw std::runtime_error("gesture restore window did not expire at ten seconds");
    renderer.gestureMinimized.at(fixture.window).original=bounds;
    renderer.RecoverGestureSources(minimizedAt+9.99);
    if(std::none_of(renderer.overviewSources.begin(),renderer.overviewSources.end(),[&](const auto& q){
        return q.window==fixture.window&&q.minimized&&EqualRect(&q.bounds,&bounds);}))
        throw std::runtime_error("missing minimized window not recovered");
    std::fputs("MISSING WINDOW RECOVERY PASS\n",logFile);
    renderer.gestureMinimized.erase(fixture.window);
    std::fputs("GESTURE RESTORE ELIGIBILITY AND EXPIRY PASS\n",logFile);
    if(!renderer.SubmitRevealWindow(fixture.window,false)||!wait([&]{return IsIconic(fixture.window)==FALSE;}))
        throw std::runtime_error("disposable window did not restore");
    renderer.FinishRevealHandoff();
            }
            if(displayCheck)renderer.DisplayTargetsCheck();
            if(dualDesktopCheck)renderer.DualDesktopCheck(args==L"--placement-check");
            if(dockPixelCheck){renderer.DockPixelCheck();}
            else if(animationFirstCheck){
                if(renderer.displayLayout.size()!=1)throw std::runtime_error("cover check needs one monitor");
                const GUID a{1},b{2};
                const ULONGLONG second=10000000;
                const std::vector<Renderer::DesktopVisit> visits{{second,a},{3*second,b}};
                const auto origin=Renderer::LaunchOrigin(visits,2*second,4*second);
                if(!origin||!IsEqualGUID(*origin,a)||Renderer::LaunchOrigin(visits,0,4*second)||
                   Renderer::LaunchOrigin(visits,2*second,13*second)||
                   Renderer::WordWindowKind(L"MsoSplash")!=Renderer::WordWindow::Splash||
                   Renderer::WordWindowKind(L"OpusApp")!=Renderer::WordWindow::Main||
                   Renderer::WordWindowKind(L"Office dialog"))
                    throw std::runtime_error("Word desktop origin failed time or lifetime matching");
                std::fputs("WORD LAUNCH ORIGIN CHECK PASS\n",logFile);
                Renderer::SwitchCapture completed{};
                completed.preview.wholeDesktop=true;
                completed.session=4;
                completed.inputTick=50;
                if(Renderer::LandingBlendDuration(.018)>.080||Renderer::LandingBlendDuration(.8)>.135||
                   !Renderer::CapturedSessionMatches(completed,4,50)||Renderer::CapturedSessionMatches(completed,6,50)||
                   Renderer::CapturedSessionMatches(completed,4,51))
                    throw std::runtime_error("snapshot refresh or interrupted visit used the wrong input");
                completed.preview.identities.push_back({GetShellWindow(),0,0,{0,0,50,80}});
                std::vector<Source> layout{{GetShellWindow(),{0,0,50,80},1,false}};
                if(!Renderer::WholePreviewMatchesScene(completed.preview,1,layout))
                    throw std::runtime_error("matching desktop snapshot was rejected");
                ++layout.front().process;
                if(Renderer::WholePreviewMatchesScene(completed.preview,1,layout))
                    throw std::runtime_error("reused window handle accepted stale desktop pixels");
                --layout.front().process;
                layout.front().bounds.right=51;
                if(Renderer::WholePreviewMatchesScene(completed.preview,1,layout)||
                   Renderer::WholePreviewMatchesScene(completed.preview,1,{}))
                    throw std::runtime_error("old snapshot survived moved or closed app");
                layout.front().bounds.right=50;
                const HWND other=renderer.window;
                layout.push_back({other,{10,10,60,90},1,false});
                completed.preview.identities.push_back({other,0,0,{10,10,60,90}});
                if(!Renderer::WholePreviewMatchesScene(completed.preview,1,layout))
                    throw std::runtime_error("matching desktop snapshot stacking order was rejected");
                completed.preview.captured=10.;
                if(!Renderer::FreshWholeFrame(completed.preview,1,layout,10.1)||
                   Renderer::FreshWholeFrame(completed.preview,1,layout,13.)||
                   Renderer::FreshWholeFrame(completed.preview,0,layout,10.1))
                    throw std::runtime_error("desktop frame age or page check failed");
                layout.back().minimized=true;
                if(Renderer::FreshWholeFrame(completed.preview,1,layout,10.1))
                    throw std::runtime_error("minimized app stayed baked into slide");
                layout.back().minimized=false;
                const auto unchanged=layout;
                std::swap(layout[0],layout[1]);
                if(!Renderer::SameOverviewLayout(unchanged,layout))
                    throw std::runtime_error("stacking-only change reset the Overview layout");
                if(Renderer::WholePreviewMatchesScene(completed.preview,1,layout))
                    throw std::runtime_error("desktop snapshot survived a changed stacking order");
                std::fputs("DESKTOP SNAPSHOT REFRESH AND STALE CAPTURE REJECTION PASS\n",logFile);
                Renderer::SwitchPreview preview{};
                preview.image.window=GetShellWindow();
                preview.image.thread=GetWindowThreadProcessId(preview.image.window,&preview.image.process);
                if(!GetWindowRect(preview.image.window,&preview.image.bounds))throw std::runtime_error("missing cover source");
                preview.crop=preview.workArea=renderer.work;
                preview.desktop=renderer.desktops.ids.at(renderer.selected);
                preview.captured=Now();preview.image.width=preview.image.height=1;
                const float tint[]{.2f,.2f,.2f,1.f};
                preview.image.surface=renderer.SolidSurface(1,1,tint);
                renderer.switchPreviews.push_back(preview);
                if(renderer.LandingCoverFor(-1)||renderer.LandingCoverFor(static_cast<int>(renderer.desktops.ids.size())))
                    throw std::runtime_error("invalid desktop accepted as cover");
                renderer.switchPreviews.front().captured=Now()-Renderer::SwitchPreviewLifetime-1.;
                if(renderer.LandingCoverFor(renderer.selected))
                    throw std::runtime_error("expired cover accepted");
                renderer.switchPreviews.front().captured=Now();
                const RECT savedCrop=renderer.switchPreviews.front().crop;
                --renderer.switchPreviews.front().crop.right;
                if(renderer.LandingCoverFor(renderer.selected))
                    throw std::runtime_error("partial cover accepted as full desktop");
                renderer.switchPreviews.front().crop=savedCrop;
                --renderer.switchPreviews.front().workArea.bottom;
                if(renderer.LandingCoverFor(renderer.selected))
                    throw std::runtime_error("cover from a different display work area was accepted");
                renderer.switchPreviews.front().workArea=renderer.work;
                ++renderer.switchPreviews.front().image.process;
                if(renderer.LandingCoverFor(renderer.selected))
                    throw std::runtime_error("reused source identity accepted");
                renderer.switchPreviews.front().image.process=preview.image.process;
                renderer.switchPreviews.front().wholeDesktop=true;
                renderer.InvalidateSwitchCover(preview.image.window);
                if(renderer.LandingCoverFor(renderer.selected))
                    throw std::runtime_error("invalidated desktop capture was used for a slide");
                renderer.switchPreviews.front().wholeDesktop=false;
                renderer.switchPreviews.front().invalidated=false;
                if(renderer.desktops.ids.size()>1){
                    const int origin=renderer.selected,destination=origin?origin-1:origin+1;
                    renderer.desktopOverlayShownAt=Now()+.2;
                    renderer.SubmitNativeSwitch(origin,destination);
                    if(renderer.nativeRequestedAt||!renderer.NativeSwitchPending())
                        throw std::runtime_error("native switch ignored the pending overlay frame");
                    renderer.selected=destination;
                    renderer.CancelNativeSwitch();
                    if(renderer.NativeSwitchPending()||renderer.selected!=origin||renderer.desktops.Current()!=origin)
                        throw std::runtime_error("cancelling an unpresented overlay did not discard its native request");
                    renderer.desktopOverlayShownAt=0.;
                    std::fputs("DESKTOP PRESENTATION GATE AND CANCEL PASS; no native request dispatched\n",logFile);
                }
                if(!renderer.StageLandingCover(renderer.selected)||renderer.landingCover.size()!=1)
                    throw std::runtime_error("opaque landing cover not staged");
                renderer.UseDepartureCover(renderer.selected,preview);
                if(renderer.departureCover.size()!=1||!renderer.departureLiveOpacity||
                   renderer.departureLive.Get()!=renderer.desktopSceneContents.at(renderer.selected).Get()||
                   renderer.departureCover.front().parent!=renderer.desktopScenes.at(renderer.selected).Get())
                    throw std::runtime_error("loaded departure did not replace the live-page layer");
                renderer.RemoveDepartureCover();
                if(renderer.departureLive||!renderer.departureCover.empty()||renderer.departureDesktop>=0)
                    throw std::runtime_error("loaded departure did not restore its live-page layer");
                std::fputs("LOADED DEPARTURE SNAPSHOT AND LIVE LAYER RESTORE PASS\n",logFile);
                renderer.deferredNative=renderer.selected;
                renderer.deferredNativeId=preview.desktop;
                renderer.animationEnd=Now()+.3;
                renderer.PumpDeferredNative();
                if(renderer.nativeRequest>=0)throw std::runtime_error("native request began before animation endpoint");
                renderer.CancelNativeSwitch();
                if(renderer.deferredNative>=0||!renderer.landingCover.empty())
                    throw std::runtime_error("cancel left an animation-first cover");
                ComPtr<IDCompositionVisual2> oldParent;
                Check(renderer.device->CreateVisual(&oldParent),"create cover ownership fixture");
                std::vector<Thumbnail> retained;
                renderer.AddCachedSwitchPreview(preview,oldParent.Get(),retained);
                if(!retained.front().parentOwner)
                    throw std::runtime_error("cached cover has no parent ownership");
                oldParent.Reset();
                // Force relocation, preserving the COM owner through Thumbnail's move.
                retained.reserve(32);
                Check(retained.front().parent->RemoveVisual(retained.front().visual.Get()),"detach retained cover after parent release");
                retained.clear();
                if(!renderer.StageLandingCover(renderer.selected))
                    throw std::runtime_error("could not restage cover before scene replacement");
                renderer.Rebuild();
                if(!renderer.landingCover.empty())
                    throw std::runtime_error("scene replacement retained an old landing cover");
                renderer.RemoveLandingCover();
                std::fputs("COVER PARENT OWNERSHIP AND SCENE REPLACEMENT PASS\n",logFile);
                Check(renderer.device->Commit(),"commit cover fixture cleanup");
                std::fputs("ANIMATION FIRST COVER AND CANCEL CHECK PASS; no desktop switch issued\n",logFile);
            }else if(switchCacheCheck){
                Renderer::SwitchPreview preview{};
                preview.image.window=GetShellWindow();
                if(!preview.image.window||!GetWindowRect(preview.image.window,&preview.image.bounds))
                    throw std::runtime_error("missing desktop source for cached thumbnail fixture");
                preview.crop=renderer.work;
                preview.image.width=preview.image.height=1;
                const float color[]{.13f,.16f,.22f,1.f};
                preview.image.surface=renderer.SolidSurface(1,1,color);
                std::vector<Thumbnail> fixture;
                const auto parent=renderer.desktopScenes.at(renderer.selected);
                renderer.AddCachedSwitchPreview(preview,parent.Get(),fixture);
                Check(renderer.device->Commit(),"commit cached desktop fixture");
                if(fixture.size()!=1||!fixture.front().cachedBounds||fixture.front().handle||
                   !renderer.RestoreLiveSwitchPreview(fixture.front())||fixture.front().cachedBounds||
                   !fixture.front().handle)
                    throw std::runtime_error("cached switch preview did not hand back to live");
                Check(parent->RemoveVisual(fixture.front().visual.Get()),"remove cached switch fixture");
                Check(renderer.device->Commit(),"commit desktop fixture cleanup");
                std::fputs("SWITCH CACHE CHECK PASS\n",logFile);
            }else if(staticDesktopCheck){
                if(renderer.displayLayout.size()!=1||renderer.desktopScenes.empty()||!renderer.thumbnails.empty())
                    throw std::runtime_error("static desktop scene loaded live content or requires one monitor");
                std::fputs("STATIC DESKTOP CHECK PASS\n",logFile);
            }else if(overviewOnly){
                std::unordered_map<HWND,HTHUMBNAIL> preparedFixture;
                if(overviewCheck&&renderer.overviewSources.size()>=Renderer::CrowdedOverviewThreshold){
                    for(size_t i=0;i<Renderer::OverviewPrepareLimit;++i)renderer.PrepareNextOverviewPreview();
                    for(const auto& [hwnd,preview]:renderer.preparedOverviewPreviews)
                        preparedFixture.emplace(hwnd,preview.thumbnail.handle);
                }
                renderer.BuildOverview();
                if(overviewCheck){
                    if(!renderer.SupportHit({185,17})||renderer.SupportHit({140,17})||renderer.SupportHit({275,17}))
                        throw std::runtime_error("project button bounds");
                    auto prior=renderer.pressedApp;renderer.pressedApp=0;
                    if(!renderer.BlockDragScroll())throw std::runtime_error("wheel allowed during pickup");
                    renderer.pressedApp=prior;
                    std::fputs("PROJECT BUTTON AND DRAG SCROLL PASS\n",logFile);
                }
                if(!preparedFixture.empty()){
                    const auto reused=std::count_if(renderer.overviewThumbnails.begin(),renderer.overviewThumbnails.end(),
                        [&](const auto& thumbnail){
                            const auto found=preparedFixture.find(thumbnail.source);
                            return found!=preparedFixture.end()&&found->second==thumbnail.handle;
                        });
                    if(!reused||!renderer.preparedOverviewPreviews.empty())
                        throw std::runtime_error("opening Overview did not reuse idle-prepared thumbnail registrations");
                    std::fprintf(logFile,"OVERVIEW IDLE PREVIEW REUSE PASS reused=%td prepared=%zu\n",reused,preparedFixture.size());
                }
                if(overviewCheck){
                    MONITORINFO monitor{sizeof(monitor),{0,0,1920,1080},{0,40,1920,1080},0};
                    WINDOWPLACEMENT placement{sizeof(placement),WPF_RESTORETOMAXIMIZED};
                    placement.rcNormalPosition={400,120,820,680};
                    auto bounds=Renderer::RestoreBounds(placement,monitor);
                    if(!EqualRect(&bounds,&monitor.rcWork))throw std::runtime_error("maximized restore used normal bounds");
                    placement.flags=0;
                    bounds=Renderer::RestoreBounds(placement,monitor);
                    const RECT normal{400,160,820,720};
                    if(!EqualRect(&bounds,&normal))throw std::runtime_error("restore did not apply work area origin");
                    std::fputs("MAXIMIZED AND NORMAL RESTORE BOUNDS PASS\n",logFile);
                    for(double target:{1000.,720.}){
                        const auto start=Renderer::RevealGeometry(100.,50.,900.,850.,420.,target,0.);
                        const auto end=Renderer::RevealGeometry(100.,50.,900.,850.,420.,target,1.);
                        if(start.x!=100.||start.y!=50.||start.width!=900.||start.height!=850.||
                           std::abs(end.x-414.)>.001||std::abs(end.y+end.height/2.-target)>.001||std::abs(end.width-12.)>.001||end.opacity!=0.)
                            throw std::runtime_error("reveal surface geometry missed its endpoint");
                        for(int i=0;i<=100;++i){
                            const auto frame=Renderer::RevealGeometry(100.,50.,900.,850.,420.,target,i/100.);
                            if(!std::isfinite(frame.x)||!std::isfinite(frame.y)||frame.width<=0.||frame.height<=0.||frame.width>900.||frame.height>850.)
                                throw std::runtime_error("reveal surface folded at intermediate progress");
                        }
                    }
                    const auto middle=Renderer::RevealGeometry(100.,50.,900.,850.,420.,1000.,.45);
                    if(middle.width/900.>=middle.height/850.||
                       Renderer::RevealRestoreOpacity(0.,false)!=0.||
                       Renderer::RevealRestoreOpacity(0.,true)!=1.||
                       Renderer::RevealRestoreOpacity(.5,false)!=1.)
                        throw std::runtime_error("reveal deformation or restore preview handoff regressed");
                    std::fputs("REVEAL SURFACE GEOMETRY PASS\n",logFile);
                    double x1=0.,v1=0.,x2=0.,v2=0.;
                    Renderer::StepScroll(x1,v1,300.,.048);
                    for(int i=0;i<3;++i)Renderer::StepScroll(x2,v2,300.,.016);
                    if(std::abs(x1-x2)>.001||std::abs(v1-v2)>.001)
                        throw std::runtime_error("scroll motion depends on callback count");
                    std::fputs("OVERVIEW SCROLL ELAPSED TIME PASS\n",logFile);
                    const RECT previewArea{-1920,-60,0,980};
                    const RECT firstHalf{-1920,-60,-1000,980},secondHalf{-1000,-60,0,980};
                    const auto firstPixels=Renderer::DockPreviewPixels(firstHalf,previewArea,251,136);
                    const auto secondPixels=Renderer::DockPreviewPixels(secondHalf,previewArea,251,136);
                    if(firstPixels.left!=0||firstPixels.top!=0||firstPixels.right!=secondPixels.left||
                       secondPixels.right!=251||secondPixels.bottom!=136)
                        throw std::runtime_error("desktop preview mapping shifted or split a shared edge");
                    const auto placed=Renderer::PlaceDroppedWindow(firstHalf,previewArea,{10,20,261,156},{260,155});
                    const RECT expected{-920,-60,0,980};
                    if(!EqualRect(&placed,&expected))
                        throw std::runtime_error("positioned window did not keep its size and stay inside the desktop");
                    const RECT normalWindow{-1700,100,-1300,400};
                    const auto centered=Renderer::PlaceDroppedWindow(normalWindow,previewArea,{0,0,240,130},{120,65});
                    const RECT centeredExpected{-1160,310,-760,610};
                    if(!EqualRect(&centered,&centeredExpected))
                        throw std::runtime_error("desktop tile drop did not map to the intended window center");
                    std::fputs("OVERVIEW NATIVE PIXEL TILE AND DROP MAPPING PASS\n",logFile);
                    for(double progress:{0.,.2,.5,.8,1.}){
                        const double limit=Renderer::VerticalTravelLimit(progress);
                        if(std::abs(Renderer::VerticalPreviewTravel(limit)-progress)>.0001)
                            throw std::runtime_error("vertical preview cannot reach its endpoint");
                        if(progress>0.&&Renderer::VerticalPreviewTravel(limit-80.)>=progress)
                            throw std::runtime_error("vertical preview does not move away from its endpoint");
                    }
                    if(Renderer::VerticalPreviewTravel(1080.)>=.3)
                        throw std::runtime_error("vertical preview follows small travel too closely");
                    std::fputs("OVERVIEW VERTICAL TRAVEL PASS\n",logFile);
                    renderer.Ready(true);
                    renderer.revealCommitted=true;
                    renderer.BeginOverview(-300,true);
                    renderer.MoveOverview(-2000);
                    renderer.EndOverview(false);
                    if(!renderer.deferredOverview.finished||renderer.deferredOverview.movement!=-2000||!renderer.revealCommitted)
                        throw std::runtime_error("gesture interrupted the committed window handoff");
                    renderer.RequestRevealButton(false);
                    if(!renderer.deferredOverview.button||!renderer.deferredOverview.finished||
                       renderer.deferredOverview.initial>=0||!renderer.revealCommitted)
                        throw std::runtime_error("restore button was not queued through the live handoff");
                    renderer.deferredOverview={};renderer.revealCommitted=false;
                    std::fputs("REVEAL HANDOFF INPUT QUEUE PASS\n",logFile);
                    renderer.SetFeatureFlags(1);
                    if((GetPropW(renderer.window,MotionProtocol::ReadyProperty)!=nullptr)!=renderer.desktopBridgeConnected||GetPropW(renderer.window,MotionProtocol::OverviewReady))
                        throw std::runtime_error("overview toggle also changed desktop switching");
                    renderer.SetFeatureFlags(2);
                    if(GetPropW(renderer.window,MotionProtocol::ReadyProperty)||(GetPropW(renderer.window,MotionProtocol::OverviewReady)!=nullptr)!=renderer.overviewBridgeConnected)
                        throw std::runtime_error("desktop toggle also changed overview");
                    renderer.SetFeatureFlags(0);
                    if(GetPropW(renderer.window,MotionProtocol::ReadyProperty)||
                       GetPropW(renderer.window,MotionProtocol::OverviewReady)||
                       GetPropW(renderer.window,MotionProtocol::RevealReady))
                        throw std::runtime_error("parent toggle left a bridge ready");
                    renderer.BeginOverview(300,true);
                    if(renderer.overviewVisible||renderer.desktopReveal!=Renderer::DesktopReveal::None)
                        throw std::runtime_error("disabled minimize still started a reveal");
                    renderer.SetFeatureFlags(4);
                    if(GetPropW(renderer.window,MotionProtocol::ReadyProperty)||
                       GetPropW(renderer.window,MotionProtocol::OverviewReady)||
                       (GetPropW(renderer.window,MotionProtocol::RevealReady)!=nullptr)!=renderer.overviewBridgeConnected)
                        throw std::runtime_error("minimize toggle also changed desktop switching or overview");
                    renderer.SetFeatureFlags(7);
                    std::fputs("MODULE TOGGLES PASS\n",logFile);
                    renderer.BeginOverview(-3300,true,true,false,false,true);
                    renderer.EndOverview(false);
                    for(int i=0;i<7;++i)renderer.TickOverview();
                    const double keyboardProgress=renderer.overviewProgress;
                    if(renderer.VerticalResponse()>=20.||keyboardProgress<=0.||keyboardProgress>=1.)
                        throw std::runtime_error("Win+Tab did not use the gentler Overview response");
                    renderer.RequestOverviewClose(true);
                    if(renderer.overviewProgress!=keyboardProgress||renderer.overviewGoal!=0.||!renderer.overviewKeyboardMotion)
                        throw std::runtime_error("Win+Tab reversal did not start at its current pose");
                    renderer.ToggleOverviewKeyboard();
                    if(renderer.overviewProgress!=keyboardProgress||renderer.overviewGoal!=1.||
                       !renderer.overviewKeyboardMotion||renderer.overviewDragging)
                        throw std::runtime_error("Win+Tab reopening did not retain the displayed pose");
                    renderer.ToggleOverviewKeyboard();
                    for(int i=0;i<60&&renderer.overviewVisible;++i)renderer.TickOverview();
                    if(renderer.overviewVisible)throw std::runtime_error("Win+Tab reversal did not settle closed");
                    std::fputs("WIN+TAB RESPONSE AND MID-ANIMATION REVERSAL PASS\n",logFile);
                    renderer.dragging=true;
                    renderer.ToggleOverviewKeyboard();
                    if(!renderer.deferredOverview.waiting||!renderer.deferredOverview.keyboard||
                       !renderer.deferredOverview.finished||renderer.overviewVisible)
                        throw std::runtime_error("Win+Tab opened over an unfinished swipe");
                    renderer.ToggleOverviewKeyboard();
                    if(renderer.deferredOverview.waiting)
                        throw std::runtime_error("second Win+Tab left a deferred open");
                    renderer.BeginOverview(-450,true);
                    renderer.MoveOverview(-500);
                    renderer.EndOverview(false);
                    if(!renderer.deferredOverview.waiting||renderer.deferredOverview.keyboard||
                       !renderer.deferredOverview.finished||renderer.deferredOverview.movement!=-500)
                        throw std::runtime_error("legacy bridge lost the overlapping swipe up");
                    renderer.deferredOverview={};
                    renderer.dragging=false;
                    const FlowDisplay display{nullptr,{0,0,1920,1080},{0,0,1920,1032},60,true};
                    if(FullscreenBottomInset(display)!=48||
                       CoversDisplay({-8,-8,1928,1040},display.bounds)||
                       !CoversDisplay(display.bounds,display.bounds))
                        throw std::runtime_error("fullscreen cover did not distinguish a game from a maximized window");
                    std::fputs("FULLSCREEN BOTTOM GEOMETRY PASS\n",logFile);
                    const HWND toggleFixture=CreateWindowExW(0,L"STATIC",L"",WS_POPUP,0,0,1,1,
                        nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
                    if(!toggleFixture)throw std::runtime_error("create Win+Tab queue fixture");
                    constexpr UINT sentinel=WM_APP+115;
                    PostMessageW(toggleFixture,MotionProtocol::OverviewToggle,0,0);
                    PostMessageW(toggleFixture,sentinel,0,0);
                    PostMessageW(toggleFixture,MotionProtocol::OverviewToggle,0,0);
                    const bool even=!Renderer::PendingOverviewToggleIsOdd(toggleFixture);
                    MSG pending{},last{};
                    const bool order=PeekMessageW(&pending,toggleFixture,0,0,PM_REMOVE|PM_QS_POSTMESSAGE)&&
                        pending.message==sentinel&&PeekMessageW(&last,toggleFixture,0,0,PM_REMOVE|PM_QS_POSTMESSAGE)&&
                        last.message==MotionProtocol::OverviewToggle;
                    DestroyWindow(toggleFixture);
                    if(!even||!order)throw std::runtime_error("Win+Tab batching reordered another action");
                    std::fputs("WIN+TAB HELD SWIPE AND MESSAGE ORDER PASS\n",logFile);
                    renderer.BeginOverview(-297,true);
                    renderer.MoveOverview(-1850);
                    renderer.TickOverview();
                    if(renderer.overviewProgress<=0)throw std::runtime_error("overview did not follow upward input");
                    renderer.MoveOverview(2150);
                    renderer.EndOverview(false);
                    for(int i=0;i<40&&renderer.overviewVisible;i++)renderer.TickOverview();
                    if(renderer.overviewVisible)throw std::runtime_error("overview did not close after reversal");
                    renderer.BeginOverview(-347,true);
                    renderer.MoveOverview(-3582);
                    renderer.EndOverview(false);
                    for(int i=0;i<40;i++)renderer.TickOverview();
                    if(renderer.overviewProgress!=1.)throw std::runtime_error("overview did not settle open");
                    const auto restingCommits=renderer.overviewFrameCommits;
                    renderer.overviewDragging=true;
                    renderer.overviewInput=Now();
                    for(int i=0;i<60;++i)renderer.TickOverview();
                    renderer.overviewDragging=false;
                    if(renderer.overviewFrameCommits!=restingCommits)
                        throw std::runtime_error("a resting held gesture repeatedly resubmitted the overview layout");
                    std::fputs("OVERVIEW RESTING GESTURE NO REDUNDANT COMMITS PASS\n",logFile);
                    if(renderer.overviewSources.size()>=Renderer::CrowdedOverviewThreshold&&renderer.gridScrollMax[renderer.selected]>0.){
                        auto& scroll=renderer.gridScroll[renderer.selected];
                        const double oldScroll=scroll,oldGoal=renderer.gridScrollGoal;
                        scroll=renderer.gridScrollGoal=0.;
                        renderer.RenderOverview(1.,true,renderer.selected);
                        const auto countCulled=[&]{return std::count_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
                            [&](const auto& card){return card.desktop==renderer.selected&&card.scrollCulled;});};
                        if(!countCulled())throw std::runtime_error("crowded Overview still updates every offscreen row");
                        const auto lowRow=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
                            [&](const auto& card){return card.desktop==renderer.selected&&card.scrollCulled&&
                                card.to.top-renderer.work.top>=renderer.gridScrollMax[renderer.selected];});
                        scroll=renderer.gridScrollGoal=renderer.gridScrollMax[renderer.selected];
                        renderer.RenderOverview(1.,true,renderer.selected);
                        if(lowRow!=renderer.overviewCards.end()&&lowRow->scrollCulled)
                            throw std::runtime_error("scrolling left a newly visible card hidden");
                        scroll=renderer.gridScrollGoal=0.;
                        renderer.RenderOverview(1.,true,renderer.selected);
                        const auto pending=std::count_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
                            [&](const auto& card){return card.desktop==renderer.selected&&card.compactPending&&!card.scrollCulled;});
                        const bool oldDirty=renderer.dirty;
                        const double oldInput=renderer.overviewInput;
                        renderer.dirty=false;
                        renderer.overviewInput=Now()-.20;
                        renderer.overviewDragging=true;
                        if(renderer.WarmVisibleOverviewPreviews())throw std::runtime_error("compact previews were built mid-gesture");
                        renderer.overviewDragging=false;
                        const auto prepared=renderer.WarmVisibleOverviewPreviews();
                        if((pending>0&&!prepared)||prepared>2)
                            throw std::runtime_error("settled Overview did not warm compact previews in a bounded batch");
                        renderer.dirty=oldDirty;
                        renderer.overviewInput=oldInput;
                        scroll=oldScroll;renderer.gridScrollGoal=oldGoal;
                        renderer.RenderOverview(1.,true,renderer.selected);
                        std::fprintf(logFile,"OVERVIEW CROWDED SCROLL CULL AND PREVIEW BUDGET PASS cards=%zu pending=%td warmed=%u\n",
                            renderer.overviewCards.size(),pending,prepared);
                    }
                    renderer.UpdateGlassGlow(POINT{35,45});
                    if(renderer.glowX!=35.||renderer.glowY!=45.)
                        throw std::runtime_error("first glass highlight frame was not centered on the pointer");
                    renderer.TickGlassGlow();
                    renderer.UpdateGlassGlow(POINT{230,45});
                    renderer.TickGlassGlow();
                    if(renderer.glowX<=35.||renderer.glowX>=230.)
                        throw std::runtime_error("glass highlight did not ease behind the pointer");
                    renderer.glowFadeAt=Now()-.16;
                    renderer.UpdateGlassGlow({});
                    const double fadeCenter=renderer.glowX;
                    renderer.UpdateGlassGlow(POINT{120,55});
                    if(renderer.glowFade.x<.9||renderer.glowX!=fadeCenter)
                        throw std::runtime_error("glass highlight jumped on re-entry during its fade");
                    if(!renderer.glowFrameScheduled)
                        throw std::runtime_error("glass highlight did not restart after fading");
                    renderer.UpdateGlassGlow({});
                    std::fputs("OVERVIEW GLASS FOLLOW AND REVERSAL PASS\n",logFile);
                    for(int i=0;i<static_cast<int>(renderer.overviewCards.size());++i){
                        const auto& card=renderer.overviewCards[i];
                        if(card.desktop!=renderer.selected)continue;
                        const LONG middle=(card.to.top+card.to.bottom)/2-renderer.work.top;
                        renderer.gridScroll[renderer.selected]=std::clamp(middle-renderer.GridBottom()/2.,
                            0.,renderer.gridScrollMax[renderer.selected]);
                        POINT center{(card.to.left+card.to.right)/2-renderer.work.left,
                            middle-static_cast<LONG>(std::lround(renderer.gridScroll[renderer.selected]))};
                        if(renderer.AppCardAt(center)!=i)throw std::runtime_error("app preview hit test mismatch");
                    }
                    if(renderer.desktopTiles.size()!=renderer.desktops.ids.size())throw std::runtime_error("desktop preview count mismatch");
                    for(int i=0;i<static_cast<int>(renderer.desktopTiles.size());++i){
                        const auto& tile=renderer.desktopTiles[i];
                        renderer.dockScroll=std::clamp((tile.left+tile.right)/2.-renderer.width/2.,0.,renderer.dockScrollMax);
                        POINT center{(tile.left+tile.right)/2-static_cast<LONG>(std::lround(renderer.dockScroll)),
                            (tile.top+tile.bottom)/2};
                        if(renderer.DesktopTileAt(center)!=i)throw std::runtime_error("desktop preview hit test mismatch");
                    }
                    if(renderer.desktopTiles.size()>1){
                        renderer.dockScroll=renderer.dockScrollGoal=0;
                        const auto& from=renderer.desktopTiles.front();
                        const auto& to=renderer.desktopTiles[1];
                        const LONG gapY=(from.top+from.bottom)/2;
                        const POINT gapLeft{from.right,gapY},gapRight{to.left-1,gapY};
                        if(renderer.DesktopTileAt(gapLeft)>=0||renderer.DesktopTileAt(gapRight)>=0||
                           !renderer.InDesktopTileGap(gapLeft)||!renderer.InDesktopTileGap(gapRight))
                            throw std::runtime_error("desktop gap should keep glow continuity without capturing clicks");
                        const float gapGlow=renderer.OverviewGlowStrength(gapLeft,-1,-1);
                        const POINT tileCenter{(from.left+from.right)/2,gapY};
                        if(gapGlow<=0.f||gapGlow>=renderer.OverviewGlowStrength(tileCenter,0,-1)||
                           renderer.OverviewGlowStrength({renderer.width/2,-80},-1,-1)!=0.f)
                            throw std::runtime_error("glass highlight did not distinguish surface, gap and outside");
                        renderer.UpdateGlassGlow(tileCenter);
                        renderer.glowFadeAt=Now()-.14;
                        renderer.UpdateGlassGlow(gapLeft,gapGlow);
                        if(renderer.glowFade.x<.99||renderer.glowFade.end!=gapGlow)
                            throw std::runtime_error("glass highlight did not fade from its current intensity into the gap");
                        renderer.UpdateGlassGlow();
                        renderer.pressedDesktop=0;
                        renderer.dragScrollOrigin=0;
                        renderer.desktopPress={(from.left+from.right)/2,(from.top+from.bottom)/2};
                        renderer.MoveDesktopDrag({(to.left+to.right)/2,(to.top+to.bottom)/2-12});
                        for(int i=0;i<8;++i)renderer.TickDesktopDrag();
                        if(!renderer.desktopDragging||renderer.dragTarget!=1||renderer.dragVisualX<=0||
                           renderer.dragVisualY>=0||renderer.dragSlotOffsets[1]>=0||renderer.markedDock>=0)
                            throw std::runtime_error("desktop drag spring or magnetic target did not engage");
                        if(renderer.dockScrollMax>0){
                            renderer.MoveDesktopDrag({renderer.dockRight-2,renderer.desktopPress.y});
                            for(int i=0;i<18;++i)renderer.TickDesktopDrag();
                            if(renderer.dockScroll<=0)throw std::runtime_error("edge drag did not scroll the dock");
                        }
                        KillTimer(renderer.window,4);
                        renderer.RestoreDesktopDragSlots(0);
                        renderer.SlideDockTile(0,from.left+renderer.desktopDragOffset,renderer.desktopDragY);
                        renderer.pressedDesktop=-1;renderer.desktopDragging=false;
                        // Start the next press on a tile still moving toward
                        // its final slot. Its visible rectangle owns the hit.
                        renderer.dockScroll=renderer.dockScrollGoal=0;
                        const auto tile=renderer.desktopTiles[1];
                        renderer.SlideDockTile(1,static_cast<float>(tile.left+12));
                        const POINT secondPress{tile.right+3,(tile.top+tile.bottom)/2};
                        if(renderer.DesktopTileAt(secondPress)!=1)
                            throw std::runtime_error("moving desktop preview could not be grabbed");
                        renderer.pressedDesktop=1;
                        renderer.desktopPress=secondPress;
                        renderer.desktopPressOffset=renderer.DockTileOffset(1,Now());
                        renderer.dragScrollOrigin=0.;
                        renderer.MoveDesktopDrag({secondPress.x-18,secondPress.y-10});
                        if(!renderer.desktopDragging||renderer.pressedDesktop!=1)
                            throw std::runtime_error("second desktop press could not become a drag");
                        renderer.CancelDesktopDrag();
                        std::fputs("OVERVIEW IMMEDIATE SECOND DESKTOP DRAG PASS\n",logFile);
                        std::fputs("OVERVIEW DRAG GAP AND EDGE SCROLL PASS\n",logFile);
                    }
                    const int current=renderer.selected;
                    const int adjacent=renderer.desktopTiles.size()==1?current:current==0?1:current-1;
                    auto* strip=renderer.overviewStrip.Get();
                    renderer.Animate(-adjacent*renderer.width,.38,.016,true,true);
                    renderer.Animate(-current*renderer.width,.38,.016,true,true);
                    const auto end=renderer.overviewTimeline->At(renderer.overviewSlideEnd+.01);
                    if(renderer.overviewStrip.Get()!=strip||std::abs(end.x+current*renderer.width)>.01||
                        std::abs(end.v)>.01)throw std::runtime_error("overview retarget did not settle");
                    std::fputs("OVERVIEW DOCK AND RETARGET PASS\n",logFile);
                    const auto currentCards=std::count_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
                        [&](const auto& card){return card.desktop==renderer.selected;});
                    if(currentCards>=2){
                        const auto topCard=std::find_if(renderer.overviewCards.rbegin(),renderer.overviewCards.rend(),
                            [&](const auto& card){return card.desktop==renderer.selected;});
                        const HWND removed=topCard->source;
                        const auto originalSources=renderer.overviewSources;
                        std::erase_if(renderer.overviewSources,[&](const Source& item){return item.window==removed;});
                        renderer.ReflowOverview();
                        if(renderer.appReflowUntil<=Now())throw std::runtime_error("remaining cards did not receive a reflow curve");
                        renderer.overviewSources=originalSources;
                        renderer.BuildOverview();
                        renderer.appReflowUntil=0.;
                        std::fputs("OVERVIEW SURVIVOR REFLOW PASS\n",logFile);
                    }
                    const auto chosen=std::find_if(renderer.overviewCards.begin(),renderer.overviewCards.end(),
                        [&](const auto& card){return card.desktop==renderer.selected;});
                    if(chosen!=renderer.overviewCards.end()){
                        renderer.pressedApp=static_cast<int>(chosen-renderer.overviewCards.begin());
                        renderer.appPress={100,100};
                        renderer.TrackAppDrag({175,140});
                        for(int i=0;i<8;++i)renderer.TickAppDrag();
                        if(!renderer.appDragging||renderer.appDragFactor<=1.03)throw std::runtime_error("app drag lift did not animate");
                        if(renderer.desktopTiles.size()>1){
                            // The earlier reorder checks deliberately left tiles animating. Settle them
                            // before probing fixed positions for the independent app drag check.
                            for(size_t i=0;i<renderer.desktopTiles.size();++i){
                                renderer.dockTileMotion[i]={};
                                Check(renderer.dockTiles[i]->SetOffsetX(static_cast<float>(renderer.desktopTiles[i].left)),
                                    "settle test dock tile x");
                                Check(renderer.dockTiles[i]->SetOffsetY(0.f),"settle test dock tile y");
                            }
                            const auto visible=std::find_if(renderer.desktopTiles.begin(),renderer.desktopTiles.end()-1,[&](const RECT& tile){
                                const auto x=tile.right-renderer.dockScroll;
                                return x>renderer.dockLeft+80&&x<renderer.dockRight-80;
                            });
                            if(visible==renderer.desktopTiles.end()-1)
                                throw std::runtime_error("could not find a visible desktop gap");
                            const auto& first=*visible;
                            const auto& second=*(visible+1);
                            const LONG gap=static_cast<LONG>((first.right+second.left)/2-renderer.dockScroll);
                            renderer.TrackAppDrag({gap-(second.left-first.right),first.top+12});
                            renderer.TickAppDrag();
                            const int marked=renderer.markedDock;
                            renderer.TrackAppDrag({gap,first.top+12});
                            for(int i=0;i<12;++i)renderer.TickAppDrag();
                            if(renderer.appDragFactor>=.68||renderer.appDropDesktop>=0||marked<0||renderer.markedDock!=marked)
                                throw std::runtime_error("app card or marker lost continuity between desktop tiles");
                            std::fputs("OVERVIEW COMPACT DRAG GAP PASS\n",logFile);
                            renderer.appDropDesktop=renderer.selected==0?1:0;
                            renderer.appDropStarted=Now()-.11;
                            renderer.TickAppDrag();
                            if(!renderer.appDragging||renderer.appDropStarted==0.)throw std::runtime_error("app drop animation ended early");
                            std::fputs("OVERVIEW DROP ANIMATION FRAME PASS\n",logFile);
                        }
                        renderer.ReturnAppDrag();
                        renderer.appReturnStarted=Now()-.08;
                        renderer.TickAppDrag();
                        const auto dragged=renderer.appDragBounds;
                        const POINT regrab{static_cast<LONG>(dragged.x+8),static_cast<LONG>(dragged.y+8)};
                        if(renderer.AppCardAt(regrab)!=renderer.pressedApp)
                            throw std::runtime_error("gliding app was not hit-testable");
                        renderer.GrabReturningApp(regrab);
                        if(renderer.appReturnStarted!=0.||!renderer.appDragging)
                            throw std::runtime_error("gliding app did not return to drag");
                        renderer.ReturnAppDrag();
                        renderer.appReturnStarted=Now()-.30;
                        renderer.TickAppDrag();
                        if(renderer.appDragging||renderer.pressedApp>=0)
                            throw std::runtime_error("gliding app did not settle");
                        std::fputs("OVERVIEW GLIDE AND REGRAB PASS\n",logFile);
                        renderer.CancelAppDrag();
                        if(renderer.appDragging||renderer.pressedApp>=0)throw std::runtime_error("app drag did not cancel");
                        std::fputs("OVERVIEW APP DRAG LIFT AND CANCEL PASS\n",logFile);
                        auto* scene=renderer.overviewScene.Get();
                        renderer.openingWindow=chosen->source;
                        renderer.RequestOverviewClose();
                        for(int i=0;i<3;++i)renderer.TickOverview();
                        renderer.BeginOverview(-300,true);
                        renderer.MoveOverview(-3600);
                        renderer.EndOverview(false);
                        if(renderer.openingWindow||renderer.interruptedOpeningWindow||
                           renderer.overviewScene.Get()!=scene||renderer.overviewGoal!=1.)
                            throw std::runtime_error("app opening did not reverse on the same scene");
                        for(int i=0;i<40;++i)renderer.TickOverview();
                        std::fputs("OVERVIEW APP OPEN REVERSAL PASS\n",logFile);
                    }
                    if(desktopCheck&&adjacent!=current){
                        const auto original=renderer.desktops.ids;
                        auto waitForDesktop=[&](int index){
                            const double deadline=Now()+1.2;
                            do{
                                if(renderer.desktops.Current()==index)return true;
                                Sleep(10);
                            }while(Now()<deadline);
                            return false;
                        };
                        auto restore=[&]{
                            renderer.desktops.Refresh();
                            auto& adapter=renderer.desktops;
                            for(int i=0;i<static_cast<int>(original.size());++i){
                                const auto found=std::find_if(adapter.ids.begin(),adapter.ids.end(),
                                    [&](const GUID& id){return IsEqualGUID(id,original[i]);});
                                if(found==adapter.ids.end())throw std::runtime_error("original desktop missing");
                                const int index=static_cast<int>(found-adapter.ids.begin());
                                if(index!=i){
                                    Check(adapter.manager->MoveDesktop(adapter.desktops[index].Get(),i),"restore original desktop order");
                                    adapter.Refresh();
                                }
                            }
                            if(adapter.Current()!=current){
                                Check(adapter.Select(current),"restore original active desktop");
                                if(!waitForDesktop(current)){
                                    Check(adapter.Select(current),"retry active desktop after shell reorder");
                                    if(!waitForDesktop(current))throw std::runtime_error("active desktop did not restore");
                                }
                            }
                        };
                        try{
                            int picked=-1;
                            for(int i=0;i<static_cast<int>(renderer.overviewCards.size());++i)
                                if(renderer.overviewCards[i].desktop!=current){picked=i;break;}
                            if(picked>=0){
                                const int destination=renderer.overviewCards[picked].desktop;
                                renderer.BrowseOverview(destination-current);
                                if(!waitForDesktop(destination))throw std::runtime_error("test desktop did not switch");
                                renderer.overviewSlideEnd=0;
                                renderer.OpenCard(picked);
                                if(renderer.pendingOpenWindow||!renderer.openingWindow||renderer.overviewSlideEnd>Now())
                                    throw std::runtime_error("click after browsing replayed the desktop slide");
                                renderer.openingWindow=nullptr;
                                renderer.overviewGoal=1.; // Keep the fixture open for the remaining desktop checks.
                                renderer.RestoreCompactPages();
                                renderer.pendingOpenWindow=nullptr;
                                renderer.overviewExitAfterSlide=false;
                                renderer.BrowseOverview(current-destination);
                                if(!waitForDesktop(current))throw std::runtime_error("test desktop did not return");
                                renderer.overviewTimeline=std::make_unique<CompositorTimeline>(Now(),-current*renderer.width);
                                Check(renderer.overviewStrip->SetOffsetX(static_cast<float>(-current*renderer.width)),"settle test overview on original desktop");
                                std::fputs("OVERVIEW APP CLICK AFTER BROWSING PASS\n",logFile);
                            }
                            const int distant=current>=2?current-2:current+2;
                            if(distant<static_cast<int>(original.size())){
                                renderer.BrowseOverview(distant-current,true,true);
                                if(renderer.compactPage!=distant||std::abs(renderer.compactSlot-current)!=1)
                                    throw std::runtime_error("app transition did not compress to one visual step");
                                if(!waitForDesktop(distant)){
                                    // Rapid synchronous test switches can be superseded by an earlier Explorer transition.
                                    Check(renderer.desktops.Select(distant),"retry the compact-slide desktop fixture");
                                    if(!waitForDesktop(distant))
                                        throw std::runtime_error("the compact-slide fixture did not reach its desktop");
                                }
                                renderer.RestoreCompactPages();
                                renderer.overviewExitAfterSlide=false;
                                renderer.BrowseOverview(current-distant);
                                if(!waitForDesktop(current))throw std::runtime_error("test desktop did not return after compact slide");
                                std::fputs("OVERVIEW ONE-SCREEN APP TRANSITION PASS\n",logFile);
                            }
                            renderer.BrowseOverview(adjacent-current,true);
                            if(!waitForDesktop(adjacent))throw std::runtime_error("overview switch was not applied");
                            renderer.overviewSlideEnd=Now()+.11;
                            renderer.TickOverview();
                            if(!renderer.overviewVisible||renderer.overviewGoal!=0.||renderer.overviewProgress>=1.||
                               renderer.overviewSlideEnd<=Now())
                                throw std::runtime_error("clicked desktop did not start closing during its slide");
                            renderer.overviewGoal=renderer.overviewProgress=1.;
                            renderer.verticalVelocity=0.;
                            std::fputs("OVERVIEW DESKTOP EXIT OVERLAP PASS\n",logFile);
                            renderer.ReorderOverview(adjacent,current);
                            if(!IsEqualGUID(renderer.desktops.ids[current],original[adjacent]))
                                throw std::runtime_error("overview reorder was not applied");
                            const int renameIndex=adjacent;
                            HSTRING originalLabel{};
                            auto desktopToRename=renderer.desktops.desktops[renameIndex];
                            Check(desktopToRename->GetName(&originalLabel),"read original desktop name");
                            try{
                                const auto originalName=renderer.DesktopName(renameIndex);
                                const int activeBeforeRename=renderer.desktops.Current();
                                const auto target=renderer.desktopTiles[renameIndex];
                                renderer.dockScroll=renderer.dockScrollGoal=std::clamp(
                                    double(target.left-renderer.dockLeft-8),0.,renderer.dockScrollMax);
                                renderer.PositionDockForScroll();
                                const auto scene=renderer.overviewScene;
                                const auto registrations=renderer.overviewThumbnails.size();
                                const double scroll=renderer.dockScroll;
                                renderer.dockSlideUntil=0.;
                                const auto label=renderer.desktopTiles[renameIndex];
                                const auto x=(label.left+label.right)/2-std::lround(renderer.dockScroll);
                                const auto beginRenameFromLabel=[&]{
                                    SendMessageW(renderer.window,WM_LBUTTONDBLCLK,MK_LBUTTON,MAKELPARAM(x,label.top-12));
                                    if(!renderer.renameEdit)throw std::runtime_error("desktop name double-click did not open the editor");
                                };
                                const auto dispatchRename=[&]{
                                    MSG message{};
                                    while(PeekMessageW(&message,renderer.window,WM_APP+119,WM_APP+119,PM_REMOVE))
                                        DispatchMessageW(&message);
                                };
                                beginRenameFromLabel();
                                RECT initialEditor{},settledEditor{};
                                GetWindowRect(renderer.renameHost,&initialEditor);
                                renderer.renameOpenedAt=Now()-.25;
                                renderer.TickRenameEditor();
                                GetWindowRect(renderer.renameHost,&settledEditor);
                                if(initialEditor.right-initialEditor.left>=settledEditor.right-settledEditor.left||
                                   initialEditor.bottom-initialEditor.top>=settledEditor.bottom-settledEditor.top||
                                   !EqualRect(&settledEditor,&renderer.renameBounds))
                                    throw std::runtime_error("rename editor did not grow from its label to the steady bounds");
                                SetWindowTextW(renderer.renameEdit,L"Cancel name check");
                                SendMessageW(renderer.renameEdit,WM_KEYDOWN,VK_ESCAPE,0);
                                dispatchRename();
                                if(renderer.renameHost||renderer.DesktopName(renameIndex)!=originalName||
                                   !renderer.dockCaptions[renameIndex].closingPill)
                                    throw std::runtime_error("cancelled desktop rename persisted text or missed its exit animation");
                                beginRenameFromLabel();
                                SetWindowTextW(renderer.renameEdit,L"Desktop Motion rename check");
                                SendMessageW(renderer.renameEdit,WM_KEYDOWN,VK_RETURN,0);
                                dispatchRename();
                                if(renderer.renameHost||renderer.DesktopName(renameIndex)!=L"Desktop Motion rename check"||
                                   renderer.overviewScene.Get()!=scene.Get()||
                                   renderer.overviewThumbnails.size()!=registrations||renderer.dockScroll!=scroll)
                                    throw std::runtime_error("desktop rename did not animate in place");
                                beginRenameFromLabel();
                                SetWindowTextW(renderer.renameEdit,L"Desktop Motion click-away check");
                                POINT stripPoint{renderer.dockLeft+1,label.top};
                                ClientToScreen(renderer.window,&stripPoint);
                                SendMessageW(renderer.window,WM_MOUSEWHEEL,MAKEWPARAM(0,WHEEL_DELTA),
                                    MAKELPARAM(stripPoint.x,stripPoint.y));
                                renderer.StopScroll(5);
                                dispatchRename();
                                if(renderer.renameHost||renderer.DesktopName(renameIndex)!=L"Desktop Motion click-away check"||
                                   renderer.desktops.Current()!=activeBeforeRename)
                                    throw std::runtime_error("clicking elsewhere in Overview did not save the desktop name");
                                for(int i=0;i<10;++i){
                                    beginRenameFromLabel();
                                    if(!renderer.dockCaptions[renameIndex].closingPill||
                                       renderer.dockCaptions[renameIndex].labelAttached)
                                        throw std::runtime_error("reopened rename is missing its pill or exposing the prior label");
                                    SendMessageW(renderer.renameEdit,WM_KEYDOWN,VK_F2,0);
                                    dispatchRename();
                                    if(renderer.renameHost||renderer.dockCaptions[renameIndex].closingAt==0.||
                                       !renderer.dockCaptions[renameIndex].labelAttached)
                                        throw std::runtime_error("rapid desktop rename toggle did not settle");
                                }
                                std::fputs("OVERVIEW TEN RAPID RENAME REVERSALS PASS\n",logFile);
                            }catch(...){
                                renderer.FinishRename(false);
                                renderer.desktops.manager->SetDesktopName(desktopToRename.Get(),originalLabel);
                                WindowsDeleteString(originalLabel);
                                throw;
                            }
                            const HRESULT restored=renderer.desktops.manager->SetDesktopName(desktopToRename.Get(),originalLabel);
                            WindowsDeleteString(originalLabel);
                            Check(restored,"restore desktop name");
                            std::fputs("OVERVIEW RENAME INACTIVE DESKTOP VIA EDITOR PASS; active desktop and original name preserved\n",logFile);
                        }catch(...){restore();throw;}
                        restore();
                        std::fputs("OVERVIEW DESKTOP SWITCH AND REORDER PASS; original desktop and order restored\n",logFile);
                        if(original.size()<24){
                            renderer.AddOverviewDesktop();
                            auto& adapter=renderer.desktops;
                            auto added=std::find_if(adapter.ids.begin(),adapter.ids.end(),[&](const GUID& id){
                                return std::none_of(original.begin(),original.end(),[&](const GUID& old){return IsEqualGUID(id,old);});
                            });
                            if(added==adapter.ids.end())throw std::runtime_error("new desktop was not created");
                            const auto addedIndex=static_cast<size_t>(added-adapter.ids.begin());
                            if(renderer.pendingNewTile>=0){
                                renderer.dockScroll=renderer.dockScrollGoal;
                                renderer.TickDockScroll();
                            }
                            const bool entranceStarted=renderer.pendingNewTile<0&&renderer.dockSlideUntil>Now();
                            renderer.RemoveOverviewDesktop(static_cast<int>(addedIndex));
                            const bool exitStarted=renderer.retiringDockTile.Get()!=nullptr;
                            if(!entranceStarted||!exitStarted)
                                throw std::runtime_error("desktop tile entrance or exit did not start");
                            std::fputs("OVERVIEW TILE ENTRANCE AND EXIT PASS\n",logFile);
                            restore();
                            if(adapter.ids.size()!=original.size())throw std::runtime_error("temporary desktop cleanup incomplete");
                            std::fputs("OVERVIEW NEW DESKTOP PASS; temporary desktop removed\n",logFile);
                        }
                    }
                    renderer.RequestOverviewClose();
                    if(!renderer.OverviewIsClosing())throw std::runtime_error("overview close state was not set");
                    for(int i=0;i<40&&renderer.overviewVisible;i++)renderer.TickOverview();
                    if(renderer.overviewVisible)throw std::runtime_error("overview exit did not complete");
                    if(desktopCheck)CheckWindowActions(renderer);
                    renderer.Ready(true);
                    if(renderer.HasRevealWindows(false)){
                        renderer.BeginOverview(300,true);
                        renderer.MoveOverview(1900);
                        renderer.TickOverview();
                        if(renderer.desktopReveal!=Renderer::DesktopReveal::Minimize||
                           renderer.overviewProgress<=0||renderer.revealCommitted)
                            throw std::runtime_error("desktop reveal did not track while held");
                        renderer.MoveOverview(-3200);
                        renderer.EndOverview(false);
                        for(int i=0;i<40&&renderer.overviewVisible;i++)renderer.TickOverview();
                        if(renderer.overviewVisible||!renderer.HasRevealWindows(false))
                            throw std::runtime_error("reversed reveal did not preserve window state");
                        std::fputs("DESKTOP REVEAL REVERSAL PASS; window states unchanged\n",logFile);
                    }
                    renderer.active=true;
                    const double overlapStart=Now();
                    const double overlapTarget=-renderer.selected*renderer.width;
                    renderer.timeline=std::make_unique<CompositorTimeline>(overlapStart,overlapTarget+renderer.width*.42);
                    if(!renderer.timeline->Retarget(overlapStart,overlapStart+.005,overlapTarget,.24))
                        throw std::runtime_error("could not set up a moving overlap fixture");
                    renderer.animationEnd=overlapStart+.245;
                    // An isolated scene rebuild clears readiness in this test.
                    renderer.ready=true;
                    renderer.animationFirst=true;
                    renderer.deferredNative=renderer.selected;
                    // The horizontal overlay can carry Overview without a cached landing image.
                    renderer.RemoveLandingCover();
                    renderer.BeginOverview(-300,true,true);
                    renderer.MoveOverview(-1900);
                    renderer.EndOverview(false);
                    renderer.TickOverview();
                    if(renderer.deferredOverview.waiting||renderer.active||!renderer.overviewVisible||
                       renderer.overviewProgress<=0.||renderer.overviewSlideEnd<=Now())
                        throw std::runtime_error("swipe-up did not advance during the desktop trajectory");
                    for(double offset:{.03,.10,.20,.25}){
                        const auto original=renderer.timeline->At(overlapStart+offset);
                        const auto inherited=renderer.overviewTimeline->At(overlapStart+offset);
                        if(original.x!=inherited.x||original.v!=inherited.v)
                            throw std::runtime_error("Overview changed the incoming desktop trajectory");
                    }
                    if(!renderer.overviewOverPendingDesktop||renderer.deferredNative!=renderer.selected)
                        throw std::runtime_error("covered desktop switch did not retain native intent during Overview");
                    renderer.deferredNative=-1;
                    renderer.overviewOverPendingDesktop=false;
                    renderer.animationFirst=false;
                    renderer.RemoveLandingCover();
                    std::fputs("OVERVIEW COVERED DESKTOP OVERLAP PASS\n",logFile);
                    const auto beforeReturn=renderer.overviewTimeline->At(overlapStart+.15);
                    renderer.CloseOverview(true);
                    const auto afterReturn=renderer.timeline->At(overlapStart+.15);
                    if(!renderer.active||renderer.overviewVisible||beforeReturn.x!=afterReturn.x||beforeReturn.v!=afterReturn.v)
                        throw std::runtime_error("return from Overview changed the moving desktop");
                    if(renderer.HasRevealWindows(false)){
                        renderer.animationEnd=Now()+.35;
                        renderer.BeginOverview(300,true);
                        renderer.MoveOverview(1900);
                        renderer.TickOverview();
                        if(renderer.desktopReveal!=Renderer::DesktopReveal::Minimize||
                           renderer.deferredOverview.waiting||renderer.overviewProgress<=0.||
                           renderer.overviewSlideEnd!=renderer.animationEnd||renderer.revealCommitted)
                            throw std::runtime_error("swipe-down did not advance during the desktop trajectory");
                        renderer.EndOverview(true);
                        for(int i=0;i<40&&renderer.overviewVisible;i++)renderer.TickOverview();
                        if(renderer.overviewVisible||renderer.revealCommitted)
                            throw std::runtime_error("cancelled overlap submitted a minimize");
                        std::fputs("SWIPE DOWN OVERLAP AND CANCEL PASS\n",logFile);
                    }
                    renderer.active=false;
                    std::fputs("OVERVIEW OVERLAPPING INPUT PASS\n",logFile);
                    renderer.Animate(-renderer.selected*renderer.width,.31,0.,true);
                    std::fputs("ZERO-LEAD TASKBAR TRAJECTORY REGRESSION PASS\n",logFile);
                    if(Renderer::ExternalDesktopChanged(3,3)||Renderer::ExternalDesktopChanged(-1,3)||
                       !Renderer::ExternalDesktopChanged(5,3))
                        throw std::runtime_error("external interruption did not require a confirmed desktop change");
                    if(Renderer::ExternalRenderedSlot(3,5,4)!=3||Renderer::ExternalRenderedSlot(5,5,4)!=4||
                       Renderer::ExternalRenderedSlot(4,5,4)!=5||Renderer::ExternalRenderedSlot(3,-1,-1)!=3)
                        throw std::runtime_error("external reversal could not reuse its displayed desktop slot");
                    std::fputs("EXTERNAL ACTIVATION DESKTOP INTERRUPTION PASS\n",logFile);
                    const auto outgoingCount=renderer.overviewThumbnails.size();
                    const auto retiringCount=renderer.retiringOverviewThumbnails.size();
                    renderer.BuildOverview(true);
                    if(!outgoingCount||renderer.retiringOverviewThumbnails.size()!=outgoingCount+retiringCount)
                        throw std::runtime_error("deferred build released outgoing thumbnails before commit");
                    Check(renderer.device->Commit(),"submit deferred overview replacement");
                    renderer.Tick();
                    if(!renderer.retiringOverviewThumbnails.empty())
                        throw std::runtime_error("outgoing thumbnails remained after replacement committed");
                    std::fputs("OVERVIEW DEFERRED THUMBNAIL RETIREMENT PASS\n",logFile);
                    if(Renderer::OverviewPreviewOpacity(0.,true,true,false)!=0.||
                       Renderer::OverviewPreviewOpacity(.1,true,true,false)>=.2||
                       Renderer::OverviewPreviewOpacity(.6,true,true,false)!=1.||
                       Renderer::OverviewPreviewOpacity(0.,true,true,true)!=1.)
                        throw std::runtime_error("minimized preview remained exposed during restore");
                    std::fputs("OVERVIEW MINIMIZED PREVIEW FADE PASS\n",logFile);
                    Check(renderer.device->WaitForCommitCompletion(),"verify overview frames");
                    std::fputs("OVERVIEW CHECK PASS\n",logFile);
                }else{
                    renderer.standaloneOverview=true;
                    renderer.overviewVisible=true;
                    renderer.overviewGoal=1.;
                    ShowWindow(renderer.window,SW_SHOW);
                    SetTimer(renderer.window,2,16,nullptr);
                }
            }
            if(!preflight&&!overviewCheck){
                if(!overviewOnly)std::fprintf(logFile,"RUNNING bridge-ready=%d. Ctrl+Alt+Shift+F12 stops helper.\n",
                    renderer.desktopBridgeConnected&&renderer.overviewBridgeConnected);
                std::fflush(logFile);
                MSG message;
                while(GetMessageW(&message,nullptr,0,0)>0){
                    TranslateMessage(&message);DispatchMessageW(&message);
                }
            }
            Renderer::instance=nullptr;result=0;
        }catch(const std::exception& e){std::fprintf(logFile,"STOP: %s\n",e.what());Renderer::instance=nullptr;}
        CoUninitialize();
    }
    std::fputs("EXIT cleanup-complete=1\n",logFile);std::fclose(logFile);logFile=nullptr;return result;
}
}
#ifdef GUI_ENTRY
int WINAPI wWinMain(HINSTANCE,HINSTANCE,LPWSTR command,int){return Run(command);}
#else
int wmain(int argc,wchar_t** argv){std::wstring args;for(int i=1;i<argc;i++){args+=argv[i];args+=L" ";}return Run(args.c_str());}
#endif
