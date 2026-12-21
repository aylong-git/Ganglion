@echo off
echo =========================================
echo Packaging Ganglion SSVEP Interface...
echo =========================================

set "VSCMD_START_DIR=%CD%"
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    set "VS_PATH=%%i"
)
if defined VS_PATH (
    echo [0/4] Initializing Visual Studio C++ Compiler...
    call "%VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" >nul
) else (
    echo [ERROR] Visual Studio C++ Compiler not found!
    echo Please ensure you have "Desktop development with C++" installed via Visual Studio Installer.
    pause
    exit /b 1
)

if not exist "vcpkg\vcpkg.exe" (
    echo [1/4] Setting up vcpkg package manager...
    git clone https://github.com/microsoft/vcpkg.git
    call vcpkg\bootstrap-vcpkg.bat
)

echo [2/4] Configuring CMake...
cmake -B build -S . ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_TOOLCHAIN_FILE="%cd%\vcpkg\scripts\buildsystems\vcpkg.cmake" ^
  -DBRAINFLOW_ROOT="%cd%\AppCore\external_packages\brainflow-prebuilt"

if %errorlevel% neq 0 (
    echo [ERROR] CMake configuration failed.
    pause
    exit /b 1
)

echo [3/4] Compiling the project...
cmake --build build --config Release
if errorlevel 1 (
    echo [ERROR] Build failed.
    pause
    exit /b 1
)

echo [4/4] Creating the clean deploy folder...
cmake --build build --config Release --target deploy
if errorlevel 1 (
    echo [ERROR] Packaging failed.
    pause
    exit /b 1
)

echo =========================================
echo Deploy folder: %~dp0dist\Ganglion_SSVEP
echo Run Ganglion_SSVEP.exe from that folder.
echo =========================================
exit
