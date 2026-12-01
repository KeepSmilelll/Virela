param(
    [string]$InnoSetupCompiler
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$DistDir = Join-Path $RepoRoot "dist\Virela"
foreach ($file in @("Virela.exe", "Qt6Core.dll", "platforms\qwindows.dll", "vcruntime140.dll", "qt.conf")) {
    if (-not (Test-Path -LiteralPath (Join-Path $DistDir $file) -PathType Leaf)) {
        throw "Missing $file in $DistDir. Run scripts\build_windows.ps1 first."
    }
}

if (-not $InnoSetupCompiler) {
    $InnoSetupCompiler = (Get-Command ISCC.exe -CommandType Application -ErrorAction SilentlyContinue).Source
}
if (-not $InnoSetupCompiler) {
    $candidates = @(
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
        "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe"
    )
    $InnoSetupCompiler = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
}
if (-not $InnoSetupCompiler -or -not (Test-Path -LiteralPath $InnoSetupCompiler -PathType Leaf)) {
    throw "Inno Setup 6.3 or newer is required. Install Inno Setup 6 or pass -InnoSetupCompiler with the path to ISCC.exe."
}

$app = Get-Item -LiteralPath (Join-Path $DistDir "Virela.exe")
$version = $app.VersionInfo
$appVersion = "{0}.{1}.{2}" -f $version.ProductMajorPart, $version.ProductMinorPart, $version.ProductBuildPart
& $InnoSetupCompiler "/DAppVersion=$appVersion" (Join-Path $PSScriptRoot "Virela.iss")
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
