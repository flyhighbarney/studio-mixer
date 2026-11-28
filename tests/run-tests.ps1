<#
Bug tests for Studio Mixer (the Sound Desk): the installer, loading in OBS,
the audio path, effect / rack / desk presets, bad preset files, and keeping
things across restarts and reinstalls.

  tests\run-tests.ps1 [-Setup <StudioMixer-Setup-x.y.z.exe>]
                      [-OldSetup <an older setup, for the upgrade test>]
                      [-ObsDir 'C:\Program Files\obs-studio'] [-Rig <folder>]
                      [-ChurchControl <church-control plugin folder>] [-Keep]

Everything runs in a portable copy of the official OBS in -Rig (a temporary
folder by default), with the plugin installed there by the real setup
(/CURRENTUSER /DIR), so the OBS installed on this PC, its plugins and its
settings are never used. OBS's updater is off in the copy: its "New update
available" box would block closing. The desk is driven through obs-websocket
(vendor "studio-mixer" requests) and measured with OBS's own meters.

One line per case (PASS / FAIL / SKIP), a summary, exit code 1 on any FAIL.
Never run it while an OBS is open: it refuses.
#>
param(
	[string]$Setup = '',
	[string]$OldSetup = '',
	[string]$ObsDir = 'C:\Program Files\obs-studio',
	[string]$Rig = (Join-Path $env:TEMP 'studio-mixer-tests'),
	[string]$ChurchControl = 'C:\ProgramData\obs-studio\plugins\church-control',
	[int]$Port = 4473,
	[switch]$Keep
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
$version = (Get-Content (Join-Path $repo 'buildspec.json') -Raw | ConvertFrom-Json).version
if (-not $Setup) { $Setup = Join-Path $repo "installer\output\StudioMixer-Setup-$version.exe" }
if (-not $OldSetup) { $OldSetup = Join-Path $repo 'installer\output\ChurchStudioMixingConsole-Setup-1.0.0.exe' }
if (-not (Test-Path $Setup)) { throw "no setup at $Setup (installer\build.ps1 makes it)" }
if (Get-Process obs64 -ErrorAction SilentlyContinue) { throw 'An OBS is open. Close it first.' }

$obs = Join-Path $Rig 'obs'
$bin = Join-Path $obs 'bin\64bit'
$cfg = Join-Path $obs 'config\obs-studio'
$plugins = Join-Path $Rig 'plugins'
$pdata = Join-Path $Rig 'pdata'
$mixerDir = Join-Path $plugins 'studio-mixer'
$presetDir = Join-Path $cfg 'plugin_config\studio-mixer\presets'

# ------------------------------------------------------------------ results

$script:results = New-Object Collections.Generic.List[object]
function Report([string]$id, [string]$what, [string]$state, [string]$note = '') {
	$script:results.Add([pscustomobject]@{ Id = $id; What = $what; State = $state; Note = $note })
	$colour = @{ PASS = 'Green'; FAIL = 'Red'; SKIP = 'Yellow' }[$state]
	Write-Host ('{0,-4} {1,-5} {2}{3}' -f $id, $state, $what, $(if ($note) { "  ($note)" } else { '' })) -ForegroundColor $colour
}
# Runs a check: true passes, a string fails with that note, an exception fails.
function Check([string]$id, [string]$what, [scriptblock]$test) {
	try {
		$r = & $test
		if ($r -is [array]) { $r = $r[-1] }
		if ($r -eq $true) { Report $id $what 'PASS' }
		elseif ($r -is [string] -and $r.StartsWith('SKIP')) { Report $id $what 'SKIP' $r.Substring(4).Trim(': ') }
		else { Report $id $what 'FAIL' "$r" }
	} catch { Report $id $what 'FAIL' $_.Exception.Message }
}
function Near([double]$a, [double]$b, [double]$tol) { [Math]::Abs($a - $b) -le $tol }

# ------------------------------------------------------------------ the rig

function New-Rig {
	if (Test-Path $Rig) { Remove-Item $Rig -Recurse -Force }
	New-Item -ItemType Directory -Force $plugins, $pdata | Out-Null
	robocopy $ObsDir $obs /E /XF uninstall.exe /XD config /NFL /NDL /NJH /NJS /NP | Out-Null
	if ($LASTEXITCODE -ge 8) { throw "copying OBS failed ($LASTEXITCODE)" }
	Set-Content (Join-Path $obs 'portable_mode.txt') '' -NoNewline
	Set-Content (Join-Path $obs 'disable_updater.txt') '' -NoNewline
}

function Install-Setup([string]$exe, [string]$log) {
	$p = Start-Process $exe -ArgumentList '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/CURRENTUSER',
		"/DIR=`"$mixerDir`"", "/CONFIGDIR=`"$cfg`"", "/LOG=`"$log`"" -Wait -PassThru
	$p.ExitCode
}

function Uninstall-Mixer {
	$un = Join-Path $mixerDir 'unins000.exe'
	if (-not (Test-Path $un)) { return -1 }
	$p = Start-Process $un -ArgumentList '/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART' -Wait -PassThru
	# The uninstaller runs a copy of itself from %TEMP%: wait for the files to go.
	for ($i = 0; $i -lt 40 -and (Test-Path (Join-Path $mixerDir 'bin')); $i++) { Start-Sleep -Milliseconds 500 }
	$p.ExitCode
}

# Fresh settings (unless -Keep): no wizard, a scene collection with one empty
# scene (and whatever modules are given), obs-websocket on without a password,
# the Sound Desk's interface off so first start picks nothing.
function Write-Config([hashtable]$modules = @{}, [switch]$AutoInterface) {
	foreach ($d in 'basic\scenes', 'plugin_config\obs-websocket') { New-Item -ItemType Directory -Force (Join-Path $cfg $d) | Out-Null }
	$ini = "[General]`r`nFirstRun=true`r`n[Basic]`r`nSceneCollection=Test`r`nSceneCollectionFile=Test`r`n[StudioMixer]`r`nConsoleWindow=open`r`n"
	if (-not $AutoInterface) { $ini += "Driver=none`r`n" }
	[IO.File]::WriteAllText((Join-Path $cfg 'user.ini'), $ini, (New-Object Text.UTF8Encoding $true))
	$scene = @{ name = 'Scene'; uuid = [guid]::NewGuid().ToString(); id = 'scene'; versioned_id = 'scene'
		settings = @{ id_counter = 0; custom_size = $false; items = @() }; mixers = 0; enabled = $true; muted = $false; volume = 1 }
	$collection = [ordered]@{ name = 'Test'; current_scene = 'Scene'; current_program_scene = 'Scene'
		scene_order = @(@{ name = 'Scene' }); sources = @($scene); groups = @(); transitions = @()
		current_transition = 'Fade'; transition_duration = 300; modules = $modules }
	[IO.File]::WriteAllText((Join-Path $cfg 'basic\scenes\Test.json'), ($collection | ConvertTo-Json -Depth 30), (New-Object Text.UTF8Encoding $false))
	$ws = @{ first_load = $false; server_enabled = $true; server_port = $Port; alerts_enabled = $false; auth_required = $false; server_password = '' }
	[IO.File]::WriteAllText((Join-Path $cfg 'plugin_config\obs-websocket\config.json'), ($ws | ConvertTo-Json), (New-Object Text.UTF8Encoding $false))
}

function Link-PluginData {
	foreach ($j in Get-ChildItem $pdata -Directory -ErrorAction SilentlyContinue) { cmd /c rmdir "$($j.FullName)" | Out-Null }
	foreach ($m in Get-ChildItem $plugins -Directory) {
		$data = Join-Path $m.FullName 'data'
		if (Test-Path $data) { New-Item -ItemType Junction -Path (Join-Path $pdata $m.Name) -Target $data | Out-Null }
	}
}

Add-Type @'
using System; using System.Text; using System.Runtime.InteropServices;
public static class TestWin { delegate bool CB(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] static extern bool EnumWindows(CB cb, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static IntPtr MainWindow(uint pid) { IntPtr found = IntPtr.Zero; EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h)) { var sb = new StringBuilder(256); GetWindowText(h, sb, 256); if (sb.ToString().StartsWith("OBS ")) { found = h; return false; } } return true; }, IntPtr.Zero); return found; }
  public static string Titles(uint pid) { var all = new StringBuilder(); EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h)) { var sb = new StringBuilder(256); GetWindowText(h, sb, 256); all.Append("[" + sb + "] "); } return true; }, IntPtr.Zero); return all.ToString(); } }
