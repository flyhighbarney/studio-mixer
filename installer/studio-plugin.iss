; Installs one of the two Studio plugins into an installed official OBS Studio
; (any PC, any OBS from 31.1). OBS itself is never changed. Built by build.ps1;
; the same file is in both plugin repositories (church-studio-ui and
; church-studio-mixing-console), so keep the two copies the same:
;
;   /DPart=ui     Church Studio UI   studio-ui plugin + the Studio theme
;   /DPart=mixer  Mixing Console     studio-mixer plugin (the Sound Desk)
;
; Installed OBS loads third-party plugins from
; C:\ProgramData\obs-studio\plugins\<name>\bin\64bit, with their data in
; ...\<name>\data (frontend/widgets/OBSBasic.cpp, AddExtraModulePaths).
; A portable OBS skips that folder.
;
; Command-line options, for tests:
;   /DIR=<folder>        the plugin folder, instead of ProgramData's
;   /CONFIGDIR=<folder>  OBS's settings folder (user.ini, themes), instead of
;                        %APPDATA%\obs-studio
;   /CURRENTUSER         no admin rights (only with /DIR outside ProgramData)

#ifndef AppVersion
  #error Pass /DAppVersion=x.y.z (build.ps1 does)
#endif
#ifndef Part
  #error Pass /DPart=ui or /DPart=mixer (build.ps1 does)
#endif
#ifndef Stage
  #error Pass /DStage=<cmake --install prefix> (build.ps1 does)
#endif

#if Part == "ui"
  #define Module "studio-ui"
  #define Title "Church Studio UI"
  #define FileBase "ChurchStudioUI"
  #define AppGuid "{{0D83E097-6FC0-474C-BFF2-1D2D46A1F210}"
  #define License "..\LICENSE"
  #define What "the Studio UI plugin and the Studio theme"
  #ifndef Theme
    #error Pass /DTheme=<Studio.ovt> (build.ps1 does)
  #endif
#elif Part == "mixer"
  #define Module "studio-mixer"
  #define Title "Church Studio Mixing Console"
  #define FileBase "ChurchStudioMixingConsole"
  #define AppGuid "{{20D58008-5092-4FEB-A5F6-B4F3D66CC1C3}"
  ; Built with the ASIO SDK under its GPLv3 option, so the plugin is GPLv3.
  #define License "..\LICENSE-GPL-3.0.txt"
  #define What "the Studio Mixer plugin (the Sound Desk)"
#else
  #error Part must be ui or mixer
#endif

; The plugins are built against OBS 31.1.1 and its Qt 6.8.
#define MinObs "31.1"
#define TestedObs "32.2"

