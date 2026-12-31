# Building WinFlow

You'll need 64-bit Windows, PowerShell, .NET Framework 4.8 and [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw/releases) with C++23 support.

Download the x86_64 Windows toolchain and extract it. Open PowerShell in the folder containing build.ps1 and run this with the path to your copy of clang++.

```powershell
.\build.ps1 -Compiler 'C:\llvm-mingw\bin\clang++.exe'
```

If clang++ from LLVM-MinGW is already on your PATH, just run `.\build.ps1`.

Open `build\WinFlow.exe`. The gesture engine is already inside it so that's the only file you need to copy. You don't need Windhawk installed to run it.
