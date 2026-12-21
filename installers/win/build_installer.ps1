# Build the Windows installer: CMake Release build of the OFX plugin, then Inno Setup,
# then the command-line tool archive (installers\adr-cli-VERSION-win64.zip) when the
# dirt detection model is at build\models\figue-model.bin.
# Run from the repo root:
#   powershell -ExecutionPolicy Bypass -File installers\win\build_installer.ps1 [-Version 2.0.0] [-NoCuda]
# Needs Visual Studio 2022 (C++), CMake 3.21+, Inno Setup 6 (iscc), and the CUDA
# toolkit unless -NoCuda is given.
param(
    [string]$Version = "2.0.0",
    [switch]$NoCuda
)
$ErrorActionPreference = "Stop"
$root = Resolve-Path (Join-Path $PSScriptRoot "..\..")
$build = Join-Path $root "build\release-win"

$iscc = Get-Command iscc -ErrorAction SilentlyContinue
if (-not $iscc) {
    $candidates = @(
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
        "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe"
    )
    $found = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($found) { $iscc = Get-Item $found } else {
        Write-Host "Inno Setup (iscc) not found. Install from https://jrsoftware.org/isinfo.php" -ForegroundColor Red
        exit 1
    }
}

$cuda = if ($NoCuda) { "OFF" } else { "ON" }
$figue = Join-Path $root "build\models\figue-model.bin"
$ringo = Join-Path $root "build\models\ringo-r23m.bin"
$ringoJson = Join-Path $root "ofx\resources\ringo-r23m.json"
$model = @()
if (Test-Path $figue) { $model += "-DADR_FIGUE_MODEL_FILE=$figue" }
if (Test-Path $ringo) {
    $model += "-DADR_RECOVERY_MODEL_FILE=$ringo"
    $model += "-DADR_RECOVERY_MODEL_JSON=$ringoJson"
}
cmake -S $root -B $build -G "Visual Studio 17 2022" -A x64 "-DADR_WITH_CUDA=$cuda" -DADR_WITH_OPENCL=ON @model
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cmake --build $build --config Release --parallel
if ($LASTEXITCODE) { exit $LASTEXITCODE }

$bundle = Join-Path $build "AdvancedDirtRemoval.ofx.bundle"
if (-not (Test-Path (Join-Path $bundle "Contents\Win64\AdvancedDirtRemoval.ofx"))) {
    Write-Host "Plugin not found in $bundle" -ForegroundColor Red
    exit 1
}
$path = if ($iscc.Source) { $iscc.Source } else { $iscc.FullName }
& $path "/DMyAppVersion=$Version" "/DBundleDir=$bundle" (Join-Path $PSScriptRoot "AdvancedDirtRemoval.iss")
if ($LASTEXITCODE) { exit $LASTEXITCODE }

$cli = Join-Path $build "cli\Release\adr.exe"
$res = Join-Path $bundle "Contents\Resources"
if ((Test-Path $cli) -and (Test-Path (Join-Path $res "figue-model.bin"))) {
    $python = Get-Command python -ErrorAction SilentlyContinue
    $pyArgs = @()
    if (-not $python) { $python = Get-Command py -ErrorAction Stop; $pyArgs = @("-3") }
    $out = Join-Path $root "installers"
    Remove-Item (Join-Path $out "adr-cli-$Version-win64.zip") -ErrorAction SilentlyContinue
    & $python.Source @pyArgs (Join-Path $root "tools\package_cli.py") --version $Version --platform win64 `
        --program $cli --recovery-model (Join-Path $res "recovery-model.bin") `
        --dirt-model (Join-Path $res "figue-model.bin") --output-dir $out
    exit $LASTEXITCODE
}
Write-Host "Command-line tool archive skipped: needs $cli and the dirt detection model in the bundle" -ForegroundColor Yellow
exit 0