'@

$script:proc = $null
function Start-Obs([switch]$NoPlugins) {
	$script:noPlugins = [bool]$NoPlugins
	Link-PluginData
	$env:OBS_PLUGINS_PATH = if ($NoPlugins) { Join-Path $Rig 'none\%module%' } else { "$plugins\%module%\bin\64bit" }
	$env:OBS_PLUGINS_DATA_PATH = $pdata
	# OBS 33 reads the bin\64bit + data layout from these instead.
	$env:OBS_LEGACY_PLUGINS_PATH = $env:OBS_PLUGINS_PATH
	$env:OBS_LEGACY_PLUGINS_DATA_PATH = $pdata
	$script:proc = Start-Process (Join-Path $bin 'obs64.exe') -WorkingDirectory $bin -ArgumentList '--disable-missing-files-check' -PassThru
	for ($i = 0; $i -lt 60; $i++) {
		Start-Sleep -Milliseconds 500
		if ($script:proc.HasExited) { throw "OBS exited at start (code $($script:proc.ExitCode))" }
		if ([TestWin]::MainWindow([uint32]$script:proc.Id) -ne [IntPtr]::Zero) { break }
	}
	Connect-Ws
}

# Closes OBS as a person would (WM_CLOSE to its main window). The exit code;
# -1 when it had to be stopped (and why, in $script:hang).
function Stop-Obs {
	Disconnect-Ws
	$script:hang = ''
	if (-not $script:proc -or $script:proc.HasExited) { return $script:proc.ExitCode }
	$h = [TestWin]::MainWindow([uint32]$script:proc.Id)
	[void][TestWin]::PostMessage($h, 0x10, [IntPtr]::Zero, [IntPtr]::Zero)
	if (-not $script:proc.WaitForExit(40000)) {
		$script:hang = 'still open after 40 s; windows: ' + [TestWin]::Titles([uint32]$script:proc.Id)
		$script:proc.Kill(); [void]$script:proc.WaitForExit(10000)
		return -1
	}
	$script:proc.ExitCode
}

function Last-Log { Get-ChildItem (Join-Path $cfg 'logs') -ErrorAction SilentlyContinue | Sort-Object LastWriteTime | Select-Object -Last 1 }
function Leaks($log) {
	$m = Select-String $log.FullName -Pattern 'Number of memory leaks: (\d+)' | Select-Object -Last 1
	if ($m) { [int]$m.Matches[0].Groups[1].Value } else { -1 }
}

# ------------------------------------------------------------------ obs-websocket

$script:ws = $null
$script:reqId = 0
$script:meters = @{}
$none = [Threading.CancellationToken]::None
function Connect-Ws {
	$deadline = (Get-Date).AddSeconds(30)
	while ($true) {
		try {
			$script:ws = New-Object Net.WebSockets.ClientWebSocket
			$script:ws.Options.AddSubProtocol('obswebsocket.json')
			$null = $script:ws.ConnectAsync([Uri]"ws://127.0.0.1:$Port", $none).GetAwaiter().GetResult()
			break
		} catch { if ((Get-Date) -gt $deadline) { throw 'obs-websocket did not answer' }; Start-Sleep 1 }
	}
	$null = Receive-Msg 15
	Send-Msg @{ op = 1; d = @{ rpcVersion = 1; eventSubscriptions = 65536 } }   # InputVolumeMeters only
	$null = Receive-Msg 15
	# The desk starts once OBS has loaded the collection.
	if ($script:noPlugins) { return }
	for ($i = 0; $i -lt 30; $i++) { if ((Vendor 'GetDesk').ok) { break }; Start-Sleep -Milliseconds 500 }
}
function Disconnect-Ws {
	if ($script:ws -and $script:ws.State -eq 'Open') {
		try { $null = $script:ws.CloseAsync([Net.WebSockets.WebSocketCloseStatus]::NormalClosure, 'done', $none).GetAwaiter().GetResult() } catch {}
	}
	$script:ws = $null
}
function Send-Msg($obj) {
	$bytes = [Text.Encoding]::UTF8.GetBytes(($obj | ConvertTo-Json -Depth 40 -Compress))
	$null = $script:ws.SendAsync((New-Object ArraySegment[byte] -ArgumentList (, $bytes)), [Net.WebSockets.WebSocketMessageType]::Text, $true, $none).GetAwaiter().GetResult()
}
function Receive-Msg([int]$seconds) {
	$cts = New-Object Threading.CancellationTokenSource ([TimeSpan]::FromSeconds($seconds))
	$buf = New-Object byte[] 1048576
	$ms = New-Object IO.MemoryStream
	do {
		$r = $script:ws.ReceiveAsync((New-Object ArraySegment[byte] -ArgumentList (, $buf)), $cts.Token).GetAwaiter().GetResult()
		$ms.Write($buf, 0, $r.Count)
	} until ($r.EndOfMessage)
	$m = [Text.Encoding]::UTF8.GetString($ms.ToArray()) | ConvertFrom-Json
	if ($m.op -eq 5 -and $m.d.eventType -eq 'InputVolumeMeters') {
		foreach ($i in $m.d.eventData.inputs) {
			if (-not $script:meters.ContainsKey($i.inputName)) { $script:meters[$i.inputName] = New-Object Collections.Generic.List[double] }
			foreach ($ch in $i.inputLevelsMul) { $script:meters[$i.inputName].Add([double]$ch[1]) }
		}
	}
	$m
}
# An OBS request; its responseData (with .status from requestStatus).
function Obs([string]$type, $data = @{}) {
	$id = "r$((++$script:reqId))"
	Send-Msg @{ op = 6; d = @{ requestType = $type; requestId = $id; requestData = $data } }
	while ($true) {
		$m = Receive-Msg 20
		if ($m.op -eq 7 -and $m.d.requestId -eq $id) {
			$out = if ($m.d.responseData) { $m.d.responseData } else { [pscustomobject]@{} }
			$out | Add-Member -NotePropertyName status -NotePropertyValue $m.d.requestStatus -Force
			return $out
		}
	}
}
# A studio-mixer request; its answer ({ok, error, …}).
function Vendor([string]$type, $data = @{}) {
	$r = Obs 'CallVendorRequest' @{ vendorName = 'studio-mixer'; requestType = $type; requestData = $data }
	if (-not $r.status.result) { return [pscustomobject]@{ ok = $false; error = "obs-websocket: $($r.status.comment)" } }
	$r.responseData
}
# Peak dBFS of an audio source over a few seconds, after letting it settle.
function Peak([string]$name, [double]$seconds = 2, [double]$settle = 1.5) {
	$end = (Get-Date).AddSeconds($settle)
	while ((Get-Date) -lt $end) { $null = Receive-Msg 5 }
	$script:meters = @{}
	$end = (Get-Date).AddSeconds($seconds)
	while ((Get-Date) -lt $end) { $null = Receive-Msg 5 }
	$v = @($script:meters[$name] | Where-Object { $_ -gt 0 })
	if ($v.Count -eq 0) { return [pscustomobject]@{ min = -999; max = -999 } }
	$db = $v | ForEach-Object { 20 * [Math]::Log10($_) }
	[pscustomobject]@{ min = ($db | Measure-Object -Minimum).Minimum; max = ($db | Measure-Object -Maximum).Maximum }
}
# OBS's sources for the desk's outs, in order of the desk's outs.
function Out-Sources {
	$list = Obs 'GetInputList' @{ inputKind = 'studio_mixer_out' }
	$byId = @{}
	foreach ($i in $list.inputs) { $s = Obs 'GetInputSettings' @{ inputUuid = $i.inputUuid }; $byId[$s.inputSettings.console_out_id] = $i }
	$desk = (Vendor 'GetDesk').desk
	foreach ($o in $desk.outs) { $byId[$o.id] }
}
function Master-Name { (Out-Sources | Select-Object -First 1).inputName }

