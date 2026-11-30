<#
.SYNOPSIS
  Builds a release: a clean Release build, the staged program folder, the
  Inno Setup installer and its SHA-256, a portable Windows-x64 zip (with
  recomplauncher.json, for RecompLauncher), and (with -Publish) a GitHub release.

.DESCRIPTION
  The version is the one in CMakeLists.txt (project(... VERSION x.y.z)); bump
  it there first. The launcher of every installed copy compares its own
  version with the latest GitHub release's tag (vX.Y.Z) and offers the
  release's *-setup.exe asset as the update.

  Needs: CMake, Ninja, clang (as for a normal build), the recompiled sources in
  build/gen (py tools/setup.py <cue>), Inno Setup 6, and for -Publish the
  GitHub CLI (gh), logged in with push access to the repository.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\release.ps1
  powershell -ExecutionPolicy Bypass -File tools\release.ps1 -Publish -Notes notes.md
#>
param(
    [switch]$NoHd,          # leave out the hd artwork folder (included by default, from -HdDir)
    [string]$HdDir = "",    # default: build\bin\hd
    [switch]$Publish,       # create the GitHub release and upload the setup
    [switch]$Draft,         # with -Publish: as a draft
    [string]$Notes = "",    # release notes file (Markdown); default: generated from commits
    [string]$Repo = ""      # owner/name; default: DD2_UPDATE_REPO from CMakeLists.txt
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

function Step($m) { Write-Host "==> $m" -ForegroundColor Cyan }

$cm = Get-Content "$root\CMakeLists.txt" -Raw
$m = [regex]::Match($cm, 'project\(dd2recomp VERSION ([0-9]+\.[0-9]+\.[0-9]+)')
if (-not $m.Success) { throw "No project(dd2recomp VERSION x.y.z) in CMakeLists.txt" }
$ver = $m.Groups[1].Value
if (-not $Repo) {
    $r = [regex]::Match($cm, 'set\(DD2_UPDATE_REPO "([^"]+)"')
    if ($r.Success) { $Repo = $r.Groups[1].Value }
}
if ($Repo -notmatch '^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$') { throw "Repository '$Repo' is not owner/name" }
Write-Host "Destruction Derby 2 - Recompiled $ver  ($Repo)"

# ---- build
$bld = "$root\build\release"
Step "Configuring $bld"
cmake -G Ninja -S $root -B $bld -DCMAKE_BUILD_TYPE=Release "-DDD2_VERSION_SUFFIX=" "-DDD2_UPDATE_REPO=$Repo" | Out-Null
if ($LASTEXITCODE) { throw "cmake failed" }
Step "Building"
ninja -C $bld dd2recomp
if ($LASTEXITCODE) { throw "build failed" }
$exe = "$bld\dd2recomp.exe"
$pv = (Get-Item $exe).VersionInfo.ProductVersion
if ($pv -ne $ver) { throw "Built exe reports version '$pv', expected $ver" }

# ---- stage
$stage = "$root\build\stage"
Step "Staging $stage"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory $stage | Out-Null
Copy-Item $exe $stage
Copy-Item "$root\installer\README.txt" $stage
Copy-Item "$root\recomplauncher.json" $stage   # RecompLauncher reads it from beside the exe
if (-not $NoHd) {
    if (-not $HdDir) { $HdDir = "$root\build\bin\hd" }
    if (-not (Test-Path "$HdDir\*.png")) { throw "No hd artwork in $HdDir (make it with tools/hd_art.py, or pass -NoHd)" }
    New-Item -ItemType Directory "$stage\hd" | Out-Null
    Copy-Item "$HdDir\*" "$stage\hd" -Recurse
    $n = (Get-ChildItem "$stage\hd" -File -Recurse).Count
    Write-Host "  hd artwork: $n files"
}

# ---- installer
$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe",
          "$env:ProgramFiles\Inno Setup 6\ISCC.exe") | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw "Inno Setup 6 not found (winget install JRSoftware.InnoSetup)" }
$dist = "$root\build\dist"
New-Item -ItemType Directory -Force $dist | Out-Null
Step "Compiling the installer"
& $iscc /Q "/DAppVersion=$ver" "/DStageDir=$stage" "/DOutputDir=$dist" "/DRepo=$Repo" "$root\installer\dd2recomp.iss"
if ($LASTEXITCODE) { throw "ISCC failed" }
$setup = "$dist\dd2recomp-$ver-setup.exe"
$hash = (Get-FileHash -Algorithm SHA256 $setup).Hash.ToLower()
"$hash  dd2recomp-$ver-setup.exe" | Set-Content -Encoding ascii "$setup.sha256"
$mb = [math]::Round((Get-Item $setup).Length / 1MB, 1)
Write-Host ""
Write-Host "Installer: $setup ($mb MB)" -ForegroundColor Green
Write-Host "SHA-256:   $hash"

# ---- portable zip (what RecompLauncher installs; recomplauncher.json at the top, next to the exe)
$zip = "$dist\dd2recomp-$ver-Windows-x64.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
Step "Packing $zip"
# entry by entry, with / in the paths (Compress-Archive in Windows PowerShell writes \)
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$za = [IO.Compression.ZipFile]::Open($zip, 'Create')
try {
    Get-ChildItem $stage -File -Recurse | ForEach-Object {
        $name = $_.FullName.Substring($stage.Length + 1).Replace('\', '/')
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($za, $_.FullName, $name, 'Optimal') | Out-Null
    }
} finally { $za.Dispose() }
$mb = [math]::Round((Get-Item $zip).Length / 1MB, 1)
Write-Host "Zip:       $zip ($mb MB)" -ForegroundColor Green

# ---- publish
$tag = "v$ver"
$args = @("release", "create", $tag, $setup, "$setup.sha256", $zip, "--repo", $Repo, "--title", "Destruction Derby 2 - Recompiled $ver")
if ($Notes) { $args += @("--notes-file", $Notes) } else { $args += "--generate-notes" }
if ($Draft) { $args += "--draft" }
if ($Publish) {
    Step "Publishing $tag to github.com/$Repo"
    & gh @args
    if ($LASTEXITCODE) { throw "gh release create failed" }
} else {
    Write-Host ""
    Write-Host "Not published. To publish this build:"
    Write-Host ("  gh " + (($args | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) -join ' '))
}
