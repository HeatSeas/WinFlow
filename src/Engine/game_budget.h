#pragma once
#include <windows.h>
#include <string>
#include <cstdio>

namespace GameBudget {
struct Slot {
    volatile LONG pid;
    FILETIME born;
    DWORD_PTR original, limited;
};
struct Shared {
    volatile LONG enabled, quit;
    Slot slots[8];
};
inline bool Restore(Slot& slot,HANDLE process){
    DWORD_PTR mask=0,system=0;
    if(WaitForSingleObject(process,0)==WAIT_OBJECT_0)return true;
    if(!GetProcessAffinityMask(process,&mask,&system))return false;
    // Do not undo a later manual affinity change.
    return mask!=slot.limited||SetProcessAffinityMask(process,slot.original);
}
inline bool Born(HANDLE p,FILETIME& birth){
    FILETIME a{},b{},c{};
    return GetProcessTimes(p,&birth,&a,&b,&c)!=FALSE;
}
class Monitor {
    HANDLE child{},mapping{};
    Shared* view{};
    ULONGLONG retry{};
    void Cleanup(){
        if(view){
            for(auto& slot:view->slots)if(slot.pid){
                HANDLE p=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|PROCESS_SET_INFORMATION|SYNCHRONIZE,FALSE,slot.pid);
                if(p){
                    FILETIME birth{};
                    if(Born(p,birth)&&!CompareFileTime(&birth,&slot.born))Restore(slot,p);
                    CloseHandle(p);
                }
            }
            UnmapViewOfFile(view);view=nullptr;
        }
        if(child){CloseHandle(child);child=nullptr;}
        if(mapping){CloseHandle(mapping);mapping=nullptr;}
    }
    bool Start(){
        wchar_t path[32768]{};
        DWORD n=GetModuleFileNameW(nullptr,path,32768);
        if(!n||n>=32768)return false;
        std::wstring exe(path,n);
        exe.resize(exe.find_last_of(L"\\/")+1);
        exe+=L"Flow Game Guard.exe";
        SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};
        mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,&sa,PAGE_READWRITE,0,sizeof(Shared),nullptr);
        if(!mapping)return false;
        view=static_cast<Shared*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(Shared)));
        if(!view)return false;
        STARTUPINFOEXW si{};si.StartupInfo.cb=sizeof(si);
        SIZE_T bytes=0;
        InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
        si.lpAttributeList=static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(),0,bytes));
        if(!si.lpAttributeList)return false;
        PROCESS_INFORMATION pi{};
        if(InitializeProcThreadAttributeList(si.lpAttributeList,1,0,&bytes)){
            if(UpdateProcThreadAttribute(si.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,&mapping,sizeof(mapping),nullptr,nullptr)){
                auto cmd=L"\""+exe+L"\" "+std::to_wstring(GetCurrentProcessId())+L" "+std::to_wstring(reinterpret_cast<ULONG_PTR>(mapping));
                CreateProcessW(exe.c_str(),cmd.data(),nullptr,nullptr,TRUE,EXTENDED_STARTUPINFO_PRESENT|CREATE_NO_WINDOW,nullptr,nullptr,&si.StartupInfo,&pi);
            }
            DeleteProcThreadAttributeList(si.lpAttributeList);
        }
        HeapFree(GetProcessHeap(),0,si.lpAttributeList);
        SetHandleInformation(mapping,HANDLE_FLAG_INHERIT,0);
        if(pi.hThread)CloseHandle(pi.hThread);
        child=pi.hProcess;
        return child!=nullptr;
    }
public:
    void Tick(bool on,FILE* log){
        if(child&&WaitForSingleObject(child,0)==WAIT_OBJECT_0){
            Cleanup();retry=GetTickCount64()+10000;
            std::fputs("GAME GUARD worker stopped; checked recovery slots\n",log);
        }
        if(!child&&on&&GetTickCount64()>=retry){
            if(!Start()){
                Cleanup();retry=GetTickCount64()+60000;
                std::fputs("GAME GUARD unavailable; games unrestricted\n",log);
            }else std::fputs("GAME GUARD started\n",log);
        }
        if(view)InterlockedExchange(&view->enabled,on);
    }
    ~Monitor(){
        if(view)InterlockedExchange(&view->quit,1);
        if(child)WaitForSingleObject(child,1250);
        Cleanup();
    }
};
}

