#Requires -RunAsAdministrator
<#
.SYNOPSIS
Prepare a Windows host for MTL: the DPDK drivers, large pages, and cores
that only the MTL scheduler threads use.

.DESCRIPTION
windows_setup.ps1 status|apply|undo [-SchedulerCpus <list>|auto[:<cores>]] [-Items <names>]

The items, in order:

  testsign   bcdedit testsigning on. NetUIO and virt2phys are test-signed.
             Secure Boot must be off.
  lockpages  "Lock pages in memory" for -User. DPDK uses large pages.
  dirs       C:\temp (the MTL lcore lock file) and C:\dpdk\lib (ice.pkg).
  path       -BinDir (RxTxApp.exe, libmtl.dll and the DLLs they need) at the
             end of the machine PATH, so RxTxApp starts from any shell. At
             the end, it does not hide a program of Windows. The default is
             the bin folder of the installer, or C:\msys64\ucrt64\bin for a
             source build.
  cpusets    ReservedCpuSets = -SchedulerCpus. Windows then runs on these
             CPUs only a thread with a hard affinity to them
             (SetThreadGroupAffinity). Windows ignores a CPU Set selection
             (SetThreadSelectedCpuSets) of a reserved CPU. The machine
             variable MTL_LCORES gets the lcores: the first thread of each
             reserved core. MTL takes it when the program gives no lcores
             (RxTxApp --lcores, FFmpeg -lcores). An lcore out of the reserved
             CPUs shares its CPU with Windows threads, and two lcores on the
             two threads of one core make each other late: in both cases the
             RX drops packets.
  irq        The interrupt affinity policy of each PCI device: the CPUs that
             -SchedulerCpus does not name.
  power      The Ultimate Performance power plan (High performance when the
             first is not available), no core parking, minimum processor
             state 100 %, and no CPU idle states (IdleDisable): a CPU that
             wakes from an idle state starts a scheduler late. The CPUs then
             use more power.
  rss        Receive Side Scaling (RSS) of each RSS-capable network adapter
             on CPUs 0 up to the first scheduler CPU, so that the DPCs of the
             NICs stay off the MTL cores. It runs last: a change of RSS
             restarts the adapter. It does not change the adapter of the
             default route or of the SSH session of the script; undo keeps
             it too, and names the command to run from its console.

Only when -Items names them, because they lower the security of Windows (use
them on a test or lab host only):

  defender   Microsoft Defender exclusions for -ExcludePaths and for the
             files that the processes of -ExcludeProcesses open. The default
             paths are the folder of the installer and C:\dpdk, or C:\mtl,
             C:\msys64 and C:\dpdk for a source build; the default processes
             are RxTxApp.exe, ffmpeg.exe, ffplay.exe and ffprobe.exe of
             -BinDir, with their full paths (the FFmpeg with the MTL devices
             writes its files anywhere). With no exclusion, Defender used 1.8
             CPUs to scan the files that FFmpeg wrote, and the RX lost each
             stream.
  vbs        Virtualization-based security and Memory Integrity (HVCI) off,
             and with VBS Credential Guard. Nobody has tested NetUIO and
             virt2phys with Memory Integrity on: use it only when a driver
             does not load.
  dps        The Diagnostic Policy Service (DPS) disabled and stopped. Its
             resource usage monitor (SRUM) reads the pool tag table of the
             kernel about each 16 minutes, two times. Each read runs work
             on each CPU, also on a reserved CPU, and stops each CPU for
             about 1 ms: a TX scheduler then sends a frame up to 2 ms late.
             Without DPS, Windows keeps no SRUM data (the App history of
             Task Manager, the data usage) and runs no automatic problem
             diagnosis. A DPS that does not stop in 15 s stops at the
             restart.
  search     Windows Search (WSearch) and SysMain disabled and stopped.
             Their index and prefetch work ran on each CPU and stalled the
             RX of a VM. Without them, the search of Start and of File
             Explorer does not use an index, and Windows does not prefetch
             programs.
  updates    No Windows Update while MTL runs.
             The services wuauserv and UsoSvc are disabled and stopped, and
             the policy NoAutoUpdate is 1. The Defender signature updates
             come through Windows Update, so they stop too. An update
             stops the CPUs of Windows: a Defender update stopped a VM for
             22 ms, and its RX port dropped 333290 packets. Use it for a
             long run, and run undo -Items updates after it.

apply records the value of an item before it changes the item, in
C:\ProgramData\mtl-windows-setup\state.json, and only the first time. undo
puts these values back, also when an item failed after the first value.
Both are safe to run again. status and undo do each item. testsign,
cpusets, irq and vbs take effect after a restart of Windows; lockpages at
the next logon.

Do not reserve CPU 0, keep two CPUs or more for Windows, and reserve both
threads of a core when SMT is on. -SchedulerCpus auto does this: the last
half of the cores of the NUMA node of the NetUIO ports (of CPU 0 when no
port gives its node), at most 8 cores, each core with all its threads, all
in the last processor group of the node. With fewer than 4 cores on that
node, auto reserves no CPU. auto:<cores> reserves that number of cores:
give one core for each MTL scheduler (one lcore), and one more for each
process with a dedicated system lcore. On a host that copies with the CPU,
a 2160p59.94 stream takes one scheduler (-sch_session_quota 4): 11 TX and 11
RX 2160p59.94 streams in two processes with --dedicated_sys_lcore take
auto:24.

A CPU number is the number that DPDK gives the CPU: the CPUs of processor
group 0, then of group 1, and so on. With 64 CPUs in group 0 and 16 in group
1, CPU 64 is the first CPU of group 1 and CPU 80 the first of group 2.

