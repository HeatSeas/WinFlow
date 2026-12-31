#include <windows.h>
#include <atomic>
#include <thread>
extern "C" {
#include <hidsdi.h>
}
#include <vector>
#include <map>
#include <cstdio>
#include <cmath>
#include <algorithm>
using namespace std;
struct Device{
 vector<BYTE> bytes;
 PHIDP_PREPARSED_DATA pp(){return (PHIDP_PREPARSED_DATA)bytes.data();}
 map<int,pair<int,int>> links;
 bool init(HANDLE dev){
  UINT size=0;GetRawInputDeviceInfo(dev,RIDI_PREPARSEDDATA,nullptr,&size);
  if(!size)return false;
  bytes.resize(size);if(GetRawInputDeviceInfo(dev,RIDI_PREPARSEDDATA,bytes.data(),&size)==UINT(-1))return false;
  HIDP_CAPS caps{};if(HidP_GetCaps(pp(),&caps)!=HIDP_STATUS_SUCCESS||caps.UsagePage!=13||caps.Usage!=5)return false;
  USHORT n=caps.NumberInputValueCaps;vector<HIDP_VALUE_CAPS> v(n);
  if(HidP_GetValueCaps(HidP_Input,v.data(),&n,pp())!=HIDP_STATUS_SUCCESS)return false;
  for(auto &c:v){
   int u=c.IsRange?c.Range.UsageMin:c.NotRange.Usage;

   if(c.UsagePage==1&&u==48)links[c.LinkCollection].first=c.LogicalMax;
   if(c.UsagePage==1&&(u==49||(c.IsRange&&u==48&&c.Range.UsageMax>=49)))links[c.LinkCollection].second=c.LogicalMax;
  }
  return !links.empty();
 }
};
int devices(){
 UINT n=0;GetRawInputDeviceList(nullptr,&n,sizeof(RAWINPUTDEVICELIST));vector<RAWINPUTDEVICELIST> list(n);
 if(GetRawInputDeviceList(list.data(),&n,sizeof(RAWINPUTDEVICELIST))==UINT(-1))return 2;
 for(auto &d:list)if(d.dwType==RIM_TYPEHID&&Device().init(d.hDevice))return 1; return 0;
}

