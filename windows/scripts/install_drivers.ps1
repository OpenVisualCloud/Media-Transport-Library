#Requires -RunAsAdministrator
<#
.SYNOPSIS
Build and install the NetUIO and virt2phys drivers that DPDK needs on Windows.

.DESCRIPTION
install_drivers.ps1 status|apply|undo [-Ewdk <folder or ISO>] [-HardwareIds <IDs>] [-Ivshmem]

DPDK on Windows needs two kernel drivers of dpdk-kmods: virt2phys gives the
physical address of a large page, and NetUIO gives a NIC to DPDK. Nobody signs
them. apply builds them on this host with the Enterprise WDK (EWDK), so the
build makes its test certificate here, and only this host trusts it.

The items, in order:

  build      Build both drivers in -WorkDir with the EWDK. When the drivers
             are already there, apply does not build them again (-Rebuild
             does).
  trust      Put the test certificates of the build in the Root and the
             TrustedPublisher stores of the machine, so the driver install
             shows no prompt.
  virt2phys  Make the virt2phys device (Root\virt2phys).
  netuio     Give NetUIO to each device of -HardwareIds, and to each Intel
             DSA (Data Streaming Accelerator) device that DPDK drives. A
             device that is not there yet (a VF that you make later) gets
             NetUIO when it comes.

The drivers load only with test signing on and Secure Boot off, after a
restart (windows_setup.ps1 apply -Items testsign). undo removes the driver
packages, the virt2phys device and the certificates; Windows then gives each
NIC its own driver again.

-Ewdk: a folder (the EWDK ISO mounted, for example E:\) or the ISO file.
With no -Ewdk, the script takes the newest EWDK ISO (*ewdk*.iso) of the
Downloads folder of the user that runs it, and mounts it. It does not look for
an EWDK on each drive: a standard user can make C:\BuildEnv, and the script
runs its SetupBuildEnv.cmd as administrator.

-HardwareIds: the IDs of the last apply, or the Intel Ethernet Adaptive
Virtual Function (the iavf VF of E810 and E830). For a PF, give its ID, for
example 'PCI\VEN_8086&DEV_1592' (E810-C for QSFP) or 'PCI\VEN_8086&DEV_12D2'
(E830-CC for QSFP). NetUIO takes each device with that ID: never give the ID
of the NIC that Windows uses for its own network.

-Ivshmem: also give NetUIO the QEMU ivshmem-plain device of this VM
(PCI\VEN_1AF4&DEV_1110), whose shared memory MTL reads with MTL_FLAG_PTP_SHARED_MEMORY.
NetUIO then takes each such device of the VM, so do not give it when another
program uses ivshmem. apply keeps the choice of the last apply; undo removes it.

-Source: the windows folder of dpdk-kmods. The default is the copy of the MTL
installer (..\drivers\dpdk-kmods\windows).