# ------------------------------------------------------------------ desks

function Dev([string]$type, [hashtable]$params = @{}, [bool]$on = $true) { [ordered]@{ type = $type; on = $on; params = $params } }
function Strip([string]$name, [object[]]$devices = @(), $in = $null, [double]$volume = 0) {
	$s = [ordered]@{ id = ''; name = $name; color = '#4d9dff'; volume = $volume; pan = 0; mute = $false; solo = $false; out = 0
		sends = @(@{ db = -70 }, @{ db = -70 }, @{ db = -70 }, @{ db = -70 }); devices = @($devices) }
	if ($in) { $s.input = $in }
	$s
}
$tone = [ordered]@{ type = 4; device = ''; label = 'Test tone'; channels = 0 }
function Desk([object[]]$tracks, [object[]]$returns = @(), [object[]]$outs = @((Strip 'Master'))) {
	[ordered]@{ version = 1; tracks = @($tracks); returns = @($returns); outs = @($outs) }
}
$eq9 = { Dev 'eq8' @{ a5_freq = 1000; a5_gain = 9; a5_q = 0.71 } }
$comp2 = { Dev 'compressor' @{ ratio = 2 } }
function Set-Desk($desk) { Vendor 'SetDesk' @{ desk = $desk } }
# The desk without ids, as text, to compare two desks.
function Plain($desk) {
	$copy = $desk | ConvertTo-Json -Depth 40 | ConvertFrom-Json
	foreach ($k in 'tracks', 'returns', 'outs') { foreach ($s in @($copy.$k)) { if ($s) { $s.id = '' } } }
	# A counter of structure changes (1.3): it moves on every load, it isn't part of the desk.
	if ($copy.PSObject.Properties['structureRevision']) { $copy.structureRevision = 0 }
	$copy | ConvertTo-Json -Depth 40 -Compress
}
function Write-Preset([string]$kind, [string]$file, [string]$text) {
	$dir = Join-Path $presetDir $kind
	New-Item -ItemType Directory -Force $dir | Out-Null
	[IO.File]::WriteAllText((Join-Path $dir $file), $text, (New-Object Text.UTF8Encoding $false))
}

# ================================================================== tests

Write-Host "Studio Mixer $version tests: $Setup" -ForegroundColor Cyan
Write-Host "OBS: $ObsDir   rig: $Rig"
New-Rig

# ---- baseline: plain OBS with no plugins, for the leak count. Its first
# run counts one more than later ones (first-run setup), so the second.
Write-Config
$baseLeaks = @()
foreach ($run in 1, 2) {
	Start-Obs -NoPlugins
	$obsVersion = (Obs 'GetVersion').obsVersion
	$code = Stop-Obs
	$baseLeaks += Leaks (Last-Log)
}
Write-Host "plain OBS $obsVersion : exit $code, leaks $($baseLeaks -join ' then ')" -ForegroundColor DarkGray
$baseLeaks = $baseLeaks[-1]

# ---- I: install
if (Test-Path $OldSetup) {
	Check 'I0' 'older setup installs (for the upgrade test)' { (Install-Setup $OldSetup (Join-Path $Rig 'setup-old.log')) -eq 0 }
	Write-Config @{ studio_mixer = (Desk @((Strip 'Old track' @((& $eq9)) $tone))) }
	Start-Obs
	$null = Stop-Obs
}
Check 'I1' 'setup installs silently, every file in place' {
	$code = Install-Setup $Setup (Join-Path $Rig 'setup.log')
	if ($code -ne 0) { return "exit $code" }
	$missing = 'bin\64bit\studio-mixer.dll', 'data\locale\en-US.ini', 'data\fonts\Onest.ttf', 'unins000.exe' | Where-Object { -not (Test-Path (Join-Path $mixerDir $_)) }
	if ($missing) { return "missing: $($missing -join ', ')" }
	$true
}
Check 'I2' 'setup refuses while OBS runs (OBSStudioCore mutex held)' {
	$dll = Join-Path $mixerDir 'bin\64bit\studio-mixer.dll'
	$before = (Get-Item $dll).LastWriteTimeUtc
	$mutex = New-Object Threading.Mutex($true, 'OBSStudioCore')
	try { $code = Install-Setup $Setup (Join-Path $Rig 'setup-mutex.log') } finally { $mutex.ReleaseMutex(); $mutex.Dispose() }
	if ($code -eq 0) { return 'setup went ahead (exit 0)' }
	if ((Get-Item $dll).LastWriteTimeUtc -ne $before) { return 'the plugin was replaced' }
	$true
}

# ---- L: load
Start-Obs
$desk0 = Vendor 'GetDesk'
if (Test-Path $OldSetup) {
	Check 'I3' 'upgrade from 1.0.0 keeps the saved desk' {
		if (-not $desk0.ok -or -not $desk0.desk) { return 'no desk' }
		if ($desk0.desk.tracks[0].name -ne 'Old track') { return "track 1 is '$($desk0.desk.tracks[0].name)'" }
		$true
	}
} else { Report 'I3' 'upgrade keeps the saved desk' 'SKIP' "no $OldSetup" }
Check 'L1' "the plugin loads, version $version" {
	$hit = Select-String (Last-Log).FullName -Pattern "\[studio-mixer\] plugin loaded \(version ([^)]+)\)" | Select-Object -Last 1
	if (-not $hit) { return 'no load line' }
	if ($hit.Matches[0].Groups[1].Value -ne $version) { return "version $($hit.Matches[0].Groups[1].Value)" }
	if ($desk0.version -ne $version) { return "GetDesk says $($desk0.version)" }
	$true
}
Check 'C1' "OBS $obsVersion and obs-websocket answer the desk's requests" { $desk0.ok -and $desk0.running }