using Points=map<int,pair<double,double>>;
struct Gesture{
 Points prev;int axis=0;double x=0,y=0;int last=0;
 HWND target=nullptr;bool held=false,blocked=false;
 int moves=0,total=0,end=0;
 void post(int code,int value,int extra=0){
  if(target)PostMessage(target,WM_APP+code,(WPARAM)(LONG_PTR)value,extra);
  if(code==102||code==112){moves++;total+=value;}
  if(code==103||code==113||code==104)end=code;
 }
 void finish(bool cancel){
  if(axis==1)post(cancel?104:103,0,GetTickCount());
  if(axis==2)post(113,cancel);
  axis=last=0;x=y=0;prev.clear();
 }
 void frame(const Points& p,int fingers){
  if(fingers!=3&&fingers!=4){finish(true);return;}
  // Count every contact, including the finger holding down the click.
  // Never reinterpret a surplus gesture as a swipe while fingers lift.
  if(p.size()<=1){blocked=false;finish(false);return;}
  if(blocked)return;
  if(p.size()>size_t(fingers)){finish(true);blocked=true;return;}
  if(p.size()<size_t(fingers)){
   bool active=axis!=0;
   finish(false);blocked=active;return;
  }
  if(held){
   for(auto &[id,pt]:p)if(!prev.count(id)){
    bool active=axis!=0;finish(true);blocked=active;prev=p;return;
   }
   double dx[4]{},dy[4]{};int i=0;
   for(auto &[id,pt]:p){
    dx[i]=pt.first-prev[id].first;dy[i]=pt.second-prev[id].second;++i;
   }
   prev=p;
   // Ignore the least mobile contact. All remaining fingers must travel
   // together, mostly horizontally, with comparable displacement.
   int anchor=0;
   for(i=1;i<fingers;i++)if(abs(dx[i])<abs(dx[anchor]))anchor=i;
   double sum=0,peak=0;
   for(i=0;i<fingers;i++)peak=max(peak,abs(dx[i]));
   for(i=0;i<fingers;i++)if(i!=anchor){
    if(abs(dx[i])<max(1.,peak*.35)||abs(dx[i])<abs(dy[i])||sum*dx[i]<0)return;
    sum+=dx[i];
   }
   x+=sum/(fingers-1);
   if(!axis){if(abs(x)<185)return;axis=1;post(101,10000,GetSystemMetrics(SM_CXSCREEN));}
   int pos=lround(x);
   if(pos!=last)post(102,pos-last,GetTickCount());
   last=pos;return;
  }
  double dx=0,dy=0;
  for(auto &[id,pt]:p){
   if(!prev.count(id)){finish(true);prev=p;return;}
   dx+=pt.first-prev[id].first;dy+=pt.second-prev[id].second;
  }
  prev=p;x+=dx/fingers;y+=dy/fingers;
  if(!axis){
   if(max(abs(x),abs(y))<135)return;
   axis=abs(x)>=abs(y)?1:2;
   if(axis==1)post(101,10000,GetSystemMetrics(SM_CXSCREEN));
   else {last=lround(y);post(111,last);}
  }
  int pos=lround(axis==1?x:y);
  if(pos!=last)post(axis==1?102:112,pos-last,GetTickCount());
  last=pos;
 }
} g;
struct Reader:Device{
 Points pending;int remain=0;
 bool value(char* r,int len,int page,int link,int usage,ULONG& out){
  return HidP_GetUsageValue(HidP_Input,page,link,usage,&out,pp(),r,len)==HIDP_STATUS_SUCCESS;
 }
 void report(char* r,int len,int fingers){
  ULONG count=0;if(!value(r,len,13,0,0x54,count))return;
  if(count>0){pending.clear();remain=count;}
  if(!remain){g.frame({},fingers);return;}
  for(auto &[link,scale]:links){
   ULONG id=0,x=0,y=0;
   if(!scale.first||!scale.second||!value(r,len,13,link,0x51,id)||!value(r,len,1,link,48,x)||!value(r,len,1,link,49,y))continue;
   USAGE flags[32]{};ULONG n=32;
   if(HidP_GetUsages(HidP_Input,13,link,flags,&n,pp(),r,len)!=HIDP_STATUS_SUCCESS){g.finish(true);remain=0;return;}
   if(find(flags,flags+n,0x42)!=flags+n)pending[id]={10000.*x/scale.first,6800.*y/scale.second};
   if(--remain==0){g.frame(pending,fingers);break;}
  }
 }
} pad;
HANDLE device=nullptr;
#define API extern "C" __declspec(dllexport) int
API setup(HWND window){
 if(!devices())return 0;
 RAWINPUTDEVICE d{13,5,RIDEV_INPUTSINK,window};
 return RegisterRawInputDevices(&d,1,sizeof(d))?1:0;
}
API reset(){
 g.finish(true);g=Gesture{};device=nullptr;pad=Reader{};return 1;
}
API input(HANDLE raw,HWND renderer,int fingers){
 UINT size=0;GetRawInputData((HRAWINPUT)raw,RID_INPUT,nullptr,&size,sizeof(RAWINPUTHEADER));
 if(size<sizeof(RAWINPUTHEADER)||size>1048576)return 0;
 vector<BYTE> buf(size);
 if(GetRawInputData((HRAWINPUT)raw,RID_INPUT,buf.data(),&size,sizeof(RAWINPUTHEADER))!=size)return 0;
 auto data=(RAWINPUT*)buf.data();if(data->header.dwType!=RIM_TYPEHID)return 0;
 if(device!=data->header.hDevice){
  reset();if(!pad.init(data->header.hDevice))return 0;device=data->header.hDevice;
 }
 g.target=renderer;
 bool holding=renderer&&(GetPropW(renderer,L"Flow.CardHeld")!=nullptr||(GetAsyncKeyState(VK_LBUTTON)&0x8000));
 if(holding!=g.held){
  bool active=g.axis!=0;g.finish(true);g.blocked|=active;g.held=holding;
 }
 auto &h=data->data.hid;
 if((size_t)h.dwSizeHid*h.dwCount>size-(h.bRawData-buf.data())||!h.dwSizeHid)return 0;
 for(unsigned i=0;i<h.dwCount;i++)pad.report((char*)h.bRawData+i*h.dwSizeHid,h.dwSizeHid,fingers);
 return g.axis?10+g.axis:(int)g.prev.size();
}
API test(){
 for(int fingers:{3,4})for(int count=1;count<=7;count++)for(int dir:{-1,1}){
  Gesture t;t.held=true;Points p;
  for(int i=0;i<count;i++)p[i]={1500.+i*800,1000.};
  t.frame(p,fingers);
  auto move=[&](int movers){
   for(int step=0;step<8;step++){
    for(int j=0;j<movers;j++)p[j].first+=dir*100;
    t.frame(p,fingers);
   }
  };
  move(1);
  if(t.axis||t.moves)return 0;
  move(count==2?2:count-1);
  if(count==fingers){
   if(t.axis!=1||t.total!=dir*800)return 0;
   p.erase(count-1);t.frame(p,fingers);if(t.end!=103)return 0;
  }else if(t.axis||t.moves)return 0;
  if(count>fingers){
   while(int(p.size())>fingers)p.erase(int(p.size())-1);
   move(fingers-1);if(t.axis||t.moves)return 0;
  }
  t.frame({},fingers);
  if(t.blocked)return 0;
 }
 for(int fingers:{3,4}){
  Gesture t;t.held=true;Points p;
  for(int i=0;i<fingers;i++)p[i]={1000.+i*500,2000.};
  t.frame(p,fingers);
  for(auto &[id,pt]:p)pt.first+=250;
  t.frame(p,fingers);
  if(t.axis!=1)return 0;
  p[fingers]={6000,1000};t.frame(p,fingers);
  if(t.axis||t.end!=104||!t.blocked)return 0;
 }
 for(int n:{3,4})for(int a:{1,2}){
  Gesture t;Points p;for(int i=0;i<n;i++)p[i]={1000.+i*500,2000.};
  t.frame(p,n);for(int step:{200,300,-100,-600}){
   for(auto &[id,pt]:p)(a==1?pt.first:pt.second)+=step;
   t.frame(p,n);
  }
  if(t.axis!=a||t.moves!=(a==1?4:3)||t.total!=(a==1?-200:-400))return 0;
  p.erase(0);t.frame(p,n);if(t.end!=(a==1?103:113))return 0;
 }
 return 1;
}
API verifyReports(){
 UINT n=0;GetRawInputDeviceList(nullptr,&n,sizeof(RAWINPUTDEVICELIST));vector<RAWINPUTDEVICELIST> list(n);
 if(GetRawInputDeviceList(list.data(),&n,sizeof(RAWINPUTDEVICELIST))==UINT(-1))return 11;
 Reader r;
 for(auto &d:list)if(d.dwType==RIM_TYPEHID&&r.init(d.hDevice))break;
 if(r.links.size()!=1)return 12;
 HIDP_CAPS caps{};HidP_GetCaps(r.pp(),&caps);
 int len=caps.InputReportByteLength;
 reset();
 for(int shift:{0,100,200,125,0})for(int i=1;i<=3;i++){
  vector<char> b(len);char* a=b.data();
  if(HidP_InitializeReportForID(HidP_Input,4,r.pp(),a,len)!=HIDP_STATUS_SUCCESS)return 13;
  auto set=[&](int page,int link,int usage,int val){return HidP_SetUsageValue(HidP_Input,page,link,usage,val,r.pp(),a,len)==HIDP_STATUS_SUCCESS;};
  if(!set(13,0,0x54,i==1?3:0)||!set(13,1,0x51,i)||!set(1,1,48,500*i+shift)||!set(1,1,49,900))return 14;
  USAGE tip=0x42;ULONG num=1;
  if(HidP_SetUsages(HidP_Input,13,1,&tip,&num,r.pp(),a,len)!=HIDP_STATUS_SUCCESS)return 15;
  r.report(a,len,3);
 }
 int result=g.axis==1&&g.moves==4&&g.total==0?0:16;
 reset();return result;
}


