#Requires -RunAsAdministrator
<#
.SYNOPSIS
The basic test of MTL on Windows: RxTxApp sends sets of two 1080p59 video,
two audio and two ancillary streams from one port and receives them on a
second port.

.DESCRIPTION
run_test.ps1 [-Sets <number>] [-Seconds <number>] [-Ports <TX>,<RX>[,<TX2>,<RX2>]]
             [-DstMac <MAC>[,<MAC2>]] [-Ip <TX IP>,<RX IP>] [-Ptp] [-Avx512]
             [-Extra <RxTxApp options>] [-Detach]

-Sets: the number of sets. -Seconds: the test time. With no -Sets or no
-Seconds, the test asks for it (the defaults are 1 set and 30 s; the time
can have a unit: 90s, 20m, 1h). Each stream of a set has its own queue on each port, so a set needs 6
RX queues: a VF with 16 queues takes 2 sets. A VF with a 512-entry RSS LUT on
a Linux host takes more (doc/platforms/windows_vm.md).

The two ports must reach each other: two VFs of one PF, or two PFs on one
network. The default ports are the first two NetUIO ports
(install_drivers.ps1 status). With four ports, the test has two TX and RX
pairs (port 0 to port 1, port 2 to port 3), and each pair takes half of the
sets. Use it when one VF has too few queues: a Windows VF with more than 16
queue pairs hangs at its reset (the iavf queue request), so use more VFs, not
a larger VF. The lcores are one thread of each core that windows_setup.ps1
reserved. The configuration, the source files and the log are in
C:\ProgramData\MTL\test.

The multicast group comes from the computer name, so two hosts on one network
do not send to one group. A VF also sends a multicast stream out of its PF
port, to the switch. -DstMac: the MAC of the RX port (on a KVM host,
`ip link show <pf>`). The test then sends unicast to that MAC with no ARP,
and the stream between two VFs of one PF stays in the adapter. A VF of a KVM host with the in-tree ice driver gets
no flow rule: then the test runs again with --rss_mode l3_l4. With four
ports, give one MAC for each RX port: -DstMac <MAC of port 1>,<MAC of port 3>.

-Ip: the IP addresses of the TX and the RX port (default 192.168.96.10 and
192.168.96.20; port 2 and port 3 get the next address). -Ptp: the MTL PTP
client on the TX port (--ptp), and a dedicated lcore for the system tasks of
MTL (--dedicated_sys_lcore), so the PTP work does not delay a scheduler. The
test then gives the grandmaster that MTL follows and the PTP delta. MTL takes
the first PTP Announce of each domain: keep one grandmaster on the network.
-Avx512: the AVX-512 packet path (--rxtx_simd_512), on a CPU with AVX-512.
-Extra: more RxTxApp options, for example '--tx_copy_once --nb_rx_desc 4096'.

-Detach: start the test in a new process that does not end with the session,
and return at once. Windows OpenSSH stops each process of a session when the
session closes, so use -Detach for a long test over SSH. The output of the
test goes to run_test.out in the test folder; the last line is PASS or FAIL.
In the first 10 minutes after Windows starts, the test gives a warning: the
start-up work of Windows stops the CPUs for up to 4 ms.

.EXAMPLE
.\run_test.ps1
.\run_test.ps1 -Sets 4 -Ports 0000:01:00.0,0000:02:00.0 -Seconds 60
.\run_test.ps1 -DstMac 02:00:00:00:00:02
.\run_test.ps1 -Sets 2 -Seconds 4h -Ptp -Avx512 -Detach
.\run_test.ps1 -Ports 0000:01:00.0,0000:02:00.0,0000:03:00.0,0000:04:00.0 -Sets 4
#>
param(
    [int]$Sets = 0,
    [string[]]$Ports = @(),
    [int]$Seconds = 0,
    [string[]]$DstMac = @(),
    [string[]]$Ip = @('192.168.96.10', '192.168.96.20'),
    [switch]$Ptp,
    [switch]$Avx512,
    [string]$Extra = '',
    [switch]$Detach
)

