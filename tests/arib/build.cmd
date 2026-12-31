@echo off
setlocal
cd /d "%~dp0..\.."
set "arch=%VSCMD_ARG_TGT_ARCH%"
if /i "%arch%"=="x64" (
    set "libdir=bin_x64\lib"
) else if /i "%arch%"=="x86" (
    set "libdir=bin_Win32\lib"
) else (
    echo Use an x64 or x86 Visual Studio Native Tools Command Prompt.
    exit /b 2
)
if not exist "%libdir%\strmbase.lib" (
    echo Build Release DirectShow base classes for %arch% first.
    exit /b 2
)
set "out=bin_build\arib\%arch%"
if not exist "%out%" mkdir "%out%"
cl.exe /nologo /EHsc /std:c++17 /MT /O2 /utf-8 tests\arib\parser.cpp ^
    /Fe"%out%\parser.exe" /Fo"%out%\parser.obj"
if errorlevel 1 exit /b %errorlevel%
"%out%\parser.exe"
if errorlevel 1 exit /b %errorlevel%
cl.exe /nologo /EHsc /std:c++17 /MT /O2 /utf-8 /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0602 ^
    /Icommon\baseclasses /Icommon\includes /Iinclude tests\arib\graph-regression.cpp ^
    /Fe"%out%\graph-regression.exe" /Fo"%out%\graph-regression.obj" ^
    /link /LTCG /LIBPATH:"%libdir%" strmbase.lib ole32.lib oleaut32.lib strmiids.lib winmm.lib uuid.lib advapi32.lib user32.lib
exit /b %errorlevel%
