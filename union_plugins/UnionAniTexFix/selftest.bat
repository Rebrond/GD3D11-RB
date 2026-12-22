@echo off
setlocal
set "ROOT=%~dp0"
if not defined VCVARS set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
call "%VCVARS%" x86 >nul
if errorlevel 1 exit /b 1
if not exist "%ROOT%build" mkdir "%ROOT%build"
pushd "%ROOT%build"
cl /nologo /std:c++17 /utf-8 /EHsc /W4 /O2 /MT /DANITEXFIX_SELFTEST "%ROOT%plugin_g2a.cpp" kernel32.lib user32.lib /Fe:selftest.exe /link /MACHINE:X86
if errorlevel 1 (popd & exit /b 1)
.\selftest.exe
set "RC=%errorlevel%"
popd
exit /b %RC%
