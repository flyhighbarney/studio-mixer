; Installs Studio Mixer (the Sound Desk) into an installed official OBS Studio
; (any PC, any OBS from 31.1). OBS itself and its settings are never changed.
; Built by build.ps1.
;
; Installed OBS loads third-party plugins from
; C:\ProgramData\obs-studio\plugins\<name>\bin\64bit, with their data in
; ...\<name>\data (frontend/widgets/OBSBasic.cpp, AddExtraModulePaths).
; A portable OBS skips that folder: use the zip (see the README).
;
; Command-line options:
;   /DIR=<folder>        the plugin folder, instead of ProgramData's
;   /CURRENTUSER         no admin rights (only with /DIR outside ProgramData)
;   /NOOBSCHECK          install without looking for OBS
;   /VERYSILENT /SUPPRESSMSGBOXES   unattended

#ifndef AppVersion
  #error Pass /DAppVersion=x.y.z (build.ps1 does)
#endif
#ifndef Stage
  #error Pass /DStage=<cmake --install prefix> (build.ps1 does)
#endif

#define Module "studio-mixer"
#define Title "Studio Mixer"
#define FileBase "StudioMixer"
; The same AppId as every earlier version, so 1.x installs upgrade in place.
#define AppGuid "{{20D58008-5092-4FEB-A5F6-B4F3D66CC1C3}"
; Built with the ASIO SDK under its GPLv3 option, so the plugin is GPLv3.
#define License "..\LICENSE-GPL-3.0.txt"
#define What "the Studio Mixer plugin (the Sound Desk)"
#define Website "https://github.com/flyhighbarney/church-studio-mixing-console"

; The plugin is built against OBS 31.1.1 and its Qt 6.8.
#define MinObs "31.1"
#define TestedObs "32.2"

