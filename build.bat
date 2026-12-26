@echo off
rem Build DesktopWater with MSVC + Vulkan SDK (glslc).
rem Needs: VS2022 C++ workload (or Build Tools) + Windows SDK, LunarG Vulkan SDK.
rem The Vulkan SDK is taken from %%VULKAN_SDK%% or the newest folder in C:\VulkanSDK.
setlocal enabledelayedexpansion
cd /d "%~dp0"

rem ---- locate MSVC: vswhere first, then common install locations ----
set "VSINSTALL="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
)
if not defined VSINSTALL (
    for %%p in ("D:\vs studio" "%ProgramFiles%\Microsoft Visual Studio\2022\Community" "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools" "%ProgramFiles%\Microsoft Visual Studio\2022\Professional" "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise") do (
        if not defined VSINSTALL if exist "%%~p\VC\Auxiliary\Build\vcvars64.bat" set "VSINSTALL=%%~p"
    )
)
if not defined VSINSTALL (
    echo [error] Visual Studio with the C++ workload was not found.
    exit /b 1
)
call "%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1

rem ---- locate the Vulkan SDK ----
if not defined VULKAN_SDK (
    if exist "C:\VulkanSDK\" (
        for /f "delims=" %%d in ('dir /b /ad /o-n "C:\VulkanSDK" 2^>nul') do (
            if not defined VULKAN_SDK if exist "C:\VulkanSDK\%%d\Bin\glslc.exe" set "VULKAN_SDK=C:\VulkanSDK\%%d"
        )
    )
)
if not defined VULKAN_SDK (
    echo [error] Vulkan SDK not found. Install it from https://vulkan.lunarg.com/
    echo         or set the VULKAN_SDK environment variable to its root folder.
    exit /b 1
)
set "SDK=%VULKAN_SDK%"
if not exist build mkdir build

rem ---- application icon (regenerate with the script only when missing) ----
if not exist src\app.ico (
    powershell -NoProfile -ExecutionPolicy Bypass -File tools\make_icon.ps1 || exit /b 1
)
rc /nologo /fo build\app.res src\app.rc || exit /b 1

"%SDK%\Bin\glslc.exe" src\shaders\sph_grid.comp -o build\sph_grid.comp.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\sph_density.comp -o build\sph_density.comp.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\sph_force.comp -o build\sph_force.comp.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\spawn.comp -o build\spawn.comp.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\field.vert -o build\field.vert.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\field.frag -o build\field.frag.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\water.vert -o build\water.vert.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\water.frag -o build\water.frag.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\particle.vert -o build\particle.vert.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\particle.frag -o build\particle.frag.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\residue.vert -o build\residue.vert.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\residue.frag -o build\residue.frag.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\bubbles.comp -o build\bubbles.comp.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\bubble.vert -o build\bubble.vert.spv || exit /b 1
"%SDK%\Bin\glslc.exe" src\shaders\bubble.frag -o build\bubble.frag.spv || exit /b 1

cl /nologo /std:c++17 /O2 /EHsc /utf-8 /DNDEBUG /DUNICODE /D_UNICODE ^
   src\main.cpp /I"%SDK%\Include" /Fe:build\DesktopWater.exe /Fo:build\ ^
   /link /MAP /LIBPATH:"%SDK%\Lib" vulkan-1.lib user32.lib gdi32.lib shell32.lib winmm.lib ole32.lib oleaut32.lib wbemuuid.lib mfplat.lib mf.lib mfreadwrite.lib mfuuid.lib ^
   build\app.res /SUBSYSTEM:WINDOWS || exit /b 1

echo.
echo Build OK: build\DesktopWater.exe
endlocal