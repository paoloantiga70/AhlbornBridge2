; AhlbornBridge Installer - Inno Setup script
; AppVersion is patched automatically by the post-build step from Version.h.
; Do NOT edit @APP_VERSION@ manually - update Version.h instead.

#define ServiceExeName "ProcessManagerService.exe"
#define ServiceExeInScriptDir AddBackslash(SourcePath) + ServiceExeName
#define ServiceExeInRepoRelease AddBackslash(SourcePath) + "..\ProcessManagerService\x64\Release\ProcessManagerService.exe"
#define ServiceExeInRepoDebug AddBackslash(SourcePath) + "..\ProcessManagerService\x64\Debug\ProcessManagerService.exe"
#if FileExists(ServiceExeInScriptDir)
  #define ServiceExeSource ServiceExeInScriptDir
#elif FileExists(ServiceExeInRepoRelease)
  #define ServiceExeSource ServiceExeInRepoRelease
#elif FileExists(ServiceExeInRepoDebug)
  #define ServiceExeSource ServiceExeInRepoDebug
#else
  #error ProcessManagerService.exe not found. Build ProcessManagerService (x64 Release) or copy it next to the .iss before compiling setup.
#endif

[Setup]
AppName=AhlbornBridge2
AppVersion=@APP_VERSION@
AppPublisher=AhlbornBridge2
DefaultDirName={localappdata}\AhlbornBridge2
DefaultGroupName=AhlbornBridge2
OutputBaseFilename=AhlbornBridge2_Setup
Compression=lzma
SolidCompression=yes
PrivilegesRequired=admin
ArchitecturesAllowed=x64
;ArchitecturesInstallIn64BitMode=yes
WizardStyle=modern

; Includi i file di build dalla cartella contenente questo .iss. Metti qui l'eseguibile, le DLL e le risorse.
[Files]
; Includi tutto il contenuto della cartella di build (se metti lo .iss in quella cartella).
; Esclusi gli artefatti non usati dal runtime: plugin Stream Deck (ha il suo installer),
; DLL MIDI 2.0 della NuGet (le porte virtuali usano midi.exe di Windows MIDI Services),
; progetto di test, copie dei blocchi Config_patch e FileLocations (percorsi del PC di build).
Source: "*"; DestDir: "{app}"; Excludes: "*.pdb,*.iss,*.exp,*.lib,Output\*,Output,\Bidule_profiles,\StreamDeckPlugin,\IR_thumbnails,\Windows.Devices.Midi2.*,\PerformanceTests1.*,\SysFunction*.xml,\Settings.xml,\Config_patch\FileLocations*"; Flags: ignoreversion recursesubdirs createallsubdirs
; Include ProcessManagerService.exe from a validated compile-time source.
Source: "{#ServiceExeSource}"; DestDir: "{app}"; DestName: "ProcessManagerService.exe"; Flags: ignoreversion
; Changelog — read at runtime to show What's New on first launch after update.
Source: "CHANGELOG.md"; DestDir: "{app}"; Flags: ignoreversion

; Installa la cartella Icons nella posizione Roaming dell'utente corrente usata dal runtime e dal collegamento
Source: "Icons\*"; DestDir: "{userappdata}\AhlbornBridge2\Icons"; Flags: ignoreversion recursesubdirs createallsubdirs

; Blocchi MIDI pronti (SysFunctionSwitchInputOutput / SysFunctionCCInputOutput) applicati agli organi al caricamento.
Source: "Config_patch\*.xml"; DestDir: "{userappdata}\AhlbornBridge2\Config_patch"; Flags: ignoreversion

; Profili Bidule modello (Default = template per organi senza profilo, Empty = caricato allo scarico).
; Il runtime li legge da %APPDATA%\AhlbornBridge2\BiduleProfiles: vengono sempre aggiornati.
; I profili degli organi "<nome> (PresetNN).bidule" dell'utente non vengono toccati.
Source: "Bidule_profiles\Default.bidule"; DestDir: "{userappdata}\AhlbornBridge2\BiduleProfiles"; Flags: ignoreversion
Source: "Bidule_profiles\Empty.bidule"; DestDir: "{userappdata}\AhlbornBridge2\BiduleProfiles"; Flags: ignoreversion

