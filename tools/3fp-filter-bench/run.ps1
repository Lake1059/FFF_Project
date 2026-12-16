$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$exe = Join-Path $root '3fp_filter_bench.exe'
$stamp = Get-Date -Format 'yyyyMMdd_HHmmss'
$results = Join-Path $root 'results'
$log = Join-Path $results "3fp_filter_$stamp.txt"
New-Item -ItemType Directory -Force -Path $results | Out-Null
if (-not (Test-Path -LiteralPath $exe)) { throw 'Run build.bat first.' }

"Start: $(Get-Date -Format o)" | Tee-Object -FilePath $log
"GPU before: $(nvidia-smi --query-gpu=name,driver_version,temperature.gpu,clocks.gr,power.draw --format=csv,noheader)" |
    Tee-Object -FilePath $log -Append
& $exe (Join-Path $root 'lanczos_filter.hlsl') (Join-Path $root 'lanczos_compute.dxil') 2>&1 |
    Tee-Object -FilePath $log -Append
if ($LASTEXITCODE -ne 0) { throw "3FP filter benchmark failed: $LASTEXITCODE" }
"GPU after: $(nvidia-smi --query-gpu=name,temperature.gpu,clocks.gr,power.draw --format=csv,noheader)" |
    Tee-Object -FilePath $log -Append
"End: $(Get-Date -Format o)" | Tee-Object -FilePath $log -Append
"Results: $log"
