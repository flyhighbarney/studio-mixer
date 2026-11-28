<#
Studio Mixer: builds and runs the offline UI tests (tests/ui/ui-test.cpp) with MSVC and the Qt of .deps.
No OBS and no CMake reconfigure: only Qt Core and Gui and three source files of the plug-in are compiled.

  tests\ui\build.ps1 [-Out <folder>] [-Sheet <contact-sheet.png>] [-NoRun]

Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
#>
param(
	[string]$Out = (Join-Path $env:TEMP 'sm-ui-test'),
	[string]$Sheet = '',
	[switch]$NoRun
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$qt = Join-Path $repo '.deps\obs-deps-qt6-2025-07-11-x64'
$libobs = Join-Path $repo '.deps\obs-studio-31.1.1\libobs'
$vcvars = 'C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat'
New-Item -ItemType Directory -Force $Out | Out-Null
# libobs's headers want obsconfig.h, which the build generates: an empty one is enough here.
$stub = Join-Path $Out 'stub'
New-Item -ItemType Directory -Force $stub | Out-Null
Set-Content -Path (Join-Path $stub 'obsconfig.h') -Value '#pragma once'
$src = @(
	(Join-Path $PSScriptRoot 'ui-test.cpp'),
	(Join-Path $repo 'src\analysis\roles.cpp'),
	(Join-Path $repo 'src\console\role-icons.cpp')
)
$inc = @($stub, "$qt\include", "$qt\include\QtCore", "$qt\include\QtGui", $libobs, (Join-Path $repo '.deps\obs-deps-2025-07-11-x64\include'))
$incFlags = ($inc | ForEach-Object { "/I`"$_`"" }) -join ' '
$sources = ($src | ForEach-Object { "`"$_`"" }) -join ' '
$cmd = "`"$vcvars`" >nul && cl /nologo /std:c++17 /EHsc /O2 /W3 /Zc:__cplusplus /permissive- /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX $incFlags $sources /Fo`"$Out\\`" /Fe`"$Out\ui-test.exe`" /link /LIBPATH:`"$qt\lib`" Qt6Core.lib Qt6Gui.lib /SUBSYSTEM:CONSOLE"
$ErrorActionPreference = 'Continue'
cmd /c $cmd
$ErrorActionPreference = 'Stop'
if ($LASTEXITCODE -ne 0) { throw 'compile failed' }
if ($NoRun) { return }
$env:PATH = "$qt\bin;$env:PATH"
$env:QT_PLUGIN_PATH = "$qt\plugins"
if ($Sheet) { & "$Out\ui-test.exe" $Sheet } else { & "$Out\ui-test.exe" }
exit $LASTEXITCODE