; Settings.xml viene distribuito VUOTO (0 byte) in %APPDATA% solo se non esiste gia.
; Un file vuoto fa fallire TryReadSettingsXml sul controllo di dimensione, quindi
; nessun input MIDI risulta assegnato e al primo avvio parte il wizard di rilevamento
; dispositivi (DetectMidiInputInteractive), che poi scrive il vero Settings.xml.
; NON si distribuisce un seed con dati reali: conterrebbe dati personali (organi,
; percorsi, device) del PC di build e non sarebbe valido su altre macchine.
; uninsneveruninstall: alla disinstallazione e' l'utente a decidere se cancellare i propri dati.
Source: "Settings.xml"; DestDir: "{userappdata}\AhlbornBridge2"; Flags: onlyifdoesntexist uninsneveruninstall

; Se preferisci specificare file singoli, sostituisci il pattern * con percorsi espliciti
; Source: "Release\AhlbornBridge.exe"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{group}\AhlbornBridge2"; Filename: "{app}\AhlbornBridge.exe"; IconFilename: "{userappdata}\AhlbornBridge2\Icons\AhlbornBridge.ico"
Name: "{group}\AhlbornBridge2 Quick Guide"; Filename: "{app}\QuickGuide.html"
Name: "{group}\Uninstall AhlbornBridge2"; Filename: "{uninstallexe}"
Name: "{userdesktop}\AhlbornBridge2"; Filename: "{app}\AhlbornBridge.exe"; Tasks: desktopicon
Name: "{userstartup}\AhlbornBridge2"; Filename: "{app}\AhlbornBridge.exe"; Tasks: autostart

[Tasks]
Name: "desktopicon"; Description: "Crea icona sul Desktop"; GroupDescription: "Opzioni installazione"
Name: "autostart"; Description: "Avvia AhlbornBridge2 con Windows"; GroupDescription: "Opzioni installazione"

[Code]
const
  HauptwerkAppTag = '<RootFolder_HauptwerkApplication>';
  MidiServicesUrl = 'https://aka.ms/midisrv';

var
  DeleteUserData: Boolean;

// Same rules as InitHauptwerkPaths: default install folder, or the folder
// already saved in Settings.xml by a previous installation.
function IsHauptwerkInstalled(): Boolean;
var
  Xml: AnsiString;
  P: Integer;
begin
  Result := DirExists(ExpandConstant('{commonpf64}\Hauptwerk Virtual Pipe Organ'));
  if Result then
    Exit;

  if LoadStringFromFile(ExpandConstant('{userappdata}\AhlbornBridge2\Settings.xml'), Xml) then
  begin
    P := Pos(HauptwerkAppTag, Xml);
    if P > 0 then
    begin
      Delete(Xml, 1, P + Length(HauptwerkAppTag) - 1);
      P := Pos('</RootFolder_HauptwerkApplication>', Xml);
      if P > 1 then
        Result := DirExists(Trim(Copy(Xml, 1, P - 1)));
    end;
  end;
end;

// Same service names checked by IsMidi2ServiceInstalled.
function IsMidiServicesInstalled(): Boolean;
begin
  Result := RegKeyExists(HKLM, 'SYSTEM\CurrentControlSet\Services\MidiSrv2')
    or RegKeyExists(HKLM, 'SYSTEM\CurrentControlSet\Services\WindowsMidiService')
    or RegKeyExists(HKLM, 'SYSTEM\CurrentControlSet\Services\midisrv');
end;

// The app refuses to start without these prerequisites: stop setup up front.
function InitializeSetup(): Boolean;
var
  HasHauptwerk, HasMidi: Boolean;
  Missing, Msg: String;
  ErrorCode: Integer;