static HWND flowTarget;
static HHOOK flowKeys;
// Tab is suppressed, so Windows cannot use its normal key-state bit
// to distinguish physical Tab repeats from another press.
struct TabLatch{
 bool consumed=false;
 template<class F> bool handle(bool down,bool eligible,F claim){
  if(!down){bool was=consumed;consumed=false;return was;}
  if(consumed)return true;
  if(!eligible)return false;
  consumed=claim();return consumed;
 }
};
static TabLatch tabLatch;
static bool claimOverview(){
 // Mark the Windows key as part of a chord without generating a command.
 // Never suppress either physical Windows key or synthesize its release.
 INPUT mask[2]{};
 for(auto &i:mask){i.type=INPUT_KEYBOARD;i.ki.wVk=0xE8;}
 mask[1].ki.dwFlags=KEYEVENTF_KEYUP;
 if(SendInput(2,mask,sizeof(INPUT))!=2)return false;
 return PostMessageW(flowTarget,WM_APP+114,0,0)!=FALSE;
}
static LRESULT CALLBACK desktopKey(int code,WPARAM m,LPARAM data){
 if(code==HC_ACTION&&flowTarget){
  auto k=reinterpret_cast<KBDLLHOOKSTRUCT*>(data)->vkCode;
  auto held=[](int vk){return GetAsyncKeyState(vk)<0;};
  bool down=m==WM_KEYDOWN||m==WM_SYSKEYDOWN;
  if(k==VK_TAB){
   const bool eligible=down&&(held(VK_LWIN)||held(VK_RWIN))&&!held(VK_CONTROL)&&!held(VK_MENU)&&!held(VK_SHIFT)
        &&GetPropW(flowTarget,L"DesktopMotion.OverviewKeyboardReady.v1");
   if(tabLatch.handle(down,eligible,claimOverview))return 1;
  }
  if(m!=WM_KEYDOWN)return CallNextHookEx(nullptr,code,m,data);
  if((k==VK_LEFT||k==VK_RIGHT)&&GetPropW(flowTarget,L"DesktopMotion.Ready.v1")&&held(VK_CONTROL)&&(held(VK_LWIN)||held(VK_RWIN))&&!held(VK_SHIFT)&&!held(VK_MENU)){
   static DWORD last,when;
   DWORD now=GetTickCount();
   if(last==k&&now-when<115)return 1;
   if(PostMessageW(flowTarget,WM_APP+105,k==VK_LEFT?WPARAM(-1):1,now)){last=k;when=now;return 1;}
  }
 }
 return CallNextHookEx(nullptr,code,m,data);
}

