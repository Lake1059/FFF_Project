# Build and run against the project's shared FFmpeg. No arguments = controls only.
# .\build_sofa_probe.ps1 -Sofa @('.\a.sofa', '.\b.sofa')
[CmdletBinding()]
param([string[]]$Sofa = @(), [switch]$Isolated)
$ErrorActionPreference = 'Stop'
$kernel = Split-Path $PSScriptRoot -Parent
$out = Join-Path $PSScriptRoot 'sofa_probe_out'
$ffmpeg = Join-Path $kernel '.deps\native\ffmpeg'
$bin = Join-Path $ffmpeg 'bin\x64'
$include = Join-Path $ffmpeg 'include'
$lib = Join-Path $ffmpeg 'lib\x64'
$assets = foreach ($path in $Sofa) {
    $item = Get-Item -LiteralPath $path
    if ($item.PSIsContainer -or $item.Extension -ne '.sofa' -or
        !$item.FullName.StartsWith($kernel + '\', [StringComparison]::OrdinalIgnoreCase)) {
        throw "Expected a local .sofa file under kernel: $path"
    }
    $item.FullName
}
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'MSVC x64 tools not found' }
$vc = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$oldPath, $oldTemp, $oldTmp = $env:Path, $env:TEMP, $env:TMP
$oldNativeDependencyRoot = $env:FFF_NATIVE_DEPENDENCY_ROOT
Push-Location $out
try {
    $env:TEMP = $env:TMP = $out
    $env:FFF_NATIVE_DEPENDENCY_ROOT = Join-Path $kernel '.deps\native'
    $compile = 'cl /nologo /std:c++20 /EHsc /MD /O2 /W4 /utf-8 /external:W0 /external:I"{0}" ..\SofaFilterProbe.cpp /Fe:SofaFilterProbe.exe /link /LIBPATH:"{1}" avfilter-12.lib avutil-61.lib delayimp.lib /DELAYLOAD:avfilter-12.dll /DELAYLOAD:avutil-61.dll' -f $include,$lib
    & $env:ComSpec /d /c "call `"$vc`" >nul && $compile"
    if ($LASTEXITCODE) { throw "Probe compilation failed ($LASTEXITCODE)" }
    $env:Path = "$bin;$env:SystemRoot\System32;$env:SystemRoot"
    # Resolve shared toolchain runtimes through PATH only after the project DLLs.
    if (!$Isolated) { $env:Path += ";$oldPath" }
    $report = if ($Isolated) { 'isolated.txt' } else { 'report.txt' }
    & .\SofaFilterProbe.exe @assets | Tee-Object -FilePath $report
    if ($LASTEXITCODE) { throw "Probe failed ($LASTEXITCODE); see $out\$report" }
} finally {
    Pop-Location
    $env:Path, $env:TEMP, $env:TMP = $oldPath, $oldTemp, $oldTmp
    if ($null -eq $oldNativeDependencyRoot) {
        Remove-Item Env:FFF_NATIVE_DEPENDENCY_ROOT -ErrorAction SilentlyContinue
    } else { $env:FFF_NATIVE_DEPENDENCY_ROOT = $oldNativeDependencyRoot }
}
