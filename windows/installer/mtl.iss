; SPDX-License-Identifier: BSD-3-Clause
; Copyright 2026 Intel Corporation
;
; The Windows installer of MTL, for Inno Setup 6. windows/scripts/package.sh
; makes the folder of the files and compiles this script:
;   iscc /DMtlVersion=<version> /DMtlNumVersion=<a.b.c.d> /DStageDir=<folder> mtl.iss
;
;   iscc ... /DFfmpegDir=<folder> /DFfmpegVersion=<version> mtl.iss adds the task "ffmpeg".
;
; Silent install (all options are optional):
;   mtl-<version>-win64-setup.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART
;     /TASKS="host,drivers,desktopicon" /SCHEDCPUS=auto /MTLUSER=<user>
;     /HWIDS="PCI\VEN_8086&DEV_1592" /EWDK=<EWDK folder or ISO>
; The tasks defender, dps, search, vbs and updates lower the security of Windows
; and are off by default. A test host takes all of them:
;     /TASKS="host,drivers,drivers\ivshmem,desktopicon,ffmpeg,defender,dps,search,vbs,updates"
; (drivers\ivshmem only in a VM with the ivshmem device, ffmpeg only in the FFmpeg setup).

#ifndef MtlVersion
  #error Give /DMtlVersion=<version>
#endif
#ifndef MtlNumVersion
  #error Give /DMtlNumVersion=<a.b.c.d>
#endif
#ifndef StageDir
  #error Give /DStageDir=<folder of package.sh>
#endif