# ---- A: audio, measured on the Master in OBS's Audio Mixer
$cases = @(
	@{ id = 'A1'; what = 'test tone -18 dBFS'; devs = @(); want = -18.00; tol = 0.05 },
	@{ id = 'A2'; what = 'EQ +9 dB at 1 kHz: -9.00'; devs = @((& $eq9)); want = -9.00; tol = 0.05 },
	@{ id = 'A3'; what = 'compressor 2:1, soft knee: -19.04'; devs = @((& $comp2)); want = -19.04; tol = 0.05 },
	@{ id = 'A4'; what = 'EQ then compressor: -14.50'; devs = @((& $eq9), (& $comp2)); want = -14.50; tol = 0.05 }
)
foreach ($c in $cases) {
	Check $c.id $c.what {
		$r = Set-Desk (Desk @((Strip 'Tone' $c.devs $tone)))
		if (-not $r.ok) { return "SetDesk: $($r.error)" }
		$p = Peak (Master-Name)
		if (-not (Near $p.max $c.want $c.tol) -or -not (Near $p.min $c.want $c.tol)) { return ('{0:N2} .. {1:N2}' -f $p.min, $p.max) }
		$true
	}
}
Check 'A5' 'Gain +20 into the Limiter: never above -1 dBTP' {
	$null = Set-Desk (Desk @((Strip 'Hot' @((Dev 'utility' @{ gain = 20 }), (Dev 'limiter')) $tone)))
	$p = Peak (Master-Name)
	if ($p.max -gt -0.95 -or $p.max -lt -3) { return ('peak {0:N2}' -f $p.max) }
	$true
}
Check 'A6' 'Reverb and Delay give sound (no silence, no overflow)' {
	foreach ($t in 'reverb', 'delay') {
		$null = Set-Desk (Desk @((Strip $t @((Dev $t @{ dry_wet = 100 })) $tone)))
		$p = Peak (Master-Name) 2 2.5
		if ($p.max -lt -60 -or $p.max -gt 0) { return ('{0}: peak {1:N2}' -f $t, $p.max) }
	}
	$true
}

Check 'A7' 'an OBS filter hosted in the rack (Gain -6 dB): -24.00' {
	$gain = Dev 'obs:gain_filter'
	$gain.extra = '{"db":-6.0}'
	$r = Set-Desk (Desk @((Strip 'Tone' @($gain) $tone)))
	if (-not $r.ok) { return "SetDesk: $($r.error)" }
	$p = Peak (Master-Name)
	if (-not (Near $p.max -24.00 0.05)) { return ('{0:N2}' -f $p.max) }
	$true
}
Check 'A8' 'a 60 s reverb tail still rings 14 s after its source stops (no early rest)' {
	$t = Strip 'Tone' @() $tone
	$t.sends[0] = @{ db = 0 }
	$null = Set-Desk (Desk @($t) @((Strip 'Hall' @((Dev 'reverb' @{ dry_wet = 100; decay = 60 })))))
	Start-Sleep 3
	$r = Vendor 'SetStrip' @{ strip = @{ kind = 'track'; index = 0 }; mute = $true }
	if (-not $r.ok) { return "SetStrip: $($r.error)" }
	$p = Peak (Master-Name) 2 14
	if ($p.max -lt -90) { return ('silent ({0:N2}) after 14 s' -f $p.max) }
	$true
}

# ---- E: effect presets
$null = Set-Desk (Desk @((Strip 'Tone' @((& $eq9), (& $comp2)) $tone)))
$track0 = @{ kind = 'track'; index = 0 }
Check 'E1' 'effect preset: save, change, load gives every value back' {
	$before = (Vendor 'GetDesk').desk.tracks[0].devices[0].params
	$r = Vendor 'SavePreset' @{ kind = 'effect'; name = 'Test EQ'; strip = $track0; device = 0 }
	if (-not $r.ok) { return "save: $($r.error)" }
	$null = Vendor 'SetParam' @{ strip = $track0; device = 0; id = 'a5_gain'; value = -6 }
	$null = Vendor 'SetParam' @{ strip = $track0; device = 0; id = 'a2_freq'; value = 444 }
	$r = Vendor 'LoadPreset' @{ kind = 'effect'; name = 'Test EQ'; strip = $track0; device = 0 }
	if (-not $r.ok) { return "load: $($r.error)" }
	$after = (Vendor 'GetDesk').desk.tracks[0].devices[0].params
	foreach ($p in $before.PSObject.Properties) { if (-not (Near $p.Value $after.($p.Name) 1e-9)) { return "$($p.Name): $($p.Value) vs $($after.($p.Name))" } }
	$pk = Peak (Master-Name)
	if (-not (Near $pk.max -14.50 0.05)) { return ('level {0:N2} after load' -f $pk.max) }
	$true
}
Check 'E2' 'effect presets list by effect type' {
	$eq = @((Vendor 'ListPresets' @{ kind = 'effect'; type = 'eq8' }).presets | ForEach-Object { $_.name })
	$co = @((Vendor 'ListPresets' @{ kind = 'effect'; type = 'compressor' }).presets | ForEach-Object { $_.name })
	if ($eq -notcontains 'Test EQ') { return "eq8: $($eq -join ', ')" }
	if ($co -contains 'Test EQ') { return 'listed under compressor too' }
	$true
}
Check 'E3' 'an EQ preset is refused by the compressor' {
	$r = Vendor 'LoadPreset' @{ kind = 'effect'; name = 'Test EQ'; strip = $track0; device = 1 }
	if ($r.ok) { return 'loaded' }
	$true
}
Check 'E4' 'names with : ? " Unicode, a reserved name and spaces save and list as typed' {
	$names = @('Pastor: mic?', 'Choir "loud"', 'Ünïcode ✓ 名前', 'CON', '  spaced name  ', 'a/b\c')
	foreach ($n in $names) { $r = Vendor 'SavePreset' @{ kind = 'effect'; name = $n; strip = $track0; device = 1 }; if (-not $r.ok) { return "save '$n': $($r.error)" } }
	$listed = (Vendor 'ListPresets' @{ kind = 'effect'; type = 'compressor' }).presets
	foreach ($n in $names) {
		$e = $listed | Where-Object { $_.name -eq $n.Trim() }
		if (-not $e) { return "'$n' not listed (have: $(($listed | ForEach-Object { $_.name }) -join ' | '))" }
		$leaf = Split-Path $e.path -Leaf
		if ($leaf -match '[:?"<>|*]' -or $leaf -match '^CON\.json$') { return "file name $leaf" }
		$r = Vendor 'LoadPreset' @{ kind = 'effect'; name = $n; strip = $track0; device = 1 }
		if (-not $r.ok) { return "load '$n': $($r.error)" }
	}
	$true
}
Check 'E5' 'saving under an existing name replaces it' {
	$null = Vendor 'SetParam' @{ strip = $track0; device = 1; id = 'threshold'; value = -30 }
	$null = Vendor 'SavePreset' @{ kind = 'effect'; name = 'CON'; strip = $track0; device = 1 }
	$count = @((Vendor 'ListPresets' @{ kind = 'effect'; type = 'compressor' }).presets).Count
	$null = Vendor 'SetParam' @{ strip = $track0; device = 1; id = 'threshold'; value = -20 }
	$null = Vendor 'LoadPreset' @{ kind = 'effect'; name = 'con'; strip = $track0; device = 1 }
	$t = (Vendor 'GetDesk').desk.tracks[0].devices[1].params.threshold
	if ($t -ne -30) { return "threshold $t" }
	if ($count -ne 6) { return "$count compressor presets, want 6" }
	$true
}
Check 'E6' 'remove a preset' {
	$r = Vendor 'RemovePreset' @{ kind = 'effect'; type = 'compressor'; name = 'Choir "loud"' }
	if (-not $r.ok) { return $r.error }
	$left = @((Vendor 'ListPresets' @{ kind = 'effect'; type = 'compressor' }).presets | ForEach-Object { $_.name })
	if ($left -contains 'Choir "loud"') { return 'still listed' }
	if ((Vendor 'RemovePreset' @{ kind = 'effect'; type = 'compressor'; name = 'never saved' }).ok) { return 'removing a missing preset said ok' }
	$true
}
Check 'E7' 'on/off is not part of an effect preset' {
	$null = Vendor 'SetParam' @{ strip = $track0; device = 0; on = $false }
	$null = Vendor 'LoadPreset' @{ kind = 'effect'; name = 'Test EQ'; strip = $track0; device = 0 }
	$on = (Vendor 'GetDesk').desk.tracks[0].devices[0].on
	$null = Vendor 'SetParam' @{ strip = $track0; device = 0; on = $true }
	if ($on) { return 'loading switched it on' }
	$true
}

