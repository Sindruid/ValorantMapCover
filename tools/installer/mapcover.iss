; Valorant Map Cover's Windows installer (Inno Setup 6.7+). Built by tools/package.py, which passes:
;   /DAppVersion=0.1.0  /DStage=<folder holding mapcover\ and the text files>  /DOutDir=<dist>
; and optionally /DSignCmd=1 with /Smapcover=<sign command> to sign Setup and the uninstaller.
;
; It copies mapcover\ to %ProgramData%\obs-studio\plugins\mapcover (where OBS loads plugins for every
; user, so Windows asks for permission once), waits for OBS to be closed, and can open OBS when
; done. It shows up in Windows' "Installed apps" as Valorant Map Cover, which uninstalls it. The
; filters' settings live in the scene collections, so they stay.
;
; Update mode, started by the plugin's Update card (src/updater.cpp) with /VERYSILENT and
; /MAPCOVERUPDATE=<update.txt>: Windows asks for permission, Setup writes the "ready" file named in
; update.txt (OBS then closes itself), waits up to 2 minutes for that OBS to be gone (or for the "cancel"
; file), installs, and opens that same OBS again with its own command line, as the user who
; started it (not elevated).
;
; Uninstall mode, started by the settings page's Uninstall link (src/updater.cpp) as
; uninstall\unins000.exe /VERYSILENT /MAPCOVERUNINSTALL=<uninstall.txt>: once Windows gave permission it
; writes the "ready" file (OBS then closes itself), waits up to 2 minutes for that OBS to be gone
; (or for the "cancel" file), removes Map Cover and, if asked, its config folder. The plugin opens
; OBS again itself (the uninstaller runs elevated).
;
; For testing without touching a real OBS: /DTest=1 installs for the current user only into
; /DTestDir=<folder>, /DObsProcess=<name.exe> changes which program counts as "OBS is open",
; /DTestObs=<path to obs64.exe> is the OBS it looks for and opens, and /DObsParams=--multi.

#ifndef AppVersion
  #error Build this with tools/package.py
#endif
#ifndef ObsProcess
  #define ObsProcess "obs64.exe"
#endif
#ifndef ObsParams
  #define ObsParams ""
#endif