.EXAMPLE
.\install_drivers.ps1 apply
.\install_drivers.ps1 apply -Ewdk D:\iso\EWDK.iso -HardwareIds 'PCI\VEN_8086&DEV_1592'
.\install_drivers.ps1 status
.\install_drivers.ps1 undo
#>
param(
    [Parameter(Position = 0)]
    [ValidateSet('status', 'apply', 'undo')]
    [string]$Action = 'status',
    [string]$Ewdk = '',
    [string[]]$HardwareIds = @(),
    [string]$Source = '',
    [string]$WorkDir = (Join-Path $env:ProgramData 'MTL\drivers'),
    [switch]$Rebuild,
    [switch]$Ivshmem
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'protect_folder.ps1')
# PowerShell 5.1 has no $PSScriptRoot yet in the param() block.
if ($Source -eq '') { $Source = Join-Path $PSScriptRoot '..\drivers\dpdk-kmods\windows' }
$StateFile = Join-Path $WorkDir 'state.json'
$Devcon = Join-Path $WorkDir 'devcon.exe'
# Where the build puts each driver package and its test certificate.
$Drivers = @{
    virt2phys = @{ Pkg = 'virt2phys\x64\Release\virt2phys'; Cer = 'virt2phys\x64\Release\virt2phys.cer'; Inf = 'virt2phys.inf' }
    netuio    = @{ Pkg = 'netuio\x64\Release\netuio\netuio'; Cer = 'netuio\x64\Release\netuio\netuio.cer'; Inf = 'netuio.inf' }
}
# DPDK drives E830 and E835 PFs, but netuio.inf of dpdk-kmods does not list
# them (drivers/net/intel/ice/base/ice_devids.h of DPDK).
$AddedIds = [ordered]@{
    '12D1' = 'E830-CC for backplane'; '12D2' = 'E830-CC for QSFP'; '12D3' = 'E830-CC for SFP'
    '12D5' = 'E830-C for backplane'; '12D8' = 'E830-C for QSFP'; '12DA' = 'E830-C for SFP'
    '12DC' = 'E830-L for backplane'; '12DD' = 'E830-L for QSFP'; '12DE' = 'E830-L for SFP'
    '1248' = 'E835-CC for backplane'; '1249' = 'E835-CC for QSFP'; '124A' = 'E835-CC for SFP'
    '1261' = 'E835-C for backplane'; '1262' = 'E835-C for QSFP'; '1263' = 'E835-C for SFP'
    '1265' = 'E835-L for backplane'; '1266' = 'E835-L for QSFP'; '1267' = 'E835-L for SFP'
}
# The DSA devices that DPDK drives (drivers/dma/idxd/idxd_pci.c of DPDK).
$DsaIds = [ordered]@{
    '0B25' = '(Sapphire Rapids, Granite Rapids)'; '11FB' = '(Granite Rapids-D)'; '1212' = '(Diamond Rapids)'
}
$DsaHwids = @($DsaIds.Keys | ForEach-Object { "PCI\VEN_8086&DEV_$_" })
$IvshmemHwid = 'PCI\VEN_1AF4&DEV_1110'
# Change it when the build steps change: apply then builds again.
$BuildId = 'netuio-e830-e835-dsa-1'
$script:Failed = $false
$script:NeedRestart = $false
$script:Mounted = ''

function Result([string]$item, [string]$st, [string]$detail) {
    if ($st -eq 'error') { $script:Failed = $true }
    if ($st -eq 'restart') { $script:NeedRestart = $true }
    [pscustomobject]@{ Item = $item; State = $st; Detail = $detail }
}

function Get-State {
    if (Test-Path $StateFile) { return Get-Content $StateFile -Raw | ConvertFrom-Json }
    return [pscustomobject]@{ certs = @() }
}

function Save-State($state) {
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
    $state | ConvertTo-Json -Depth 4 | Set-Content -Path $StateFile -Encoding UTF8
}

# The root folder of the EWDK: -Ewdk, or an EWDK ISO of the Downloads folder
# of this user. The script mounts an ISO, and the end of the script unmounts it.
function Find-Ewdk {
    $iso = $Ewdk
    if ($iso -eq '') {
        $f = Get-ChildItem (Join-Path $env:USERPROFILE 'Downloads') -Filter '*ewdk*.iso' -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($null -eq $f) { return '' }
        $iso = $f.FullName
    }
    if ($iso -notlike '*.iso') { return $iso }
    $img = Mount-DiskImage -ImagePath (Resolve-Path $iso).Path -PassThru
    $script:Mounted = $img.ImagePath
    return "$(($img | Get-Volume).DriveLetter):\"
}

function Test-Built {
    if ((Get-Content (Join-Path $WorkDir 'build.id') -ErrorAction SilentlyContinue) -ne $BuildId) { return $false }
    foreach ($n in $Drivers.Keys) {
        if (-not (Test-Path (Join-Path $WorkDir "$n\$n.sys"))) { return $false }
    }
    return (Test-Path $Devcon)
}

# The PCI address of a device, or '' when it is not a PCI device.
function Get-PciAddress([string]$instanceId) {
    $bus = (Get-PnpDeviceProperty -InstanceId $instanceId -KeyName DEVPKEY_Device_BusNumber -ErrorAction SilentlyContinue).Data
    $adr = (Get-PnpDeviceProperty -InstanceId $instanceId -KeyName DEVPKEY_Device_Address -ErrorAction SilentlyContinue).Data
    if ($instanceId -notlike 'PCI\*' -or $null -eq $bus -or $null -eq $adr) { return '' }
    return '0000:{0:x2}:{1:x2}.{2:x}' -f $bus, ($adr -shr 16), ($adr -band 0xffff)
}