[Setup]
AppId={#AppGuid}
AppName={#Title}
AppVersion={#AppVersion}
AppVerName={#Title} {#AppVersion}
AppPublisher=Glad Tidings Media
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
#if Part == "ui"
; Church Studio installs the same theme file: sharedfile keeps it until both are gone.
Source: "{#Theme}"; DestDir: "{code:ConfigDir}\themes"; Flags: ignoreversion sharedfile uninsnosharedfileprompt; Check: IsAdminInstallMode
; Shared counts live in HKLM, which /CURRENTUSER can't write.
Source: "{#Theme}"; DestDir: "{code:ConfigDir}\themes"; Flags: ignoreversion; Check: not IsAdminInstallMode
#endif

#if Part == "ui"
[Tasks]
Name: theme; Description: "Switch OBS to the Studio theme (Settings → Appearance can change it back)"
#endif

[UninstallDelete]
Type: files; Name: "{app}\install.txt"

[Run]
Filename: "{code:ObsExe}"; WorkingDir: "{code:ObsBin}"; Description: "Start OBS"; Flags: postinstall nowait runasoriginaluser skipifsilent; Check: HaveObs

[Code]
const
  ObsKey = 'SOFTWARE\OBS Studio';
  { OBS from Steam (app 1905180) writes no ObsKey; it loads the same plugin folder. }
  SteamObsKey = 'SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Steam App 1905180';
  ObsDownload = 'https://obsproject.com/download';
  StudioTheme = 'org.gladtidings.Yami.Studio';
  ObsDefaultTheme = 'com.obsproject.Yami.Original';
  Bom = #$EF#$BB#$BF;

function ObsDir: String;
begin
  if not RegQueryStringValue(HKLM64, ObsKey, '', Result) then
    if not RegQueryStringValue(HKLM64, SteamObsKey, 'InstallLocation', Result) then
      if not RegQueryStringValue(HKLM32, SteamObsKey, 'InstallLocation', Result) then
        Result := '';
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

{ OBS's settings folder: %APPDATA%\obs-studio, or /CONFIGDIR. }
function ConfigDir(Param: String): String;
begin
  Result := ExpandConstant('{param:CONFIGDIR|}');
  if Result = '' then
    Result := ExpandConstant('{userappdata}\obs-studio');
  Result := RemoveBackslashUnlessRoot(Result);
end;

{ user.ini is UTF-8 with a BOM, and profile and scene collection names can be
  any language, so it is edited as raw bytes: only the one line changes. }
function LineEnd(const S: AnsiString; From: Integer): Integer;
begin
  Result := From;
  while (Result <= Length(S)) and (S[Result] <> #10) do
    Result := Result + 1;
end;

function LineText(const S: AnsiString; From, Stop: Integer): String;
var
  L: AnsiString;
begin
  L := Copy(S, From, Stop - From);
  if Copy(L, 1, 3) = Bom then
    L := Copy(L, 4, Length(L));
  Result := Trim(L);
end;

{ True when [Section] is there. SecEnd: where a new key goes in it.
  KeyStart..KeyStop: the Key=... line without its line break (0 when absent). }
function FindKey(const S: AnsiString; const Section, Key: String;
  var SecEnd, KeyStart, KeyStop: Integer): Boolean;
var
  P, Q, Eq: Integer;
  L: String;
  InSec: Boolean;
begin
  Result := False;
  InSec := False;
  SecEnd := 0;
  KeyStart := 0;
  KeyStop := 0;
  P := 1;
  while P <= Length(S) do begin
    Q := LineEnd(S, P);
    L := LineText(S, P, Q);
    if Copy(L, 1, 1) = '[' then begin
      if InSec then begin
        SecEnd := P;
        Exit;
      end;
      InSec := CompareText(L, '[' + Section + ']') = 0;
      if InSec then
        Result := True;
    end else if InSec and (KeyStart = 0) then begin
      Eq := Pos('=', L);
      if (Eq > 0) and (CompareText(Trim(Copy(L, 1, Eq - 1)), Key) = 0) then begin
        KeyStart := P;
        KeyStop := Q;
        if (Q > P) and (Q - 1 <= Length(S)) and (S[Q - 1] = #13) then
          KeyStop := Q - 1;
      end;
    end;
    P := Q + 1;
  end;
  if InSec then
    SecEnd := Length(S) + 1;
end;

function IniGet(const Path, Section, Key: String): String;
var
  S: AnsiString;
  SecEnd, A, B: Integer;
begin
  Result := '';
  if LoadStringFromFile(Path, S) and FindKey(S, Section, Key, SecEnd, A, B) and (A > 0) then begin
    Result := LineText(S, A, B);
    Result := Trim(Copy(Result, Pos('=', Result) + 1, Length(Result)));
  end;
end;

procedure IniSet(const Path, Section, Key, Value: String);
var
  S, NL, Line: AnsiString;
  SecEnd, A, B: Integer;
begin
  if not LoadStringFromFile(Path, S) then
    S := '';
  if (S <> '') and (Pos(#13#10, S) = 0) then
    NL := #10
  else
    NL := #13#10;
  Line := Key + '=' + Value;
  if FindKey(S, Section, Key, SecEnd, A, B) then begin
    if A > 0 then
      S := Copy(S, 1, A - 1) + Line + Copy(S, B, Length(S))
    else begin
      if (SecEnd > Length(S)) and (S[Length(S)] <> #10) then begin
        S := S + NL;
        SecEnd := Length(S) + 1;
      end;
      S := Copy(S, 1, SecEnd - 1) + Line + NL + Copy(S, SecEnd, Length(S));
    end;
  end else begin
    if S = '' then
      S := Bom
    else if S[Length(S)] <> #10 then
      S := S + NL;
    S := S + '[' + Section + ']' + NL + Line + NL;
  end;
  ForceDirectories(ExtractFileDir(Path));
  if not SaveStringToFile(Path, S, False) then
    Log('Could not write ' + Path);
end;

{ install.txt in the plugin folder: where the settings are and the theme that
  was on before, so uninstall can put it back. One UTF-8 value per line. }
procedure SaveInstallInfo(const Dir, PrevTheme: String);
begin
  SaveStringToFile(ExpandConstant('{app}\install.txt'),
    Utf8Encode(Dir) + #13#10 + Utf8Encode(PrevTheme) + #13#10, False);
end;

procedure LoadInstallInfo(var Dir, PrevTheme: String);
var
  S: AnsiString;
  N: Integer;
begin
  Dir := '';
  PrevTheme := '';
  if not LoadStringFromFile(ExpandConstant('{app}\install.txt'), S) then
    Exit;
  N := Pos(#13#10, S);
  if N = 0 then
    Exit;
  Dir := Utf8Decode(Copy(S, 1, N - 1));
  S := Copy(S, N + 2, Length(S));
  N := Pos(#13#10, S);
  if N > 0 then
    PrevTheme := Utf8Decode(Copy(S, 1, N - 1));
end;

{ Church Studio's plugin, next to where this one goes. }
function ChurchControlInstalled: Boolean;
var
  Dir: String;
begin
  Dir := ExpandConstant('{param:DIR|{commonappdata}\obs-studio\plugins\{#Module}}');
  Result := FileExists(ExtractFileDir(RemoveBackslashUnlessRoot(Dir)) + '\church-control\bin\64bit\church-control.dll');
end;

function InitializeSetup: Boolean;
var
  V: String;
  Code: Integer;
begin
  Result := True;
  V := ObsVersion;
  if V = '' then
    case SuppressibleMsgBox('OBS Studio isn''t installed on this PC. {#Title} runs inside OBS, ' +
      'so install OBS Studio {#MinObs} or newer first (free, from obsproject.com), then run this setup again.' + #13#10#13#10 +
      'Yes: open the OBS download page' + #13#10 +
      'No: install {#Title} anyway (OBS from somewhere else, or installed later)' + #13#10 +
      'Cancel: stop', mbConfirmation, MB_YESNOCANCEL, IDCANCEL) of
      IDYES: begin
        ShellExec('open', ObsDownload, '', '', SW_SHOWNORMAL, ewNoWait, Code);
        Result := False;
      end;
      IDNO: Result := True;
    else
      Result := False;
    end
  else if VersionLess(V, '{#MinObs}') then begin
    SuppressibleMsgBox('This PC has OBS ' + V + '. {#Title} needs OBS {#MinObs} or newer.' + #13#10#13#10 +
      'Update OBS (obsproject.com), then run this setup again.', mbCriticalError, MB_OK, IDOK);
    Result := False;
  end else if VersionLess('{#TestedObs}.99', V) then
    Result := SuppressibleMsgBox('This PC has OBS ' + V + '. {#Title} {#AppVersion} was made for OBS {#TestedObs}, ' +
      'so it may not load in this one.' + #13#10#13#10 + 'Install anyway?',
      mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDYES) = IDYES;
#if Part == "ui"
  { Both restyle the same OBS window and would fight over it. }
  if Result and ChurchControlInstalled then
    Result := SuppressibleMsgBox('Church Studio (the Church Control plugin) is installed in this OBS. ' +
      'It already has this interface, and the two would change the same window.' + #13#10#13#10 +
      'Uninstall Church Studio first (Settings → Apps). Install {#Title} anyway?',
      mbConfirmation, MB_YESNO or MB_DEFBUTTON2, IDNO) = IDYES;
#endif
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Ini, Prev: String;
begin
  if CurStep <> ssPostInstall then
    Exit;
  Ini := ConfigDir('') + '\user.ini';
  Prev := '';
#if Part == "ui"
  if WizardIsTaskSelected('theme') then begin
    Prev := IniGet(Ini, 'Appearance', 'Theme');
    if Prev = StudioTheme then
      Prev := ''
    else if Prev = '' then
      Prev := ObsDefaultTheme;
    IniSet(Ini, 'Appearance', 'Theme', StudioTheme);
    Log('Theme: ' + StudioTheme + ' (was ' + Prev + ') in ' + Ini);
  end;
#endif
  SaveInstallInfo(ConfigDir(''), Prev);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Dir, Prev, Ini: String;
begin
  if CurUninstallStep <> usUninstall then
    Exit;
  LoadInstallInfo(Dir, Prev);
  if (Dir = '') or (Prev = '') then
    Exit;
  { Put the theme back only when Studio is still the one picked. }
  Ini := Dir + '\user.ini';
  if IniGet(Ini, 'Appearance', 'Theme') = StudioTheme then
    IniSet(Ini, 'Appearance', 'Theme', Prev);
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
  if MemoTasksInfo <> '' then
    Result := Result + NewLine + MemoTasksInfo;
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if CurPageID = wpFinished then
#if Part == "ui"
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'In OBS, the top bar has Go live, Record, Layout and Studio mode. ' +
      'Pick a layout from Layout, and find the options in Tools → Studio. ' +
      'With the Mixing Console installed too, the Sound desk button opens it.';
#else
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'In OBS, open it from Tools → Studio Mixer (Sound Desk) or Docks → Sound Desk. ' +
      'Pick your audio interface in its Audio settings. ' +
      'Each output shows up in OBS''s Audio Mixer as "Sound Desk · Master".';
#endif
end;