.EXAMPLE
.\windows_setup.ps1 apply -SchedulerCpus 8-15
.\windows_setup.ps1 apply -SchedulerCpus auto
.\windows_setup.ps1 apply -SchedulerCpus auto:24
.\windows_setup.ps1 status
.\windows_setup.ps1 undo -Items cpusets,irq,rss
.\windows_setup.ps1 apply -Items defender,dps,search,updates
#>
param(
    [Parameter(Position = 0)]
    [ValidateSet('status', 'apply', 'undo')]
    [string]$Action = 'status',
    [string]$SchedulerCpus = '',
    [ValidateSet('testsign', 'lockpages', 'dirs', 'path', 'cpusets', 'irq', 'power', 'defender', 'vbs', 'dps', 'search', 'updates', 'rss')]
    [string[]]$Items = @('testsign', 'lockpages', 'dirs', 'path', 'cpusets', 'irq', 'power', 'rss'),
    [string]$User = $env:USERNAME,
    [string[]]$ExcludePaths = @(),
    [string[]]$ExcludeProcesses = @(),
    [Alias('MsysBin')]
    [string]$BinDir = '',
    [switch]$Restart
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'protect_folder.ps1')
# The installer puts this script in <MTL>\scripts, beside <MTL>\bin. A source
# build puts its programs in MSYS2.
$App = Split-Path $PSScriptRoot -Parent
$Installed = Test-Path (Join-Path $App 'bin\libmtl.dll')
if ($BinDir -eq '') { $BinDir = if ($Installed) { Join-Path $App 'bin' } else { 'C:\msys64\ucrt64\bin' } }
# A bare image name excludes a program of that name in each folder.
if (-not $ExcludeProcesses.Count) { $ExcludeProcesses = @('RxTxApp.exe', 'ffmpeg.exe', 'ffplay.exe', 'ffprobe.exe' | ForEach-Object { Join-Path $BinDir $_ }) }
if (-not $ExcludePaths.Count) { $ExcludePaths = if ($Installed) { @($App, 'C:\dpdk') } else { @('C:\mtl', 'C:\msys64', 'C:\dpdk') } }
$StateFile = Join-Path $env:ProgramData 'mtl-windows-setup\state.json'
$KernelKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\kernel'
$DgKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard'
$HvciKey = "$DgKey\Scenarios\HypervisorEnforcedCodeIntegrity"
$WuKey = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\WindowsUpdate\AU'
$WuServices = @('wuauserv', 'UsoSvc')
$SearchServices = @('WSearch', 'SysMain')
$UltimateGuid = 'e9a42b02-d5df-448d-aa00-03f14749eb61'
$HighPerfGuid = '8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c'
$script:NeedRestart = @()
$script:Failed = $false

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class MtlCpuSet {
    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESSOR_NUMBER {
        public ushort Group;
        public byte Number;
        public byte Reserved;
    }
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetSystemCpuSetInformation(byte[] info, uint length,
        out uint returned, IntPtr process, uint flags);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetNumaProcessorNodeEx(ref PROCESSOR_NUMBER proc,
        out ushort node);
}
'@

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

function Get-State {
    if (Test-Path $StateFile) { return Get-Content $StateFile -Raw | ConvertFrom-Json }
    return [pscustomobject]@{}
}

function Save-State($state) {
    New-Item -ItemType Directory -Force -Path (Split-Path $StateFile) | Out-Null
    $state | ConvertTo-Json -Depth 8 | Set-Content -Path $StateFile -Encoding UTF8
}

function Set-StateItem($state, [string]$name, $value) {
    $state | Add-Member -NotePropertyName $name -NotePropertyValue $value -Force
}

function Remove-StateItem($state, [string]$name) {
    $state.PSObject.Properties.Remove($name)
}

# A service can stay StopPending for minutes: wait 15 s at most.
function Stop-ServiceBounded([string]$name) {
    Stop-Service -Name $name -Force -NoWait -ErrorAction SilentlyContinue
    $svc = Get-Service -Name $name
    try { $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(15)) } catch { }
    $svc.Refresh()
    return [string]$svc.Status
}

function Result([string]$item, [string]$st, [string]$detail) {
    if ($st -eq 'error') { $script:Failed = $true }
    if ($st -eq 'restart') { $script:NeedRestart += $item }
    [pscustomobject]@{ Item = $item; State = $st; Detail = $detail }
}

# "8-15,20" -> 8,9,...,15,20
function ConvertTo-CpuList([string]$text) {
    $cpus = @()
    foreach ($part in ($text -split ',')) {
        $p = $part.Trim()
        if ($p -eq '') { continue }
        if ($p -match '^(\d+)-(\d+)$') { $cpus += [int]$Matches[1]..[int]$Matches[2] }
        elseif ($p -match '^\d+$') { $cpus += [int]$p }
        else { throw "bad CPU list part: '$p'" }
    }
    return @($cpus | Sort-Object -Unique)
}

# 8,9,10,11,20 -> "8-11,20"
function ConvertTo-CpuRange([int[]]$cpus) {
    $parts = @()
    $sorted = @($cpus | Sort-Object -Unique)
    for ($i = 0; $i -lt $sorted.Count; $i++) {
        $a = $sorted[$i]
        while ($i + 1 -lt $sorted.Count -and $sorted[$i + 1] -eq $sorted[$i] + 1) { $i++ }
        $parts += if ($a -eq $sorted[$i]) { "$a" } else { "$a-$($sorted[$i])" }
    }
    return $parts -join ','
}

# Each CPU set of the system. Cpu is the number that DPDK gives the CPU: the
# rank by group, then by logical processor index (lib/eal/windows/eal_lcore.c).
function Get-CpuSets {
    $len = [uint32]0
    [void][MtlCpuSet]::GetSystemCpuSetInformation($null, 0, [ref]$len, [IntPtr]::Zero, 0)
    $buf = New-Object byte[] $len
    if (-not [MtlCpuSet]::GetSystemCpuSetInformation($buf, $len, [ref]$len, [IntPtr]::Zero, 0)) {
        throw "GetSystemCpuSetInformation failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    }
    $sets = @()
    $off = 0
    while ($off -lt $len) {
        $size = [BitConverter]::ToUInt32($buf, $off)
        $group = [BitConverter]::ToUInt16($buf, $off + 12)
        $lp = $buf[$off + 14]
        $pn = New-Object MtlCpuSet+PROCESSOR_NUMBER
        $pn.Group = $group
        $pn.Number = $lp
        $pn.Reserved = 0
        $globalNode = [uint16]0
        $numa = if ([MtlCpuSet]::GetNumaProcessorNodeEx([ref]$pn, [ref]$globalNode)) { [int]$globalNode } else { [int]$buf[$off + 17] }
        $sets += [pscustomobject]@{
            Id    = [BitConverter]::ToUInt32($buf, $off + 8)
            Group = $group
            Lp    = $lp
            Core  = $buf[$off + 15]
            Numa  = $numa
            Flags = $buf[$off + 19]
            Cpu   = 0
        }
        $off += $size
    }
    $sets = @($sets | Sort-Object Group, Lp)
    for ($i = 0; $i -lt $sets.Count; $i++) { $sets[$i].Cpu = $i }
    return $sets
}

# A bit mask of CPUs, least significant byte first, in $bytes bytes.
function ConvertTo-Mask([int[]]$cpus, [int]$bytes) {
    $mask = New-Object byte[] $bytes
    foreach ($c in $cpus) { $mask[[math]::Floor($c / 8)] = $mask[[math]::Floor($c / 8)] -bor (1 -shl ($c % 8)) }
    return , $mask
}

# Windows ReservedCpuSets uses 64 bits per processor group (bit = Group * 64 + Lp),
# even when a group holds fewer than 64 logical processors.
function ConvertTo-CpuSetMask([int[]]$cpus, $sets) {
    $maxGroup = 0
    foreach ($s in $sets) { if ($s.Group -gt $maxGroup) { $maxGroup = [int]$s.Group } }
    $bytes = 8 * ($maxGroup + 1)
    $mask = New-Object byte[] $bytes
    foreach ($s in ($sets | Where-Object { $cpus -contains $_.Cpu })) {
        $bit = ([int]$s.Group * 64) + [int]$s.Lp
        $mask[[math]::Floor($bit / 8)] = $mask[[math]::Floor($bit / 8)] -bor (1 -shl ($bit % 8))
    }
    return , $mask
}

function ConvertTo-Hex($bytes) {
    if ($null -eq $bytes) { return '(none)' }
    return (@($bytes) | ForEach-Object { '{0:x2}' -f [int]$_ }) -join ''
}

function Get-RegValue([string]$key, [string]$name) {
    $p = Get-ItemProperty -Path $key -Name $name -ErrorAction SilentlyContinue
    if ($null -eq $p) { return $null }
    return $p.$name
}

function Restore-RegValue([string]$key, [string]$name, $value, [string]$type) {
    if ($null -eq $value) {
        Remove-ItemProperty -Path $key -Name $name -ErrorAction SilentlyContinue
    } else {
        if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
        if ($type -eq 'Binary') { $value = [byte[]]@($value) }
        Set-ItemProperty -Path $key -Name $name -Value $value -Type $type
    }
}

# The NUMA node of most NetUIO ports, the lowest on a tie; -1 with no port that
# gives one. The DSA devices of NetUIO do not count.
function Get-PortNumaNode {
    $dsa = '^PCI\\VEN_8086&DEV_(0B25|11FB|1212)&'
    $nodes = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object {
            $_.InstanceId -notmatch $dsa -and
            (Get-RegValue "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)" 'Service') -eq 'netuio'
        } | ForEach-Object {
                (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Numa_Node -ErrorAction SilentlyContinue).Data
            } | Where-Object { $null -ne $_ })
    if (-not $nodes.Count) { return -1 }
    return [int](@($nodes | Group-Object | Sort-Object @{ Expression = 'Count'; Descending = $true }, @{ Expression = { [int]$_.Name } })[0].Name)
}