# ---- R: rack presets
Check 'R1' 'rack preset: Track 1''s effects load into Track 2, same order, values, on/off' {
	$null = Set-Desk (Desk @((Strip 'Source' @((& $eq9), (& $comp2), (Dev 'utility' @{ gain = -3 } $false)) $tone), (Strip 'Empty' @() $null)))
	$r = Vendor 'SavePreset' @{ kind = 'rack'; name = 'Chain'; strip = $track0 }
	if (-not $r.ok) { return "save: $($r.error)" }
	$r = Vendor 'LoadPreset' @{ kind = 'rack'; name = 'Chain'; strip = @{ kind = 'track'; index = 1 } }
	if (-not $r.ok) { return "load: $($r.error)" }
	$d = (Vendor 'GetDesk').desk
	$a = $d.tracks[0].devices | ConvertTo-Json -Depth 10 -Compress
	$b = $d.tracks[1].devices | ConvertTo-Json -Depth 10 -Compress
	if ($a -ne $b) { return 'the two racks differ' }
	$true
}
Check 'R2' 'the loaded rack sounds the same (-14.50 through Track 2)' {
	$null = Set-Desk (Desk @((Strip 'Tone' @() $tone)))
	$r = Vendor 'LoadPreset' @{ kind = 'rack'; name = 'Chain'; strip = $track0 }
	if (-not $r.ok) { return $r.error }
	$p = Peak (Master-Name)
	if (-not (Near $p.max -14.50 0.05)) { return ('{0:N2}' -f $p.max) }
	$true
}
Check 'R3' 'a 20-effect rack file loads the first 16' {
	$devs = 1..20 | ForEach-Object { @{ type = 'utility'; on = $true; params = @{ gain = 0 } } }
	Write-Preset 'racks' 'Twenty.json' (@{ format = 'studio-mixer-preset'; kind = 'rack'; version = 1; name = 'Twenty'; devices = @($devs) } | ConvertTo-Json -Depth 10)
	$r = Vendor 'LoadPreset' @{ kind = 'rack'; name = 'Twenty'; strip = $track0 }
	if (-not $r.ok) { return $r.error }
	$n = @((Vendor 'GetDesk').desk.tracks[0].devices).Count
	if ($n -ne 16) { return "$n effects" }
	$true
}
Check 'R4' 'an effect this PC lacks is skipped and named, the rest load' {
	$devs = @(@{ type = 'eq8'; on = $true; params = @{} }, @{ type = 'no_such_effect'; on = $true; params = @{} }, @{ type = 'compressor'; on = $true; params = @{} })
	Write-Preset 'racks' 'Missing.json' (@{ format = 'studio-mixer-preset'; kind = 'rack'; version = 1; name = 'Missing one'; devices = $devs } | ConvertTo-Json -Depth 10)
	$r = Vendor 'LoadPreset' @{ kind = 'rack'; name = 'Missing one'; strip = $track0 }
	if (-not $r.ok) { return $r.error }
	$types = @((Vendor 'GetDesk').desk.tracks[0].devices | ForEach-Object { $_.type }) -join ','
	if ($types -ne 'eq8,compressor') { return "loaded $types" }
	if (@($r.skipped | ForEach-Object { $_.type }) -notcontains 'no_such_effect') { return 'not named as skipped' }
	$true
}
Check 'R5' 'a rack preset into a strip that isn''t there is refused' {
	-not (Vendor 'LoadPreset' @{ kind = 'rack'; name = 'Chain'; strip = @{ kind = 'track'; index = 9 } }).ok
}

# ---- D: desk presets
$full = Desk @((Strip 'Pastor' @((& $eq9), (& $comp2)) $tone -3), (Strip 'Band' @((Dev 'utility' @{ gain = -6 })) $tone -10)) `
	@((Strip 'Hall' @((Dev 'reverb' @{ dry_wet = 100 }))), (Strip 'Echo' @((Dev 'delay' @{ dry_wet = 100 })))) `
	@((Strip 'Master' @((Dev 'limiter'))), (Strip 'Recording'), (Strip 'Lobby'))
