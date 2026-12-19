# Dot-sourced by the MTL scripts that run as administrator.

# Make $path a folder that only Administrators and SYSTEM can change, and that
# Users can read: the scripts run as administrator what they write there. A
# folder that a user made first loses each entry of that user.
function Protect-MtlFolder([string]$path) {
    New-Item -ItemType Directory -Force -Path $path | Out-Null
    $runs = @(
        @($path, '/setowner', '*S-1-5-32-544', '/T', '/C', '/Q'),
        @($path, '/reset', '/T', '/C', '/Q'),
        @($path, '/inheritance:r', '/grant:r', '*S-1-5-32-544:(OI)(CI)F', '*S-1-5-18:(OI)(CI)F', '*S-1-5-32-545:(OI)(CI)RX', '/Q')
    )
    foreach ($a in $runs) {
        $out = & icacls.exe @a 2>&1
        if ($LASTEXITCODE -ne 0) { throw "icacls $($a -join ' ') failed: $out" }
    }
}