# -SchedulerCpus auto[:<cores>]: the last cores of the NUMA node of the NetUIO
# ports (of CPU 0 with no port), in the last processor group of the node: the
# number of cores asked, else half of them, at most 8. Never a CPU of another
# node, which would put the scheduler threads far from the NIC, or of another
# group, whose lcores loop slower.
function Get-AutoCpus([int]$asked) {
    $sets = @(Get-CpuSets)
    $node = Get-PortNumaNode
    if ($node -lt 0) { $node = ($sets | Where-Object { $_.Cpu -eq 0 }).Numa }
    $cores = @($sets | Where-Object { $_.Numa -eq $node } | Group-Object Group, Core | Sort-Object { [int]$_.Group[0].Cpu })
    if (-not $cores.Count) { return , @() }
    $group = $cores[-1].Group[0].Group
    $cores = @($cores | Where-Object { $_.Group[0].Group -eq $group })
    $n = [math]::Min([math]::Floor($cores.Count / 2), 8)
    if ($asked) {
        if ($asked -ge $cores.Count) { throw "auto:$asked`: NUMA node $node has $($cores.Count) cores in processor group $group, keep one or more for Windows" }
        return , @($cores[($cores.Count - $asked)..($cores.Count - 1)] | ForEach-Object { $_.Group.Cpu } | Sort-Object)
    }
    if ($cores.Count -lt 4 -or $n -lt 1) { return , @() }
    return , @($cores[($cores.Count - $n)..($cores.Count - 1)] | ForEach-Object { $_.Group.Cpu } | Sort-Object)
}

# The lcores of MTL: the first reserved thread of each core of $cpus.
function Get-LcoreCpus([int[]]$cpus, $sets) {
    return , @($sets | Where-Object { $cpus -contains $_.Cpu } | Group-Object Group, Core |
            ForEach-Object { ($_.Group | Sort-Object Cpu)[0].Cpu } | Sort-Object)
}

# The CPUs to reserve: -SchedulerCpus, or the CPUs of the last apply.
function Get-SchedulerCpus($state) {
    if ($SchedulerCpus -match '^auto(:([1-9]\d*))?$') { return , (Get-AutoCpus ([int]$Matches[2])) }
    if ($SchedulerCpus -ne '') { return , (ConvertTo-CpuList $SchedulerCpus) }
    if ($state.PSObject.Properties['SchedulerCpus']) { return , (ConvertTo-CpuList $state.SchedulerCpus) }
    return , @()
}

function Test-SchedulerCpus([int[]]$cpus, $sets) {
    $all = @($sets | ForEach-Object Cpu)
    foreach ($c in $cpus) { if ($all -notcontains $c) { throw "CPU $c is not in this system (0-$($all.Count - 1))" } }
    if ($cpus -contains 0) { throw 'do not reserve CPU 0: Windows needs it' }
    if ($all.Count - $cpus.Count -lt 2) { throw 'keep two CPUs or more for Windows' }
    foreach ($s in ($sets | Where-Object { $cpus -contains $_.Cpu })) {
        $siblings = $sets | Where-Object { $_.Group -eq $s.Group -and $_.Core -eq $s.Core -and $cpus -notcontains $_.Cpu }
        foreach ($t in $siblings) { Write-Warning "CPU $($s.Cpu) is reserved, but its SMT sibling CPU $($t.Cpu) is not" }
    }
}

# ---------------------------------------------------------------------------
# Items. Each one takes the action and the state, and gives one result.
# ---------------------------------------------------------------------------

function Item-TestSign([string]$act, $state) {
    $on = [bool](bcdedit.exe /enum '{current}' | Select-String -Pattern '^testsigning\s+Yes' -Quiet)
    $sb = $false
    try { $sb = Confirm-SecureBootUEFI } catch { $sb = $false }
    switch ($act) {
        'status' { return Result 'testsign' $(if ($on) { 'ok' } else { 'differs' }) "testsigning $on, Secure Boot $sb" }
        'apply' {
            if ($on) { return Result 'testsign' 'ok' 'testsigning on' }
            if ($sb) { return Result 'testsign' 'error' 'Secure Boot is on: turn it off in the firmware setup first' }
            if (-not $state.PSObject.Properties['testsign']) { Set-StateItem $state 'testsign' @{ on = $on } }
            bcdedit.exe /set testsigning on | Out-Null
            return Result 'testsign' 'restart' 'testsigning on'
        }
        'undo' {
            if (-not $state.PSObject.Properties['testsign']) { return Result 'testsign' 'ok' 'nothing to undo' }
            $old = [bool]$state.testsign.on
            if (-not $old) { bcdedit.exe /set testsigning off | Out-Null }
            Remove-StateItem $state 'testsign'
            return Result 'testsign' 'restart' "testsigning $old"
        }
    }
}

function Get-LockPagesLines {
    $cfg = Join-Path $env:windir 'Temp\mtl-setup-sec.inf'
    secedit.exe /export /cfg $cfg /areas USER_RIGHTS | Out-Null
    return , @(Get-Content $cfg)
}

function Set-LockPagesLines([string[]]$lines) {
    $cfg = Join-Path $env:windir 'Temp\mtl-setup-sec.inf'
    $lines | Set-Content $cfg -Encoding Unicode
    secedit.exe /configure /db (Join-Path $env:windir 'Temp\mtl-setup-sec.sdb') /cfg $cfg /areas USER_RIGHTS | Out-Null
}

