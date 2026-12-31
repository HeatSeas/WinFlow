#pragma once
#include <windows.h>
namespace MotionProtocol {
constexpr wchar_t ClassName[]=L"DesktopMotion.PersistentNativeRenderer.v1";
constexpr wchar_t ReadyProperty[]=L"DesktopMotion.Ready.v1";
constexpr wchar_t HeartbeatProperty[]=L"DesktopMotion.Heartbeat.v1";
constexpr UINT Begin=WM_APP+101, Move=WM_APP+102, Finish=WM_APP+103;
constexpr UINT Cancel=WM_APP+104, Keyboard=WM_APP+105;
constexpr unsigned Version=1;
constexpr wchar_t OverviewReady[]=L"DesktopMotion.OverviewReady.v1";
constexpr wchar_t OverviewKeyboardReady[]=L"DesktopMotion.OverviewKeyboardReady.v1";
constexpr wchar_t RevealReady[]=L"DesktopMotion.RevealReady.v1";
constexpr wchar_t OverviewOpen[]=L"DesktopMotion.OverviewOpen.v1";
constexpr UINT OverviewBegin=WM_APP+111, OverviewMove=WM_APP+112,
    OverviewEnd=WM_APP+113, OverviewToggle=WM_APP+114;
}
