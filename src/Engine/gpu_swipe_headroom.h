#pragma once

#include <windows.h>
#include <pdh.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <map>
#include <string>
#include <string_view>
#include <vector>

// The worker owns the external priority changes and can restore them if the
// renderer stops responding or exits. The renderer only signals a deadline.
class GpuSwipeHeadroom {
    struct Shared {
        alignas(8) volatile LONG64 deadline{};
        alignas(8) volatile LONG64 pressureUntil{};
        volatile LONG stop{};
        volatile LONG available{};
        LONG adapterHigh{};
        DWORD adapterLow{};
        DWORD session{};
    };
    static constexpr DWORD SampleMs=350, SampleMaxAgeMs=600, RequestMs=200, MaxLeaseMs=1000;
    // Based on the measured DWM 3D cost during Flow swipes. These are policy
    // thresholds, not GPU quotas. Windows applies a relative priority class.
    static constexpr double Headroom=20., MinimumContribution=5.;
    static constexpr int Normal=2, BelowNormal=1;
    static constexpr size_t MaxApplications=4;
    using GetPriority=LONG(WINAPI*)(HANDLE,int*);
    using SetPriority=LONG(WINAPI*)(HANDLE,int);
    struct Lease { HANDLE process; DWORD pid; int original; };
    using Utilization=std::map<DWORD,double>;
    using Engines=std::map<std::wstring,Utilization>;
    HANDLE mapping{},wake{},child{};
    Shared* shared{};
    bool requested=false;

    static Engines ReadEngines(PDH_HQUERY query,PDH_HCOUNTER counter,const Shared& shared){
        if(PdhCollectQueryData(query))return {};
        DWORD bytes=0,count=0;
        PdhGetFormattedCounterArrayW(counter,PDH_FMT_DOUBLE,&bytes,&count,nullptr);
        if(!bytes||bytes>8*1024*1024)return {};
        std::vector<PDH_FMT_COUNTERVALUE_ITEM_W> buffer((bytes+sizeof(PDH_FMT_COUNTERVALUE_ITEM_W)-1)/sizeof(PDH_FMT_COUNTERVALUE_ITEM_W));
        if(PdhGetFormattedCounterArrayW(counter,PDH_FMT_DOUBLE,&bytes,&count,buffer.data()))return {};
        Engines engines;
        for(DWORD i=0;i<count;++i){
            const auto& row=buffer[i];
            if(!row.szName||row.FmtValue.CStatus>1||!std::isfinite(row.FmtValue.doubleValue)||row.FmtValue.doubleValue<=0.)continue;
            unsigned long pid=0,high=0,low=0,physical=0,engine=0;
            int suffix=0;
            if(swscanf(row.szName,L"pid_%lu_luid_0x%lx_0x%lx_phys_%lu_eng_%lu_engtype_%n",
                       &pid,&high,&low,&physical,&engine,&suffix)!=5||!pid||!suffix||
               high!=static_cast<DWORD>(shared.adapterHigh)||low!=shared.adapterLow)continue;
            const wchar_t* type=row.szName+suffix;
            if((_wcsnicmp(type,L"3D",2)!=0||(type[2]&&type[2]!=L'#'))&&
               (_wcsnicmp(type,L"Compute",7)!=0||(type[7]&&type[7]!=L'#')))continue;
            const std::wstring key=std::to_wstring(physical)+L":"+std::to_wstring(engine);
            engines[key][pid]+=std::min(100.,row.FmtValue.doubleValue);
        }
        return engines;
    }
    static bool SameUser(HANDLE target){
        HANDLE targetToken{},selfToken{};
        if(!OpenProcessToken(target,TOKEN_QUERY,&targetToken))return false;
        if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&selfToken)){CloseHandle(targetToken);return false;}
        alignas(TOKEN_USER) unsigned char a[512]{},b[512]{};
        DWORD bytes=0;
        const bool same=GetTokenInformation(targetToken,TokenUser,a,sizeof(a),&bytes)&&
            GetTokenInformation(selfToken,TokenUser,b,sizeof(b),&bytes)&&
            EqualSid(reinterpret_cast<TOKEN_USER*>(a)->User.Sid,reinterpret_cast<TOKEN_USER*>(b)->User.Sid);
        CloseHandle(targetToken);CloseHandle(selfToken);
        return same;
    }
    static bool EligibleApp(HANDLE process,DWORD pid,DWORD session){
        using QueryCritical=BOOL(WINAPI*)(HANDLE,PBOOL);
        static const auto queryCritical=reinterpret_cast<QueryCritical>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"IsProcessCritical"));
        DWORD targetSession=0;
        BOOL critical=FALSE;
        wchar_t path[MAX_PATH]{},windows[MAX_PATH]{};
        DWORD length=MAX_PATH;
        const UINT systemLength=GetWindowsDirectoryW(windows,MAX_PATH);
        return ProcessIdToSessionId(pid,&targetSession)&&targetSession==session&&
            queryCritical&&queryCritical(process,&critical)&&!critical&&SameUser(process)&&
            QueryFullProcessImageNameW(process,0,path,&length)&&systemLength&&systemLength<MAX_PATH&&
            (_wcsnicmp(path,windows,systemLength)!=0||path[systemLength]!=L'\\');
    }
    static double BusiestEngine(const Engines& engines){
        double peak=0.;
        for(const auto& entry:engines){
            double sum=0.;
            for(const auto& usage:entry.second)sum+=usage.second;
            peak=std::max(peak,sum);
        }
        return std::min(100.,peak);
    }
    static double LowerApplications(const Engines& engines,DWORD parent,DWORD session,FILETIME sampleTime,
                                    GetPriority get,SetPriority set,std::vector<Lease>& leases){
        double peak=0.;
        for(const auto& [engine,usage]:engines){
            double total=0.;
            std::vector<std::pair<DWORD,double>> contributors;
            for(const auto& [pid,percent]:usage){
                total+=percent;
                if(pid!=parent&&pid!=GetCurrentProcessId()&&percent>=MinimumContribution)
                    contributors.emplace_back(pid,percent);
            }
            peak=std::max(peak,std::min(100.,total));
            if(total<100.-Headroom||contributors.empty())continue;
            std::sort(contributors.begin(),contributors.end(),[](const auto& a,const auto& b){return a.second>b.second;});
            // Favor the largest contributors. Their sampled share is a selection
            // budget, not an estimate of how much priority reduction will free.
            double selectedShare=0.;
            const double target=std::min(100.,total)-(100.-Headroom)+MinimumContribution;
            for(const auto& [pid,percent]:contributors){
                const auto already=std::find_if(leases.begin(),leases.end(),[&](const auto& item){return item.pid==pid;});
                if(already!=leases.end())selectedShare+=percent;
                else if(leases.size()<MaxApplications){
                    HANDLE process=OpenProcess(PROCESS_QUERY_INFORMATION|PROCESS_SET_INFORMATION,FALSE,pid);
                    if(!process)continue;
                    int original=0;
                    FILETIME created{},exited{},kernel{},user{};
                    if(GetProcessTimes(process,&created,&exited,&kernel,&user)&&CompareFileTime(&created,&sampleTime)<=0&&
                       EligibleApp(process,pid,session)&&!get(process,&original)&&original==Normal&&!set(process,BelowNormal)){
                        leases.push_back({process,pid,original});
                        selectedShare+=percent;
                    }else CloseHandle(process);
                }
                if(selectedShare>=target)break;
            }
        }
        return peak;
    }
    static void RestoreApplications(std::vector<Lease>& leases,GetPriority get,SetPriority set,FILE* log){
        if(leases.empty())return;
        for(const auto& lease:leases){
            int current=0;
            if(!get(lease.process,&current)&&current==BelowNormal){
                LONG restored=set(lease.process,lease.original);
                if(restored)restored=set(lease.process,lease.original);
                if(log)std::fprintf(log,"restore pid=%lu status=%08lx\n",lease.pid,static_cast<unsigned long>(restored));
            }
            CloseHandle(lease.process);
        }
        leases.clear();
        if(log)std::fflush(log);
    }

