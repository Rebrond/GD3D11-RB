@echo off
rem Builds every Union plugin in this folder (x86, static CRT) into build\.
rem Needs Visual Studio 2022 or newer with the C++ x86 tools. Set VCVARS if vcvarsall.bat is elsewhere.
rem UnionCrashInfo also needs the Union "gothic-api" sources: set GOTHIC_API to that folder
rem (https://gitlab.com/union-framework/gothic-api); without it UnionCrashInfo is skipped.
setlocal
set "ROOT=%~dp0"
if not defined VCVARS set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
call "%VCVARS%" x86 >nul || (echo vcvarsall.bat not found: set VCVARS & exit /b 1)
if not exist "%ROOT%build" mkdir "%ROOT%build"
pushd "%ROOT%build"
set "CLF=/nologo /std:c++17 /utf-8 /EHsc /W4 /O2 /MT /LD /d1trimfile:%ROOT%"
for %%P in (UnionSoundCacheFix UnionRayTurboPrebuild UnionFilePrefetch UnionHighFpsFix) do (
  cl %CLF% "%ROOT%%%P\plugin_g2a.cpp" kernel32.lib /Fe:%%P.dll /link /MACHINE:X86 || goto :fail
)
for %%P in (UnionWaynetFix UnionAniTexFix UnionFloorFix UnionWayBoxFix UnionSpawnSpread) do (
  cl %CLF% "%ROOT%%%P\plugin_g2a.cpp" kernel32.lib user32.lib /Fe:%%P.dll /link /MACHINE:X86 || goto :fail
)
cl %CLF% "%ROOT%0UnionStackReserveFix\plugin.cpp" kernel32.lib /Fe:0UnionStackReserveFix.dll /link /MACHINE:X86 || goto :fail
if not defined GOTHIC_API (echo GOTHIC_API not set: UnionCrashInfo skipped & goto :done)
cl /nologo /c /std:c++17 /utf-8 /EHsc /W4 /MT /D__G2A /DPSAPI_VERSION=2 /d1trimfile:%ROOT% /I"%GOTHIC_API%" /I"%GOTHIC_API%\ZenGin\Gothic_UserAPI" "%ROOT%UnionCrashInfo\plugin_g2a.cpp" "%GOTHIC_API%\ZenGin\zGothicAPI.cpp" || goto :fail
link /nologo /DLL /MACHINE:X86 /LIBPATH:"%GOTHIC_API%" /OUT:UnionCrashInfo.dll plugin_g2a.obj zGothicAPI.obj "%GOTHIC_API%\ZenGin\Shw32.lib" kernel32.lib user32.lib advapi32.lib || goto :fail
cl /nologo /std:c++17 /utf-8 /EHsc /W4 /MT /DPSAPI_VERSION=2 /d1trimfile:%ROOT% /Fe:UnionCrashInfoHelper.exe "%ROOT%UnionCrashInfo\helper.cpp" dbghelp.lib kernel32.lib /link /LARGEADDRESSAWARE || goto :fail
:done
del /q *.obj *.exp *.lib 2>nul
popd
echo OK
exit /b 0
:fail
popd
echo BUILD FAILED
exit /b 1