begin
  Result := True;
  HasHauptwerk := IsHauptwerkInstalled();
  HasMidi := IsMidiServicesInstalled();
  if HasHauptwerk and HasMidi then
    Exit;

  Missing := '';
  if not HasHauptwerk then
    Missing := Missing + '   - Hauptwerk Virtual Pipe Organ' + #13#10;
  if not HasMidi then
    Missing := Missing + '   - Windows MIDI Services (' + MidiServicesUrl + ')' + #13#10;
  Log('Missing prerequisites:' + #13#10 + Missing);

  Msg := 'AhlbornBridge2 richiede i seguenti programmi, non trovati su questo PC:' + #13#10#13#10 +
    Missing + #13#10 + 'Installarli e poi eseguire di nuovo il setup di AhlbornBridge2.';

  if HasMidi then
    SuppressibleMsgBox(Msg, mbCriticalError, MB_OK, IDOK)
  else if SuppressibleMsgBox(Msg + #13#10#13#10 + 'Aprire ora la pagina di download di Windows MIDI Services?',
    mbCriticalError, MB_YESNO, IDNO) = IDYES then
    ShellExec('open', MidiServicesUrl, '', '', SW_SHOWNORMAL, ewNoWait, ErrorCode);

  Result := False;
end;

// Ask before removing the user's data; silent uninstalls keep it.
procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    DeleteUserData := False;
    if not UninstallSilent then
      DeleteUserData := MsgBox('Eliminare anche le impostazioni e i profili Bidule degli organi?' + #13#10#13#10 +
        ExpandConstant('{userappdata}\AhlbornBridge2') + #13#10#13#10 +
        'Scegliere No per conservarli in caso di reinstallazione.',
        mbConfirmation, MB_YESNO or MB_DEFBUTTON2) = IDYES;
  end
  else if (CurUninstallStep = usPostUninstall) and DeleteUserData then
  begin
    if DelTree(ExpandConstant('{userappdata}\AhlbornBridge2'), True, True, True) then
      Log('User data deleted.')
    else
      Log('User data could not be fully deleted.');
  end;
end;

// Stop any running AhlbornBridge before install so the new files can be copied.
procedure CurStepChanged(CurStep: TSetupStep);
var
  ResultCode: Integer;
  ServiceExe: String;
  ServiceInstalled: Boolean;
begin
  if CurStep = ssInstall then
  begin
    Exec('taskkill', '/f /im AhlbornBridge.exe', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(500);

    // Best-effort stop previous service instance before replacing binaries.
    Exec('sc.exe', 'stop AhlbornBridgeProcessManager', '', SW_HIDE, ewWaitUntilTerminated, ResultCode);
    Sleep(500);
  end
  else if CurStep = ssPostInstall then
  begin
    ServiceExe := ExpandConstant('{app}\ProcessManagerService.exe');
    if FileExists(ServiceExe) then
    begin
      Log('ProcessManagerService.exe found at: ' + ServiceExe);

      ServiceInstalled := Exec('sc.exe', 'query AhlbornBridgeProcessManager', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) and (ResultCode = 0);
      if ServiceInstalled then
      begin
        Log('ProcessManager service already installed. Skipping --install.');
      end
      else
      begin
        if Exec(ServiceExe, '--install', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then
          Log('ProcessManager service install command executed. ExitCode=' + IntToStr(ResultCode))
        else
          Log('ProcessManager service install command FAILED. LastError=' + IntToStr(ResultCode));
      end;

      if Exec('sc.exe', 'start AhlbornBridgeProcessManager', '', SW_HIDE, ewWaitUntilTerminated, ResultCode) then
        Log('ProcessManager service start command executed. ExitCode=' + IntToStr(ResultCode))
      else
        Log('ProcessManager service start command FAILED. LastError=' + IntToStr(ResultCode));
    end
    else
    begin
      Log('ProcessManagerService.exe NOT found in {app}. Service installation skipped.');
      MsgBox('ProcessManagerService.exe was not found in the installation folder. Process priority service was not installed.', mbError, MB_OK);
    end;
  end;
end;

[Run]
Filename: "{app}\AhlbornBridge.exe"; Description: "Avvia AhlbornBridge2"; Flags: nowait postinstall skipifsilent

[InstallDelete]
; Vecchia copia (non usata dal runtime) dei profili Bidule nella cartella programma.
Type: filesandordirs; Name: "{app}\Bidule_profiles"
; Artefatti di build installati dalle versioni precedenti e non usati dal runtime.
Type: filesandordirs; Name: "{app}\StreamDeckPlugin"
Type: filesandordirs; Name: "{app}\IR_thumbnails"
Type: files; Name: "{app}\Windows.Devices.Midi2.*"
Type: files; Name: "{app}\PerformanceTests1.*"
Type: files; Name: "{app}\SysFunction*.xml"
Type: files; Name: "{app}\Settings.xml"
Type: files; Name: "{app}\Config_patch\FileLocations*"

[UninstallRun]
Filename: "taskkill"; Parameters: "/f /im AhlbornBridge.exe"; Flags: runhidden; RunOnceId: "KillBridge"
Filename: "sc.exe"; Parameters: "stop AhlbornBridgeProcessManager"; Flags: runhidden; RunOnceId: "StopService"
Filename: "{app}\ProcessManagerService.exe"; Parameters: "--uninstall"; Flags: runhidden; RunOnceId: "RemoveService"

[UninstallDelete]
Type: filesandordirs; Name: "{app}\logs"
; I dati utente in {userappdata}\AhlbornBridge2 vengono cancellati solo se
; l'utente lo conferma (vedi CurUninstallStepChanged).

; Note:
; - Se l'app richiede Visual C++ Redistributable, includi il controllo o il pacchetto separato.
; - Modifica il nome dell'eseguibile in [Icons] e [Run] se non si chiama "AhlbornBridge.exe" dopo la build.