Check 'D1' 'desk preset: save, change everything, load gives the same desk' {
	$null = Set-Desk $full
	$saved = Plain (Vendor 'GetDesk').desk
	$r = Vendor 'SavePreset' @{ kind = 'desk'; name = 'Sunday' }
	if (-not $r.ok) { return "save: $($r.error)" }
	$null = Set-Desk (Desk @((Strip 'Other' @() $tone), (Strip 'Other 2'), (Strip 'Other 3')))
	$r = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Sunday' }
	if (-not $r.ok) { return "load: $($r.error)" }
	$now = Plain (Vendor 'GetDesk').desk
	if ($now -ne $saved) { return 'the desk differs from the saved one' }
	$true
}
Check 'D2' 'the Master stays the same OBS source, with its OBS filter' {
	$m = Out-Sources | Select-Object -First 1
	$f = Obs 'CreateSourceFilter' @{ sourceUuid = $m.inputUuid; filterName = 'Test gain'; filterKind = 'gain_filter'; filterSettings = @{ db = 0 } }
	if (-not $f.status.result) { return "filter: $($f.status.comment)" }
	$null = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Sunday' }
	$m2 = Out-Sources | Select-Object -First 1
	if ($m2.inputUuid -ne $m.inputUuid) { return 'a new Master source' }
	$filters = @((Obs 'GetSourceFilterList' @{ sourceUuid = $m2.inputUuid }).filters | ForEach-Object { $_.filterName })
	if ($filters -notcontains 'Test gain') { return 'the filter is gone' }
	$true
}
Check 'D3' 'outs follow the preset: 3 outs made, then back to 1 (gone from OBS)' {
	$null = Set-Desk (Desk @((Strip 'T' @() $tone)))
	$null = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Sunday' }
	$n3 = @((Obs 'GetInputList' @{ inputKind = 'studio_mixer_out' }).inputs).Count
	$null = Set-Desk (Desk @((Strip 'T' @() $tone)))
	$n1 = @((Obs 'GetInputList' @{ inputKind = 'studio_mixer_out' }).inputs).Count
	if ($n3 -ne 3 -or $n1 -ne 1) { return "outs in OBS: $n3 then $n1" }
	$names = @((Obs 'GetInputList' @{ inputKind = 'studio_mixer_out' }).inputs | ForEach-Object { $_.inputName })
	if ($names[0] -notmatch 'Master') { return "Master named $($names[0])" }
	$true
}
Check 'D4' 'sound after a desk load: Pastor -3 dB fader, Band at -10 + Gain -6' {
	$null = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Sunday' }
	$p = Peak (Master-Name) 3 3
	if ($p.max -lt -30 -or $p.max -gt -1) { return ('{0:N2}' -f $p.max) }
	$true
}
Check 'D5' 'twenty desk loads in a row: still running, still sounding' {
	foreach ($i in 1..20) {
		$name = if ($i % 2) { 'Sunday' } else { $null }
		if ($name) { $r = Vendor 'LoadPreset' @{ kind = 'desk'; name = $name } } else { $r = Set-Desk (Desk @((Strip 'Tone' @((& $eq9)) $tone))) }
		if (-not $r.ok) { return "load $i : $($r.error)" }
	}
	$p = Peak (Master-Name)
	if (-not (Near $p.max -9.00 0.05)) { return ('level {0:N2}' -f $p.max) }
	if (@((Obs 'GetInputList' @{ inputKind = 'studio_mixer_out' }).inputs).Count -ne 1) { return 'left-over outs' }
	$true
}

Check 'D6' 'a desk saved with Listen off turns Listen off on the Master it keeps' {
	# Muted in OBS first, so OBS's monitoring plays nothing through the speakers.
	$m = Out-Sources | Select-Object -First 1
	$null = Obs 'SetInputMute' @{ inputUuid = $m.inputUuid; inputMuted = $true }
	try {
		$quiet = Desk @((Strip 'T' @() $tone))
		$loud = $quiet | ConvertTo-Json -Depth 30 | ConvertFrom-Json
		$loud.outs[0] | Add-Member -NotePropertyName listen -NotePropertyValue $true -Force
		$null = Set-Desk $quiet
		$null = Vendor 'SavePreset' @{ kind = 'desk'; name = 'Listen off' }
		$null = Set-Desk $loud
		$on = (Obs 'GetInputAudioMonitorType' @{ inputUuid = $m.inputUuid }).monitorType
		$null = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Listen off' }
		$off = (Obs 'GetInputAudioMonitorType' @{ inputUuid = $m.inputUuid }).monitorType
		$listen = (Vendor 'GetDesk').desk.outs[0].listen
		if ($on -eq 'OBS_MONITORING_TYPE_NONE') { return 'Listen on in the desk did not turn monitoring on' }
		if ($off -ne 'OBS_MONITORING_TYPE_NONE' -or $listen) { return "after the preset: $off, listen $listen" }
		$true
	} finally {
		$null = Obs 'SetInputMute' @{ inputUuid = $m.inputUuid; inputMuted = $false }
	}
}

# ---- B: bad files (each refused, the desk as it was, OBS fine)
$null = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Sunday' }
$deskBefore = Plain (Vendor 'GetDesk').desk
$bad = @(
	@{ id = 'B1'; what = 'broken JSON'; file = 'Broken.json'; text = '{ "format": "studio-mixer-preset", "kind": "desk", ' },
	@{ id = 'B2'; what = 'a rack preset in the desk folder'; file = 'Wrong kind.json'; text = '{"format":"studio-mixer-preset","kind":"rack","version":1,"name":"Wrong kind","devices":[]}' },
	@{ id = 'B3'; what = 'a newer version'; file = 'Future.json'; text = '{"format":"studio-mixer-preset","kind":"desk","version":99,"name":"Future","desk":{"outs":[{"name":"Master"}]}}' },
	@{ id = 'B4'; what = 'an empty file'; file = 'Empty.json'; text = '' },
	@{ id = 'B5'; what = 'a desk with no outs'; file = 'No outs.json'; text = '{"format":"studio-mixer-preset","kind":"desk","version":1,"name":"No outs","desk":{"version":1,"tracks":[],"outs":[]}}' },
	@{ id = 'B6'; what = 'another program''s JSON'; file = 'Other.json'; text = '{"hello":"world"}' }
)
foreach ($b in $bad) {
	Check $b.id "refused: $($b.what)" {
		Write-Preset 'desks' $b.file $b.text
		$r = Vendor 'LoadPreset' @{ kind = 'desk'; name = [IO.Path]::GetFileNameWithoutExtension($b.file) }
		if ($r.ok) { return 'it loaded' }
		if ((Plain (Vendor 'GetDesk').desk) -ne $deskBefore) { return 'the desk changed' }
		$true
	}
}
Check 'B7' 'a desk with 9 returns and 9 outs keeps 4 of each' {
	$many = Desk @((Strip 'T' @() $tone)) @(1..9 | ForEach-Object { Strip "R$_" }) @(1..9 | ForEach-Object { Strip "O$_" })
	$r = Set-Desk $many
	$d = (Vendor 'GetDesk').desk
	$n = @((Obs 'GetInputList' @{ inputKind = 'studio_mixer_out' }).inputs).Count
	if (@($d.returns).Count -ne 4 -or @($d.outs).Count -ne 4 -or $n -ne 4) { return "returns $(@($d.returns).Count), outs $(@($d.outs).Count), in OBS $n" }
	$true
}