# The present devices that use a driver service, with their PCI address.
function Get-ServiceDevices([string]$service) {
    Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | ForEach-Object {
        $key = "HKLM:\SYSTEM\CurrentControlSet\Enum\$($_.InstanceId)"
        $svc = (Get-ItemProperty -Path $key -Name Service -ErrorAction SilentlyContinue).Service
        if ($svc -eq $service) {
            [pscustomobject]@{ Id = $_.InstanceId; Status = $_.Status; Pci = (Get-PciAddress $_.InstanceId) }
        }
    }
}

function Get-HwidDevices([string]$hwid) {
    @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like "$hwid*" })
}

# The driver packages of the driver store that came from netuio.inf or
# virt2phys.inf (oemNN.inf names).
function Get-StorePackages {
    @(Get-WindowsDriver -Online -ErrorAction SilentlyContinue | Where-Object {
            @('netuio.inf', 'virt2phys.inf') -contains (Split-Path $_.OriginalFileName -Leaf) })
}

# Run a program. A line on its standard error must not stop the script, so
# the error action is Continue here.
function Invoke-Native([string]$exe, [string[]]$arguments) {
    $ErrorActionPreference = 'Continue'
    $out = & $exe @arguments 2>&1 | Out-String
    return [pscustomobject]@{ Code = $LASTEXITCODE; Out = $out.Trim() }
}

function Invoke-Devcon([string[]]$arguments) {
    $r = Invoke-Native $Devcon $arguments
    # 0: done; 1: done, a restart is necessary.
    if ($r.Code -gt 1) { throw "devcon $($arguments -join ' ') failed ($($r.Code)): $($r.Out)" }
    return $r.Code
}

# ---------------------------------------------------------------------------
# Items
# ---------------------------------------------------------------------------

