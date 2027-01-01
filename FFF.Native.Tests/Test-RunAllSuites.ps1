# Focused runner regressions. Does not execute the complete Native matrix.
param(
    [string]$NativeReleaseDir = '',
    [string]$RuntimeDir = '',
    [Parameter(Mandatory)][string]$PythonExe,
    [string]$OutDir = ''
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$runner = Join-Path $PSScriptRoot 'run_all_suites.ps1'
$server = Join-Path $PSScriptRoot 'http_range_server.py'
if (-not $OutDir) { $OutDir = Join-Path $repo ('.tmp-tests\non-green-fix-20261216\runner\selftest-' + [guid]::NewGuid().ToString('N')) }
$OutDir = [IO.Path]::GetFullPath($OutDir)
if ((Test-Path -LiteralPath $OutDir) -and @(Get-ChildItem -LiteralPath $OutDir -Force).Count) { throw 'Use a fresh self-test directory' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$script:Checks = 0
function Assert-That([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw "FAIL $Message" }
    $script:Checks++
    Write-Host "PASS $Message"
}
function Invoke-Matrix([string]$Name, [string[]]$Additional) {
    $psi = [Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = Join-Path $PSHOME 'pwsh.exe'
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true
    $common = @('-NoProfile','-File',$runner,'-PythonExe',$PythonExe)
    if ($RuntimeDir) { $common += @('-RuntimeDirs', $RuntimeDir) }
    foreach ($arg in ($common + $Additional)) { $psi.ArgumentList.Add($arg) }
    $proc = [Diagnostics.Process]::Start($psi)
    $out = $proc.StandardOutput.ReadToEndAsync(); $err = $proc.StandardError.ReadToEndAsync()
    if (-not $proc.WaitForExit(180000)) { $proc.Kill($true); throw "Runner self-test timed out: $Name" }
    $text = $out.Result + $err.Result
    Set-Content -LiteralPath (Join-Path $OutDir ($Name + '.log')) -Value $text -Encoding UTF8
    return @{Code=$proc.ExitCode; Text=$text}
}
$parseTokens = $null; $parseErrors = $null
$null = [Management.Automation.Language.Parser]::ParseFile($runner, [ref]$parseTokens, [ref]$parseErrors)
Assert-That ($parseErrors.Count -eq 0) 'runner parses without errors'
$listOut = Join-Path $OutDir 'list-no-write'
$listed = Invoke-Matrix 'list' @('-List','-Filter','SnapshotCompatibility|IamfElementTap|IamfPlayerSession','-OutDir',$listOut)
Assert-That ($listed.Code -eq 0 -and $listed.Text -match 'SnapshotCompatibilityTests' -and $listed.Text -match 'IAMF=libiamf') 'List registers Snapshot and IAMF dependency builds'
Assert-That (-not (Test-Path -LiteralPath $listOut)) 'List creates no output directory'
$pureOut = Join-Path $OutDir 'pure'
$pure = Invoke-Matrix 'pure' @('-Suite','StepGateTests','-OutDir',$pureOut)
Assert-That ($pure.Code -eq 0 -and $pure.Text -match 'PASS=1 SKIP=0 FAIL=0 BUILD_FAIL=0') 'pure suite runs with isolated bin/build/tmp'
Assert-That (Test-Path -LiteralPath (Join-Path $pureOut 'bin\StepGateTests.exe')) 'binary is beside run-local assets'
$sentinel = Join-Path $pureOut 'sentinel.txt'
Set-Content -LiteralPath $sentinel -Value 'preserve existing run'
$hash = (Get-FileHash -LiteralPath $sentinel).Hash
$again = Invoke-Matrix 'refuse-overwrite' @('-Suite','StepGateTests','-OutDir',$pureOut)
Assert-That ($again.Code -ne 0 -and $again.Text -match 'Refusing to overwrite nonempty OutDir') 'nonempty output fails explicitly'
Assert-That ((Get-FileHash -LiteralPath $sentinel).Hash -eq $hash) 'refusing rerun preserves existing files'

# The occupied listener belongs to this self-test. Runner must neither reuse nor
# terminate it, even though it is a healthy 200 origin with matching fixtures.
$externalReady = Join-Path $OutDir 'external-ready.json'
$externalId = [guid]::NewGuid().ToString('N')
$externalArgs = @('"' + $server + '"','--root','"' + (Join-Path $PSScriptRoot 'assets') + '"','--port','0','--ready-file','"' + $externalReady + '"','--run-id',$externalId)
$external = Start-Process -FilePath $PythonExe -ArgumentList $externalArgs -PassThru -WindowStyle Hidden -RedirectStandardOutput (Join-Path $OutDir 'external.out.log') -RedirectStandardError (Join-Path $OutDir 'external.err.log')
try {
    for ($i=0; $i -lt 50 -and -not (Test-Path -LiteralPath $externalReady) -and -not $external.HasExited; $i++) { Start-Sleep -Milliseconds 100 }
    Assert-That (Test-Path -LiteralPath $externalReady) 'test origin reports atomically bound ephemeral port'
    $externalState = Get-Content -LiteralPath $externalReady -Raw | ConvertFrom-Json
    $conflict = Invoke-Matrix 'http-conflict' @('-Suite','HttpMediaReaderTests','-HttpPort',"$($externalState.port)",'-OutDir',(Join-Path $OutDir 'conflict'))
    Assert-That ($conflict.Code -eq 1 -and $conflict.Text -match 'FAIL=1' -and $conflict.Text -match 'conflict/bind/readiness') 'occupied explicit port is FAIL with evidence, never SKIP or PASS'
    $response = Invoke-WebRequest -Uri "http://127.0.0.1:$($externalState.port)/__fff_test_ready" -TimeoutSec 2
    Assert-That (-not $external.HasExited -and $response.Content.Trim() -eq $externalId) 'runner leaves pre-existing healthy listener alive'
    $dynamicOut = Join-Path $OutDir 'dynamic'
    $dynamic = Invoke-Matrix 'http-dynamic' @('-Suite','HttpMediaReaderTests','-HttpPort','0','-OutDir',$dynamicOut)
    Assert-That ($dynamic.Code -eq 0 -and $dynamic.Text -match 'HTTP_OWNED requested=0' -and $dynamic.Text -match 'PASS=1 SKIP=0 FAIL=0') 'argv suite uses private ephemeral origin and matching fixture'
    $ownedReady = Get-ChildItem -LiteralPath (Join-Path $dynamicOut 'tmp') -Filter '*.ready.json' | Select-Object -First 1
    $owned = Get-Content -LiteralPath $ownedReady.FullName -Raw | ConvertFrom-Json
    Assert-That (-not (Get-Process -Id $owned.pid -ErrorAction SilentlyContinue)) 'runner shuts down its own HTTP process after completion'
} finally {
    if (-not $external.HasExited) { $external.Kill(); $external.WaitForExit() }
}
if ($NativeReleaseDir) {
    $nativeOut = Join-Path $OutDir 'native'
    $native = Invoke-Matrix 'native' @('-Filter','^(SnapshotCompatibilityTests|RouteAdmissionTests|LicensedSpatialHostTests|SpatialInputHostTests)$','-NativeReleaseDir',$NativeReleaseDir,'-OutDir',$nativeOut)
    Assert-That ($native.Code -eq 0 -and $native.Text -match 'PASS=4 SKIP=0 FAIL=0 BUILD_FAIL=0') 'snapshot, exe-relative media and both mock hosts pass from isolated build'
    Assert-That ((Get-FileHash -LiteralPath (Join-Path $NativeReleaseDir 'FFF.Native.dll')).Hash -eq (Get-FileHash -LiteralPath (Join-Path $nativeOut 'bin\FFF.Native.dll')).Hash) 'app-local DLL exactly matches chosen Native build'
    Assert-That (Test-Path -LiteralPath (Join-Path $nativeOut 'bin\SpatialMockModule.dll')) 'mock DLL builds automatically inside selected output'
    Assert-That ((Get-FileHash -LiteralPath (Join-Path $PSScriptRoot 'assets\test.mp4')).Hash -eq (Get-FileHash -LiteralPath (Join-Path $nativeOut 'assets\test.mp4')).Hash) 'exe-relative local fixture is an unchanged run-local copy'
}
Write-Host "Runner regression: $script:Checks checks passed. Logs: $OutDir"