[Setup]
AppId={{3601FA9F-92CD-452F-9B6C-331102B80776}
AppName=Media Transport Library
AppVersion={#MtlVersion}
AppVerName=Media Transport Library {#MtlVersion}
AppPublisher=Intel Corporation
AppPublisherURL=https://github.com/OpenVisualCloud/Media-Transport-Library
VersionInfoVersion={#MtlNumVersion}
DefaultDirName={autopf}\MTL
DefaultGroupName=MTL
DisableProgramGroupPage=yes
LicenseFile={#StageDir}\licenses\MTL-LICENSE.txt
#ifdef FfmpegDir
OutputBaseFilename=mtl-{#MtlVersion}-win64-ffmpeg-setup
#else
OutputBaseFilename=mtl-{#MtlVersion}-win64-setup
#endif
Compression=lzma2
SolidCompression=yes
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
PrivilegesRequired=admin
; pnputil /remove-device of install_drivers.ps1 needs Windows 10 2004.
MinVersion=10.0.19041
ChangesEnvironment=yes
SetupLogging=yes
WizardStyle=modern

[Messages]
SelectTasksLabel2=Use MTL on a test or lab host only. The drivers are test-signed and need Secure Boot off, and the tasks that say "lab host only" lower the security of Windows more. Uninstall puts each setting back.

[Tasks]
Name: host; Description: "Set up Windows for MTL: test signing, large pages, reserved CPUs for the MTL lcores (MTL_LCORES), interrupt and RSS affinity, power plan with no CPU idle states (windows_setup.ps1)"
Name: drivers; Description: "Build and install the NetUIO and virt2phys drivers with the EWDK (install_drivers.ps1)"; Check: EwdkFound
Name: drivers\ivshmem; Description: "Also give NetUIO the ivshmem-plain device of this VM: MTL reads the PTP time of the host from it (MTL_FLAG_PTP_SHARED_MEMORY)"; Check: IvshmemFound
Name: desktopicon; Description: "Put ""MTL test"" on the desktop: 2 video, 2 audio and 2 ancillary streams, port 0 to port 1"
Name: defender; Description: "Lab host only: exclude the MTL folder, C:\dpdk, and RxTxApp, ffmpeg, ffplay and ffprobe of the MTL bin folder from the Defender scans. With no exclusion, Defender used 1.8 CPUs to scan the files that FFmpeg wrote, and the RX lost each stream."; Flags: unchecked
Name: dps; Description: "Lab host only: turn off the Diagnostic Policy Service. About each 16 minutes it stops each CPU for about 1 ms, and a TX frame goes up to 2 ms late. Windows then keeps no app history and runs no automatic problem diagnosis."; Flags: unchecked
Name: search; Description: "Lab host only: turn off Windows Search and SysMain. Their index and prefetch work stalled the RX of a VM. Start and File Explorer then search with no index."; Flags: unchecked
Name: vbs; Description: "Lab host only: turn off virtualization-based security, Memory Integrity and Credential Guard. Nobody has tested NetUIO and virt2phys with Memory Integrity on: select it only when a driver does not load."; Flags: unchecked
; An update stops the CPUs of Windows for up to 45 ms. Uninstall turns the updates on again.
Name: updates; Description: "Lab host only: stop Windows Update (also the Defender signature updates through it), for long stream runs."; Flags: unchecked
#ifdef FfmpegDir
Name: ffmpeg; Description: "FFmpeg {#FfmpegVersion} with the MTL devices (mtl_st20p, mtl_st22p, mtl_st30p), and ffplay to show a stream (LGPL)"
#endif

[Files]
Source: "{#StageDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs
; The ice PMD of DPDK reads C:\dpdk\lib\ice.pkg (DPDK patch 0001) for an E810 or
; E830 PF. Setup keeps an ice.pkg that is already there.
Source: "{#StageDir}\ddp\ice.pkg"; DestDir: "C:\dpdk\lib"; Flags: onlyifdoesntexist
#ifdef FfmpegDir
; ffmpeg.exe and ffplay.exe beside libmtl.dll: no other folder on the PATH.
Source: "{#FfmpegDir}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs; Tasks: ffmpeg
#endif

[Registry]
; mtl_init() reads its plugin list from KAHAWAI_CFG_PATH, else from
; kahawai.json of the working folder. Uninstall removes the value.
Root: HKLM; Subkey: "SYSTEM\CurrentControlSet\Control\Session Manager\Environment"; ValueType: string; ValueName: "KAHAWAI_CFG_PATH"; ValueData: "{app}\config\kahawai.json"; Flags: uninsdeletevalue

; Each entry opens a PowerShell window as administrator (admin_shell.ps1).
[Icons]
Name: "{group}\MTL status"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File ""{app}\scripts\admin_shell.ps1"" status"; Comment: "The Windows settings and the drivers of MTL"
Name: "{group}\MTL install drivers"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File ""{app}\scripts\admin_shell.ps1"" drivers"; Comment: "Build and install the NetUIO and virt2phys drivers with the EWDK"
Name: "{group}\MTL test"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File ""{app}\scripts\admin_shell.ps1"" test"; Comment: "RxTxApp: 2 video, 2 audio and 2 ancillary streams for 30 s"
Name: "{autodesktop}\MTL test"; Filename: "{sys}\WindowsPowerShell\v1.0\powershell.exe"; Parameters: "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File ""{app}\scripts\admin_shell.ps1"" test"; Comment: "RxTxApp: 2 video, 2 audio and 2 ancillary streams for 30 s"; Tasks: desktopicon

[Code]
var
  HostPage: TInputQueryWizardPage;

function LogFile(Name: String): String;
begin
  Result := ExpandConstant('{commonappdata}\MTL\logs\') + Name;
end;

// A string in single quotes for PowerShell.
function PsQuote(S: String): String;
begin
  StringChangeEx(S, '''', '''''', True);
  Result := '''' + S + '''';
end;

// "a, b" -> 'a','b'
function PsList(S: String): String;
var
  Part: String;
  P: Integer;
begin
  Result := '';
  S := S + ',';
  P := Pos(',', S);
  while P > 0 do begin
    Part := Trim(Copy(S, 1, P - 1));
    if Part <> '' then begin
      if Result <> '' then Result := Result + ',';
      Result := Result + PsQuote(Part);
    end;
    Delete(S, 1, P);
    P := Pos(',', S);
  end;
end;

// Run a script of {app}\scripts. Its output goes to a log file.
function RunScript(Script, Args, LogName: String): Integer;
var
  Params: String;
begin
  ForceDirectories(ExtractFileDir(LogFile(LogName)));
  Params := '-NoProfile -ExecutionPolicy Bypass -Command "& ' +
    PsQuote(ExpandConstant('{app}\scripts\') + Script) + ' ' + Args +
    ' *> ' + PsQuote(LogFile(LogName)) + '; exit $LASTEXITCODE"';
  Log('powershell.exe ' + Params);
  if not Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'), Params, '',
              SW_HIDE, ewWaitUntilTerminated, Result) then
    Result := -1;
  Log(Script + ' exit code ' + IntToStr(Result));
end;

// An EWDK ISO of the Downloads folder, or ''. install_drivers.ps1 mounts it.
function EwdkIso(): String;
var
  F: TFindRec;
  Dir: String;
begin
  Result := '';
  Dir := ExpandConstant('{%USERPROFILE}\Downloads\');
  if FindFirst(Dir + '*ewdk*.iso', F) then begin
    Result := Dir + F.Name;
    FindClose(F);
  end;
end;

// The root folder of a mounted EWDK, or ''.
function EwdkRoot(): String;
var
  I: Integer;
begin
  Result := '';
  for I := Ord('C') to Ord('Z') do
    if FileExists(Chr(I) + ':\BuildEnv\SetupBuildEnv.cmd') then begin
      Result := Chr(I) + ':\';
      Exit;
    end;
end;

function EwdkFound(): Boolean;
begin
  Result := (ExpandConstant('{param:EWDK|}') <> '') or (EwdkRoot() <> '') or (EwdkIso() <> '');
end;

// An ivshmem-plain device (1af4:1110) that Windows knows.
function IvshmemFound(): Boolean;
var
  Names: TArrayOfString;
  I: Integer;
begin
  Result := False;
  if RegGetSubkeyNames(HKLM64, 'SYSTEM\CurrentControlSet\Enum\PCI', Names) then
    for I := 0 to GetArrayLength(Names) - 1 do
      if Pos('VEN_1AF4&DEV_1110', Uppercase(Names[I])) = 1 then begin
        Result := True;
        Exit;
      end;
end;

function SecureBootOn(): Boolean;
var
  V: Cardinal;
begin
  Result := RegQueryDWordValue(HKLM64, 'SYSTEM\CurrentControlSet\Control\SecureBoot\State',
                               'UEFISecureBootEnabled', V) and (V = 1);
end;

procedure InitializeWizard();
begin
  HostPage := CreateInputQueryPage(wpSelectTasks, 'Host settings',
    'The settings of windows_setup.ps1 and install_drivers.ps1.',
    'Scheduler CPUs: the CPUs that only the MTL scheduler threads use. auto: the last half of ' +
    'the cores, at most 8 cores with all their threads. Or give a list, for example 8-15: not CPU 0, two CPUs or more ' +
    'for Windows, and with SMT both threads of a core. Empty: no CPU reserved.' + #13#10#13#10 +
    'NetUIO device IDs: NetUIO takes each device with one of these IDs. Empty: the IDs of the ' +
    'last install, or the iavf VF of E810 and E830. For a PF, give its ID, for example ' +
    'PCI\VEN_8086&DEV_1592 (E810-C for QSFP) or PCI\VEN_8086&DEV_12D2 (E830-CC for QSFP). ' +
    'Never give the ID of the NIC that Windows uses for its network.');
  HostPage.Add('Scheduler CPUs:', False);
  HostPage.Add('User that runs MTL (gets "Lock pages in memory"):', False);
  HostPage.Add('NetUIO device IDs, comma-separated (empty: see above):', False);
  HostPage.Values[0] := ExpandConstant('{param:SCHEDCPUS|auto}');
  HostPage.Values[1] := ExpandConstant('{param:MTLUSER|' + GetUserNameString() + '}');
  HostPage.Values[2] := ExpandConstant('{param:HWIDS|}');
end;

function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := (PageID = HostPage.ID) and
            not (WizardIsTaskSelected('host') or WizardIsTaskSelected('drivers'));
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  I: Integer;
  Cpus: String;
begin
  Result := True;
  if CurPageID = wpSelectTasks then begin
    if WizardIsTaskSelected('host') and SecureBootOn() then
      SuppressibleMsgBox('Secure Boot is on. The NetUIO and virt2phys drivers are test-signed, ' +
        'and Windows loads them only with Secure Boot off. Setup goes on. Then turn off Secure ' +
        'Boot in the firmware, and run windows_setup.ps1 apply again.', mbInformation, MB_OK, IDOK);
    if not EwdkFound() then
      SuppressibleMsgBox('No EWDK found (mounted, or an EWDK ISO in Downloads), so setup does not ' +
        'install the NetUIO and virt2phys drivers. Put the EWDK ISO in Downloads, then open ' +
        'Start > MTL > MTL install drivers.', mbInformation, MB_OK, IDOK);
  end;
  if CurPageID = HostPage.ID then begin
    Cpus := Trim(HostPage.Values[0]);
    for I := 1 to Length(Cpus) do
      if (Cpus <> 'auto') and (Pos(Cpus[I], '0123456789,-') = 0) then begin
        MsgBox('Scheduler CPUs: auto, or numbers and ranges, for example 8-15 or 8-11,20-23.', mbError, MB_OK);
        Result := False;
        Exit;
      end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Args, Ewdk, Items: String;
  Code: Integer;
begin
  if CurStep <> ssPostInstall then Exit;
  // A moving bar while the scripts run: the driver build takes a minute.
  WizardForm.ProgressGauge.Style := npbstMarquee;
  // Install drivers first so NetUIO ports exist when windows_setup.ps1 -SchedulerCpus auto
  // selects scheduler CPUs on the port NUMA node and skips NetUIO devices in IRQ policy.
  if WizardIsTaskSelected('drivers') then begin
    WizardForm.StatusLabel.Caption := 'Building and installing the NetUIO and virt2phys drivers...';
    Args := 'apply';
    if Trim(HostPage.Values[2]) <> '' then Args := Args + ' -HardwareIds ' + PsList(HostPage.Values[2]);
    Ewdk := ExpandConstant('{param:EWDK|}');
    if Ewdk <> '' then Args := Args + ' -Ewdk ' + PsQuote(Ewdk);
    if WizardIsTaskSelected('drivers\ivshmem') then Args := Args + ' -Ivshmem';
    Code := RunScript('install_drivers.ps1', Args, 'install_drivers.log');
    if Code <> 0 then
      SuppressibleMsgBox('install_drivers.ps1 did not install the drivers (exit code ' + IntToStr(Code) +
        '). See ' + LogFile('install_drivers.log') + '.', mbError, MB_OK, IDOK);
  end;
  if WizardIsTaskSelected('host') then begin
    WizardForm.StatusLabel.Caption := 'Setting up Windows for MTL...';
    // The script finds the bin folder and the Defender exclusions of {app}.
    Args := 'apply -User ' + PsQuote(Trim(HostPage.Values[1]));
    if Trim(HostPage.Values[0]) <> '' then
      Args := Args + ' -SchedulerCpus ' + PsQuote(Trim(HostPage.Values[0]))
    else
      Args := Args + ' -Items testsign,lockpages,dirs,path,power';
    Code := RunScript('windows_setup.ps1', Args, 'windows_setup.log');
    if Code <> 0 then
      SuppressibleMsgBox('windows_setup.ps1 did not apply each setting (exit code ' + IntToStr(Code) +
        '). See ' + LogFile('windows_setup.log') + '.', mbError, MB_OK, IDOK);
  end;
  Items := '';
  if WizardIsTaskSelected('defender') then Items := Items + ',defender';
  if WizardIsTaskSelected('dps') then Items := Items + ',dps';
  if WizardIsTaskSelected('search') then Items := Items + ',search';
  if WizardIsTaskSelected('vbs') then Items := Items + ',vbs';
  if WizardIsTaskSelected('updates') then Items := Items + ',updates';
  if Items <> '' then begin
    Items := Copy(Items, 2, Length(Items));
    WizardForm.StatusLabel.Caption := 'Applying the lab host settings: ' + Items + '...';
    Code := RunScript('windows_setup.ps1', 'apply -Items ' + Items, 'windows_setup_lab.log');
    if Code <> 0 then
      SuppressibleMsgBox('windows_setup.ps1 did not apply each lab host setting (exit code ' +
        IntToStr(Code) + '). See ' + LogFile('windows_setup_lab.log') + '.', mbError, MB_OK, IDOK);
  end;
  WizardForm.ProgressGauge.Style := npbstNormal;
end;

// The lcores of windows_setup.ps1: one thread of each reserved core, or ''.
function MtlLcores(): String;
var
  V: String;
begin
  Result := '';
  if RegQueryStringValue(HKLM64, 'SYSTEM\CurrentControlSet\Control\Session Manager\Environment',
                         'MTL_LCORES', V) then
    Result := V;
end;

procedure CurPageChanged(CurPageID: Integer);
begin
  if (CurPageID = wpFinished) and (MtlLcores() <> '') then
    WizardForm.FinishedLabel.Caption := WizardForm.FinishedLabel.Caption + #13#10#13#10 +
      'MTL lcores: ' + MtlLcores() + ', one thread of each reserved core. MTL_LCORES holds ' +
      'them, and MTL takes them when a program gives no lcores. Else give RxTxApp --lcores ' +
      MtlLcores() + '.';
end;

function NeedRestart(): Boolean;
begin
  Result := WizardIsTaskSelected('host') or WizardIsTaskSelected('drivers') or
            WizardIsTaskSelected('vbs');
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then begin
    RunScript('install_drivers.ps1', 'undo', 'uninstall_drivers.log');
    RunScript('windows_setup.ps1', 'undo', 'uninstall_windows_setup.log');
  end;
end;

function UninstallNeedRestart(): Boolean;
begin
  Result := True;
end;