function Item-LockPages([string]$act, $state) {
    $sid = (New-Object System.Security.Principal.NTAccount($User)).Translate([System.Security.Principal.SecurityIdentifier]).Value
    $lines = Get-LockPagesLines
    $i = [array]::FindIndex([string[]]$lines, [Predicate[string]] { param($l) $l -like 'SeLockMemoryPrivilege*' })
    # secedit writes a local account by name, and other accounts as *SID.
    $forms = @("*$sid", $User, "$env:COMPUTERNAME\$User")
    $entries = @()
    if ($i -ge 0) { $entries = @(($lines[$i] -split '=', 2)[1] -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne '' }) }
    $has = @($entries | Where-Object { $forms -contains $_ }).Count -gt 0
    switch ($act) {
        'status' { return Result 'lockpages' $(if ($has) { 'ok' } else { 'differs' }) "$User has the right: $has" }
        'apply' {
            if ($has) { return Result 'lockpages' 'ok' "$User has the right" }
            if (-not $state.PSObject.Properties['lockpages']) { Set-StateItem $state 'lockpages' @{ sid = $sid } }
            if ($i -ge 0) { $lines[$i] = $lines[$i] + ",*$sid" }
            else {
                $j = [array]::IndexOf([string[]]$lines, '[Privilege Rights]')
                $lines = $lines[0..$j] + "SeLockMemoryPrivilege = *$sid" + $lines[($j + 1)..($lines.Count - 1)]
            }
            Set-LockPagesLines $lines
            return Result 'lockpages' 'set' "$User has the right from the next logon"
        }
        'undo' {
            if (-not $state.PSObject.Properties['lockpages']) { return Result 'lockpages' 'ok' 'nothing to undo' }
            $old = $state.lockpages.sid
            if ($i -ge 0) {
                $kept = @($entries | Where-Object { $forms -notcontains $_ -and $_ -ne "*$old" })
                $lines[$i] = if ($kept.Count) { "SeLockMemoryPrivilege = $($kept -join ',')" } else { 'SeLockMemoryPrivilege =' }
                Set-LockPagesLines $lines
            }
            Remove-StateItem $state 'lockpages'
            return Result 'lockpages' 'set' "right removed from $old"
        }
    }
}

function Item-Dirs([string]$act, $state) {
    $dirs = @('C:\temp', 'C:\dpdk\lib')
    $missing = @($dirs | Where-Object { -not (Test-Path $_) })
    $pkg = Test-Path 'C:\dpdk\lib\ice.pkg'
    switch ($act) {
        'status' { return Result 'dirs' $(if ($missing.Count) { 'differs' } else { 'ok' }) "missing: $($missing -join ' '); ice.pkg: $pkg" }
        'apply' {
            if (-not $missing.Count) { return Result 'dirs' 'ok' "ice.pkg: $pkg (the ice PMD needs it for a PF)" }
            if (-not $state.PSObject.Properties['dirs']) { Set-StateItem $state 'dirs' @{ made = $missing } }
            $missing | ForEach-Object { New-Item -ItemType Directory -Force -Path $_ | Out-Null }
            return Result 'dirs' 'set' "made: $($missing -join ' ')"
        }
        'undo' {
            if (-not $state.PSObject.Properties['dirs']) { return Result 'dirs' 'ok' 'nothing to undo' }
            foreach ($d in @($state.dirs.made)) {
                if ((Test-Path $d) -and -not (Get-ChildItem $d -Force)) { Remove-Item $d }
            }
            Remove-StateItem $state 'dirs'
            return Result 'dirs' 'set' 'empty folders removed'
        }
    }
}

# The machine PATH as the registry keeps it (REG_EXPAND_SZ, with %...%).
# [Environment]::SetEnvironmentVariable would write it back as REG_SZ, and
# then %SystemRoot% in it does not expand.
$EnvKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment'
function Get-MachinePath { (Get-Item $EnvKey).GetValue('Path', '', 'DoNotExpandEnvironmentNames') }
function Set-MachinePath([string]$value) {
    Set-ItemProperty -Path $EnvKey -Name Path -Value $value -Type ExpandString
    Send-EnvironmentChange
}

function Set-MtlLcores($value) {
    Restore-RegValue $EnvKey 'MTL_LCORES' $value 'String'
    Send-EnvironmentChange
}

# Tell the running programs that the environment changed.
function Send-EnvironmentChange {
    Add-Type -Namespace MtlEnv -Name Win32 -MemberDefinition @'
[DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Auto)]
public static extern IntPtr SendMessageTimeout(IntPtr hWnd, uint Msg, UIntPtr wParam, string lParam, uint fuFlags, uint uTimeout, out UIntPtr lpdwResult);
'@ -ErrorAction SilentlyContinue
    $r = [UIntPtr]::Zero
    [void][MtlEnv.Win32]::SendMessageTimeout([IntPtr]0xffff, 0x1a, [UIntPtr]::Zero, 'Environment', 2, 5000, [ref]$r)
}