// Receive Precision Touchpad reports even while another app has focus or the
// compositor is rebuilding a scene. Only decoded gestures go to the renderer.
static std::thread padThread;
static HWND receiver;
static int fingerCount;
static int padStatus;
static HANDLE inputReady;
static LRESULT CALLBACK receivePad(HWND h,UINT message,WPARAM w,LPARAM l){
 if(message==WM_INPUT){
  static DWORD lastSample;
  DWORD now=GetTickCount();
  if(lastSample&&now-lastSample>650)reset();
  lastSample=now;
  int result=input((HANDLE)l,flowTarget,fingerCount);
  static DWORD lastUpdate;
  static int lastCode=-1;
  if(result!=lastCode||now-lastUpdate>=150){
   SetPropW(flowTarget,L"WinFlow.PadState",HANDLE(INT_PTR(result+1)));
   SetPropW(flowTarget,L"WinFlow.SampleTime",HANDLE(UINT_PTR(now)));
   lastUpdate=now;lastCode=result;
  }
 }else if(message==WM_INPUT_DEVICE_CHANGE){
  reset();
  SetPropW(flowTarget,L"WinFlow.PadPresent",HANDLE(INT_PTR(devices()==1?2:1)));
 }else if(message==WM_CLOSE){PostQuitMessage(0);return 0;}
 return DefWindowProcW(h,message,w,l);
}
void detachPad(){
 if(padThread.joinable()){
  if(receiver)PostMessageW(receiver,WM_CLOSE,0,0);
  padThread.join();
 }
 if(inputReady)CloseHandle(inputReady);
 inputReady=nullptr;receiver=flowTarget=nullptr;
}
int attachPad(HWND h,int count){
 fingerCount=count;flowTarget=h;
 inputReady=CreateEventW(nullptr,TRUE,FALSE,nullptr);
 if(!inputReady)return 0;
 padThread=std::thread([](){
  WNDCLASSW c{};c.lpfnWndProc=receivePad;c.hInstance=GetModuleHandleW(nullptr);c.lpszClassName=L"WinFlow.Input.v2";
  RegisterClassW(&c);
  receiver=CreateWindowExW(0,c.lpszClassName,L"",0,0,0,0,0,HWND_MESSAGE,nullptr,c.hInstance,nullptr);
  RAWINPUTDEVICE d{13,5,RIDEV_INPUTSINK|RIDEV_DEVNOTIFY,receiver};
  bool registered=receiver&&RegisterRawInputDevices(&d,1,sizeof(d));
  SetPropW(flowTarget,L"WinFlow.PadPresent",HANDLE(INT_PTR(devices()==1?2:1)));
  if(receiver)flowKeys=SetWindowsHookExW(WH_KEYBOARD_LL,desktopKey,c.hInstance,0);
  padStatus=(registered?1:0)|(flowKeys?2:0);
  SetEvent(inputReady);
  if(receiver){
   MSG msg{};while(GetMessageW(&msg,nullptr,0,0)>0)DispatchMessageW(&msg);
   if(flowKeys)UnhookWindowsHookEx(flowKeys);
   DestroyWindow(receiver);
  }
 });
 WaitForSingleObject(inputReady,INFINITE);
 return padStatus;
}
