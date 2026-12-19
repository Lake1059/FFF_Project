param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Debug",

    # 可覆盖项目默认的 .NET 11 Windows 目标框架。
    [string]$NetTFM = "",

    [string]$NativeDependencyRoot = "",
    [string]$NativeDependencyWorkRoot = "",
    [string]$VcpkgExe = "",
    [string]$VcpkgRoot = "",

    [switch]$SkipDependencyPreparation,

    [switch]$SkipIamf,

    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$ScriptDirectory = if ([string]::IsNullOrWhiteSpace($PSScriptRoot)) {
    Split-Path -Parent $MyInvocation.MyCommand.Path
} else { $PSScriptRoot }
$ProjectRoot = [IO.Path]::GetFullPath((Join-Path $ScriptDirectory ".."))
. (Join-Path $ScriptDirectory "Resolve-Toolchain.ps1")
. (Join-Path $ScriptDirectory "Resolve-NativeDependencies.ps1")
$NativeDependencyRoot = Get-NativeDependencyRoot -ProjectRoot $ProjectRoot `
    -DependencyRoot $NativeDependencyRoot

$MSBuild = Get-MSBuildTool
$DotNet = Get-DotNetTool

$LakeUILockPath = Join-Path $ProjectRoot "tools\LakeUI.lock.json"
if (-not (Test-Path -LiteralPath $LakeUILockPath -PathType Leaf)) {
    throw "LakeUI lock file is missing: $LakeUILockPath"
}
$LakeUILock = Get-Content -LiteralPath $LakeUILockPath -Raw | ConvertFrom-Json
foreach ($field in @("repository", "version", "commit")) {
    if ([string]::IsNullOrWhiteSpace([string]$LakeUILock.$field)) {
        throw "LakeUI lock file has an empty '$field' value: $LakeUILockPath"
    }
}
if ([string]$LakeUILock.commit -notmatch '^[0-9a-fA-F]{40}$') {
    throw "LakeUI lock file must contain a full 40-character commit: $LakeUILockPath"
}
$LakeUIRepoSpec = [string]$LakeUILock.repository
if ([IO.Path]::IsPathRooted($LakeUIRepoSpec)) {
    throw "LakeUI lock repository must be relative to the 3FP worktree: $LakeUIRepoSpec"
}
$LakeUIRepo = [IO.Path]::GetFullPath((Join-Path $ProjectRoot $LakeUIRepoSpec))
if (-not (Test-Path -LiteralPath $LakeUIRepo -PathType Container)) {
    throw "LakeUI repository is missing at $LakeUIRepo. Check out the locked sibling repository."
}
$PlayerProject = Join-Path $ProjectRoot "FFF.Player\FFF.Player.vbproj"
if (-not (Test-Path -LiteralPath $PlayerProject -PathType Leaf)) {
    throw "FFF.Player project is missing at $PlayerProject."
}
[xml]$PlayerProjectXml = Get-Content -LiteralPath $PlayerProject -Raw
$XmlNamespace = New-Object System.Xml.XmlNamespaceManager($PlayerProjectXml.NameTable)
$XmlNamespace.AddNamespace("msb", "http://schemas.microsoft.com/developer/msbuild/2003")
$ProjectReferences = @($PlayerProjectXml.SelectNodes("//msb:ProjectReference", $XmlNamespace))
if ($ProjectReferences.Count -eq 0) {
    $ProjectReferences = @($PlayerProjectXml.SelectNodes("//ProjectReference"))
}
$LakeUIReference = $ProjectReferences |
    Where-Object { ([string]$_.Include) -match "LakeUI\.vbproj$" } |
    Select-Object -First 1
if ($null -eq $LakeUIReference) {
    throw "FFF.Player.vbproj has no LakeUI ProjectReference."
}
$LakeUIProject = [IO.Path]::GetFullPath((Join-Path (Split-Path -Parent $PlayerProject) ([string]$LakeUIReference.Include)))
if (-not (Test-Path -LiteralPath $LakeUIProject -PathType Leaf)) {
    throw "The LakeUI ProjectReference resolves to a missing project: $LakeUIProject"
}
$Git = Get-GitTool
$LakeUIGitRoot = @(& $Git -C $LakeUIRepo rev-parse --show-toplevel)
if ($LASTEXITCODE -ne 0 -or $LakeUIGitRoot.Count -eq 0) {
    throw "Could not resolve the LakeUI Git repository at $LakeUIRepo."
}
$LakeUIGitRoot = [IO.Path]::GetFullPath(($LakeUIGitRoot | Select-Object -Last 1).Trim())
if (-not $LakeUIGitRoot.Equals($LakeUIRepo, [StringComparison]::OrdinalIgnoreCase)) {
    throw "LakeUI path does not resolve to the locked repository root: expected $LakeUIRepo, got $LakeUIGitRoot."
}
$ReferenceGitRoot = @(& $Git -C (Split-Path -Parent $LakeUIProject) rev-parse --show-toplevel)
if ($LASTEXITCODE -ne 0 -or $ReferenceGitRoot.Count -eq 0) {
    throw "Could not resolve the Git repository used by the LakeUI ProjectReference: $LakeUIProject."
}
$ReferenceGitRoot = [IO.Path]::GetFullPath(($ReferenceGitRoot | Select-Object -Last 1).Trim())
if (-not $ReferenceGitRoot.Equals($LakeUIGitRoot, [StringComparison]::OrdinalIgnoreCase)) {
    throw "LakeUI ProjectReference resolves to a different Git repository: expected $LakeUIGitRoot, got $ReferenceGitRoot."
}
$LakeUIHead = @(& $Git -C $LakeUIRepo rev-parse HEAD)
$actualCommit = if ($LakeUIHead.Count -gt 0) { ($LakeUIHead | Select-Object -Last 1).Trim() } else { "unavailable" }
if ($LASTEXITCODE -ne 0 -or
    -not $actualCommit.Equals([string]$LakeUILock.commit, [StringComparison]::OrdinalIgnoreCase)) {
    throw "LakeUI commit mismatch: expected $($LakeUILock.commit), got $actualCommit."
}
$LakeUIStatus = @(& $Git -C $LakeUIRepo status --porcelain --untracked-files=all)
if ($LASTEXITCODE -ne 0) { throw "Could not inspect the LakeUI work tree at $LakeUIRepo." }
if ($LakeUIStatus.Count -gt 0) {
    throw "LakeUI work tree is not clean at $LakeUIRepo; refusing to build against an unrecorded source tree."
}
$LakeUIVersionOutput = @(& $DotNet msbuild $LakeUIProject -nologo -v:q -getProperty:Version)
if ($LASTEXITCODE -ne 0) { throw "Could not evaluate the LakeUI version from $LakeUIProject." }
$LakeUIVersionValue = $LakeUIVersionOutput | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Select-Object -Last 1
$LakeUIVersion = if ($null -ne $LakeUIVersionValue) { $LakeUIVersionValue.Trim() } else { "" }
if ($LakeUIVersion -ne [string]$LakeUILock.version) {
    throw "LakeUI version mismatch: expected $($LakeUILock.version), got '$LakeUIVersion'."
}

Initialize-NativeDependencies -ProjectRoot $ProjectRoot -Configuration $Configuration `
    -DependencyRoot $NativeDependencyRoot -DependencyWorkRoot $NativeDependencyWorkRoot `
    -VcpkgExe $VcpkgExe -VcpkgSourceRoot $VcpkgRoot `
    -SkipPreparation:$SkipDependencyPreparation -SkipIamf:$SkipIamf

$TfmArgs = @()
if (-not [string]::IsNullOrWhiteSpace($NetTFM)) { $TfmArgs += "-p:NetTFM=$NetTFM" }
$TfmArgs += "-p:NativeDependencyRoot=$NativeDependencyRoot"

Invoke-ProductNativeBuild -MSBuild $MSBuild -ProjectRoot $ProjectRoot -Configuration $Configuration `
    -DependencyRoot $NativeDependencyRoot -SkipIamf:$SkipIamf

& $DotNet build (Join-Path $ProjectRoot "FFF.Player\FFF.Player.vbproj") `
    -c $Configuration --nologo @TfmArgs
if ($LASTEXITCODE -ne 0) { throw "FFF.Player x64 $Configuration build failed." }

if (-not $SkipTests) {
    & $DotNet build (Join-Path $ProjectRoot "FFF.Player.Tests\FFF.Player.Tests.vbproj") `
        -c $Configuration --nologo @TfmArgs
    if ($LASTEXITCODE -ne 0) { throw "FFF.Player.Tests x64 $Configuration build failed." }
}

Write-Host "3FP $Configuration build completed with MSBuild: $MSBuild"