function Item-Build([string]$act, $state) {
    $built = Test-Built
    switch ($act) {
        'status' { return Result 'build' $(if ($built) { 'ok' } else { 'differs' }) "drivers in $WorkDir`: $built" }
        'undo' { return Result 'build' 'ok' 'removed with the folder' }
        'apply' {
            if ($built -and -not $Rebuild) { return Result 'build' 'ok' "drivers in $WorkDir" }
            if (-not (Test-Path (Join-Path $Source 'netuio\netuio.sln'))) {
                return Result 'build' 'error' "no dpdk-kmods source in $Source (give -Source <dpdk-kmods>\windows)"
            }
            $root = Find-Ewdk
            if ($root -eq '' -or -not (Test-Path (Join-Path $root 'BuildEnv\SetupBuildEnv.cmd'))) {
                return Result 'build' 'error' 'no EWDK: put the EWDK ISO in Downloads, or give -Ewdk <ISO file>'
            }
            $src = Join-Path $WorkDir 'src'
            if (Test-Path $src) { Remove-Item -Recurse -Force $src }
            New-Item -ItemType Directory -Force -Path $src | Out-Null
            Copy-Item -Recurse (Join-Path $Source 'netuio'), (Join-Path $Source 'virt2phys') $src
            # netuio.inf: the WDK 10.0.28000 refuses an INF with no PnpLockdown,
            # and E830, E835 and DSA are not in it.
            $inf = Join-Path $src 'netuio\netuio.inf'
            $lines = [System.Collections.Generic.List[string]](Get-Content $inf)
            foreach ($h in '[Version]', '[Standard.NT$ARCH$]', '[Strings]') {
                if ($lines.IndexOf($h) -lt 0) { return Result 'build' 'error' "no $h in $inf" }
            }
            if (-not ($lines -match '^\s*PnpLockdown').Count) { $lines.Insert($lines.IndexOf('[Version]') + 1, 'PnpLockdown=1') }
            $infIds = [ordered]@{}
            foreach ($id in $AddedIds.Keys) { $infIds[$id] = "Ethernet Controller $($AddedIds[$id])" }
            foreach ($id in $DsaIds.Keys) { $infIds[$id] = "Data Streaming Accelerator $($DsaIds[$id])" }
            foreach ($id in $infIds.Keys) {
                if (($lines -match "DEV_$id").Count) { continue }
                $lines.Insert($lines.IndexOf('[Standard.NT$ARCH$]') + 1, "%Intel.F$id.Description%=netuio_Device, PCI\VEN_8086&DEV_$id")
                $lines.Insert($lines.IndexOf('[Strings]') + 1, "Intel.F$id.Description = `"Intel(R) $($infIds[$id])`"")
            }
            if ($Ivshmem -and -not ($lines -match 'VEN_1AF4&DEV_1110').Count) {
                $lines.Insert($lines.IndexOf('[Standard.NT$ARCH$]') + 1, "%Ivshmem.Description%=netuio_Device, $IvshmemHwid")
                $lines.Insert($lines.IndexOf('[Strings]') + 1, 'Ivshmem.Description = "QEMU ivshmem-plain (MTL PTP time of the host)"')
            }
            $lines | Set-Content $inf -Encoding ASCII
            $log = Join-Path $WorkDir 'build.log'
            $bat = Join-Path $WorkDir 'build.cmd'
            # stampinf writes the local date, which inf2cat checks against UTC by default.
            $msbuild = 'msbuild /p:Configuration=Release /p:Platform=x64 /p:Inf2CatUseLocalTime=true /m /nr:false /v:minimal /nologo'
            @(
                '@echo off'
                'set VSCMD_SKIP_SENDTELEMETRY=1'
                "call `"$(Join-Path $root 'BuildEnv\SetupBuildEnv.cmd')`" amd64 >NUL || exit /b 1"
                "cd /d `"$src\virt2phys`" || exit /b 2"
                "$msbuild virt2phys.sln || exit /b 3"
                "cd /d `"$src\netuio`" || exit /b 4"
                "$msbuild netuio.sln || exit /b 5"
            ) | Set-Content $bat -Encoding ASCII
            # Wait for cmd.exe only. Start-Process -Wait also waits for each
            # child, and VCTIP.EXE of the EWDK compiler stays after the build.
            $p = Start-Process cmd.exe -ArgumentList '/d', '/c', "`"$bat`"" -RedirectStandardOutput $log `
                -RedirectStandardError "$log.err" -NoNewWindow -PassThru
            $null = $p.Handle # Without the handle, PowerShell 5.1 loses the exit code.
            $p.WaitForExit()
            $rc = $p.ExitCode
            Get-Process VCTIP -ErrorAction SilentlyContinue |
                Where-Object { $_.Path -and $_.Path.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) } |
                Stop-Process -Force -ErrorAction SilentlyContinue
            if ($rc -ne 0) { return Result 'build' 'error' "the build failed ($rc): see $log" }
            foreach ($n in $Drivers.Keys) {
                $dst = Join-Path $WorkDir $n
                if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
                Copy-Item -Recurse (Join-Path $src $Drivers[$n].Pkg) $dst
                Copy-Item (Join-Path $src $Drivers[$n].Cer) (Join-Path $dst "$n.cer")
            }
            $dc = Get-ChildItem (Join-Path $root 'Program Files\Windows Kits\10\Tools\*\x64\devcon.exe') | Select-Object -First 1
            if ($null -eq $dc) { return Result 'build' 'error' "no devcon.exe in the EWDK $root" }
            # A file of the ISO is read-only, also in its copy.
            Copy-Item $dc.FullName $Devcon -Force
            (Get-Item $Devcon).Attributes = 'Normal'
            # A build tool that is still running can hold a file of src.
            Remove-Item -Recurse -Force $src -ErrorAction SilentlyContinue
            Set-Content (Join-Path $WorkDir 'build.id') $BuildId -Encoding ASCII
            return Result 'build' 'set' "drivers built in $WorkDir (log $log)"
        }
    }
}

function Item-Trust([string]$act, $state) {
    $have = @($state.certs | Where-Object { (Test-Path "Cert:\LocalMachine\Root\$_") -and (Test-Path "Cert:\LocalMachine\TrustedPublisher\$_") })
    switch ($act) {
        'status' {
            $ok = $state.certs.Count -gt 0 -and $have.Count -eq $state.certs.Count
            return Result 'trust' $(if ($ok) { 'ok' } else { 'differs' }) "$($have.Count) test certificates trusted"
        }
        'apply' {
            if (-not (Test-Built)) { return Result 'trust' 'error' 'no drivers: the build item failed' }
            $thumbs = @()
            foreach ($n in $Drivers.Keys) {
                $cer = Join-Path $WorkDir "$n\$n.cer"
                $thumbs += (New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 $cer).Thumbprint
                foreach ($store in 'Root', 'TrustedPublisher') {
                    $r = Invoke-Native certutil.exe @('-f', '-addstore', $store, $cer)
                    if ($r.Code -ne 0) { return Result 'trust' 'error' "certutil $store $cer`: $($r.Out)" }
                }
            }
            $thumbs = @($thumbs | Sort-Object -Unique)
            $state.certs = @(@($state.certs) + $thumbs | Sort-Object -Unique)
            return Result 'trust' 'set' "trusted: $($thumbs -join ' ')"
        }
        'undo' {
            foreach ($t in @($state.certs)) {
                foreach ($store in 'Root', 'TrustedPublisher') { Remove-Item "Cert:\LocalMachine\$store\$t" -ErrorAction SilentlyContinue }
            }
            $n = @($state.certs).Count
            $state.certs = @()
            return Result 'trust' 'set' "$n test certificates removed"
        }
    }
}