function Item-Path([string]$act, $state) {
    $now = Get-MachinePath
    $parts = @($now -split ';' | Where-Object { $_ -ne '' })
    $has = @($parts | Where-Object { $_.TrimEnd('\') -ieq $BinDir.TrimEnd('\') }).Count -gt 0
    switch ($act) {
        'status' { return Result 'path' $(if ($has) { 'ok' } else { 'differs' }) "$BinDir in the machine PATH: $has" }
        'apply' {
            if ($has) { return Result 'path' 'ok' "$BinDir in the machine PATH" }
            if (-not (Test-Path $BinDir)) { return Result 'path' 'error' "$BinDir is not there: build and install MTL first" }
            # A source build and the installer each add their own folder.
            $added = @()
            if ($state.PSObject.Properties['path']) { $added = @($state.path.entry) }
            Set-StateItem $state 'path' @{ entry = @($added + $BinDir) }
            Set-MachinePath (($parts + $BinDir) -join ';')
            return Result 'path' 'set' "$BinDir added at the end of the machine PATH (a new shell sees it)"
        }
        'undo' {
            if (-not $state.PSObject.Properties['path']) { return Result 'path' 'ok' 'nothing to undo' }
            # Remove only the entries that apply added: keep each later change.
            $entries = @($state.path.entry | ForEach-Object { $_.TrimEnd('\') })
            Set-MachinePath ((@($parts | Where-Object { $entries -notcontains $_.TrimEnd('\') })) -join ';')
            Remove-StateItem $state 'path'
            return Result 'path' 'set' "$($entries -join ', ') removed from the machine PATH"
        }
    }
}

function Item-CpuSets([string]$act, $state) {
    $sets = @(Get-CpuSets)
    $cpus = Get-SchedulerCpus $state
    $now = Get-RegValue $KernelKey 'ReservedCpuSets'
    $allocList = @($sets | Where-Object { $_.Flags -band 2 } | ForEach-Object Cpu)
    $alloc = $allocList -join ','
    $lcores = Get-RegValue $EnvKey 'MTL_LCORES'
    switch ($act) {
        'status' {
            if (-not $cpus.Count) { return Result 'cpusets' 'differs' "ReservedCpuSets $(ConvertTo-Hex $now); no -SchedulerCpus" }
            $want = ConvertTo-CpuSetMask $cpus $sets
            $regOk = (ConvertTo-Hex $now) -eq (ConvertTo-Hex $want)
            $allocOk = $alloc -eq ($cpus -join ',')
            $lcoresOk = $lcores -eq (ConvertTo-CpuRange (Get-LcoreCpus $cpus $sets))
            $st = if ($regOk -and $allocOk -and $lcoresOk) { 'ok' } else { 'differs' }
            return Result 'cpusets' $st "ReservedCpuSets $(ConvertTo-Hex $now), want $(ConvertTo-Hex $want) (CPUs $($cpus -join ',')); allocated now: $alloc; MTL_LCORES $lcores"
        }
        'apply' {
            if (-not $cpus.Count -and $SchedulerCpus -like 'auto*') { return Result 'cpusets' 'skip' 'auto: fewer than 4 cores on the NUMA node of the ports, no CPU reserved' }
            if (-not $cpus.Count) { return Result 'cpusets' 'error' 'give -SchedulerCpus, for example 8-15' }
            Test-SchedulerCpus $cpus $sets
            $want = ConvertTo-CpuSetMask $cpus $sets
            Set-StateItem $state 'SchedulerCpus' ($cpus -join ',')
            $range = ConvertTo-CpuRange (Get-LcoreCpus $cpus $sets)
            Set-StateItem $state 'Lcores' $range
            if ($lcores -ne $range) {
                if (-not $state.PSObject.Properties['mtl_lcores']) { Set-StateItem $state 'mtl_lcores' @{ value = $lcores } }
                Set-MtlLcores $range
            }
            if ((ConvertTo-Hex $now) -eq (ConvertTo-Hex $want)) { return Result 'cpusets' 'ok' "CPUs $($cpus -join ',') reserved" }
            if (-not $state.PSObject.Properties['cpusets']) { Set-StateItem $state 'cpusets' @{ value = $now } }
            Set-ItemProperty -Path $KernelKey -Name 'ReservedCpuSets' -Value $want -Type Binary
            return Result 'cpusets' 'restart' "CPUs $($cpus -join ',') reserved ($(ConvertTo-Hex $want))"
        }
        'undo' {
            if ($state.PSObject.Properties['mtl_lcores']) {
                Set-MtlLcores $state.mtl_lcores.value
                Remove-StateItem $state 'mtl_lcores'
            }
            Remove-StateItem $state 'Lcores'
            Remove-StateItem $state 'SchedulerCpus'
            if (-not $state.PSObject.Properties['cpusets']) { return Result 'cpusets' 'ok' 'MTL_LCORES back; no ReservedCpuSets to undo' }
            $old = $state.cpusets.value
            Restore-RegValue $KernelKey 'ReservedCpuSets' $old 'Binary'
            Remove-StateItem $state 'cpusets'
            return Result 'cpusets' 'restart' "ReservedCpuSets $(ConvertTo-Hex $old)"
        }
    }
}

# Present PCI devices with an interrupt management key, but not NetUIO ones:
# DPDK polls those.
function Get-IrqDevices {
    Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'PCI\*' } | ForEach-Object {
        $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)"
        $svc = Get-RegValue $key 'Service'
        if ((Test-Path "$key\Device Parameters\Interrupt Management") -and $svc -ne 'netuio') {
            [pscustomobject]@{ Id = $_.InstanceId; Name = $_.FriendlyName; Key = "$key\Device Parameters\Interrupt Management\Affinity Policy" }
        }
    }
}

function Item-Irq([string]$act, $state) {
    $cpus = Get-SchedulerCpus $state
    $sets = @(Get-CpuSets)
    $house = @($sets | Where-Object { $_.Group -eq 0 -and $cpus -notcontains $_.Cpu } | ForEach-Object Cpu)
    $want = ConvertTo-Hex (ConvertTo-Mask $house 8)
    $devs = @(Get-IrqDevices)
    $off = @($devs | Where-Object {
            (Get-RegValue $_.Key 'DevicePolicy') -ne 4 -or (ConvertTo-Hex (Get-RegValue $_.Key 'AssignmentSetOverride')) -ne $want })
    switch ($act) {
        'status' {
            if (-not $cpus.Count) { return Result 'irq' 'differs' "$($devs.Count) devices; no -SchedulerCpus" }
            return Result 'irq' $(if ($off.Count) { 'differs' } else { 'ok' }) "$($devs.Count - $off.Count) of $($devs.Count) devices on CPUs $($house -join ',')"
        }
        'apply' {
            if (-not $cpus.Count -and $SchedulerCpus -like 'auto*') { return Result 'irq' 'skip' 'auto: no CPU reserved' }
            if (-not $cpus.Count) { return Result 'irq' 'error' 'give -SchedulerCpus, for example 8-15' }
            if (-not $off.Count) { return Result 'irq' 'ok' "$($devs.Count) devices on CPUs $($house -join ',')" }
            $saved = @{}
            if ($state.PSObject.Properties['irq']) { $state.irq.PSObject.Properties | ForEach-Object { $saved[$_.Name] = $_.Value } }
            foreach ($d in $off) {
                if (-not $saved.ContainsKey($d.Id)) {
                    $saved[$d.Id] = @{ exists = (Test-Path $d.Key)
                        policy = Get-RegValue $d.Key 'DevicePolicy'
                        mask = Get-RegValue $d.Key 'AssignmentSetOverride' }
                }
                New-Item -Path $d.Key -Force | Out-Null
                Set-ItemProperty -Path $d.Key -Name 'DevicePolicy' -Value 4 -Type DWord
                Set-ItemProperty -Path $d.Key -Name 'AssignmentSetOverride' -Value (ConvertTo-Mask $house 8) -Type Binary
            }
            Set-StateItem $state 'irq' $saved
            return Result 'irq' 'restart' "$($off.Count) devices set to CPUs $($house -join ',')"
        }
        'undo' {
            if (-not $state.PSObject.Properties['irq']) { return Result 'irq' 'ok' 'nothing to undo' }
            $n = 0
            $irqEntries = if ($state.irq -is [System.Collections.IDictionary]) { $state.irq.GetEnumerator() } else { $state.irq.PSObject.Properties }
            foreach ($p in $irqEntries) {
                $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($p.Name)\Device Parameters\Interrupt Management\Affinity Policy"
                if (-not $p.Value.exists) { Remove-Item -Path $key -Recurse -Force -ErrorAction SilentlyContinue }
                else {
                    Restore-RegValue $key 'DevicePolicy' $p.Value.policy 'DWord'
                    Restore-RegValue $key 'AssignmentSetOverride' $p.Value.mask 'Binary'
                }
                $n++
            }
            Remove-StateItem $state 'irq'
            return Result 'irq' 'restart' "$n devices back to their old policy"
        }
    }
}

# Highest contiguous CPU from 0 in $house (group 0) so RSS CPUs 0..N never touch
# a reserved scheduler CPU. Returns -1 if CPU 0 is not in $house.
function Get-RssMaxCpu([int[]]$house) {
    if ($house -notcontains 0) { return -1 }
    $max = 0
    while ($house -contains ($max + 1)) { $max++ }
    return $max
}

# Enabled RSS-capable network adapters, or empty if NetAdapter RSS is unavailable.
function Get-RssAdapters {
    try {
        return @(Get-NetAdapterRss -ErrorAction SilentlyContinue | Where-Object { $_.Enabled })
    } catch {
        return @()
    }
}

# A change of RSS restarts the adapter: on the adapter of the default route or of
# the SSH session it drops the session, and the script with it.
function Get-SessionAdapterNames {
    $idx = @(Get-NetRoute -DestinationPrefix '0.0.0.0/0', '::/0' -ErrorAction SilentlyContinue | ForEach-Object InterfaceIndex)
    if ($env:SSH_CONNECTION) {
        $local = ($env:SSH_CONNECTION -split ' ')[2]
        $idx += @(Get-NetIPAddress -IPAddress $local -ErrorAction SilentlyContinue | ForEach-Object InterfaceIndex)
    }
    return , @($idx | Sort-Object -Unique | ForEach-Object { (Get-NetAdapter -InterfaceIndex $_ -ErrorAction SilentlyContinue).Name } | Where-Object { $_ })
}

# A restore from the console of the adapter leaves the saved values in the state.
function Test-RssIsSaved([string]$name, $v) {
    $cur = Get-NetAdapterRss -Name $name -ErrorAction SilentlyContinue
    if (-not $cur) { return $false }
    return ([int]$cur.BaseProcessorGroup -eq [int]$v.baseGroup -and [int]$cur.BaseProcessorNumber -eq [int]$v.base -and
        [int]$cur.MaxProcessorGroup -eq [int]$v.maxGroup -and [int]$cur.MaxProcessorNumber -eq [int]$v.max)
}

function Get-SavedRss($state) {
    $saved = @{}
    if ($state.PSObject.Properties['irq_rss']) {
        $entries = if ($state.irq_rss -is [System.Collections.IDictionary]) { $state.irq_rss.GetEnumerator() } else { $state.irq_rss.PSObject.Properties }
        foreach ($e in $entries) { $saved[$e.Name] = $e.Value }
    }
    return $saved
}

# The state key stays irq_rss: the irq item kept RSS before.
function Item-Rss([string]$act, $state) {
    $cpus = Get-SchedulerCpus $state
    $house = @(Get-CpuSets | Where-Object { $_.Group -eq 0 -and $cpus -notcontains $_.Cpu } | ForEach-Object Cpu)
    $rssMax = Get-RssMaxCpu $house
    $session = Get-SessionAdapterNames
    $all = @(Get-RssAdapters)
    $kept = @($all | Where-Object { $session -contains $_.Name } | ForEach-Object Name)
    $adapters = @($all | Where-Object { $session -notcontains $_.Name })
    $off = @(if ($rssMax -ge 0) {
            $adapters | Where-Object {
                $_.BaseProcessorGroup -ne 0 -or $_.BaseProcessorNumber -ne 0 -or
                $_.MaxProcessorGroup -ne 0 -or $_.MaxProcessorNumber -ne $rssMax }
        })
    $keptMsg = if ($kept.Count) { "; $($kept -join ', ') kept: the default route or this session" } else { '' }
    switch ($act) {
        'status' {
            if (-not $cpus.Count) { return Result 'rss' 'differs' "$($adapters.Count) RSS adapters; no -SchedulerCpus" }
            return Result 'rss' $(if ($off.Count) { 'differs' } else { 'ok' }) "$($adapters.Count - $off.Count) of $($adapters.Count) RSS adapters on CPUs 0-$rssMax$keptMsg"
        }
        'apply' {
            if (-not $cpus.Count -and $SchedulerCpus -like 'auto*') { return Result 'rss' 'skip' 'auto: no CPU reserved' }
            if (-not $cpus.Count) { return Result 'rss' 'error' 'give -SchedulerCpus, for example 8-15' }
            foreach ($k in $kept) { Write-Warning "RSS of $k stays: a change restarts the adapter of the default route or of this session" }
            if (-not $off.Count) { return Result 'rss' 'ok' "$($adapters.Count) RSS adapters on CPUs 0-$rssMax$keptMsg" }
            $saved = Get-SavedRss $state
            $failed = @()
            foreach ($a in $off) {
                if (-not $saved.ContainsKey($a.Name)) {
                    $saved[$a.Name] = @{
                        baseGroup = [int]$a.BaseProcessorGroup
                        base      = [int]$a.BaseProcessorNumber
                        maxGroup  = [int]$a.MaxProcessorGroup
                        max       = [int]$a.MaxProcessorNumber
                    }
                    Set-StateItem $state 'irq_rss' $saved
                    Save-State $state
                }
                try { Set-NetAdapterRss -Name $a.Name -BaseProcessorGroup 0 -BaseProcessorNumber 0 -MaxProcessorGroup 0 -MaxProcessorNumber $rssMax -ErrorAction Stop }
                catch { $failed += "$($a.Name): $($_.Exception.Message)" }
            }
            if ($failed.Count) { return Result 'rss' 'error' "$($off.Count - $failed.Count) of $($off.Count) RSS adapters set; $($failed -join '; ')" }
            return Result 'rss' 'set' "$($off.Count) RSS adapters set to CPUs 0-$rssMax$keptMsg"
        }
        'undo' {
            $saved = Get-SavedRss $state
            if (-not $saved.Count) { return Result 'rss' 'ok' 'nothing to undo' }
            $failed = @()
            $keptBack = @()
            foreach ($name in @($saved.Keys)) {
                $v = $saved[$name]
                if (Test-RssIsSaved $name $v) {
                    $saved.Remove($name)
                    continue
                }
                $restore = "Set-NetAdapterRss -Name '$name' -BaseProcessorGroup $($v.baseGroup) -BaseProcessorNumber $($v.base) -MaxProcessorGroup $($v.maxGroup) -MaxProcessorNumber $($v.max)"
                if ($session -contains $name) {
                    Write-Warning "RSS of $name stays: it carries the default route or this session. Run from its console: $restore"
                    $keptBack += $name
                    continue
                }
                try {
                    Set-NetAdapterRss -Name $name -BaseProcessorGroup ([int]$v.baseGroup) -BaseProcessorNumber ([int]$v.base) -MaxProcessorGroup ([int]$v.maxGroup) -MaxProcessorNumber ([int]$v.max) -ErrorAction Stop
                    $saved.Remove($name)
                } catch { $failed += "$($name): $($_.Exception.Message)" }
            }
            if ($saved.Count) { Set-StateItem $state 'irq_rss' $saved } else { Remove-StateItem $state 'irq_rss' }
            if ($failed.Count) { return Result 'rss' 'error' "kept in the state to undo again: $($failed -join '; ')" }
            if ($keptBack.Count) { return Result 'rss' 'skip' "$($keptBack -join ', ') kept in the state: the default route or this session" }
            return Result 'rss' 'set' 'RSS adapters restored'
        }
    }
}

function Get-ActiveScheme { ((powercfg.exe /getactivescheme) -replace '.*GUID: ([0-9a-f-]+).*', '$1').Trim() }

# The AC value of a processor setting of a plan, from the registry: powercfg
# /query does not show a hidden setting such as CPMINCORES.
$PowerGuids = @{
    CPMINCORES = '0cc5b647-c1df-4637-891a-dec35c318583'; PROCTHROTTLEMIN = '893dee8e-2bef-41e0-89c6-b55d0929964c'
    IDLEDISABLE = '5d76a2ca-e8c0-402f-a133-2158492d58ad'
}
function Get-PowerValue([string]$scheme, [string]$setting) {
    $key = "HKLM:\SYSTEM\CurrentControlSet\Control\Power\User\PowerSchemes\$scheme\54533251-82be-4824-96c1-47b60b740d00\$($PowerGuids[$setting])"
    $v = Get-RegValue $key 'ACSettingIndex'
    if ($null -eq $v) { return -1 }
    return [int]$v
}

function Item-Power([string]$act, $state) {
    $active = Get-ActiveScheme
    $ours = if ($state.PSObject.Properties['power']) { $state.power.scheme } else { '' }
    $good = ($active -eq $ours) -and (Get-PowerValue $active 'CPMINCORES') -eq 100 -and (Get-PowerValue $active 'PROCTHROTTLEMIN') -eq 100 -and
        (Get-PowerValue $active 'IDLEDISABLE') -eq 1
    switch ($act) {
        'status' { return Result 'power' $(if ($good) { 'ok' } else { 'differs' }) "active $active, core parking min $(Get-PowerValue $active 'CPMINCORES') %, min state $(Get-PowerValue $active 'PROCTHROTTLEMIN') %, idle disable $(Get-PowerValue $active 'IDLEDISABLE')" }
        'apply' {
            if ($good) { return Result 'power' 'ok' "plan $active" }
            $scheme = $ours
            $made = $false
            if ($scheme -eq '') {
                foreach ($base in $UltimateGuid, $HighPerfGuid) {
                    # A native error line must not stop the script here.
                    $out = & { $ErrorActionPreference = 'Continue'; powercfg.exe -duplicatescheme $base 2>&1 }
                    if ($LASTEXITCODE -eq 0 -and "$out" -match 'GUID: ([0-9a-f-]+)') { $scheme = $Matches[1]; $made = $true; break }
                }
                if ($scheme -eq '') { return Result 'power' 'error' 'no Ultimate Performance and no High performance plan' }
                Set-StateItem $state 'power' @{ before = $active; scheme = $scheme; made = $made }
            }
            powercfg.exe -setacvalueindex $scheme SUB_PROCESSOR CPMINCORES 100 | Out-Null
            powercfg.exe -setacvalueindex $scheme SUB_PROCESSOR PROCTHROTTLEMIN 100 | Out-Null
            powercfg.exe -setacvalueindex $scheme SUB_PROCESSOR IDLEDISABLE 1 | Out-Null
            powercfg.exe /setactive $scheme | Out-Null
            return Result 'power' 'set' "plan $scheme active, no CPU idle states"
        }
        'undo' {
            if (-not $state.PSObject.Properties['power']) { return Result 'power' 'ok' 'nothing to undo' }
            $old = $state.power.before
            powercfg.exe /setactive $old | Out-Null
            if ($state.power.made) { powercfg.exe -delete $state.power.scheme | Out-Null }
            Remove-StateItem $state 'power'
            return Result 'power' 'set' "plan $old active"
        }
    }
}

function Item-Defender([string]$act, $state) {
    try { $pref = Get-MpPreference } catch { return Result 'defender' 'skip' "Defender is not available: $($_.Exception.Message)" }
    $have = @($pref.ExclusionPath)
    $haveProc = @($pref.ExclusionProcess)
    $missing = @($ExcludePaths | Where-Object { $have -notcontains $_ })
    $missingProc = @($ExcludeProcesses | Where-Object { $haveProc -notcontains $_ })
    $all = @($ExcludePaths + $ExcludeProcesses)
    switch ($act) {
        'status' { return Result 'defender' $(if ($missing.Count -or $missingProc.Count) { 'differs' } else { 'ok' }) "missing exclusions: $(@($missing + $missingProc) -join ' ')" }
        'apply' {
            if (-not ($missing.Count -or $missingProc.Count)) { return Result 'defender' 'ok' "excluded: $($all -join ' ')" }
            $added = @(); $addedProc = @()
            if ($state.PSObject.Properties['defender']) {
                $added = @($state.defender.added)
                if ($state.defender.PSObject.Properties['processes']) { $addedProc = @($state.defender.processes) }
            }
            if ($missing.Count) { Add-MpPreference -ExclusionPath $missing }
            if ($missingProc.Count) { Add-MpPreference -ExclusionProcess $missingProc }
            Set-StateItem $state 'defender' @{
                added     = @($added + $missing | Sort-Object -Unique)
                processes = @($addedProc + $missingProc | Sort-Object -Unique)
            }
            return Result 'defender' 'set' "excluded: $(@($missing + $missingProc) -join ' ')"
        }
        'undo' {
            if (-not $state.PSObject.Properties['defender']) { return Result 'defender' 'ok' 'nothing to undo' }
            $old = @($state.defender.added)
            $oldProc = @()
            if ($state.defender.PSObject.Properties['processes']) { $oldProc = @($state.defender.processes) }
            if ($old.Count) { Remove-MpPreference -ExclusionPath $old }
            if ($oldProc.Count) { Remove-MpPreference -ExclusionProcess $oldProc }
            Remove-StateItem $state 'defender'
            return Result 'defender' 'set' "removed: $(@($old + $oldProc) -join ' ')"
        }
    }
}

function Item-Vbs([string]$act, $state) {
    $vbs = Get-RegValue $DgKey 'EnableVirtualizationBasedSecurity'
    $hvci = Get-RegValue $HvciKey 'Enabled'
    $running = 'unknown'
    try { $running = (Get-CimInstance -ClassName Win32_DeviceGuard -Namespace root\Microsoft\Windows\DeviceGuard).VirtualizationBasedSecurityStatus } catch { }
    $good = ($vbs -eq 0) -and ($hvci -eq 0)
    switch ($act) {
        'status' { return Result 'vbs' $(if ($good) { 'ok' } else { 'differs' }) "VBS key $vbs, HVCI key $hvci, VBS status $running (0 off, 2 running)" }
        'apply' {
            if ($good) { return Result 'vbs' 'ok' "VBS status $running" }
            if (-not $state.PSObject.Properties['vbs']) { Set-StateItem $state 'vbs' @{ vbs = $vbs; hvci = $hvci } }
            Restore-RegValue $DgKey 'EnableVirtualizationBasedSecurity' 0 'DWord'
            Restore-RegValue $HvciKey 'Enabled' 0 'DWord'
            return Result 'vbs' 'restart' 'VBS and Memory Integrity off'
        }
        'undo' {
            if (-not $state.PSObject.Properties['vbs']) { return Result 'vbs' 'ok' 'nothing to undo' }
            Restore-RegValue $DgKey 'EnableVirtualizationBasedSecurity' $state.vbs.vbs 'DWord'
            Restore-RegValue $HvciKey 'Enabled' $state.vbs.hvci 'DWord'
            Remove-StateItem $state 'vbs'
            return Result 'vbs' 'restart' 'VBS keys back'
        }
    }
}

function Item-Dps([string]$act, $state) {
    $svc = Get-Service DPS -ErrorAction SilentlyContinue
    if (-not $svc) { return Result 'dps' 'ok' 'no DPS service' }
    $good = ($svc.StartType -eq 'Disabled') -and ($svc.Status -eq 'Stopped')
    $text = "DPS $($svc.StartType) $($svc.Status)"
    switch ($act) {
        'status' { return Result 'dps' $(if ($good) { 'ok' } else { 'differs' }) $text }
        'apply' {
            if ($good) { return Result 'dps' 'ok' $text }
            if (-not $state.PSObject.Properties['dps']) { Set-StateItem $state 'dps' @{ start = [string]$svc.StartType } }
            Set-Service -Name DPS -StartupType Disabled
            $now = Stop-ServiceBounded 'DPS'
            if ($now -ne 'Stopped') { return Result 'dps' 'restart' "DPS disabled, $($now): it stops at the restart" }
            return Result 'dps' 'set' 'DPS off'
        }
        'undo' {
            if (-not $state.PSObject.Properties['dps']) { return Result 'dps' 'ok' 'nothing to undo' }
            $start = [string]$state.dps.start
            Set-Service -Name DPS -StartupType $start
            if ($start -eq 'Automatic') { Start-Service -Name DPS -ErrorAction SilentlyContinue }
            Remove-StateItem $state 'dps'
            return Result 'dps' 'set' "DPS back to $start"
        }
    }
}

function Item-Search([string]$act, $state) {
    $svc = @($SearchServices | ForEach-Object { Get-Service $_ -ErrorAction SilentlyContinue } | Where-Object { $_ })
    $good = -not @($svc | Where-Object { $_.StartType -ne 'Disabled' -or $_.Status -ne 'Stopped' }).Count
    $text = "$(@($svc | ForEach-Object { "$($_.Name) $($_.StartType) $($_.Status)" }) -join ', ')"
    switch ($act) {
        'status' { return Result 'search' $(if ($good) { 'ok' } else { 'differs' }) $text }
        'apply' {
            if ($good) { return Result 'search' 'ok' $text }
            if (-not $state.PSObject.Properties['search']) {
                $before = @{}
                foreach ($s in $svc) { $before[$s.Name] = [string]$s.StartType }
                Set-StateItem $state 'search' $before
            }
            $pending = @()
            foreach ($s in $svc) {
                Set-Service -Name $s.Name -StartupType Disabled
                if ((Stop-ServiceBounded $s.Name) -ne 'Stopped') { $pending += $s.Name }
            }
            if ($pending.Count) { return Result 'search' 'restart' "$($pending -join ', ') stop at the restart" }
            return Result 'search' 'set' "$($SearchServices -join ', ') off"
        }
        'undo' {
            if (-not $state.PSObject.Properties['search']) { return Result 'search' 'ok' 'nothing to undo' }
            foreach ($p in $state.search.PSObject.Properties) {
                Set-Service -Name $p.Name -StartupType $p.Value
                if ($p.Value -like 'Automatic*') { Start-Service -Name $p.Name -ErrorAction SilentlyContinue }
            }
            Remove-StateItem $state 'search'
            return Result 'search' 'set' "$($SearchServices -join ', ') back"
        }
    }
}

function Item-Updates([string]$act, $state) {
    $svc = @($WuServices | ForEach-Object { Get-Service $_ -ErrorAction SilentlyContinue } | Where-Object { $_ })
    $policy = Get-RegValue $WuKey 'NoAutoUpdate'
    $good = ($policy -eq 1) -and -not @($svc | Where-Object { $_.StartType -ne 'Disabled' -or $_.Status -ne 'Stopped' }).Count
    $text = "$(@($svc | ForEach-Object { "$($_.Name) $($_.StartType) $($_.Status)" }) -join ', '), NoAutoUpdate $policy"
    switch ($act) {
        'status' { return Result 'updates' $(if ($good) { 'ok' } else { 'differs' }) $text }
        'apply' {
            if ($good) { return Result 'updates' 'ok' $text }
            if (-not $state.PSObject.Properties['updates']) {
                $before = @{ policy = $policy; services = @{} }
                foreach ($s in $svc) { $before.services[$s.Name] = [string]$s.StartType }
                Set-StateItem $state 'updates' $before
            }
            $pending = @()
            foreach ($s in $svc) {
                Set-Service -Name $s.Name -StartupType Disabled
                if ((Stop-ServiceBounded $s.Name) -ne 'Stopped') { $pending += $s.Name }
            }
            Restore-RegValue $WuKey 'NoAutoUpdate' 1 'DWord'
            if ($pending.Count) { return Result 'updates' 'restart' "Windows Update off; $($pending -join ', ') stop at the restart" }
            return Result 'updates' 'set' 'Windows Update off'
        }
        'undo' {
            if (-not $state.PSObject.Properties['updates']) { return Result 'updates' 'ok' 'nothing to undo' }
            $old = $state.updates
            foreach ($p in $old.services.PSObject.Properties) { Set-Service -Name $p.Name -StartupType $p.Value }
            Restore-RegValue $WuKey 'NoAutoUpdate' $old.policy 'DWord'
            Remove-StateItem $state 'updates'
            return Result 'updates' 'set' 'Windows Update settings back'
        }
    }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

if ($Action -ne 'status') { Protect-MtlFolder (Split-Path $StateFile) }
$state = Get-State
$map = @{
    testsign = 'Item-TestSign'; lockpages = 'Item-LockPages'; dirs = 'Item-Dirs'; path = 'Item-Path'; cpusets = 'Item-CpuSets'
    irq = 'Item-Irq'; power = 'Item-Power'; defender = 'Item-Defender'; vbs = 'Item-Vbs'; dps = 'Item-Dps'; search = 'Item-Search'
    updates = 'Item-Updates'
    rss = 'Item-Rss'
}
$order = @('testsign', 'lockpages', 'dirs', 'path', 'cpusets', 'irq', 'power', 'defender', 'vbs', 'dps', 'search', 'updates', 'rss')
# apply does defender, vbs, dps, search and updates only when -Items names them; status and undo do each item.
if ($Action -ne 'apply' -and -not $PSBoundParameters.ContainsKey('Items')) { $Items = $order }
if ($Action -eq 'undo') {
    # rss last in undo too: it restarts adapters
    $rest = @($order | Where-Object { $_ -ne 'rss' })
    [array]::Reverse($rest)
    $order = $rest + 'rss'
}
$results = foreach ($name in ($order | Where-Object { $Items -contains $_ })) {
    try { & $map[$name] $Action $state }
    catch { Result $name 'error' $_.Exception.Message }
    if ($Action -ne 'status') { Save-State $state }
}
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200 | Write-Host
if ($state.PSObject.Properties['Lcores']) {
    Write-Host "Scheduler CPUs: $(ConvertTo-CpuRange (ConvertTo-CpuList $state.SchedulerCpus)). Use --lcores $($state.Lcores): one thread of each core."
    Write-Host "MTL takes them from MTL_LCORES (a new shell sees it) when a program gives no lcores (RxTxApp --lcores, FFmpeg -lcores)."
}
if ($script:NeedRestart.Count) {
    Write-Host "Restart Windows to finish: $($script:NeedRestart -join ', ')"
    if ($Restart) { Restart-Computer -Force }
}
# not the exit code of the last native program of the script
if ($script:Failed) { exit 1 }
exit 0
