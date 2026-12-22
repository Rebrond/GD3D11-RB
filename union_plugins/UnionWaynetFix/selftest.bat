@echo off
rem Usage: selftest.bat [Gothic2.exe]  (only read: the original GetNearestWaypoint code is copied from it)
setlocal
set "ROOT=%~dp0"
set "EXE=%~1"
if not defined EXE (echo set EXE to the path of Gothic2.exe ^(2.6 fix^) & exit /b 1)
if not defined VCVARS set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
call "%VCVARS%" x86 >nul
if not exist "%ROOT%build\test" mkdir "%ROOT%build\test"
pushd "%ROOT%build\test"
cl /nologo /std:c++17 /utf-8 /EHsc /W4 /O2 /MT "%ROOT%test\selftest.cpp" /Fe:selftest.exe /link /MACHINE:X86 || goto fail
.\selftest.exe "%EXE%" || goto fail
popd
exit /b 0
:fail
popd
exit /b 1
