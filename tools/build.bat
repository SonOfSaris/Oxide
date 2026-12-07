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

for %%t in (gippower gipsvc gipctl gipvpad gipbind gipdongle) do (
    cl %CFLAGS% /Fo"%OBJ%\\" /Fe"%OUT%\%%t.exe" "%TOOLS%%%t\%%t.cpp" /link /SUBSYSTEM:CONSOLE
    if errorlevel 1 exit /b 1
)

echo Built gipmon, gippower, gipsvc, gipctl, gipvpad, gipbind and gipdongle in %OUT%