public:
    ~GpuSwipeHeadroom(){Stop();}
    bool Start(LUID adapter,const wchar_t* executable){
        SECURITY_ATTRIBUTES inherit{sizeof(inherit),nullptr,TRUE};
        mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,&inherit,PAGE_READWRITE,0,sizeof(Shared),nullptr);
        wake=CreateEventW(&inherit,FALSE,FALSE,nullptr);
        HANDLE parent=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,TRUE,GetCurrentProcessId());
        if(mapping)shared=static_cast<Shared*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(Shared)));
        if(!shared||!wake||!parent){if(parent)CloseHandle(parent);Stop();return false;}
        shared->adapterHigh=adapter.HighPart;
        shared->adapterLow=adapter.LowPart;
        ProcessIdToSessionId(GetCurrentProcessId(),&shared->session);
        HANDLE handles[]{mapping,wake,parent};
        SIZE_T bytes=0;
        InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
        std::vector<unsigned char> memory(bytes);
        auto* attributes=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(memory.data());
        STARTUPINFOEXW startup{};startup.StartupInfo.cb=sizeof(startup);startup.lpAttributeList=attributes;
        PROCESS_INFORMATION launched{};
        bool started=false;
        if(InitializeProcThreadAttributeList(attributes,1,0,&bytes)){
            if(UpdateProcThreadAttribute(attributes,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,handles,sizeof(handles),nullptr,nullptr)){
                wchar_t command[190]{};
                swprintf(command,190,L"DesktopMotionFlow --gpu-headroom-worker %llu %llu %llu",
                    static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(mapping)),
                    static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(wake)),
                    static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(parent)));
                started=CreateProcessW(executable,command,nullptr,nullptr,TRUE,EXTENDED_STARTUPINFO_PRESENT|CREATE_NO_WINDOW,
                    nullptr,nullptr,&startup.StartupInfo,&launched)!=FALSE;
            }
            DeleteProcThreadAttributeList(attributes);
        }
        CloseHandle(parent);
        SetHandleInformation(mapping,HANDLE_FLAG_INHERIT,0);
        SetHandleInformation(wake,HANDLE_FLAG_INHERIT,0);
        if(!started){Stop();return false;}
        child=launched.hProcess;CloseHandle(launched.hThread);
        return true;
    }
    void Update(bool moving){
        if(!shared||!InterlockedCompareExchange(&shared->available,0,0))return;
        if(moving){
            InterlockedExchange64(&shared->deadline,GetTickCount64()+RequestMs);
            if(!requested)SetEvent(wake);
        }else if(requested){
            InterlockedExchange64(&shared->deadline,0);
            SetEvent(wake);
        }
        requested=moving;
    }
    bool UnderPressure() const {
        return shared&&static_cast<ULONGLONG>(InterlockedCompareExchange64(&shared->pressureUntil,0,0))>GetTickCount64();
    }
    void Stop(){
        if(shared&&child){InterlockedExchange(&shared->stop,1);SetEvent(wake);WaitForSingleObject(child,550);}
        if(child){CloseHandle(child);child=nullptr;}
        if(shared){UnmapViewOfFile(shared);shared=nullptr;}
        if(mapping){CloseHandle(mapping);mapping=nullptr;}
        if(wake){CloseHandle(wake);wake=nullptr;}
    }
    static int Work(HANDLE mapping,HANDLE wake,HANDLE parent,const wchar_t* logPath){
        SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
        auto* shared=static_cast<Shared*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(Shared)));
        const auto gdi=GetModuleHandleW(L"gdi32.dll");
        const auto get=reinterpret_cast<GetPriority>(GetProcAddress(gdi,"D3DKMTGetProcessSchedulingPriorityClass"));
        const auto set=reinterpret_cast<SetPriority>(GetProcAddress(gdi,"D3DKMTSetProcessSchedulingPriorityClass"));
        PDH_HQUERY query{};PDH_HCOUNTER counter{};
        if(!shared||!get||!set||PdhOpenQueryW(nullptr,0,&query)||
           PdhAddEnglishCounterW(query,L"\\GPU Engine(*)\\Utilization Percentage",0,&counter)||PdhCollectQueryData(query)){
            if(query)PdhCloseQuery(query);
            if(shared)UnmapViewOfFile(shared);
            return 1;
        }
        FILE* log=_wfopen(logPath,L"w");
        if(log){std::fputs("GPU headroom worker active; target=20%; scheduling priority only\n",log);std::fflush(log);}
        HANDLE waits[]{parent,wake};
        const DWORD parentId=GetProcessId(parent);
        ULONGLONG sampledAt=0,leaseUntil=0;
        FILETIME sampleTime{};
        Engines latest;
        std::vector<Lease> leases;
        leases.reserve(MaxApplications);
        bool inRequest=false;
        InterlockedExchange(&shared->available,1);
        try{while(WaitForSingleObject(parent,0)==WAIT_TIMEOUT&&!InterlockedCompareExchange(&shared->stop,0,0)){
            const ULONGLONG now=GetTickCount64();
            const auto deadline=static_cast<ULONGLONG>(InterlockedCompareExchange64(&shared->deadline,0,0));
            if(!deadline||now>=deadline){
                RestoreApplications(leases,get,set,log);
                inRequest=false;
                if(!sampledAt||now-sampledAt>=SampleMs){
                    GetSystemTimeAsFileTime(&sampleTime);
                    latest=ReadEngines(query,counter,*shared);sampledAt=GetTickCount64();
                    if(BusiestEngine(latest)>=100.-Headroom)
                        InterlockedExchange64(&shared->pressureUntil,sampledAt+SampleMaxAgeMs);
                }
            }else if(!inRequest){
                inRequest=true;
                leaseUntil=now+MaxLeaseMs;
                if(sampledAt&&now-sampledAt<=SampleMaxAgeMs){
                    const double peak=LowerApplications(latest,parentId,shared->session,sampleTime,get,set,leases);
                    if(log){
                        if(std::ftell(log)>32768){std::fclose(log);log=_wfopen(logPath,L"w");}
                        if(log){
                            std::fprintf(log,"pulse tick=%llu processes=%zu engine_busy=%.1f sample_age_ms=%llu\n",now,leases.size(),peak,now-sampledAt);
                            std::fflush(log);
                        }
                    }
                }
            }else if(!leases.empty()&&now>=leaseUntil)RestoreApplications(leases,get,set,log);
            const DWORD wait=leases.empty()?100:20;
            const DWORD state=WaitForMultipleObjects(2,waits,FALSE,wait);
            if(state==WAIT_OBJECT_0||state==WAIT_FAILED)break;
        }}catch(...){if(log)std::fputs("GPU headroom worker stopped after a sampling error\n",log);}
        RestoreApplications(leases,get,set,log);
        if(log)std::fclose(log);
        InterlockedExchange(&shared->available,0);
        PdhCloseQuery(query);
        UnmapViewOfFile(shared);
        return 0;
    }
};
