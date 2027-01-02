# 3FP 唯一发布流程：单文件发布。
# 原生运行库（FFF.Native/libraw/libass/DiscRuntime）经 Brotli 压缩嵌入 FFF.Player.dll，
# 启动时由 原生运行库自解包 解压到 exe 同目录加载；产物只有 FFF.Player.exe 与同目录的
# FFF.Player.exe.sha256（SHA-256 校验文件），运行数据仍保留在发布目录。
param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [string]$OutputDirectory = "",
    [string]$NetTFM = "",
    [switch]$AllowFrameworkMismatch = $false,
    [switch]$ReadyToRun,
    [switch]$SkipIamf,
    [switch]$SkipDependencyPreparation
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot "Resolve-Toolchain.ps1")
. (Join-Path $PSScriptRoot "Resolve-NativeDependencies.ps1")
. (Join-Path $PSScriptRoot "Publish-Common.ps1")

$OutputDirectory = Get-PublishOutputDirectory -ProjectRoot $ProjectRoot -OutputDirectory $OutputDirectory -DefaultDirectory "publish\win-x64"
$Project = Join-Path $ProjectRoot "FFF.Player\FFF.Player.vbproj"
$DotNet = Get-DotNetTool
$Framework = Get-ProductTargetFramework -ProjectPath $Project -NetTFM $NetTFM -DotNet $DotNet
if (-not $AllowFrameworkMismatch) {
    Assert-ProductFrameworkPair -OutputDirectory $OutputDirectory -Product "FFF.Player" `
        -Framework $Framework -CheckOnly
}

Initialize-NativeDependencies -ProjectRoot $ProjectRoot -Configuration $Configuration `
    -SkipPreparation:$SkipDependencyPreparation -SkipIamf:$SkipIamf -SkipFfmpegRuntime
Invoke-ProductNativeBuild -MSBuild (Get-MSBuildTool) -ProjectRoot $ProjectRoot -Configuration $Configuration -SkipIamf:$SkipIamf
Assert-PlayerRawKernel -ProjectRoot $ProjectRoot -Configuration $Configuration
Assert-NoFdkAacClosure -DllPath (Join-Path $ProjectRoot "FFF.Native\x64\$Configuration\FFF.Native.dll")

$PublishArgs = @()
if ($NetTFM) { $PublishArgs += "-p:NetTFM=$NetTFM" }
$PublishArgs += '-p:BodyOnly=true', '-p:PublishDocumentationFiles=false'
if ($ReadyToRun) { $PublishArgs += '-p:PublishReadyToRun=true' }

$StagingDirectory = New-PublishStagingDirectory
try {
    & $DotNet publish $Project -c $Configuration -r win-x64 --self-contained false -o $StagingDirectory `
        -p:PublishSingleFile=true -p:IncludeNativeLibrariesForSelfExtract=false `
        -p:DebugType=None -p:DebugSymbols=false @PublishArgs
    if ($LASTEXITCODE -ne 0) { throw "FFF.Player single-file publish failed." }

    Publish-SingleExecutable -StagingDirectory $StagingDirectory -OutputDirectory $OutputDirectory `
        -Product "FFF.Player" -Framework $Framework `
        -AllowFrameworkMismatch:$AllowFrameworkMismatch

    # 交付包目录严格只有 exe 与 .sha256；运行数据/旧日志不得留在发布目录内。
    $allowedNames = @("FFF.Player.exe", "FFF.Player.exe.sha256")
    foreach ($entry in @(Get-ChildItem -LiteralPath $OutputDirectory -Force)) {
        if ($entry.Name -notin $allowedNames) {
            Remove-Item -LiteralPath $entry.FullName -Recurse -Force
        }
    }
    $remaining = @(Get-ChildItem -LiteralPath $OutputDirectory -Force | Select-Object -ExpandProperty Name | Sort-Object)
    $expected = @($allowedNames | Sort-Object)
    if (($remaining -join "`n") -ne ($expected -join "`n")) {
        throw "发布后交付包目录不纯净：$OutputDirectory 实际包含 [$($remaining -join ', ')]"
    }
}
finally {
    Remove-PublishStagingDirectory -Path $StagingDirectory
}
