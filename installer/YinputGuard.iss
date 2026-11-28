; Build with Inno Setup 7. The same payload is used by the portable ZIP.
#ifndef AppVersion
  #error AppVersion must be supplied by tools/package.ps1
#endif
#ifndef PayloadDirectory
  #error PayloadDirectory must be an absolute clean staging directory
#endif
#ifdef InstallerTestId
  #define ProductAppId "YIG.Test." + InstallerTestId
  #define RegistryBase "Software\YinputGuard.InstallerTests\" + InstallerTestId
  #define StartupKey RegistryBase + "\Run"
  #define TrayKey RegistryBase + "\NotifyIconSettings"
  #define ControllerClass "YIG.InstallerTest." + InstallerTestId
#else
  #define ProductAppId "YinputGuard.76d27e50-145d-45ae-974c-a632feb38c2d"
  #define RegistryBase "Software\YinputGuard"
  #define StartupKey "Software\Microsoft\Windows\CurrentVersion\Run"
  #define TrayKey "Control Panel\NotifyIconSettings"
  #define ControllerClass "YinputGuard.Controller.1"
#endif

[Setup]
AppId={#ProductAppId}
AppName=YinputGuard
AppVersion={#AppVersion}
AppPublisher=YinputGuard
DefaultDirName={localappdata}\Programs\YinputGuard
DisableDirPage=no
DefaultGroupName=YinputGuard
DisableProgramGroupPage=yes
AllowNoIcons=yes
PrivilegesRequired=lowest
UsePreviousAppDir=yes
SetupArchitecture=x64
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
OutputBaseFilename=YinputGuard-{#AppVersion}-setup-x64
Compression=lzma2
SolidCompression=yes
WizardStyle=modern
UninstallDisplayIcon={app}\YinputGuard.exe
CloseApplications=yes
CloseApplicationsFilter=YinputGuard.exe,YinputGuard.BridgeHost32.exe
RestartApplications=no
SetupMutex={#ProductAppId}.Setup
Uninstallable=yes
ChangesAssociations=no
DisableReadyPage=no

[Tasks]
Name: desktopicon; Description: "Create a desktop shortcut"; Flags: unchecked

[Dirs]
; Data-directory removal belongs to the guarded, optional uninstall cleanup.
Name: "{app}\data"; Flags: uninsneveruninstall

[Files]
Source: "{#PayloadDirectory}\YinputGuard.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDirectory}\YinputGuard.ImeBridge.dll"; DestDir: "{app}"; Flags: ignoreversion
Source: "{#PayloadDirectory}\YinputGuard.BridgeHost32.exe"; DestDir: "{app}"; Flags: ignoreversion
#ifdef InstallerTestId
Source: "{#PayloadDirectory}\YinputGuard.ImeBridge32.dll"; DestDir: "{app}"; Flags: ignoreversion; BeforeInstall: TestRuntimeFailure
#else
Source: "{#PayloadDirectory}\YinputGuard.ImeBridge32.dll"; DestDir: "{app}"; Flags: ignoreversion
#endif
Source: "{#PayloadDirectory}\README.md"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#PayloadDirectory}\README.en.md"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#PayloadDirectory}\LICENSE"; DestDir: "{app}"; Flags: ignoreversion skipifsourcedoesntexist
Source: "{#PayloadDirectory}\data\WhiteListProcess.json"; DestDir: "{app}\data"; Flags: onlyifdoesntexist uninsneveruninstall; Check: InstallDefaultProcessList
Source: "{#PayloadDirectory}\data\WhiteListExecute.json"; DestDir: "{app}\data"; Flags: onlyifdoesntexist uninsneveruninstall

[Icons]
Name: "{group}\YinputGuard"; Filename: "{app}\YinputGuard.exe"
Name: "{autodesktop}\YinputGuard"; Filename: "{app}\YinputGuard.exe"; Tasks: desktopicon

[Run]
Filename: "{app}\YinputGuard.exe"; Description: "Launch YinputGuard"; Flags: nowait postinstall skipifsilent unchecked; Check: MayLaunchApplication

[Code]
const
  InstallationKey = '{#RegistryBase}\Installation';
  StartupRegistryKey = '{#StartupKey}';
  TrayRegistryKey = '{#TrayKey}';
  InstallerIdentity = '{#ProductAppId}';
  ControllerWindowClass = '{#ControllerClass}';
  InvalidAttributes = $FFFFFFFF;
  DirectoryAttribute = $10;
  DeviceAttribute = $40;
  ReparseAttribute = $400;
  GenericWrite = $40000000;
  ShareAll = 7;
  OpenExisting = 3;

var
  OldDirectory, OldStartup, OldUninstaller: String;
  HasOldStartup, OldStartupValueExists, MovingInstallation, Committed, CanRemoveOldRuntime: Boolean;
  OldRuntimeHashes: array[0..3] of String;
  OldUninstallerHashes: array[0..2] of String;
  SavedRegistration: array[0..9] of String;
  SavedRegistrationExists: array[0..9] of Boolean;
  RegistrationExisted, RegistrationTouched: Boolean;
  RuntimeBackupReady: Boolean;
  RuntimeBackupFiles, RuntimeOriginalHashes: array[0..3] of String;
  RuntimeOriginallyPresent: array[0..3] of Boolean;
  KeepUninstallData: Boolean;
  Notices: String;
#ifdef InstallerTestId
  TestRuntimeLock: NativeInt;
#endif

function GetFileAttributesW(Name: String): LongWord;
  external 'GetFileAttributesW@kernel32.dll stdcall';
function GetLongPathNameW(ShortPath: String; LongPath: String; Size: LongWord): LongWord;
  external 'GetLongPathNameW@kernel32.dll stdcall';
function CreateFileW(Name: String; Access, Share: LongWord; Security: NativeInt;
  Disposition, Flags: LongWord; Template: NativeInt): NativeInt;
  external 'CreateFileW@kernel32.dll stdcall';
function CloseHandle(Handle: NativeInt): Boolean;
  external 'CloseHandle@kernel32.dll stdcall';
function RegDeleteKeyW(RootKey: NativeInt; Subkey: String): LongInt;
  external 'RegDeleteKeyW@advapi32.dll stdcall';
function RegCreateKeyExW(RootKey: NativeInt; Subkey: String; Reserved: LongWord;
  KeyClass: String; Options, Access: LongWord; Security: NativeInt;
  var Key: NativeInt; var Disposition: LongWord): LongInt;
  external 'RegCreateKeyExW@advapi32.dll stdcall';
function RegCloseKey(Key: NativeInt): LongInt;
  external 'RegCloseKey@advapi32.dll stdcall';

function RuntimeName(Index: Integer): String;
begin
  case Index of
    0: Result := 'YinputGuard.exe';
    1: Result := 'YinputGuard.ImeBridge.dll';
    2: Result := 'YinputGuard.BridgeHost32.exe';
    3: Result := 'YinputGuard.ImeBridge32.dll';
  end;
end;

function ConfigName(Index: Integer): String;
begin
  case Index of
    0: Result := 'YinputGuard.ini';
    1: Result := 'data\WhiteListProcess.json';
    2: Result := 'data\WhiteListExecute.json';
    3: Result := 'data\whitelist.json';
  end;
end;

function RegistrationValueName(Index: Integer): String;
begin
  case Index of
    0: Result := 'Identity';
    1: Result := 'InstallDirectory';
    2: Result := 'UninstallExecutable';
  else
    if Index <= 6 then Result := 'Hash.' + RuntimeName(Index - 3)
    else Result := 'UninstallHash.' + IntToStr(Index - 7);
  end;
end;

function SnapshotRegistration: Boolean;
var
  I: Integer;
begin
  Result := True;
  RegistrationExisted := RegKeyExists(HKCU, InstallationKey);
  for I := 0 to 9 do begin
    SavedRegistrationExists[I] := RegValueExists(HKCU, InstallationKey, RegistrationValueName(I));
    if SavedRegistrationExists[I] and
       not RegQueryStringValue(HKCU, InstallationKey, RegistrationValueName(I), SavedRegistration[I]) then
      Result := False;
  end;
end;

function RestoreRegistration: Boolean;
var
  I: Integer;
begin
  Result := True;
  for I := 0 to 9 do begin
    if SavedRegistrationExists[I] then
      Result := RegWriteStringValue(HKCU, InstallationKey, RegistrationValueName(I), SavedRegistration[I]) and Result
    else if RegValueExists(HKCU, InstallationKey, RegistrationValueName(I)) then
      Result := RegDeleteValue(HKCU, InstallationKey, RegistrationValueName(I)) and Result;
  end;
  if not RegistrationExisted and RegKeyExists(HKCU, InstallationKey) then
    Result := RegDeleteKeyIfEmpty(HKCU, InstallationKey) and Result;
  if Result then RegistrationTouched := False;
end;

function RegistrationWritable: Boolean;
var
  Key: NativeInt;
  Disposition: LongWord;
begin
  { Open with KEY_QUERY_VALUE | KEY_SET_VALUE. A new empty probe key is removed
    immediately; existing registration values are never modified here. }
  Result := RegCreateKeyExW(-2147483647, InstallationKey, 0, '', 0, 3, 0, Key, Disposition) = 0;
  if Result then begin
    RegCloseKey(Key);
    if Disposition = 1 then RegDeleteKeyIfEmpty(HKCU, InstallationKey);
  end;
end;

function UninstallerPart(Executable: String; Index: Integer): String;
begin
  case Index of
    0: Result := Executable;
    1: Result := ChangeFileExt(Executable, '.dat');
    2: Result := ChangeFileExt(Executable, '.msg');
  end;
end;

function CanonicalPath(Path: String): String;
var
  Buffer, Parent: String;
  Count: LongWord;
begin
  Result := RemoveBackslashUnlessRoot(ExpandFileName(Path));
  SetLength(Buffer, 32768);
  Count := GetLongPathNameW(Result, Buffer, Length(Buffer));
  if (Count > 0) and (Count < LongWord(Length(Buffer))) then begin
    SetLength(Buffer, Count);
    Result := RemoveBackslashUnlessRoot(Buffer);
  end else begin
    Parent := RemoveBackslashUnlessRoot(ExtractFileDir(Result));
    if (Parent <> '') and (CompareText(Parent, Result) <> 0) then
      Result := AddBackslash(CanonicalPath(Parent)) + ExtractFileName(Result);
  end;
end;

function SamePath(Left, Right: String): Boolean;
begin
  Result := (Left <> '') and (Right <> '') and
    (CompareText(CanonicalPath(Left), CanonicalPath(Right)) = 0);
end;

function PathAttributes(Path: String): LongWord;
begin
#ifdef InstallerTestId
  if IsUninstaller and
     (ExpandConstant('{param:TESTUNREADABLEDATA|0}') = '1') and
     (CompareText(ExpandFileName(Path), ExpandConstant('{app}\data')) = 0) then begin
    Log('Installer test: unavailable path attributes: ' + Path);
    Result := InvalidAttributes;
    Exit;
  end;
#endif
  Result := GetFileAttributesW(Path);
end;

function SafePath(Path: String): Boolean;
var
  Current, Parent: String;
  Attributes: LongWord;
begin
  Result := (Length(Path) > 3) and (Copy(Path, 2, 2) = ':\');
  if not Result then Exit;
  Current := ExpandFileName(Path);
  while Length(Current) > 3 do begin
    Attributes := PathAttributes(Current);
    if (Attributes <> InvalidAttributes) and ((Attributes and ReparseAttribute) <> 0) then begin
      Result := False;
      Exit;
    end;
    Parent := RemoveBackslashUnlessRoot(ExtractFileDir(Current));
    if CompareText(Parent, Current) = 0 then Break;
    Current := Parent;
  end;
end;

function VerifiedUninstallPath(Path: String): Boolean;
var
  Current, Parent: String;
  Attributes: LongWord;
begin
  { Unlike installation preparation, deletion requires every component to
    exist and be readable. An inaccessible ancestor may conceal a junction. }
  Result := False;
  if (Length(Path) <= 3) or (Copy(Path, 2, 2) <> ':\') then Exit;
  Current := ExpandFileName(Path);
  while True do begin
    Attributes := PathAttributes(Current);
    if (Attributes = InvalidAttributes) or ((Attributes and ReparseAttribute) <> 0) then Exit;
    Parent := RemoveBackslashUnlessRoot(ExtractFileDir(Current));
    if CompareText(Parent, Current) = 0 then Break;
    if Parent = '' then Exit;
    Current := Parent;
  end;
  Result := True;
end;

procedure Notice(Message: String);
begin
  Log(Message);
  if Notices <> '' then Notices := Notices + #13#10;
  Notices := Notices + Message;
end;

function FileHash(Path: String): String;
begin
  Result := '';
  if FileExists(Path) and SafePath(Path) then
    try Result := GetSHA256OfFile(Path); except Log('Could not hash ' + Path); end;
end;

function ExactStartup(Command, Directory: String): Boolean;
begin
  { Accept only the exact command generated by this application. No shell,
    extra arguments, environment expansion, or ambiguous unquoted spaces. }
  Result := (Length(Command) > 10) and
    (Copy(Command, Length(Command) - 9, 10) = ' --startup') and
    (CompareText(Copy(Command, 1, Length(Command) - 10),
      '"' + AddBackslash(Directory) + 'YinputGuard.exe"') = 0);
end;

function MayLaunchApplication: Boolean;
begin
#ifdef InstallerTestId
  Result := False;
#else
  Result := ExpandConstant('{param:RUNAPP|1}') <> '0';
#endif
end;

function InstallDefaultProcessList: Boolean;
begin
  { The application owns legacy-name conversion. Do not create both names. }
  Result := not FileExists(ExpandConstant('{app}\data\whitelist.json'));
end;

#ifdef InstallerTestId
procedure TestRuntimeFailure;
begin
  if ExpandConstant('{param:TESTFAILRUNTIME|0}') = '1' then begin
    { An actual sharing violation exercises Inno's file-copy rollback; a
      BeforeInstall script exception is only displayed and is not an abort. }
    TestRuntimeLock := CreateFileW(ExpandConstant('{app}\YinputGuard.ImeBridge32.dll'),
      GenericWrite, 0, 0, 4, 0, 0);
    if TestRuntimeLock = -1 then RaiseException('Could not create the runtime failure fixture.');
  end;
end;
#endif

function InitializeSetup: Boolean;
var
  Identity, RegisteredPath, Value: String;
  I: Integer;
begin
  Result := True;
  CanRemoveOldRuntime := True;
  if not SnapshotRegistration then begin
    SuppressibleMsgBox('Existing installer registration could not be safely read. No files were changed.', mbError, MB_OK, IDOK);
    Result := False;
    Exit;
  end;
  if RegQueryStringValue(HKCU, InstallationKey, 'Identity', Identity) and
     (Identity = InstallerIdentity) and
     RegQueryStringValue(HKCU, InstallationKey, 'InstallDirectory', RegisteredPath) then begin
    if not SafePath(RegisteredPath) then begin
      SuppressibleMsgBox('The registered installation directory is unsafe or uses a directory link. No files were changed.', mbError, MB_OK, IDOK);
      Result := False;
      Exit;
    end;
    OldDirectory := CanonicalPath(RegisteredPath);
    for I := 0 to 3 do
      RegQueryStringValue(HKCU, InstallationKey, 'Hash.' + RuntimeName(I), OldRuntimeHashes[I]);
    if RegQueryStringValue(HKCU, InstallationKey, 'UninstallExecutable', Value) and
       SamePath(ExtractFileDir(Value), OldDirectory) and
       (CompareText(Copy(ExtractFileName(Value), 1, 5), 'unins') = 0) and
       (CompareText(ExtractFileExt(Value), '.exe') = 0) then begin
      OldUninstaller := Value;
      for I := 0 to 2 do
        RegQueryStringValue(HKCU, InstallationKey, 'UninstallHash.' + IntToStr(I), OldUninstallerHashes[I]);
    end;
    OldStartupValueExists := RegValueExists(HKCU, StartupRegistryKey, 'YinputGuard');
    HasOldStartup := RegQueryStringValue(HKCU, StartupRegistryKey, 'YinputGuard', OldStartup);
  end;
end;

function ValidateMigration: String;
var
  I: Integer;
  Source, Destination, SourceHash, DestinationHash: String;
begin
  Result := '';
  if not SafePath(WizardDirValue) then begin
    Result := 'Choose a writable local directory without symbolic links or junctions.';
    Exit;
  end;
  for I := 0 to 3 do begin
    Destination := AddBackslash(WizardDirValue) + ConfigName(I);
    if not SafePath(Destination) or DirExists(Destination) then begin
      Result := 'Configuration uses a file or directory link, or is not a regular file: ' + ConfigName(I);
      Exit;
    end;
  end;
  MovingInstallation := (OldDirectory <> '') and not SamePath(OldDirectory, WizardDirValue);
  if not MovingInstallation then Exit;
  if (FileExists(AddBackslash(OldDirectory) + 'data\whitelist.json') or
      FileExists(AddBackslash(WizardDirValue) + 'data\whitelist.json')) and
     (FileExists(AddBackslash(OldDirectory) + 'data\WhiteListProcess.json') or
      FileExists(AddBackslash(WizardDirValue) + 'data\WhiteListProcess.json')) then begin
    Result := 'Legacy whitelist.json and WhiteListProcess.json would coexist after migration. Resolve the conflicting lists before retrying. Neither copy was changed.';
    Exit;
  end;
  for I := 0 to 3 do begin
    Source := AddBackslash(OldDirectory) + ConfigName(I);
    Destination := AddBackslash(WizardDirValue) + ConfigName(I);
    if not SafePath(Source) or not SafePath(Destination) or DirExists(Source) then begin
      Result := 'Configuration uses a file or directory link. Migration was stopped: ' + ConfigName(I);
      Exit;
    end;
    if FileExists(Source) and FileExists(Destination) then begin
      SourceHash := FileHash(Source);
      DestinationHash := FileHash(Destination);
      if (SourceHash = '') or (DestinationHash = '') then begin
        Result := 'Could not compare existing configuration: ' + ConfigName(I) +
          '. Close any application holding these files and retry. Neither copy was overwritten.';
        Exit;
      end;
      if SourceHash <> DestinationHash then begin
        Result := 'Configuration conflict: ' + Destination + #13#10 +
          'The source and destination differ. Merge or move the destination file yourself, then retry. Neither copy was overwritten.';
        Exit;
      end;
    end;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  if FindWindowByClassName(ControllerWindowClass) <> 0 then
    Result := 'YinputGuard is running, possibly from another directory or with administrator privileges. Exit it from its tray menu and retry. Setup will not force it to close or request administrator privileges.'
  else Result := ValidateMigration;
  if (Result = '') and not RegistrationWritable then
    Result := 'The current-user installation registration is not writable. No files were changed.';
end;

procedure RegisterExtraCloseApplicationsResources;
begin
  if MovingInstallation then begin
    RegisterExtraCloseApplicationsResource(AddBackslash(OldDirectory) + 'YinputGuard.exe');
    RegisterExtraCloseApplicationsResource(AddBackslash(OldDirectory) + 'YinputGuard.BridgeHost32.exe');
  end;
end;

function WritableRuntime(Directory: String): Boolean;
var
  I: Integer;
  Path: String;
  Handle: NativeInt;
begin
  Result := True;
  for I := 0 to 3 do begin
    Path := AddBackslash(Directory) + RuntimeName(I);
    if FileExists(Path) then begin
      Handle := CreateFileW(Path, GenericWrite, ShareAll, 0, OpenExisting, 0, 0);
      if Handle = -1 then begin Result := False; Exit; end;
      CloseHandle(Handle);
    end;
  end;
end;

procedure BackupRuntimeFiles;
var
  I: Integer;
  Source, BackupDirectory: String;
begin
  BackupDirectory := ExpandConstant('{tmp}\runtime-rollback');
  if not ForceDirectories(BackupDirectory) then
    RaiseException('Could not prepare the temporary runtime backup. No runtime files were replaced.');
  for I := 0 to 3 do begin
    Source := AddBackslash(WizardDirValue) + RuntimeName(I);
    if not SafePath(Source) or DirExists(Source) then
      RaiseException('The existing runtime is not a regular file or uses a path link: ' + RuntimeName(I));
    RuntimeOriginallyPresent[I] := FileExists(Source);
    if RuntimeOriginallyPresent[I] then begin
      RuntimeOriginalHashes[I] := FileHash(Source);
      RuntimeBackupFiles[I] := AddBackslash(BackupDirectory) + RuntimeName(I);
      if (RuntimeOriginalHashes[I] = '') or
         not FileCopy(Source, RuntimeBackupFiles[I], True) or
         (FileHash(RuntimeBackupFiles[I]) <> RuntimeOriginalHashes[I]) then
        RaiseException('Could not verify the temporary backup of ' + RuntimeName(I) + '. No runtime files were replaced.');
    end;
  end;
  RuntimeBackupReady := True;
end;

function RestoreRuntimeFiles: Boolean;
var
  I: Integer;
  Destination, Failures: String;
  Restored: Boolean;
begin
  Result := True;
  for I := 0 to 3 do begin
    if RuntimeOriginallyPresent[I] then begin
      Destination := AddBackslash(WizardDirValue) + RuntimeName(I);
      Restored := SafePath(Destination) and not DirExists(Destination) and
        (FileHash(RuntimeBackupFiles[I]) = RuntimeOriginalHashes[I]);
      if Restored and (FileHash(Destination) <> RuntimeOriginalHashes[I]) then
        Restored := FileCopy(RuntimeBackupFiles[I], Destination, False) and
          (FileHash(Destination) = RuntimeOriginalHashes[I]);
      if Restored then Log('Restored previous runtime: ' + RuntimeName(I))
      else begin
        Result := False;
        Failures := Failures + #13#10 + RuntimeName(I);
        Log('FAILED to restore previous runtime: ' + RuntimeName(I));
      end;
    end;
  end;
  if not Result then
    SuppressibleMsgBox('Some previous program files could not be restored:' + Failures + #13#10 +
      'Exit YinputGuard and close any application holding these files, then run Setup again to repair the installation. User configuration was retained.',
      mbError, MB_OK, IDOK);
end;

procedure CopyConfiguration;
var
  I: Integer;
  Source, Destination, Error: String;
begin
  if FindWindowByClassName(ControllerWindowClass) <> 0 then
    RaiseException('YinputGuard started during installation preparation. Exit it from its tray menu and retry.');
  Error := ValidateMigration;
  if Error <> '' then RaiseException(Error);
  if not WritableRuntime(WizardDirValue) or
     (MovingInstallation and not WritableRuntime(OldDirectory)) then
    RaiseException('YinputGuard or one of its bridge files is still in use. Exit YinputGuard and retry. Other applications will not be forcibly closed.');
  if not MovingInstallation then Exit;
  for I := 0 to 3 do begin
    Source := AddBackslash(OldDirectory) + ConfigName(I);
    Destination := AddBackslash(WizardDirValue) + ConfigName(I);
    if FileExists(Source) and not FileExists(Destination) then begin
      if not ForceDirectories(ExtractFileDir(Destination)) or
         not FileCopy(Source, Destination, True) then
        RaiseException('Could not copy configuration: ' + ConfigName(I) + '. The original configuration was retained.');
      if FileHash(Source) <> FileHash(Destination) then
        RaiseException('Configuration copy verification failed: ' + ConfigName(I) + '. The original configuration was retained.');
    end;
  end;
end;

function SaveRegistration: Boolean;
var
  I: Integer;
  Directory, Uninstaller: String;
  PayloadHashes: array[0..3] of String;
begin
  Directory := CanonicalPath(ExpandConstant('{app}'));
  { Inno chooses the actual uninstaller filename after ssInstall. An empty
    cleanup manifest is safe until the successful-install refresh below. }
  Uninstaller := '';
  { Prepare the manifest from the immutable installer payload, before replacing
    any installed runtime or changing Inno's system uninstall registration. }
  for I := 0 to 3 do begin
    ExtractTemporaryFile(RuntimeName(I));
    PayloadHashes[I] := FileHash(ExpandConstant('{tmp}\') + RuntimeName(I));
    if PayloadHashes[I] = '' then begin Result := False; Exit; end;
  end;
  Result := RegWriteStringValue(HKCU, InstallationKey, 'Identity', InstallerIdentity);
#ifdef InstallerTestId
  if ExpandConstant('{param:TESTFAILREGISTRATION|0}') = '1' then begin
    RegWriteStringValue(HKCU, InstallationKey, 'InstallDirectory', Directory);
    Result := False;
    Exit;
  end;
#endif
  for I := 0 to 3 do
    Result := RegWriteStringValue(HKCU, InstallationKey, 'Hash.' + RuntimeName(I),
      PayloadHashes[I]) and Result;
  Result := RegWriteStringValue(HKCU, InstallationKey, 'UninstallExecutable', Uninstaller) and Result;
  for I := 0 to 2 do
    Result := RegWriteStringValue(HKCU, InstallationKey, 'UninstallHash.' + IntToStr(I),
      '') and Result;
  if Result then
    Result := RegWriteStringValue(HKCU, InstallationKey, 'InstallDirectory', Directory);
end;

procedure MigrateStartup;
var
  Current: String;
begin
  if not MovingInstallation then Exit;
  if not OldStartupValueExists then begin
    if RegValueExists(HKCU, StartupRegistryKey, 'YinputGuard') then begin
      CanRemoveOldRuntime := False;
      Notice('A startup command appeared during installation. It and the old program files were retained.');
    end;
    Exit;
  end;
  CanRemoveOldRuntime := False;
  if HasOldStartup and ExactStartup(OldStartup, OldDirectory) and
     RegQueryStringValue(HKCU, StartupRegistryKey, 'YinputGuard', Current) and (Current = OldStartup) then begin
    CanRemoveOldRuntime := RegWriteStringValue(HKCU, StartupRegistryKey, 'YinputGuard',
      '"' + ExpandConstant('{app}\YinputGuard.exe') + '" --startup');
    if not CanRemoveOldRuntime then
      Notice('Startup could not be updated. The old program files were retained; review the startup setting in YinputGuard.');
  end else
    Notice('The existing startup command could not be verified as belonging to the previous installation. It and the old program files were retained.');
end;

procedure CleanLegacyTray;
var
  Keys, ChildKeys: TArrayOfString;
  I: Integer;
  Key, Executable: String;
  Uid: Cardinal;
begin
  if FindWindowByClassName(ControllerWindowClass) <> 0 then begin
    Notice('YinputGuard is running. Legacy tray records were retained; exit it and run Setup again to clean them.');
    Exit;
  end;
  if not RegGetSubkeyNames(HKCU, TrayRegistryKey, Keys) then Exit;
  for I := 0 to GetArrayLength(Keys) - 1 do begin
    Key := TrayRegistryKey + '\' + Keys[I];
    if RegQueryStringValue(HKCU, Key, 'ExecutablePath', Executable) and
       (CompareText(ExtractFileName(Executable), 'YinputGuard.exe') = 0) then begin
      { All GUID records are retained, including the production GUID and its
        IsPromoted preference. Old releases used only UID=1 and no IconGuid. }
      if not RegValueExists(HKCU, Key, 'IconGuid') then begin
        if (Length(Executable) <= 3) or (Copy(Executable, 2, 2) <> ':\') or
           not RegQueryDWordValue(HKCU, Key, 'UID', Uid) or (Uid <> 1) then
          Notice('An unverified YinputGuard tray record was retained.')
        else begin
          if FindWindowByClassName(ControllerWindowClass) <> 0 then Exit;
          if not RegGetSubkeyNames(HKCU, Key, ChildKeys) or (GetArrayLength(ChildKeys) <> 0) then
            Notice('A YinputGuard tray record with an unknown structure was retained.')
          else if RegDeleteKeyW(-2147483647, Key) <> 0 then
            Notice('An old YinputGuard tray record could not be removed.');
        end;
      end;
    end;
  end;
end;

function RemoveVerifiedFile(Path, ExpectedHash: String): Boolean;
begin
  Result := not FileExists(Path);
  if Result then Exit;
  if (ExpectedHash = '') or not SafePath(Path) or (FileHash(Path) <> ExpectedHash) then begin
    Notice('Retained an unverified or modified old file: ' + Path);
    Exit;
  end;
  Result := DeleteFile(Path);
  if not Result then Notice('Retained an old file that could not be removed: ' + Path);
end;

procedure CleanOldInstallation;
var
  I: Integer;
begin
  if not MovingInstallation then Exit;
  if CanRemoveOldRuntime then
    for I := 0 to 3 do
      RemoveVerifiedFile(AddBackslash(OldDirectory) + RuntimeName(I), OldRuntimeHashes[I]);
  { Keep the DAT/MSG if the old EXE survives, so its path guard can still run. }
  if (OldUninstaller <> '') and RemoveVerifiedFile(OldUninstaller, OldUninstallerHashes[0]) then
    for I := 1 to 2 do RemoveVerifiedFile(UninstallerPart(OldUninstaller, I), OldUninstallerHashes[I]);
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  I: Integer;
begin
  if CurStep = ssInstall then begin
    CopyConfiguration;
#ifdef InstallerTestId
    if ExpandConstant('{param:TESTABORTAFTERCOPY|0}') = '1' then
      RaiseException('Installer test: cancellation after configuration copying.');
#endif
    BackupRuntimeFiles;
    RegistrationTouched := True;
    if not SaveRegistration then begin
      if not RestoreRegistration then
        Log('The previous custom registration could not be completely restored.');
      RaiseException('Could not commit the current-user installation registration. Installation was aborted.');
    end;
  end;
  if CurStep = ssPostInstall then begin
    { Inno has now committed its files and system uninstall entry. This is
      deliberately not used as an abort/rollback point. }
    Committed := True;
    MigrateStartup;
    CleanLegacyTray;
    CleanOldInstallation;
  end;
  if CurStep = ssDone then begin
    { The uninstall log can still change until installation has finished. }
    if not RegWriteStringValue(HKCU, InstallationKey, 'UninstallExecutable', ExpandConstant('{uninstallexe}')) then
      Notice('The uninstall-file cleanup manifest could not be refreshed; future cleanup will retain the old uninstaller.');
    for I := 0 to 2 do
      if not RegWriteStringValue(HKCU, InstallationKey, 'UninstallHash.' + IntToStr(I),
        FileHash(UninstallerPart(ExpandConstant('{uninstallexe}'), I))) then
        Notice('An uninstall-file hash could not be refreshed; future cleanup will retain unverified files.');
    if Notices <> '' then SuppressibleMsgBox(Notices, mbInformation, MB_OK, IDOK);
  end;
end;

procedure DeinitializeSetup;
begin
#ifdef InstallerTestId
  if (TestRuntimeLock <> 0) and (TestRuntimeLock <> -1) then CloseHandle(TestRuntimeLock);
#endif
  if RuntimeBackupReady and not Committed then RestoreRuntimeFiles;
  if RegistrationTouched and not Committed then
    if not RestoreRegistration then
      Log('The previous custom registration could not be completely restored.');
end;

function SelectUninstallData: Boolean;
var
  I, Choice: Integer;
  Parameter: String;
begin
  Result := True;
  KeepUninstallData := False;
  for I := 1 to ParamCount do begin
    Parameter := ParamStr(I);
    if CompareText(Copy(Parameter, 1, 9), '/KEEPDATA') = 0 then begin
      if KeepUninstallData or (CompareText(Parameter, '/KEEPDATA=1') <> 0) then begin
        Log('Invalid /KEEPDATA parameter; nothing was removed.');
        SuppressibleMsgBox('/KEEPDATA 参数无效。请使用一次 /KEEPDATA=1 保留配置和日志，或省略此参数以完全卸载。未删除任何内容。' + #13#10 +
          'Invalid /KEEPDATA parameter. Use /KEEPDATA=1 once to preserve configuration and logs, or omit it for complete uninstall. Nothing was removed.', mbError, MB_OK, IDOK);
        Result := False;
        Exit;
      end;
      KeepUninstallData := True;
    end;
  end;
  { An explicit retention switch is honored even without /SILENT. Otherwise,
    interactive users choose first; Inno's normal confirmation still follows. }
  Choice := IDYES;
  if KeepUninstallData then Choice := IDNO;
#ifdef InstallerTestId
  { Exercise the same decision branch without displaying or activating a
    window on the user's desktop. This switch is absent from release builds. }
  Parameter := ExpandConstant('{param:TESTUNINSTALLCHOICE|}');
  if Parameter <> '' then begin
    if Parameter = 'cancel' then Choice := IDCANCEL
    else if Parameter = 'keep' then Choice := IDNO
    else if Parameter = 'complete' then Choice := IDYES
    else RaiseException('Invalid test uninstall choice.');
  end else
#endif
  if not UninstallSilent and not KeepUninstallData then begin
    Choice := TaskDialogMsgBox('卸载 YinputGuard / Uninstall YinputGuard',
      '请选择是否删除 YinputGuard 的配置和诊断日志。未知文件和文件夹会保留。' + #13#10 +
      'Choose whether to remove configuration and diagnostic logs. Unknown files and folders are retained.',
      mbConfirmation, MB_YESNOCANCEL, ['完全卸载 / &Complete uninstall' + #13#10 +
       '默认：删除程序、INI、已知名单和诊断日志。' + #13#10 + 'Remove the program, INI, known lists and diagnostic logs (default).',
       '保留配置 / &Keep configuration' + #13#10 + '删除程序，保留 INI、名单和诊断日志。' + #13#10 + 'Remove the program; retain its INI, lists and diagnostic logs.',
       '取消 / &Cancel'], 0);
  end;
  case Choice of
    IDYES: KeepUninstallData := False;
    IDNO: KeepUninstallData := True;
  else
    Log('Uninstall selection cancelled; nothing was removed.');
    Result := False;
    Exit;
  end;
  if KeepUninstallData then Log('Uninstall data mode: keep configuration and logs.')
  else Log('Uninstall data mode: complete uninstall.');
end;

function UninstallDataName(Index: Integer): String;
begin
  if Index <= 3 then Result := ConfigName(Index)
  else if Index = 4 then Result := 'YinputGuard.log'
  else Result := 'YinputGuard.previous.log';
end;

procedure RemoveKnownUninstallData(Path: String);
var
  Attributes: LongWord;
  Error: LongInt;
begin
  Attributes := GetFileAttributesW(Path);
  if Attributes = InvalidAttributes then begin
    Error := DLLGetLastError;
    if (Error <> 2) and (Error <> 3) then
      Notice('Retained a configuration or log path whose attributes could not be verified: ' + Path);
    Exit;
  end;
  if not VerifiedUninstallPath(Path) then begin
    Notice('Retained a configuration or log path that uses a link or could not be verified: ' + Path);
    Exit;
  end;
  if ((Attributes and (DirectoryAttribute or DeviceAttribute or ReparseAttribute)) <> 0) or
     not FileExists(Path) then begin
    Notice('Retained a configuration or log path that is not a regular file: ' + Path);
    Exit;
  end;
  if not DeleteFile(Path) then
    Notice('Could not remove a configuration or log file. Close any application using it and remove it manually: ' + Path)
  else Log('Removed known configuration or log file: ' + Path);
end;

procedure RemoveEmptyUninstallDirectory(Path: String);
var
  Attributes: LongWord;
  Error: LongInt;
begin
  Attributes := GetFileAttributesW(Path);
  if Attributes = InvalidAttributes then begin
    Error := DLLGetLastError;
    if (Error <> 2) and (Error <> 3) then
      Notice('Retained a directory whose attributes could not be verified: ' + Path);
    Exit;
  end;
  if not VerifiedUninstallPath(Path) then
    Notice('Retained a linked or unverified directory: ' + Path)
  else if (Attributes and DirectoryAttribute) = 0 then
    Notice('Retained a path that is not an ordinary directory: ' + Path)
  else if not RemoveDir(Path) then
    Notice('Retained a directory that is not empty or could not be removed: ' + Path);
end;

procedure CleanUninstallData;
var
  I: Integer;
begin
  if KeepUninstallData then Exit;
  if FindWindowByClassName(ControllerWindowClass) <> 0 then begin
    Notice('YinputGuard started during uninstallation. Configuration and logs were retained.');
    Exit;
  end;
  for I := 0 to 5 do
    RemoveKnownUninstallData(ExpandConstant('{app}\') + UninstallDataName(I));
  { RemoveDir removes only empty directories. Never recurse, follow links, or
    match temporary files/manual backups with a wildcard. }
  RemoveEmptyUninstallDirectory(ExpandConstant('{app}\data'));
  RemoveEmptyUninstallDirectory(ExpandConstant('{app}'));
end;

function InitializeUninstall: Boolean;
var
  Identity, RegisteredPath: String;
begin
  Result := RegQueryStringValue(HKCU, InstallationKey, 'Identity', Identity) and
    (Identity = InstallerIdentity) and
    RegQueryStringValue(HKCU, InstallationKey, 'InstallDirectory', RegisteredPath) and
    SamePath(RegisteredPath, ExpandConstant('{app}'));
  if not Result then begin
    SuppressibleMsgBox('This is not the currently registered YinputGuard installation. Use the uninstaller in the current installation directory. Nothing was removed.', mbError, MB_OK, IDOK);
    Exit;
  end;
  Result := (FindWindowByClassName(ControllerWindowClass) = 0) and
    SafePath(RegisteredPath) and WritableRuntime(RegisteredPath);
  if not Result then begin
    SuppressibleMsgBox('Exit YinputGuard before uninstalling. Its files are still in use or the installation path is unsafe.', mbError, MB_OK, IDOK);
    Exit;
  end;
  Result := SelectUninstallData;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Identity, RegisteredPath, Command: String;
begin
  if CurUninstallStep = usPostUninstall then begin
    Log('Checking ownership before removing data and the installation registration.');
    if RegQueryStringValue(HKCU, InstallationKey, 'Identity', Identity) and
       (Identity = InstallerIdentity) and
       RegQueryStringValue(HKCU, InstallationKey, 'InstallDirectory', RegisteredPath) and
       SamePath(RegisteredPath, ExpandConstant('{app}')) and SafePath(RegisteredPath) then begin
      CleanUninstallData;
      if RegQueryStringValue(HKCU, StartupRegistryKey, 'YinputGuard', Command) and
         ExactStartup(Command, RegisteredPath) then
        RegDeleteValue(HKCU, StartupRegistryKey, 'YinputGuard');
      if not RegDeleteKeyIncludingSubkeys(HKCU, InstallationKey) then
        Log('Could not remove the installation registration.');
    end else Notice('Installation ownership changed; configuration, logs and registration were retained.');
    if Notices <> '' then SuppressibleMsgBox(Notices, mbInformation, MB_OK, IDOK);
  end;
end;