function Item-Virt2phys([string]$act, $state) {
    $devs = @(Get-ServiceDevices 'virt2phys')
    $good = @($devs | Where-Object { $_.Status -eq 'OK' }).Count -gt 0
    switch ($act) {
        'status' {
            $detail = if ($devs.Count) { "device $($devs[0].Status)" } else { 'no device' }
            return Result 'virt2phys' $(if ($good) { 'ok' } else { 'differs' }) $detail
        }
        'apply' {
            if (-not (Test-Built)) { return Result 'virt2phys' 'error' 'no drivers: the build item failed' }
            $inf = Join-Path $WorkDir 'virt2phys\virt2phys.inf'
            $verb = if ($devs.Count) { 'update' } else { 'install' }
            $rc = Invoke-Devcon @($verb, $inf, 'Root\virt2phys')
            $now = @(Get-ServiceDevices 'virt2phys')
            if (-not $now.Count) { return Result 'virt2phys' 'error' 'devcon made no device' }
            if ($rc -eq 1 -or $now[0].Status -ne 'OK') { return Result 'virt2phys' 'restart' "device $($now[0].Status) until the restart" }
            return Result 'virt2phys' 'set' 'device OK'
        }
        'undo' {
            foreach ($d in $devs) { [void](Invoke-Native pnputil.exe @('/remove-device', $d.Id)) }
            return Result 'virt2phys' 'set' "$($devs.Count) devices removed"
        }
    }
}

# Each NetUIO device as "<PCI address> <status>", with " DSA" for a DSA device.
function Format-NetuioDevices($devs) {
    ($devs | ForEach-Object {
            $id = $_.Id
            $dsa = if (@($DsaHwids | Where-Object { $id -like "$_*" }).Count) { ' DSA' } else { '' }
            "$($_.Pci) $($_.Status)$dsa"
        }) -join ', '
}

