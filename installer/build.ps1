<#
Builds this plugin's installer for an installed official OBS Studio.

  installer\build.ps1

Writes to installer\output\:
  ChurchStudioUI-Setup-<ver>.exe             (church-studio-ui)
  ChurchStudioMixingConsole-Setup-<ver>.exe  (church-studio-mixing-console)
  <name>-<ver>-source.zip                    the source at HEAD (git archive)
  SHA256SUMS.txt

The version comes from buildspec.json. Needs Inno Setup 6
(winget install JRSoftware.InnoSetup) and the plugin configured once
(cmake --preset windows-x64). The same script is in both plugin repositories.
#>
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$root = Split-Path $here -Parent
$work = Join-Path $here 'work'
$out = Join-Path $here 'output'

$spec = Get-Content (Join-Path $root 'buildspec.json') -Raw | ConvertFrom-Json
$module = $spec.name
$version = $spec.version
$part = @{ 'studio-ui' = 'ui'; 'studio-mixer' = 'mixer' }[$module]
if (-not $part) { throw "unknown plugin $module in buildspec.json" }
$theme = Join-Path $root 'theme\Studio.ovt'

$iscc = @("$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe") |
	Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 not found (winget install JRSoftware.InnoSetup)' }
New-Item -ItemType Directory -Force $out | Out-Null

Write-Host "$module $version"
cmake --build (Join-Path $root 'build_x64') --config Release --parallel | Out-Null
if ($LASTEXITCODE) { throw "$module build failed" }
$stage = Join-Path $work 'stage'
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
cmake --install (Join-Path $root 'build_x64') --config Release --prefix $stage | Out-Null
if ($LASTEXITCODE) { throw "$module install failed" }

# Keep the symbols of every shipped build: crash dumps only resolve against them.
$symbols = Join-Path $work "symbols\$version"
New-Item -ItemType Directory -Force $symbols | Out-Null
Copy-Item (Join-Path $stage "$module\bin\64bit\*") $symbols -Force

$defines = @("/DPart=$part", "/DAppVersion=$version", "/DStage=$stage")
if ($part -eq 'ui') { $defines += "/DTheme=$theme" }
& $iscc /Qp @defines (Join-Path $here 'studio-plugin.iss') | Out-Host
if ($LASTEXITCODE) { throw 'Inno Setup failed' }
$setup = Get-ChildItem $out -Filter "*-Setup-$version.exe" | Sort-Object LastWriteTime | Select-Object -Last 1

# The source of what was built (GPL).
$zip = Join-Path $out "$module-$version-source.zip"
git -C $root archive --format zip --prefix "$module-$version/" -o $zip HEAD
if ($LASTEXITCODE) { throw 'git archive failed (commit first)' }
if (git -C $root status --porcelain) { Write-Warning 'uncommitted changes: the source zip is HEAD, not the working tree' }

$lines = foreach ($f in $setup, (Get-Item $zip)) { '{0}  {1}' -f (Get-FileHash $f.FullName -Algorithm SHA256).Hash.ToLower(), $f.Name }
Set-Content -Path (Join-Path $out 'SHA256SUMS.txt') -Value $lines -Encoding ascii
foreach ($f in $setup, (Get-Item $zip)) { '{0,-48} {1,6:N1} MB' -f $f.Name, ($f.Length / 1MB) }
