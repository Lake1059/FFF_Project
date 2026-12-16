@echo off
setlocal EnableExtensions
cd /d "%~dp0"

set "VSWHERE=C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo ERROR: Visual Studio vswhere.exe was not found.
    exit /b 1
)
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSROOT=%%i"
if not defined VSROOT (
    echo ERROR: Visual Studio installation was not found.
    exit /b 1
)
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 2

set "DXC="
for /f "delims=" %%i in ('where.exe dxc.exe 2^>nul') do if not defined DXC set "DXC=%%i"
if not defined DXC (
    echo ERROR: dxc.exe was not found on PATH.
    exit /b 3
)
set "NVCC=%CUDA_PATH%\bin\nvcc.exe"
if not exist "%NVCC%" (
    echo ERROR: nvcc.exe was not found at "%NVCC%".
    exit /b 4
)
set "AGILITY_DIR=%D3D12_AGILITY_DIR%"
if not defined AGILITY_DIR set "AGILITY_DIR=D:\SM610_Bench\D3D12"
if not exist "%AGILITY_DIR%\D3D12Core.dll" (
    echo ERROR: D3D12Core.dll was not found under "%AGILITY_DIR%".
    echo Set D3D12_AGILITY_DIR to a DirectX Agility SDK 1.621 runtime directory.
    exit /b 4
)

"%DXC%" -E CSMain -T cs_6_10 -D FILTER_COMPUTE=1 -O3 -Fo "%~dp0lanczos_compute.dxil" "%~dp0lanczos_filter.hlsl"
if errorlevel 1 exit /b 5

"%NVCC%" -std=c++17 -O3 -arch=sm_89 -Xcompiler /EHsc -I"%~dp0." ^
    "%~dp0main.cu" "%~dp0cuda_filter.cu" "%~dp0d3d12_filter.cpp" ^
    d3d12.lib dxgi.lib d3dcompiler.lib -o "%~dp03fp_filter_bench.exe"
if errorlevel 1 exit /b 6

if not exist "%~dp0D3D12" mkdir "%~dp0D3D12"
copy /y "%AGILITY_DIR%\D3D12Core.dll" "%~dp0D3D12\D3D12Core.dll" >nul
if errorlevel 1 exit /b 7

echo Build completed: %~dp03fp_filter_bench.exe