[Setup]
AppId={#AppGuid}
AppName={#Title}
AppVersion={#AppVersion}
AppVerName={#Title} {#AppVersion}
AppPublisher=flyhighbarney
AppPublisherURL={#Website}
AppSupportURL={#Website}/issues
AppUpdatesURL={#Website}/releases
AppComments={#What} for OBS Studio
DefaultDirName={commonappdata}\obs-studio\plugins\{#Module}
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=no
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=commandline
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0.19041
OutputBaseFilename={#FileBase}-Setup-{#AppVersion}
OutputDir=output
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
UninstallDisplayName={#Title} {#AppVersion} (OBS plugin)
UsedUserAreasWarning=no
CloseApplications=no
; OBS's own single-instance mutex: never replace a plugin while OBS runs.
AppMutex=OBSStudioCore
SetupLogging=yes
LicenseFile={#License}

[Messages]
SetupAppRunningError=OBS is still open. Close OBS, then click OK.
UninstallAppRunningError=OBS is still open. Close OBS, then click OK.

[Files]
Source: "{#Stage}\{#Module}\*"; Excludes: "*.pdb"; DestDir: "{app}"; Flags: recursesubdirs ignoreversion

[UninstallDelete]
; Written by 1.0 and 1.1; nothing writes it any more.
Type: files; Name: "{app}\install.txt"

[Run]
Filename: "{code:ObsExe}"; WorkingDir: "{code:ObsBin}"; Description: "Start OBS"; Flags: postinstall nowait runasoriginaluser skipifsilent; Check: HaveObs

[Code]
const
  ObsKey = 'SOFTWARE\OBS Studio';
  { OBS from Steam (app 1905180) writes no ObsKey; it loads the same plugin folder. }
  SteamObsKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Steam App 1905180';
  ObsDownload = 'https://obsproject.com/download';

{ The first install whose obs64.exe is really there: a key left by an
  uninstalled OBS mustn't hide one from Steam. }
function ObsDir: String;
var
  Dirs: array[0..2] of String;
  I: Integer;
begin
  Result := '';
  if not RegQueryStringValue(HKLM64, ObsKey, '', Dirs[0]) then Dirs[0] := '';
  if not RegQueryStringValue(HKLM64, SteamObsKey, 'InstallLocation', Dirs[1]) then Dirs[1] := '';
  if not RegQueryStringValue(HKLM32, SteamObsKey, 'InstallLocation', Dirs[2]) then Dirs[2] := '';
  for I := 0 to 2 do
    if (Dirs[I] <> '') and FileExists(AddBackslash(Dirs[I]) + 'bin\64bit\obs64.exe') then begin
      Result := Dirs[I];
      Exit;
    end;
end;

function ObsExe(Param: String): String;
begin
  Result := '';
  if ObsDir <> '' then
    Result := AddBackslash(ObsDir) + 'bin\64bit\obs64.exe';
  if (Result <> '') and not FileExists(Result) then
    Result := '';
end;

function ObsBin(Param: String): String;
begin
  Result := ExtractFileDir(ObsExe(''));
end;

function HaveObs: Boolean;
begin
  Result := ObsExe('') <> '';
end;

{ "32.2.2" from obs64.exe's version resource; '' when OBS isn't found. }
function ObsVersion: String;
begin
  Result := '';
  if HaveObs and GetVersionNumbersString(ObsExe(''), Result) then
    while (Length(Result) > 2) and (Copy(Result, Length(Result) - 1, 2) = '.0') do
      SetLength(Result, Length(Result) - 2);
end;

function VersionLess(const A, B: String): Boolean;
var
  X, Y: Int64;
begin
  Result := StrToVersion(A, X) and StrToVersion(B, Y) and (ComparePackedVersion(X, Y) < 0);
end;

{ obs64.exe built for ARM64 (PE machine $AA64): an x64 plugin can't load in
  it. x64 OBS running emulated on an ARM PC is fine. }
function ObsIsArm64: Boolean;
var
  S: AnsiString;
  Pe: Integer;
begin
  Result := False;
  if not HaveObs or not LoadStringFromFile(ObsExe(''), S) or (Length(S) < $40) then
    Exit;
  Pe := Ord(S[$3D]) + Ord(S[$3E]) * $100 + Ord(S[$3F]) * $10000;
  if Length(S) >= Pe + 6 then
    Result := (Ord(S[Pe + 5]) = $64) and (Ord(S[Pe + 6]) = $AA);
end;

function InitializeSetup: Boolean;
var
  V: String;
  Code: Integer;
begin
  Result := True;
  V := ObsVersion;
  { /NOOBSCHECK: install without looking for OBS (a deployment that installs
    OBS afterwards). }
  if ExpandConstant('{param:NOOBSCHECK|0}') <> '0' then
    Exit;
  if V = '' then
    { Silent: installed anyway, the plugin loads once OBS is there. }
    case SuppressibleMsgBox('OBS Studio isn''t installed on this PC. {#Title} runs inside OBS, ' +
      'so install OBS Studio {#MinObs} or newer first (free, from obsproject.com), then run this setup again.' + #13#10#13#10 +
      'Yes: open the OBS download page' + #13#10 +
      'No: install {#Title} anyway (OBS installed later, or from somewhere else; a portable OBS doesn''t load it)' + #13#10 +
      'Cancel: stop', mbConfirmation, MB_YESNOCANCEL, IDNO) of
      IDYES: begin
        ShellExec('open', ObsDownload, '', '', SW_SHOWNORMAL, ewNoWait, Code);
        Result := False;
      end;
      IDNO: Result := True;
    else
      Result := False;
    end
  else if ObsIsArm64 then begin
    SuppressibleMsgBox('This PC has the ARM64 version of OBS. {#Title} is built for x64 OBS and can''t load in it.' + #13#10#13#10 +
      'Install the x64 version of OBS (obsproject.com), then run this setup again.', mbCriticalError, MB_OK, IDOK);
    Result := False;
  end else if VersionLess(V, '{#MinObs}') then begin
    SuppressibleMsgBox('This PC has OBS ' + V + '. {#Title} needs OBS {#MinObs} or newer.' + #13#10#13#10 +
      'Update OBS (obsproject.com), then run this setup again.', mbCriticalError, MB_OK, IDOK);
    Result := False;
  end else if VersionLess('{#TestedObs}.99', V) then
    Result := SuppressibleMsgBox('This PC has OBS ' + V + '. {#Title} {#AppVersion} was made for OBS {#TestedObs}, ' +
      'so it may not load in this one.' + #13#10#13#10 + 'Install anyway?',
      mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDYES) = IDYES;
end;

function UpdateReadyMemo(Space, NewLine, MemoUserInfoInfo, MemoDirInfo, MemoTypeInfo,
  MemoComponentsInfo, MemoGroupInfo, MemoTasksInfo: String): String;
begin
  Result := '{#Title} {#AppVersion} will install ' + '{#What}' + ' into' + NewLine;
  if HaveObs then
    Result := Result + Space + 'OBS Studio ' + ObsVersion + ' (' + ObsDir + ')' + NewLine
  else
    Result := Result + Space + 'OBS Studio (not found on this PC)' + NewLine;
  Result := Result + NewLine + 'Plugin folder:' + NewLine + Space + ExpandConstant('{app}') + NewLine;
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if CurPageID = wpFinished then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'In OBS, open it from Tools → Studio Mixer (Sound Desk) or Docks → Sound Desk. ' +
      'Pick your audio interface in its Audio settings. ' +
      'Each output shows up in OBS''s Audio Mixer as "Sound Desk · Master".';
end;
