@echo off
rem Builds every tool into <repo>\build using the newest Visual Studio with the x64 C++ tools.
setlocal

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo vswhere.exe not found. Install Visual Studio 2019+ with "Desktop development with C++".
    exit /b 1
)

set "VCVARS="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -all -sort -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    if not defined VCVARS if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
)
if not defined VCVARS (
    echo No Visual Studio install with x64 C++ tools found.
    exit /b 1
)

call "%VCVARS%" >nul 2>&1 || exit /b 1

set "TOOLS=%~dp0"
set "OUT=%~dp0..\build"
set "OBJ=%OUT%\obj"
if not exist "%OBJ%" mkdir "%OBJ%"

set "CFLAGS=/nologo /std:c++17 /W4 /WX /O2 /EHsc /DUNICODE /D_UNICODE"

cl %CFLAGS% /Fo"%OBJ%\\" /Fe"%OUT%\gipmon.exe" "%TOOLS%gipmon\gipmon.cpp" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED
if errorlevel 1 exit /b 1

for %%t in (gippower gipsvc gipctl gipvpad gipbind gipdongle gipcheck) do (
    cl %CFLAGS% /Fo"%OBJ%\\" /Fe"%OUT%\%%t.exe" "%TOOLS%%%t\%%t.cpp" /link /SUBSYSTEM:CONSOLE
    if errorlevel 1 exit /b 1
)

rem gipui uses Dear ImGui (third_party\imgui, MIT). It is compiled once into build\obj\imgui;
rem delete that folder to compile it again (e.g. after updating ImGui).
set "IMGUI=%~dp0..\third_party\imgui"
set "IMOBJ=%OBJ%\imgui"
if not exist "%IMOBJ%\imgui_impl_dx11.obj" (
    if not exist "%IMOBJ%" mkdir "%IMOBJ%"
    cl /nologo /std:c++17 /W3 /O2 /EHsc /DUNICODE /D_UNICODE /c /I"%IMGUI%" /Fo"%IMOBJ%\\" "%IMGUI%\imgui.cpp" "%IMGUI%\imgui_draw.cpp" "%IMGUI%\imgui_tables.cpp" "%IMGUI%\imgui_widgets.cpp" "%IMGUI%\backends\imgui_impl_win32.cpp" "%IMGUI%\backends\imgui_impl_dx11.cpp"
    if errorlevel 1 exit /b 1
)
rem gipui's icon (tools\gipui\gipui.rc) is compiled into a .res and linked in.
rc /nologo /fo "%OBJ%\gipui.res" "%TOOLS%gipui\gipui.rc"
if errorlevel 1 exit /b 1
cl %CFLAGS% /I"%IMGUI%" /I"%IMGUI%\backends" /Fo"%OBJ%\\" /Fe"%OUT%\gipui.exe" "%TOOLS%gipui\gipui.cpp" "%OBJ%\gipui.res" "%IMOBJ%\imgui.obj" "%IMOBJ%\imgui_draw.obj" "%IMOBJ%\imgui_tables.obj" "%IMOBJ%\imgui_widgets.obj" "%IMOBJ%\imgui_impl_win32.obj" "%IMOBJ%\imgui_impl_dx11.obj" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'"
if errorlevel 1 exit /b 1

echo Built gipmon, gippower, gipsvc, gipctl, gipvpad, gipbind, gipdongle, gipcheck and gipui in %OUT%