function Item-Netuio([string]$act, $state) {
    $ids = @(@($HardwareIds) + $DsaHwids + @(if ($Ivshmem) { $IvshmemHwid }) | Sort-Object -Unique)
    $devs = @(Get-ServiceDevices 'netuio')
    $want = @($ids | ForEach-Object { Get-HwidDevices $_ })
    $missing = @($want | Where-Object { $devs.Id -notcontains $_.InstanceId })
    $list = Format-NetuioDevices $devs
    switch ($act) {
        'status' {
            $ok = $devs.Count -gt 0 -and -not $missing.Count -and -not @($devs | Where-Object { $_.Status -ne 'OK' }).Count
            return Result 'netuio' $(if ($ok) { 'ok' } else { 'differs' }) "ports: $list; not on NetUIO: $($missing.Count)"
        }
        'apply' {
            if (-not (Test-Built)) { return Result 'netuio' 'error' 'no drivers: the build item failed' }
            $inf = Join-Path $WorkDir 'netuio\netuio.inf'
            $state | Add-Member -NotePropertyName hardwareIds -NotePropertyValue @($HardwareIds) -Force
            $state | Add-Member -NotePropertyName ivshmem -NotePropertyValue ([bool]$Ivshmem) -Force
            # Put the driver in the store, so a device that comes later gets it.
            $r = Invoke-Native pnputil.exe @('/add-driver', $inf)
            # 3010: added, a restart is necessary.
            if ($r.Code -ne 0 -and $r.Code -ne 3010) { return Result 'netuio' 'error' "pnputil /add-driver ($($r.Code)): $($r.Out)" }
            $restart = $false
            foreach ($id in $ids) {
                if (@(Get-HwidDevices $id).Count) { if ((Invoke-Devcon @('update', $inf, $id)) -eq 1) { $restart = $true } }
            }
            # devcon can end with 0 and bind nothing: try each device once more by its own ID.
            $now = @(Get-ServiceDevices 'netuio')
            $why = @{}
            foreach ($d in @($want | Where-Object { $now.Id -notcontains $_.InstanceId })) {
                $hw = @((Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data)
                if (-not $hw.Count -or -not $hw[0]) { $why[$d.InstanceId] = 'no hardware ID'; continue }
                try { if ((Invoke-Devcon @('update', $inf, $hw[0])) -eq 1) { $restart = $true } }
                catch { $why[$d.InstanceId] = $_.Exception.Message }
            }
            $now = @(Get-ServiceDevices 'netuio')
            $left = @($want | Where-Object { $now.Id -notcontains $_.InstanceId })
            if ($left.Count) {
                $names = ($left | ForEach-Object {
                        $detail = if ($why.ContainsKey($_.InstanceId)) { " ($($why[$_.InstanceId]))" } else { '' }
                        "$(Get-PciAddress $_.InstanceId) $($_.InstanceId)$detail"
                    }) -join ', '
                return Result 'netuio' 'error' "not on NetUIO: $names; ports: $(Format-NetuioDevices $now)"
            }
            $list = Format-NetuioDevices $now
            if (-not $now.Count) { return Result 'netuio' 'set' "driver in the store; no device of $($ids -join ' ') now" }
            if ($restart -or @($now | Where-Object { $_.Status -ne 'OK' }).Count) { return Result 'netuio' 'restart' "ports: $list" }
            return Result 'netuio' 'set' "ports: $list"
        }
        'undo' { return Result 'netuio' 'ok' 'removed with the driver packages' }
    }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

# The default -WorkDir is in C:\ProgramData\MTL, which run_test.ps1 also uses.
$Protected = if ((Split-Path $WorkDir) -eq (Join-Path $env:ProgramData 'MTL')) { Split-Path $WorkDir } else { $WorkDir }
if ($Action -ne 'status') { Protect-MtlFolder $Protected }
$state = Get-State
if (-not $HardwareIds.Count) {
    $HardwareIds = if ($state.PSObject.Properties['hardwareIds']) { @($state.hardwareIds) } else { @('PCI\VEN_8086&DEV_1889') }
}
if (-not $Ivshmem -and $state.PSObject.Properties['ivshmem']) { $Ivshmem = [bool]$state.ivshmem }
if ($Ivshmem) { $BuildId += '-ivshmem' }
$order = @('build', 'trust', 'virt2phys', 'netuio')
$map = @{ build = 'Item-Build'; trust = 'Item-Trust'; virt2phys = 'Item-Virt2phys'; netuio = 'Item-Netuio' }
if ($Action -eq 'undo') { [array]::Reverse($order) }
$results = @()
try {
    foreach ($name in $order) {
        try { $results += & $map[$name] $Action $state }
        catch { $results += Result $name 'error' $_.Exception.Message }
        if ($Action -eq 'apply') { Save-State $state }
    }
    if ($Action -eq 'undo') {
        $pkgs = @(Get-StorePackages)
        foreach ($p in $pkgs) { [void](Invoke-Native pnputil.exe @('/delete-driver', $p.Driver, '/uninstall', '/force')) }
        [void](Invoke-Native pnputil.exe @('/scan-devices'))
        $results += Result 'packages' 'set' "$($pkgs.Count) driver packages removed: $(($pkgs.Driver) -join ' ')"
        if (Test-Path $WorkDir) { Remove-Item -Recurse -Force $WorkDir }
    }
} finally {
    if ($script:Mounted -ne '') { Dismount-DiskImage -ImagePath $script:Mounted | Out-Null }
}
if ($Action -eq 'status') {
    $on = [bool](bcdedit.exe /enum '{current}' | Select-String -Pattern '^testsigning\s+Yes' -Quiet)
    $results += Result 'testsign' $(if ($on) { 'ok' } else { 'differs' }) "testsigning $on (windows_setup.ps1 apply -Items testsign)"
}
$results | Format-Table -AutoSize -Wrap | Out-String -Width 200 | Write-Host
if ($script:NeedRestart) { Write-Host 'Restart Windows to load the drivers.' }
# not the exit code of the last native program, as devcon 1 for "restart needed"
if ($script:Failed) { exit 1 }
exit 0