$ErrorActionPreference = 'Stop'
$DstMac = @($DstMac | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
foreach ($m in $DstMac) {
    if ($m -notmatch '^([0-9A-Fa-f]{2}[:-]){5}[0-9A-Fa-f]{2}$') {
        Write-Host "-DstMac $m is not a MAC address, for example 02:00:00:00:00:02."
        exit 1
    }
}
$Ip = @($Ip | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
foreach ($a in $Ip) {
    if ($a -notmatch '^\d{1,3}(\.\d{1,3}){3}$') { Write-Host "-Ip $a is not an IPv4 address."; exit 1 }
}
if ($Ip.Count -ne 2) { Write-Host '-Ip takes two addresses: the TX port and the RX port.'; exit 1 }
$Dir = Join-Path $env:ProgramData 'MTL\test'
. (Join-Path $PSScriptRoot 'protect_folder.ps1')
Protect-MtlFolder (Split-Path $Dir)
New-Item -ItemType Directory -Force -Path $Dir | Out-Null

# -Detach: run this script again in a process of WMI, which does not end with
# the SSH session, with the same options and no question.
if ($Detach) {
    if ($Sets -lt 1) { $Sets = 1 }
    if ($Seconds -lt 1) { $Seconds = 30 }
    $out = Join-Path $Dir 'run_test.out'
    $a = "-Sets $Sets -Seconds $Seconds -Ip $($Ip -join ',')"
    if ($Ports.Count) { $a += " -Ports $($Ports -join ',')" }
    if ($DstMac.Count) { $a += " -DstMac $($DstMac -join ',')" }
    if ($Ptp) { $a += ' -Ptp' }
    if ($Avx512) { $a += ' -Avx512' }
    if ($Extra) { $a += " -Extra `"$Extra`"" }
    # cmd.exe writes the output: a powershell.exe that WMI starts directly
    # with -Command and a redirection ends at once and writes nothing.
    $ps = "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
    $cmd = "cmd.exe /d /c `"`"$ps`" -NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" $a > `"$out`" 2>&1 < NUL`""
    $r = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine = $cmd; CurrentDirectory = $Dir }
    if ($r.ReturnValue -ne 0) { Write-Host "Win32_Process Create failed: $($r.ReturnValue)"; exit 1 }
    Write-Host "The test runs in process $($r.ProcessId). Output: $out; RxTxApp log: $(Join-Path $Dir 'test.log')"
    exit 0
}

# The PCI addresses of the NetUIO ports that work, in order. NetUIO also drives
# the DSA devices of install_drivers.ps1, which are not ports.
function Get-NetuioPorts {
    $dsa = '^PCI\\VEN_8086&DEV_(0B25|11FB|1212)&'
    $list = foreach ($d in Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue) {
        if ($d.InstanceId -notlike 'PCI\*' -or $d.Status -ne 'OK' -or $d.InstanceId -match $dsa) { continue }
        $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($d.InstanceId)"
        if ((Get-ItemProperty -Path $key -Name Service -ErrorAction SilentlyContinue).Service -ne 'netuio') { continue }
        $bus = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_BusNumber).Data
        $adr = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_Address).Data
        '0000:{0:x2}:{1:x2}.{2:x}' -f $bus, ($adr -shr 16), ($adr -band 0xffff)
    }
    return , @($list | Sort-Object)
}

# SetConsoleCtrlHandler(NULL, TRUE): this process ignores Ctrl+C.
# GenerateConsoleCtrlEvent(0, 0): Ctrl+C to each process of the console.
# A second run in one window has the type already.
if (-not ('MtlTest.Console' -as [type])) {
    Add-Type -Namespace MtlTest -Name Console -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
public static extern bool SetConsoleCtrlHandler(System.IntPtr handler, bool add);
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
public static extern bool GenerateConsoleCtrlEvent(uint ctrlEvent, uint processGroupId);
'@
}

# 75 -> 01:15, 4000 -> 1:06:40
function Format-Time([int]$s) {
    $t = [TimeSpan]::FromSeconds($s)
    if ($t.TotalHours -ge 1) { return '{0}:{1:D2}:{2:D2}' -f [int][math]::Floor($t.TotalHours), $t.Minutes, $t.Seconds }
    return '{0:D2}:{1:D2}' -f $t.Minutes, $t.Seconds
}

# The lcores of windows_setup.ps1 (one thread of each reserved core), or ''
# (MTL then takes MTL_LCORES, or selects).
function Get-Lcores {
    $file = Join-Path $env:ProgramData 'mtl-windows-setup\state.json'
    if (-not (Test-Path $file)) { return '' }
    $st = Get-Content $file -Raw | ConvertFrom-Json
    if (-not $st.PSObject.Properties['Lcores']) { return '' }
    # it goes into the command line of cmd.exe
    $lcores = [string]$st.Lcores
    if ($lcores -notmatch '^\d+(-\d+)?(,\d+(-\d+)?)*$') { throw "Lcores '$lcores' of $file is not a CPU list" }
    return $lcores
}

function New-SourceFile([string]$path, [int]$size) {
    if ((Test-Path $path) -and (Get-Item $path).Length -eq $size) { return }
    $b = New-Object byte[] $size
    (New-Object Random).NextBytes($b)
    [IO.File]::WriteAllBytes($path, $b)
}

$Ports = @($Ports | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
if (-not $Ports.Count) {
    # Get-NetuioPorts gives one array: assign it first, so the pipe gets each port.
    $all = Get-NetuioPorts
    $Ports = @($all | Select-Object -First 2)
}
if ($Ports.Count -lt 2) {
    Write-Host "The test needs two NetUIO ports; there are $($Ports.Count): $($Ports -join ' ')."
    Write-Host 'Run install_drivers.ps1 status, or give -Ports <TX port>,<RX port>.'
    exit 1
}
if ($Ports.Count -ne 2 -and $Ports.Count -ne 4) { Write-Host '-Ports takes two ports (TX, RX) or four (TX, RX, TX, RX).'; exit 1 }
$Pairs = $Ports.Count / 2
if ($DstMac.Count -and $DstMac.Count -ne $Pairs) { Write-Host "-DstMac takes one MAC for each RX port: $Pairs."; exit 1 }
$up = (Get-Date) - (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
if ($up.TotalMinutes -lt 10) {
    Write-Host "Windows started $([int]$up.TotalMinutes) min ago: its start-up work can stop the CPUs for up to 4 ms in the first minutes." -ForegroundColor Yellow
}

Write-Host "Making the test files in $Dir"
if ($Sets -lt 1) {
    $Sets = 1
    if (-not [Console]::IsInputRedirected) {
        $a = Read-Host 'How many sets of 2 video, 2 audio and 2 ancillary streams? [1]'
        if ($a -match '^\s*\d+\s*$' -and [int]$a -ge 1) { $Sets = [int]$a }
    }
}
if ($Seconds -lt 1) {
    $Seconds = 30
    if (-not [Console]::IsInputRedirected) {
        $a = Read-Host 'How long: seconds, or with a unit (90s, 20m, 1h)? [30s]'
        if ($a -match '^\s*(\d+)\s*([smh]?)\s*$' -and [int]$Matches[1] -ge 1) {
            $Seconds = [int]$Matches[1] * @{ '' = 1; 's' = 1; 'm' = 60; 'h' = 3600 }[$Matches[2]]
        }
    }
}
$yuv = Join-Path $Dir 'test_1080p.yuv'
$pcm = Join-Path $Dir 'test.pcm'
$txt = Join-Path $Dir 'test.txt'
New-SourceFile $yuv (1920 * 1080 * 5 / 2 * 10) # 10 frames, YUV 4:2:2 10-bit
New-SourceFile $pcm (48000 * 2 * 2 * 4) # 4 s, PCM16 stereo 48 kHz
if (-not (Test-Path $txt)) { Set-Content -Path $txt -Value 'MTL test' -Encoding ASCII }

$h = [Security.Cryptography.MD5]::Create().ComputeHash([Text.Encoding]::UTF8.GetBytes($env:COMPUTERNAME))
# The next address: 192.168.96.10 -> 192.168.96.11.
function Get-NextIp([string]$a) { $b = $a -split '\.'; $b[3] = [string]([int]$b[3] + 1); return $b -join '.' }
$video = @{ type = 'frame'; pacing = 'gap'; start_port = 20000; payload_type = 112
    tr_offset = 'default'; video_format = 'i1080p59'; pg_format = 'YUV_422_10bit' }
$audio = @{ type = 'frame'; start_port = 30000; payload_type = 111; audio_format = 'PCM16'
    audio_channel = @('ST'); audio_sampling = '48kHz'; audio_ptime = '1'; audio_url = $pcm.Replace('\', '/') }
$anc = @{ type = 'frame'; start_port = 40000; payload_type = 113 }
$interfaces = @(); $txs = @(); $rxs = @(); $groups = @()
for ($p = 0; $p -lt $Pairs; $p++) {
    $txIp = if ($p) { Get-NextIp $Ip[0] } else { $Ip[0] }
    $rxIp = if ($p) { Get-NextIp $Ip[1] } else { $Ip[1] }
    $interfaces += @{ name = $Ports[2 * $p]; ip = $txIp }, @{ name = $Ports[2 * $p + 1]; ip = $rxIp }
    # Each pair takes half of the sets: the first pair takes the odd one.
    $n = if ($p) { [math]::Floor($Sets / 2) } else { $Sets - [math]::Floor($Sets / 2) * ($Pairs - 1) }
    if ($n -lt 1) { continue }
    $group = "239.96.$(10 + $h[0] % 240).$(1 + ($h[1] + $p) % 250)"
    $groups += $group
    # Unicast to the RX port (-DstMac), else the multicast group.
    $dip = if ($DstMac.Count) { $rxIp } else { $group }
    $sip = if ($DstMac.Count) { $txIp } else { $group }
    $r = @{ replicas = 2 * $n }
    $txs += @{ dip = @($dip); interface = @(2 * $p)
        video = @($video + $r + @{ packing = 'BPM'; video_url = $yuv.Replace('\', '/') })
        audio = @($audio + $r)
        ancillary = @($anc + $r + @{ ancillary_format = 'closed_caption'; ancillary_url = $txt.Replace('\', '/'); ancillary_fps = 'p59' }) }
    $rxs += @{ ip = @($sip); interface = @(2 * $p + 1)
        video = @($video + $r + @{ display = $false })
        audio = @($audio + $r)
        ancillary = @($anc + $r) }
}
$config = [ordered]@{ interfaces = $interfaces; tx_sessions = $txs; rx_sessions = $rxs }
$json = Join-Path $Dir 'test.json'
$config | ConvertTo-Json -Depth 8 | Set-Content -Path $json -Encoding ASCII

$lcores = Get-Lcores
$base = @('--config_file', $json, '--test_time', "$Seconds")
if ($lcores -ne '') { $base += @('--lcores', "`"$lcores`"") }
# RxTxApp sends to the MAC of --p_tx_dst_mac from interface 0 and of
# --r_tx_dst_mac from interface 1: four ports cannot be all unicast.
if ($DstMac.Count -eq 1) { $base += @('--p_tx_dst_mac', ($DstMac[0] -replace '-', ':')) }
if ($DstMac.Count -gt 1) { Write-Host 'With four ports the test sends multicast: RxTxApp has a destination MAC for interface 0 and 1 only.'; exit 1 }
if ($Ptp) { $base += @('--ptp', '--dedicated_sys_lcore') }
if ($Avx512) { $base += @('--rxtx_simd_512') }
if ($Extra.Trim()) { $base += @($Extra.Trim() -split '\s+') }

# Run RxTxApp in the background. Its log goes to $log, and the window shows
# each new line of it with no time stamp ($log keeps the full line), under a
# status line that turns while RxTxApp runs. A key (or Ctrl+C) stops RxTxApp
# as Ctrl+C does: it stops its sessions and gives its results. A second key
# kills it. Gives the result lines and the exit code.
function Invoke-Test([string[]]$extra, [string]$log) {
    # A line of a program on its standard error must not stop the script.
    $ErrorActionPreference = 'Continue'
    $all = @($base + $extra | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } })
    Write-Host "RxTxApp $($all -join ' ')"
    Write-Host "  $Seconds s; log $log"
    Remove-Item -Path $log -ErrorAction SilentlyContinue
    # cmd.exe writes the standard output and error of RxTxApp to one file, in order.
    $p = Start-Process cmd.exe -ArgumentList "/d /s /c `"RxTxApp.exe $($all -join ' ') > `"$log`" 2>&1`"" -NoNewWindow -PassThru
    $null = $p.Handle # Without the handle, PowerShell 5.1 loses the exit code.
    # Ctrl+C is for RxTxApp now: the script goes on and gives the results.
    $keys = -not [Console]::IsInputRedirected
    if ($keys) { [void][MtlTest.Console]::SetConsoleCtrlHandler([IntPtr]::Zero, $true) }
    $stops = 0
    # No status line when the output goes to a file or a pipe.
    $spin = if ([Console]::IsOutputRedirected) { '' } else { '|/-\' }
    $width = 79
    try { $width = $Host.UI.RawUI.WindowSize.Width - 1 } catch { }
    $t0 = Get-Date
    $pos = 0
    $rest = ''
    $i = 0
    try {
        while ($true) {
            $exited = $p.HasExited
            $new = @()
            if (Test-Path $log) {
                $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
                try {
                    if ($fs.Length -gt $pos) {
                        $null = $fs.Seek($pos, 'Begin')
                        $buf = New-Object byte[] ($fs.Length - $pos)
                        $n = $fs.Read($buf, 0, $buf.Length)
                        $pos += $n
                        $parts = ($rest + [Text.Encoding]::UTF8.GetString($buf, 0, $n)) -split "`r?`n"
                        $rest = $parts[-1]
                        if ($parts.Count -gt 1) { $new = @($parts[0..($parts.Count - 2)]) }
                    }
                } finally { $fs.Close() }
            }
            if ($exited -and $rest -ne '') { $new += $rest; $rest = '' }
            if ($new.Count -and $spin) { Write-Host -NoNewline ("`r" + ' ' * $width + "`r") }
            foreach ($l in $new) { Write-Host ($l -replace '^MTL: \d{4}-\d\d-\d\d \d\d:\d\d:\d\d, ', 'MTL: ') }
            if ($exited) { break }
            if ($keys -and [Console]::KeyAvailable) {
                $null = [Console]::ReadKey($true)
                $stops++
                if ($spin) { Write-Host -NoNewline ("`r" + ' ' * $width + "`r") }
                if ($stops -eq 1) {
                    Write-Host 'Stopping RxTxApp after a key; it gives its results. A second key kills it.' -ForegroundColor Yellow
                    [void][MtlTest.Console]::GenerateConsoleCtrlEvent(0, 0)
                } else {
                    Write-Host 'Killing RxTxApp.' -ForegroundColor Yellow
                    & taskkill.exe /PID $p.Id /T /F *> $null
                }
            }
            if ($spin) {
                $sec = [int]((Get-Date) - $t0).TotalSeconds
                $hint = if ($keys) { ' (a key stops it)' } else { '' }
                Write-Host -NoNewline ("`r{0} RxTxApp runs: {1} of {2}{3}" -f $spin[$i % 4], (Format-Time $sec), (Format-Time $Seconds), $hint)
                $i++
            }
            Start-Sleep -Milliseconds 200
        }
        if ($spin) { Write-Host -NoNewline ("`r" + ' ' * $width + "`r") }
    } finally {
        if ($keys) { [void][MtlTest.Console]::SetConsoleCtrlHandler([IntPtr]::Zero, $false) }
        # The script stops for another cause: stop RxTxApp too.
        if (-not $p.HasExited) { & taskkill.exe /PID $p.Id /T /F *> $null }
    }
    $code = $p.ExitCode
    $lines = @(Select-String -Path $log -Pattern '\w+_result\(\d+\), (OK|FAILED).*' | ForEach-Object {
            [pscustomobject]@{ State = $_.Matches[0].Groups[1].Value; Text = $_.Matches[0].Value } })
    return [pscustomobject]@{ Code = $code; Lines = $lines }
}

Write-Host "Sets: $Sets ($(2 * $Sets) video, $(2 * $Sets) audio, $(2 * $Sets) ancillary); time $(Format-Time $Seconds)"
for ($p = 0; $p -lt $Pairs; $p++) {
    Write-Host "Ports: TX $($Ports[2 * $p]), RX $($Ports[2 * $p + 1]); $(if ($DstMac.Count) { "unicast to $($DstMac[$p])" } else { "group $($groups[$p])" })"
}
Write-Host "lcores $(if ($lcores) { $lcores } else { 'MTL selects' })$(if ($Ptp) { '; PTP on' })$(if ($Avx512) { '; AVX-512' })"
$log = Join-Path $Dir 'test.log'
$r = Invoke-Test @() $log
if ($r.Code -ne 0 -and (Select-String -Path $log -Pattern 'rte_flow_create fail|Init FDIR .* failed' -Quiet)) {
    Write-Host 'The VF gets no flow rule (in-tree ice driver on the host?): run again with --rss_mode l3_l4.'
    $log = Join-Path $Dir 'test_rss.log'
    $r = Invoke-Test @('--rss_mode', 'l3_l4') $log
}

Write-Host ''
foreach ($l in $r.Lines) { Write-Host "  $($l.Text)" }
if ($Ptp) {
    # MTL logs the clk_id of the master on the line after 'master initialized'.
    $gm = $null
    $init = Select-String -Path $log -Pattern 'master initialized' -Context 0, 1 | Select-Object -Last 1
    if ($init -and @($init.Context.PostContext).Count -gt 0 -and $init.Context.PostContext[0] -match 'clk_id: ([0-9a-f:]{23})') { $gm = $Matches[1] }
    $delta = @(Select-String -Path $log -Pattern 'PTP\(\d\): delta avg (-?\d+), min (-?\d+), max (-?\d+)' | Select-Object -Last 3)
    if ($gm) { Write-Host "  PTP grandmaster: $gm" } else { Write-Host '  PTP: no grandmaster found (no Announce?)' -ForegroundColor Yellow }
    foreach ($d in $delta) { Write-Host "  $($d.Matches[0].Value) ns" }
}
$ok = @($r.Lines | Where-Object { $_.State -eq 'OK' }).Count
# Each set: 2 TX video, then 2 RX of each of video, audio and ancillary.
$pass = $r.Code -eq 0 -and $ok -ge 8 * $Sets -and $ok -eq $r.Lines.Count
Write-Host ''
if ($pass) { Write-Host "PASS: $ok streams OK ($Sets sets)" -ForegroundColor Green }
else {
    Write-Host "FAIL: $ok of $(8 * $Sets) results OK, exit code $($r.Code). See $log" -ForegroundColor Red
    $cut = Select-String -Path $log -Pattern 'cut to the device max tx (\d+) rx (\d+)' | Select-Object -First 1
    if (Select-String -Path $log -Pattern 'link down' -Quiet) {
        Write-Host 'A port had no link for a time: a PF link can take 25 s to come up. Check the cable and the switch port, or give more -Seconds.' -ForegroundColor Yellow
    }
    if ($cut) {
        Write-Host "The port has $($cut.Matches[0].Groups[2].Value) RX queues, and each set needs 6: use fewer sets, or a VF with a 512-entry RSS LUT (doc/platforms/windows_vm.md)." -ForegroundColor Yellow
    }
}
# not the exit code of the last native program of the script
if (-not $pass) { exit 1 }
exit 0
