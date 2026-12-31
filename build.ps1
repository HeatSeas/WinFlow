param([string]$Compiler = 'clang++.exe')
$ErrorActionPreference = 'Stop'
Push-Location $PSScriptRoot
try {
    New-Item -ItemType Directory -Force build | Out-Null
    $flags = @('-target','x86_64-w64-mingw32','-std=c++23','-O2','-DUNICODE','-D_UNICODE','-mwindows','-municode','-DGUI_ENTRY')
    $libs = @('-ld3d11','-ldxgi','-ldcomp','-ldwmapi','-lole32','-loleaut32','-luuid','-luser32','-lshell32','-lruntimeobject','-lgdi32','-lgdiplus','-ladvapi32','-lpdh','-lhid','-lwinmm','-luiautomationcore')
    & $Compiler @flags src\Engine/desktop-motion-helper.cpp src\Engine/pad.cpp @libs -static -s -o build\engine.exe
    if ($LASTEXITCODE) { throw 'Engine build failed' }
    $net = "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319"
    & "$net\csc.exe" /nologo /target:winexe /platform:x64 /optimize+ /codepage:65001 /out:build\WinFlow.exe "/r:$net\WPF\PresentationFramework.dll" "/r:$net\WPF\PresentationCore.dll" "/r:$net\WPF\WindowsBase.dll" /r:System.Xaml.dll /resource:src\Launcher\ui.xaml,ui /resource:build\engine.exe,engine /win32icon:src\Assets\winflow.ico src\Launcher\WinFlow.cs
    if ($LASTEXITCODE) { throw 'Launcher build failed' }
} finally { Pop-Location }
