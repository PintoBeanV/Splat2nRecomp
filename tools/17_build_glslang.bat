@echo off
rem 17_build_glslang.bat: builds splat_glslang.dll (runtime\nvn\vk_glslang_shim.c + the glslang 16.6.0 release libraries in
rem deps\glslang, see tools\16_fetch_gfx_deps.ps1) with MSVC, into build\splat2\bin next to splat2nrecomp.exe. A DLL because the
rem glslang libraries are MSVC C++ built against /MD; the exe is C built by clang (ssbu-recomp build_glslang.bat, same reason).
setlocal
set ROOT=%~dp0..
set GL=%ROOT%\deps\glslang
set OUT=%ROOT%\build\splat2\bin
set VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe
for /f "usebackq delims=" %%i in (`"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
if "%VSDIR%"=="" ( echo 17_build_glslang: no Visual Studio / Build Tools with the C++ x64 tools & exit /b 1 )
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
if not exist "%OUT%\obj_host" mkdir "%OUT%\obj_host"
cl /nologo /MD /O2 /W3 /LD /I "%GL%\include" "%ROOT%\runtime\nvn\vk_glslang_shim.c" /Fo:"%OUT%\obj_host\vk_glslang_shim.obj" /Fe:"%OUT%\splat_glslang.dll" /link /LIBPATH:"%GL%\lib" glslang.lib glslang-default-resource-limits.lib SPIRV-Tools-opt.lib SPIRV-Tools.lib > "%ROOT%\logs\gfxport\glslang_build.txt" 2>&1
set RC=%errorlevel%
if %RC%==0 ( echo 17_build_glslang: built %OUT%\splat_glslang.dll ) else ( echo 17_build_glslang: FAILED, see logs\gfxport\glslang_build.txt )
exit /b %RC%