# ---- X: the Analyzer, roles and Auto EQ (tools/automix)
function With-Role($strip, [string]$role) { $strip.role = $role; $strip }
Check 'X1' 'Analyzer: the test tone reads 1 kHz, -18.0 LUFS, -18 dB peak' {
	$null = Set-Desk (Desk @((With-Role (Strip 'Tone' @() $tone) 'lead-vocal')))
	$null = Vendor 'GetAnalysis' @{ reset = $true }
	Start-Sleep -Seconds 4
	$a = Vendor 'GetAnalysis'
	$t = @($a.tracks)[0]
	# As doubles: Windows PowerShell reads JSON fractions as Decimal.
	$spec = @($t.spectrum | ForEach-Object { [double]$_.db })
	$top = 0
	for ($i = 1; $i -lt $spec.Count; $i++) { if ($spec[$i] -gt $spec[$top]) { $top = $i } }
	$hz = @($a.bands)[$top].hz
	if ([Math]::Abs($hz - 1000) -gt 1) { return "loudest band $hz Hz" }
	if (-not (Near $t.short_lufs -18.0 0.3)) { return "short-term $($t.short_lufs) LUFS" }
	if (-not (Near $t.peak_db -18.0 0.2)) { return "peak $($t.peak_db) dB" }
	if (-not $t.active) { return 'not active' }
	$true
}
Check 'X2' 'Analyzer: the long average counts only while a track plays' {
	$null = Set-Desk (Desk @((Strip 'Tone' @() $tone), (Strip 'Empty' @() $null)))
	$null = Vendor 'GetAnalysis' @{ reset = $true }
	Start-Sleep -Seconds 3
	$a = @((Vendor 'GetAnalysis').tracks)
	if ($a[0].long_seconds -lt 2) { return "tone: $($a[0].long_seconds) s" }
	if ($a[1].long_seconds -ne 0 -or $a[1].active) { return "empty: $($a[1].long_seconds) s, active $($a[1].active)" }
	$true
}
Check 'X3' 'a role set through SetStrip is saved with the desk' {
	$r = Vendor 'SetStrip' @{ strip = @{ kind = 'track'; index = 0 }; role = 'speech' }
	if (-not $r.ok) { return $r.error }
	$role = @((Vendor 'GetDesk').desk.tracks)[0].role
	if ($role -ne 'speech') { return "role '$role'" }
	$true
}
Check 'X4' 'AddDevice puts an EQ Eight at the start of the rack; plug-ins are refused' {
	$null = Set-Desk (Desk @((Strip 'Tone' @((& $comp2)) $tone)))
	$r = Vendor 'AddDevice' @{ strip = @{ kind = 'track'; index = 0 }; type = 'eq8'; position = 0 }
	if (-not $r.ok -or $r.device -ne 0) { return "AddDevice: $($r.error) $($r.device)" }
	$types = @((Vendor 'GetDesk').desk.tracks[0].devices | ForEach-Object { $_.type }) -join ','
	if ($types -ne 'eq8,compressor') { return "rack $types" }
	if ((Vendor 'AddDevice' @{ strip = @{ kind = 'track'; index = 0 }; type = 'vst3' }).ok) { return 'vst3 added' }
	$true
}
$python = (Get-Command python -ErrorAction SilentlyContinue).Source
if ($python) {
	Check 'X5' 'automix.py --apply sets the EQ from the rules (the low floor, a cut at the tone)' {
		$null = Set-Desk (Desk @((With-Role (Strip 'Lead' @() $tone) 'lead-vocal')))
		$script = Join-Path $repo 'tools\automix\automix.py'
		$log = & $python $script --port $Port --learn 10 --apply 2>&1
		if ($LASTEXITCODE) { return "exit $LASTEXITCODE $($log -join ' ')" }
		$dev = @((Vendor 'GetDesk').desk.tracks[0].devices)[0]
		if ($dev.type -ne 'eq8') { return "first device $($dev.type)" }
		$p = $dev.params
		# Nothing under 100 Hz on a voice (rule: a 48 dB/octave low cut at 100 Hz; a gentler cut found by the fit may sit above).
		$low = ($p.a1_type -eq 0 -and $p.a1_freq -ge 95 -and $p.a1_freq -le 200) -or ($p.a1_type -eq 1 -and $p.a1_freq -ge 100 -and $p.a1_freq -le 200)
		if ($p.a1_on -ne 1 -or -not $low) { return "band 1: on $($p.a1_on) type $($p.a1_type) $($p.a1_freq) Hz" }
		$cut = 1..8 | Where-Object { $p."a$($_)_on" -eq 1 -and $p."a$($_)_freq" -ge 850 -and $p."a$($_)_freq" -le 1200 -and $p."a$($_)_gain" -lt 0 }
		if (-not $cut) { return 'no cut at the 1 kHz tone' }
		# Measured after the EQ: the cut at 1 kHz lowers the tone.
		$after = (Peak (Master-Name)).max
		if ($after -gt -18.5) { return "the Master still at $after dB" }
		$true
	}
} else { Report 'X5' 'automix.py --apply' 'SKIP' 'python not found' }
if ($python) {
	$pilot = Join-Path $repo 'tools\automix\copilot.py'
	$threeTones = { Desk @((With-Role (Strip 'Lead' @() $tone) 'lead-vocal'), (With-Role (Strip 'BGV' @() $tone) 'bgv'), (With-Role (Strip 'Keys' @() $tone) 'piano')) }
	Check 'X6' 'co-pilot: the faders stay where the operator left them (its moves are its own gains), the Master gets a -3 dB limiter' {
		$null = Set-Desk (& $threeTones)
		$log = & $python $pilot --port $Port --apply --cycles 30 --interval 0.5 2>&1
		if ($LASTEXITCODE) { return "exit $LASTEXITCODE $($log -join ' ')" }
		$d = (Vendor 'GetDesk').desk
		$v = @($d.tracks | ForEach-Object { [double]$_.volume })
		# Since 1.3 the Auto Mix never moves a fader: what it changes is its own gain on top (shown under the fader).
		for ($i = 0; $i -lt 3; $i++) { if ([Math]::Abs($v[$i]) -gt 0.01) { return "fader $i moved to $($v[$i])" } }
		$last = @($d.outs[0].devices)[-1]
		if ($last.type -ne 'limiter' -or -not (Near ([double]$last.params.ceiling) -3 0.01)) { return "Master's last device $($last.type), ceiling $($last.params.ceiling)" }
		$true
	}
	Check 'X7' 'co-pilot: a fader pulled down by hand becomes its limit (Auto stays under it)' {
		$null = Set-Desk (& $threeTones)
		$p = Start-Process $python -ArgumentList "`"$pilot`"", '--port', $Port, '--apply', '--cycles', '50', '--interval', '0.5' -PassThru -WindowStyle Hidden
		Start-Sleep -Seconds 12
		$null = Vendor 'SetStrip' @{ strip = @{ kind = 'track'; index = 1 }; volume = -14 }
		$p.WaitForExit(60000) | Out-Null
		$v = [double]@((Vendor 'GetDesk').desk.tracks)[1].volume
		if ($v -gt -13.8) { return "BGV at $v after the hand set -14" }
		$true
	}
} else { Report 'X6' 'co-pilot' 'SKIP' 'python not found'; Report 'X7' 'co-pilot limit' 'SKIP' 'python not found' }
Check 'X8' 'DCAs: made by role; BGV -6 and Vocals -3 add up on the BGV (-9); mute silences; the fader stays; saved' {
	$null = Set-Desk (Desk @((With-Role (Strip 'BGV' @() $tone) 'bgv')))
	$base = (Peak (Master-Name)).max
	$r = Vendor 'GetDesk'
	$bgv = @($r.dcas | Where-Object { $_.id -eq 'bgv' })[0]
	if (-not $bgv -or @($bgv.members).Count -ne 1 -or @($bgv.members)[0].name -ne 'BGV') { return 'no BGV DCA with the BGV track' }
	if (-not (Vendor 'SetDca' @{ id = 'bgv'; db = -6 }).ok) { return 'SetDca refused' }
	$null = Vendor 'SetDca' @{ id = 'vocals'; db = -3 }
	$down = (Peak (Master-Name)).max
	if (-not (Near ($down - $base) -9 0.3)) { return "the BGV moved $($down - $base) dB, not -9" }
	$d = (Vendor 'GetDesk').desk
	if ([double]$d.tracks[0].volume -ne 0) { return "the track's fader moved to $($d.tracks[0].volume)" }
	$saved = @($d.dcas | Where-Object { $_.id -eq 'bgv' })[0]
	if (-not $saved -or [double]$saved.db -ne -6) { return 'the BGV DCA is not saved with the desk' }
	$null = Vendor 'SetDca' @{ id = 'bgv'; mute = $true }
	$muted = (Peak (Master-Name)).max
	if ($muted -gt -80) { return "muted DCA still at $muted dB" }
	if ((Vendor 'SetDca' @{ id = 'nope'; db = 0 }).ok) { return 'an unknown DCA was accepted' }
	$null = Vendor 'SetDca' @{ id = 'bgv'; db = 0; mute = $false }
	$null = Vendor 'SetDca' @{ id = 'vocals'; db = 0 }
	$true
}

# ---- L: a clean close, then the same desk and presets after a restart
$null = Vendor 'LoadPreset' @{ kind = 'desk'; name = 'Sunday' }
$deskSaved = Plain (Vendor 'GetDesk').desk
$code = Stop-Obs
Check 'L2' 'OBS closes cleanly with the desk running' { if ($code -eq 0) { $true } else { "exit $code $script:hang" } }
Check 'L3' "no more memory leaks than plain OBS ($baseLeaks)" { $l = Leaks (Last-Log); if ($l -ge 0 -and $l -le $baseLeaks) { $true } else { "$l leaks" } }
Check 'L4' 'no errors or warnings from the plugin in the log' {
	$lines = Select-String (Last-Log).FullName -Pattern '\[studio-mixer\].*(error|warning|fail|refused|only the first|left out)' -AllMatches | ForEach-Object { $_.Line }
	# Expected from tests B and R: refused preset files and the capped rack.
	$unexpected = $lines | Where-Object { $_ -notmatch 'preset: .* refused|only the first|rack preset has 20|no_such_effect|9 returns|9 outs' }
	if ($unexpected) { return ($unexpected -join ' | ') }
	$true
}
Start-Obs
Check 'P1' 'after a restart: the loaded desk and every preset are still there' {
	if ((Plain (Vendor 'GetDesk').desk) -ne $deskSaved) { return 'the desk differs' }
	$desks = @((Vendor 'ListPresets' @{ kind = 'desk' }).presets | ForEach-Object { $_.name })
	if ($desks -notcontains 'Sunday') { return 'Sunday is gone' }
	$true
}
Check 'L5' 'three more clean closes' {
	foreach ($i in 1..3) {
		$code = Stop-Obs
		if ($code -ne 0) { return "close $i : exit $code $script:hang" }
		$l = Leaks (Last-Log); if ($l -lt 0 -or $l -gt $baseLeaks) { return "close $i : $l leaks" }
		if ($i -lt 3) { Start-Obs }
	}
	$true
}

# ---- beside Church Studio's own plugin
if (Test-Path (Join-Path $ChurchControl 'bin\64bit\church-control.dll')) {
	robocopy $ChurchControl (Join-Path $plugins 'church-control') /E /NFL /NDL /NJH /NJS /NP | Out-Null
	$same = Desk @((Strip 'Tone' @((& $eq9), (& $comp2)) $tone))
	$churchDesk = $same | ConvertTo-Json -Depth 30 | ConvertFrom-Json
	$i = 0; foreach ($s in $churchDesk.tracks + $churchDesk.outs) { $s.id = "cc$((++$i))" }
	Write-Config @{ church_console = $churchDesk }
	Start-Obs
	$null = Set-Desk $same
	Check 'C2' 'beside church-control: both consoles run and measure the same' {
		$outs = (Obs 'GetInputList' @{ inputKind = 'church_console_out' }).inputs
		if (-not $outs) { return "church-control's console didn't start" }
		$a = Peak (Master-Name)
		$b = Peak $outs[0].inputName 2 0
		if (-not (Near $a.max $b.max 0.02)) { return ('{0:N2} vs {1:N2}' -f $a.max, $b.max) }
		$true
	}
	$code = Stop-Obs
	Check 'C3' 'beside church-control: clean close' { if ($code -eq 0) { $true } else { "exit $code $script:hang" } }
	Remove-Item (Join-Path $plugins 'church-control') -Recurse -Force
} else { Report 'C2' 'beside church-control' 'SKIP' 'church-control not installed here' }

# ---- interface with more than two inputs, when one is plugged in
Check 'C4' 'an audio interface with more than 2 inputs: a track per input on first start' {
	# The mixer's own first start: it picks a real interface (not a laptop mic
	# array, webcam or headset) and makes a track for each of its inputs.
	Write-Config -AutoInterface
	Start-Obs
	$d = Vendor 'GetDesk'
	$null = Stop-Obs
	$found = Select-String (Last-Log).FullName -Pattern '\[studio-mixer\] audio interface: shared (.+) \((\d+) inputs\)' | Select-Object -Last 1
	if (-not $found) { return 'SKIP: no audio interface plugged in (a laptop mic array doesn''t count)' }
	$inputs = [int]$found.Matches[0].Groups[2].Value
	$tracks = @($d.desk.tracks | Where-Object { $_.input.type -eq 7 })
	if ($inputs -le 2) { return "SKIP: $($found.Matches[0].Groups[1].Value) has $inputs inputs" }
	if ($tracks.Count -lt $inputs) { return "$inputs inputs but $($tracks.Count) tracks" }
	$true
}

# ---- I: uninstall and reinstall
Check 'I4' 'uninstall leaves no plugin files and keeps the presets' {
	$code = Uninstall-Mixer
	$left = @(Get-ChildItem $mixerDir -Recurse -File -ErrorAction SilentlyContinue)
	if ($left.Count) { return "left: $(($left | ForEach-Object { $_.Name }) -join ', ')" }
	if (-not (Test-Path (Join-Path $presetDir 'desks\Sunday.json'))) { return 'the presets went too' }
	$true
}
Check 'I5' 'reinstall: loads, and the presets are there again' {
	if ((Install-Setup $Setup (Join-Path $Rig 'setup-again.log')) -ne 0) { return 'setup failed' }
	Start-Obs
	$desks = @((Vendor 'ListPresets' @{ kind = 'desk' }).presets | ForEach-Object { $_.name })
	$code = Stop-Obs
	if ($desks -notcontains 'Sunday') { return 'Sunday not listed' }
	if ($code -ne 0) { return "exit $code" }
	$true
}
$null = Uninstall-Mixer

# ------------------------------------------------------------------ summary

$pass = @($script:results | Where-Object State -eq 'PASS').Count
$fail = @($script:results | Where-Object State -eq 'FAIL').Count
$skip = @($script:results | Where-Object State -eq 'SKIP').Count
Write-Host ''
Write-Host ("{0} passed, {1} failed, {2} skipped  (OBS {3}, Studio Mixer {4})" -f $pass, $fail, $skip, $obsVersion, $version) -ForegroundColor $(if ($fail) { 'Red' } else { 'Green' })
$script:results | Export-Csv (Join-Path $Rig 'results.csv') -NoTypeInformation -Encoding UTF8
if (-not $Keep) { Remove-Item (Join-Path $Rig 'obs') -Recurse -Force -ErrorAction SilentlyContinue }
if ($fail) { exit 1 }