[Setup]
AppId={{E6102703-AC63-4371-9242-DA164B1B0959}
AppName=Valorant Map Cover
AppVersion={#AppVersion}
AppVerName=Valorant Map Cover {#AppVersion}
AppPublisher=Sindruid
AppPublisherURL=https://sindruid.com/streamtools/valorant-map-cover
AppSupportURL=https://sindruid.com/streamtools/valorant-map-cover
VersionInfoVersion={#AppVersion}
VersionInfoDescription=Valorant Map Cover Setup
#ifdef Test
PrivilegesRequired=lowest
DefaultDirName={#TestDir}
#else
PrivilegesRequired=admin
DefaultDirName={commonappdata}\obs-studio\plugins\mapcover
#endif
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
DisableDirPage=yes
DisableProgramGroupPage=yes
DisableReadyPage=yes
DisableWelcomePage=no
UsePreviousAppDir=no
UninstallFilesDir={app}\uninstall
UninstallDisplayName=Valorant Map Cover (OBS plugin)
UninstallDisplayIcon={app}\uninstall\mapcover.ico
; OBS is handled in [Code], politely: Windows' own "close these apps" page could close it mid-stream.
CloseApplications=no
RestartApplications=no
WizardStyle=modern dynamic
WizardSizePercent=100
#define WizImages "art\wizard-164.png,art\wizard-205.png,art\wizard-246.png,art\wizard-287.png,art\wizard-328.png"
#define SmallImages "art\small-55.png,art\small-68.png,art\small-82.png,art\small-96.png,art\small-110.png"
; The mark, on a transparent background, in both looks (tools/installer/make-art.py); never stretched.
WizardImageFile={#WizImages}
WizardImageFileDynamicDark={#WizImages}
WizardSmallImageFile={#SmallImages}
WizardSmallImageFileDynamicDark={#SmallImages}
WizardImageStretch=no
SetupIconFile=art\mapcover.ico
OutputDir={#OutDir}
OutputBaseFilename=ValorantMapCover-{#AppVersion}-setup
Compression=lzma2/max
SolidCompression=yes
#ifdef SignCmd
SignTool=mapcover
SignedUninstaller=yes
#endif

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"

[Messages]
SetupAppTitle=Valorant Map Cover Setup
SetupWindowTitle=Valorant Map Cover Setup
UninstallAppTitle=Remove Valorant Map Cover
UninstallAppFullTitle=Remove Valorant Map Cover
WelcomeLabel1=Install Valorant Map Cover
WelcomeLabel2=Valorant Map Cover is an OBS filter that hides Valorant's minimap on your stream: your teammates, their vision cones, or all of it. It finds the minimap by itself.%n%nIt needs OBS Studio 32 or newer.%n%nYour settings stay if you're updating.
FinishedHeadingLabel=Valorant Map Cover is installed
FinishedLabelNoIcons=Next, in OBS: Tools, then Valorant Map Cover: Settings. The page that opens adds it to the source that shows Valorant.
FinishedLabel=Next, in OBS: Tools, then Valorant Map Cover: Settings. The page that opens adds it to the source that shows Valorant.
ClickFinish=
ClickNext=
ConfirmUninstall=Remove Valorant Map Cover from OBS?%n%nYour scenes keep its settings, in case you install it again.
UninstalledAll=Valorant Map Cover was removed.

[InstallDelete]
; Files a previous version left behind. [Files] puts the DLL back in both places: OBS 33
; loads {app}\<name>.dll, OBS 32 only looks in bin\64bit (OBS 33 then skips that copy).
; data\ is replaced whole; the settings are in the scene collections, untouched.
Type: filesandordirs; Name: "{app}\data"
Type: filesandordirs; Name: "{app}\bin"

[Files]
Source: "{#Stage}\mapcover\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
Source: "{#Stage}\LICENSE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#Stage}\SOURCE.txt"; DestDir: "{app}"; Flags: ignoreversion
Source: "art\mapcover.ico"; DestDir: "{app}\uninstall"; Flags: ignoreversion

[UninstallDelete]
Type: filesandordirs; Name: "{app}"

[Run]
Filename: "{code:ObsExe}"; Parameters: "{#ObsParams}"; WorkingDir: "{code:ObsDir}"; Description: "Open OBS"; Flags: postinstall nowait skipifsilent runasoriginaluser; Check: HaveObs

[Code]
var
  ObsPath: String;
  { update mode (see the top) }
  UpdateMode, ObsClosed, Reopened: Boolean;
  UpdPid, UpdExe, UpdDir, UpdArgs, UpdReady, UpdCancel, UpdVersion: String;
  { uninstall mode (see the top) }
  UninstMode, UninstFiles: Boolean;
  UninstPid, UninstReady, UninstCancel, UninstConfig: String;

{ update.txt, written by the plugin (UTF-8):
    MAPCOVER-UPDATE-1 / OBS's process id / obs64.exe / its folder / its arguments / the ready file /
    the cancel file / the version it updates to }
function ReadUpdateTask(Path: String): Boolean;
var
  Lines: TArrayOfString;
begin
  Result := False;
  if not LoadStringsFromFile(Path, Lines) then
  begin
    Log('update: can''t read ' + Path);
    Exit;
  end;
  if (GetArrayLength(Lines) < 8) or (Lines[0] <> 'MAPCOVER-UPDATE-1') then
  begin
    Log('update: ' + Path + ' isn''t an update task');
    Exit;
  end;
  UpdPid := Trim(Lines[1]);
  UpdExe := Lines[2];
  UpdDir := Lines[3];
  UpdArgs := Lines[4];
  UpdReady := Lines[5];
  UpdCancel := Lines[6];
  UpdVersion := Lines[7];
  Result := (StrToIntDef(UpdPid, 0) > 0) and FileExists(UpdExe);
  Log('update: to ' + UpdVersion + ', for OBS ' + UpdPid + ' (' + UpdExe + ' ' + UpdArgs + ')');
end;

function PidRunning(Pid: String): Boolean;
var
  Wmi, Svc, Found: Variant;
begin
  Result := False;
  try
    Wmi := CreateOleObject('WbemScripting.SWbemLocator');
    Svc := Wmi.ConnectServer('.', 'root\CIMV2');
    Found := Svc.ExecQuery('SELECT ProcessId FROM Win32_Process WHERE ProcessId = ' + IntToStr(StrToIntDef(Pid, 0)));
    Result := Found.Count > 0;
  except
    Result := False;
  end;
end;

{ Opens OBS again the way it was started, as the user who started Setup (OBS shouldn't run elevated). }
procedure ReopenObs();
var
  Rc: Integer;
begin
  if Reopened or not UpdateMode or not ObsClosed then Exit;
  Reopened := True;
  if not ExecAsOriginalUser(UpdExe, UpdArgs, UpdDir, SW_SHOWNORMAL, ewNoWait, Rc) then
    Log('update: couldn''t open OBS again (' + SysErrorMessage(Rc) + ')')
  else
    Log('update: opened OBS again');
end;

function FindObs(): String;
var
  Dir: String;
begin
  Result := '';
#ifdef TestObs
  if FileExists('{#TestObs}') then Result := '{#TestObs}';
  Exit;
#endif
  if RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', Dir) and
     FileExists(AddBackslash(Dir) + 'bin\64bit\obs64.exe') then
    Result := AddBackslash(Dir) + 'bin\64bit\obs64.exe'
  else if FileExists(ExpandConstant('{commonpf64}\obs-studio\bin\64bit\obs64.exe')) then
    Result := ExpandConstant('{commonpf64}\obs-studio\bin\64bit\obs64.exe');
end;

function HaveObs(): Boolean;
begin
  Result := ObsPath <> '';
end;

function ObsExe(Param: String): String;
begin
  Result := ObsPath;
end;

function ObsDir(Param: String): String;
begin
  Result := ExtractFileDir(ObsPath);
end;

function ObsRunning(): Boolean;
var
  Wmi, Svc, Found: Variant;
begin
  Result := False;
  try
    Wmi := CreateOleObject('WbemScripting.SWbemLocator');
    Svc := Wmi.ConnectServer('.', 'root\CIMV2');
    Found := Svc.ExecQuery('SELECT ProcessId FROM Win32_Process WHERE Name = ''{#ObsProcess}''');
    Result := Found.Count > 0;
  except
    Result := False;   // can't tell: carry on rather than block
  end;
end;

{ Whether a running program has a file loaded: Windows won't let anyone write to a DLL while a
  process has it loaded. False when it isn't there. }
function FileLoaded(Path: String): Boolean;
var
  F: TFileStream;
begin
  Result := False;
  if not FileExists(Path) then Exit;
  try
    F := TFileStream.Create(Path, fmOpenReadWrite or fmShareDenyNone);
    F.Free;
  except
    Result := True;
  end;
end;

{ Whether an OBS has this plugin loaded. Another OBS that doesn't (a portable one, with its own
  plugins) holds none of these files, so the update doesn't have to wait for it. }
function PluginInUse(): Boolean;
begin
  Result := FileLoaded(ExpandConstant('{app}\mapcover.dll')) or
            FileLoaded(ExpandConstant('{app}\bin\64bit\mapcover.dll'));
end;

{ Waits for OBS to be closed: OBS loads plugins only when it starts and holds their files while it
  runs. True once it's closed, False if the person clicked Cancel. }
function WaitForObsClosed(): Boolean;
begin
  Result := True;
  while ObsRunning() do
    if TaskDialogMsgBox('Close OBS first',
        'OBS is still open. In OBS, click File, then Exit. Then click Try again.',
        mbInformation, MB_OKCANCEL, ['Try again', 'Cancel'], 0) <> IDOK then
    begin
      Result := False;
      Exit;
    end;
end;

function InitializeSetup(): Boolean;
var
  Ms, Ls: Cardinal;
  Major: Integer;
begin
  Result := True;
  if ExpandConstant('{param:MAPCOVERUPDATE|}') <> '' then
  begin
    { The plugin started this to update itself: only with its task, and only silently }
    Result := WizardSilent() and ReadUpdateTask(ExpandConstant('{param:MAPCOVERUPDATE|}'));
    if not Result then Exit;
    UpdateMode := True;
    ObsPath := UpdExe;
    { Windows gave permission (this runs elevated): now OBS may close }
    if not SaveStringToFile(UpdReady, 'ok', False) then
      Log('update: couldn''t write ' + UpdReady);
    Exit;
  end;
  ObsPath := FindObs();
  if ObsPath = '' then
  begin
    Result := WizardSilent() or (TaskDialogMsgBox('OBS Studio wasn''t found',
        'Valorant Map Cover needs OBS Studio 32 or newer, from obsproject.com.' + #13#10#13#10 +
        'If OBS is installed somewhere else (through Steam, for example), click Install anyway.',
        mbConfirmation, MB_OKCANCEL, ['Install anyway', 'Cancel'], 0) = IDOK);
  end
  else if GetVersionNumbers(ObsPath, Ms, Ls) then
  begin
    Major := Ms shr 16;
    if Major < 32 then
      Result := WizardSilent() or (TaskDialogMsgBox('OBS needs an update',
          'Valorant Map Cover needs OBS Studio 32 or newer, and this PC has OBS ' + IntToStr(Major) + '.' + #13#10#13#10 +
          'To update it, open OBS and click Help, then Check For Updates. You can install Valorant Map Cover now and update OBS after.',
          mbConfirmation, MB_OKCANCEL, ['Install anyway', 'Cancel'], 0) = IDOK);
  end;
end;

{ Clicking Install on the first page: OBS has to be closed. Cancel stays on that page. }
function NextButtonClick(CurPageID: Integer): Boolean;
begin
  Result := True;
  { (also called when silent; an update waits for OBS in PrepareToInstall instead) }
  if (CurPageID = wpWelcome) and not UpdateMode then
    Result := WaitForObsClosed();
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  I: Integer;
begin
  Result := '';
  if UpdateMode then
  begin
    { OBS closes itself once it sees the ready file: wait for it, and for every other OBS that
      has Map Cover loaded }
    for I := 1 to 480 do
    begin
      if FileExists(UpdCancel) then
      begin
        Result := 'The update was called off in OBS.';
        Log('update: ' + Result);
        Exit;
      end;
      if not PidRunning(UpdPid) and not (ObsRunning() and PluginInUse()) then
      begin
        ObsClosed := True;
        Log('update: OBS is closed');
        Exit;
      end;
      Sleep(250);
    end;
    Result := 'OBS didn''t close.';
    Log('update: ' + Result);
    Exit;
  end;
  if WizardSilent() and ObsRunning() then
    Result := 'OBS is open. Close OBS, then run Setup again.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssDone then
    ReopenObs();
end;

{ Also when the install failed after OBS closed: the OBS that was open comes back either way }
procedure DeinitializeSetup();
begin
  try
    ReopenObs();
  except
    Log('update: ' + GetExceptionMessage());
  end;
end;

{ The ready page is skipped, so the first page starts the install: call its button Install. }
procedure CurPageChanged(CurPageID: Integer);
begin
  if CurPageID = wpWelcome then
    WizardForm.NextButton.Caption := SetupMessage(msgButtonInstall);
end;

{ uninstall.txt, written by the plugin (UTF-8, with a BOM):
    MAPCOVER-UNINSTALL-1 / OBS's process id / the ready file / the cancel file / the plugin's config
    folder / "delete" (that folder too) or "keep" }
function ReadUninstallTask(Path: String): Boolean;
var
  Lines: TArrayOfString;
  Want: String;
begin
  Result := False;
  if not LoadStringsFromFile(Path, Lines) then
  begin
    Log('uninstall: can''t read ' + Path);
    Exit;
  end;
  if (GetArrayLength(Lines) < 6) or (Lines[0] <> 'MAPCOVER-UNINSTALL-1') then
  begin
    Log('uninstall: ' + Path + ' isn''t an uninstall task');
    Exit;
  end;
  UninstPid := Trim(Lines[1]);
  UninstReady := Lines[2];
  UninstCancel := Lines[3];
  UninstConfig := RemoveBackslashUnlessRoot(Lines[4]);
  UninstFiles := Lines[5] = 'delete';
  { only ever the plugin's own config folder }
  Want := '\obs-studio\plugin_config\mapcover';
  if UninstFiles and ((Length(UninstConfig) <= Length(Want)) or
     (Lowercase(Copy(UninstConfig, Length(UninstConfig) - Length(Want) + 1, Length(Want))) <> Want)) then
  begin
    Log('uninstall: ' + UninstConfig + ' isn''t the plugin''s config folder: keeping it');
    UninstFiles := False;
  end;
  Result := StrToIntDef(UninstPid, 0) > 0;
  Log('uninstall: for OBS ' + UninstPid + ', its files: ' + Lines[5]);
end;

function InitializeUninstall(): Boolean;
var
  I: Integer;
begin
  if ExpandConstant('{param:MAPCOVERUNINSTALL|}') <> '' then
  begin
    { The plugin started this: only with its task, and only silently }
    Result := UninstallSilent() and ReadUninstallTask(ExpandConstant('{param:MAPCOVERUNINSTALL|}'));
    if not Result then Exit;
    UninstMode := True;
    { Windows gave permission (this runs elevated): now OBS may close }
    if not SaveStringToFile(UninstReady, 'ok', False) then
      Log('uninstall: couldn''t write ' + UninstReady);
    Result := False;
    for I := 1 to 480 do
    begin
      if FileExists(UninstCancel) then
      begin
        Log('uninstall: called off in OBS');
        Exit;
      end;
      if not PidRunning(UninstPid) and not (ObsRunning() and PluginInUse()) then
      begin
        Log('uninstall: OBS is closed');
        Result := True;
        Exit;
      end;
      Sleep(250);
    end;
    Log('uninstall: OBS didn''t close');
    Exit;
  end;
  if UninstallSilent() then
    Result := not ObsRunning()
  else
    Result := WaitForObsClosed();
end;

{ Uninstall mode, when the streamer asked: the plugin's config folder (its pictures, the minimap
  pictures) goes too }
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if (CurUninstallStep = usPostUninstall) and UninstMode and UninstFiles and DirExists(UninstConfig) then
  begin
    if DelTree(UninstConfig, True, True, True) then
      Log('uninstall: deleted ' + UninstConfig)
    else
      Log('uninstall: couldn''t delete all of ' + UninstConfig);
  end;
end;
