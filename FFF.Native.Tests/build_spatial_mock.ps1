# Builds the test-only licensed spatial module DLL used by
# LicensedSpatialHostTests. It links no FFmpeg and contains no licensed codec.
$ErrorActionPreference = 'Stop'
$tests = Split-Path -Parent $MyInvocation.MyCommand.Path
$native = Join-Path (Split-Path -Parent $tests) 'FFF.Native'
$out = Join-Path $tests '_out'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$vcvars = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat'
$source = Join-Path $tests 'SpatialMockModule.cpp'
$dll = Join-Path $out 'SpatialMockModule.dll'
$rsp = Join-Path $out 'SpatialMockModule.rsp'
@"
/nologo
/std:c++20
/EHsc
/LD
/I"$native"
"$source"
/Fe:"$dll"
/link
/IMPLIB:"$out\SpatialMockModule.lib"
"@ | Set-Content -LiteralPath $rsp -Encoding ASCII
$bat = Join-Path $out 'build_spatial_mock.bat'
@"
@echo off
set "PATH=C:\Windows\System32;C:\Windows;C:\Windows\System32\Wbem"
call "$vcvars" >nul
cl @"$rsp"
exit /b %ERRORLEVEL%
"@ | Set-Content -LiteralPath $bat -Encoding ASCII
& cmd.exe /c $bat
if ($LASTEXITCODE -ne 0) { throw "mock module build failed: $LASTEXITCODE" }
Write-Host "built $dll"
