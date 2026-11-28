<#
Builds Studio Mixer's release files for an official OBS Studio.

  installer\build.ps1

Writes to installer\output\:
  StudioMixer-Setup-<ver>.exe          the installer (installed OBS)
  StudioMixer-<ver>-windows-x64.zip    the plugin folder, for a manual or
                                       portable-OBS install (INSTALL.txt inside)
  studio-mixer-<ver>-source.zip        the source at HEAD (git archive)
  SHA256SUMS.txt

The version comes from buildspec.json. It refuses uncommitted changes: the
source zip is HEAD, and it must be the source of what was built (GPL).
-AllowDirty builds anyway, for tests only (never release that). Needs Inno Setup 6
(winget install JRSoftware.InnoSetup) and the plugin configured once
(cmake --preset windows-x64).
#>
param([switch]$AllowDirty)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = Split-Path $here -Parent
$work = Join-Path $here 'work'
$out = Join-Path $here 'output'

$spec = Get-Content (Join-Path $root 'buildspec.json') -Raw | ConvertFrom-Json
$module = $spec.name
$version = $spec.version
if ($module -ne 'studio-mixer') { throw "unexpected plugin $module in buildspec.json" }

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe") |
	Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 not found (winget install JRSoftware.InnoSetup)' }
New-Item -ItemType Directory -Force $out | Out-Null

if ((git -C $root status --porcelain) -and -not $AllowDirty) { throw 'uncommitted changes: commit first (the source zip must match the build), or -AllowDirty for a test build' }
Write-Host "$module $version"
cmake --build (Join-Path $root 'build_x64') --config Release --parallel | Out-Null
if ($LASTEXITCODE) { throw "$module build failed" }
$stage = Join-Path $work 'stage'
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
cmake --install (Join-Path $root 'build_x64') --config Release --prefix $stage | Out-Null
if ($LASTEXITCODE) { throw "$module install failed" }

# Auto Mix's own Python (3.12 embeddable + numpy + scipy) beside the tools, so Autopilot and Copilot work on a PC
# with no Python. The official files are fetched once into installerendor (git-ignored) and checked against the
# hashes pinned in stage-python.py.
$vendor = Join-Path $here 'vendor'
$embed = Join-Path $vendor 'python-3.12.10-embed-amd64.zip'
if (-not (Test-Path $embed)) {
	New-Item -ItemType Directory -Force $vendor | Out-Null
	Invoke-WebRequest 'https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip' -OutFile $embed -UseBasicParsing
}
if (-not (Get-ChildItem (Join-Path $vendor 'wheels') -Filter *.whl -ErrorAction SilentlyContinue)) {
	py -3.12 -m pip download numpy==2.5.5 scipy==1.18.1 --only-binary=:all: --platform win_amd64 --python-version 3.12 --implementation cp -d (Join-Path $vendor 'wheels') -q
	if ($LASTEXITCODE) { throw 'downloading numpy and scipy failed' }
}
py -3 (Join-Path $here 'stage-python.py') $vendor (Join-Path $stage "$module\data\python")
if ($LASTEXITCODE) { throw 'staging Python failed' }

# Keep the symbols of every shipped build: crash dumps only resolve against them.
$symbols = Join-Path $work "symbols\$version"
New-Item -ItemType Directory -Force $symbols | Out-Null
Copy-Item (Join-Path $stage "$module\bin\64bit\*") $symbols -Force

& $iscc /Qp "/DAppVersion=$version" "/DStage=$stage" (Join-Path $here 'studio-plugin.iss') | Out-Host
if ($LASTEXITCODE) { throw 'Inno Setup failed' }
$setup = Get-Item (Join-Path $out "StudioMixer-Setup-$version.exe")

# The plugin folder as a zip, without symbols, with how to install it by hand.
$zipStage = Join-Path $work 'zip'
Remove-Item $zipStage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $zipStage | Out-Null
robocopy (Join-Path $stage $module) (Join-Path $zipStage $module) /E /XF *.pdb /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw 'copying the plugin folder failed' }
Copy-Item (Join-Path $root 'LICENSE-GPL-3.0.txt') $zipStage
$install = @"
Studio Mixer $version for OBS Studio 31.1 or newer, Windows x64
$($spec.website)

Close OBS first.

Installed OBS (obsproject.com installer or Steam):
  Copy the studio-mixer folder into
    C:\ProgramData\obs-studio\plugins\
  so that this file exists:
    C:\ProgramData\obs-studio\plugins\studio-mixer\bin\64bit\studio-mixer.dll

Portable OBS (the zip from obsproject.com):
  Copy studio-mixer\bin\64bit\studio-mixer.dll  into  <OBS>\obs-plugins\64bit\
  Copy the contents of studio-mixer\data\        into  <OBS>\data\obs-plugins\studio-mixer\

Start OBS and open Tools > Studio Mixer (Sound Desk).
To remove it, delete the same files. Your presets stay in
  %APPDATA%\obs-studio\plugin_config\studio-mixer\

Licence: GPLv3 (LICENSE-GPL-3.0.txt). The source is on the website above.
"@
[IO.File]::WriteAllText((Join-Path $zipStage 'INSTALL.txt'), ($install -replace "`r?`n", "`r`n"), (New-Object Text.UTF8Encoding $false))
$pluginZip = Join-Path $out "StudioMixer-$version-windows-x64.zip"
Remove-Item $pluginZip -Force -ErrorAction SilentlyContinue
# Windows' tar (bsdtar) writes / in entry names; PowerShell 5.1's
# Compress-Archive writes \, which other unzip tools turn into file names.
tar.exe -a -c -f $pluginZip -C $zipStage studio-mixer INSTALL.txt LICENSE-GPL-3.0.txt
if ($LASTEXITCODE) { throw 'making the plugin zip failed' }

# The source of what was built (GPL).
$zip = Join-Path $out "$module-$version-source.zip"
git -C $root archive --format zip --prefix "$module-$version/" -o $zip HEAD
if ($LASTEXITCODE) { throw 'git archive failed (commit first)' }
if (git -C $root status --porcelain) { Write-Warning 'TEST BUILD: uncommitted changes, the source zip is HEAD, not the working tree' }

$files = $setup, (Get-Item $pluginZip), (Get-Item $zip)
$lines = foreach ($f in $files) { '{0}  {1}' -f (Get-FileHash $f.FullName -Algorithm SHA256).Hash.ToLower(), $f.Name }
Set-Content -Path (Join-Path $out 'SHA256SUMS.txt') -Value $lines -Encoding ascii
foreach ($f in $files) { '{0,-48} {1,6:N1} MB' -f $f.Name, ($f.Length / 1MB) }
