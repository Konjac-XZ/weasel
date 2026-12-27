#requires -Version 5.1
<#
.SYNOPSIS
Preview, install or restore the locally validated Moran v3 stall fix.
.DESCRIPTION
Run from unelevated 64-bit PowerShell. With no parameters checks the
existing v3 baseline. With -Manifest, checks a candidate release. With
-Restore stall-yyyyMMdd-HHmmss-xxxxxxxx, checks rollback from the named
backup without needing the build directory. All are read-only unless
-Apply is specified. -Verify checks installed release hashes and host.

Validation manifest and referenced files must be in the same folder.
Example schema (hashes abbreviated):
{"reproduced":true,"verified":true,"report":"validation.md","sha256":{
 "WeaselServer.exe":"...", "weaselx64.dll":"...", "weasel.dll":"...",
 "WeaselWatch.exe":"...", "WeaselStack.exe":"..."}}

User config is archived separately under LocalAppData and never restored
over later user edits. Neither the core nor learning data are modified.
Already running apps may keep the old mapped TSF until their next launch.
#>
[CmdletBinding()]
param(
    [string]$Manifest,
    [ValidatePattern('^stall-\d{8}-\d{6}-[0-9a-f]{8}$')][string]$Restore,
    [switch]$Apply,
    [switch]$Verify,
    [Parameter(DontShow)][ValidatePattern('^stall-\d{8}-\d{6}-[0-9a-f]{8}$')][string]$Worker,
    [Parameter(DontShow)][ValidatePattern('^[a-f0-9]{64}$')][string]$Digest
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell.' }
if (($Manifest -and $Restore) -or ($Apply -and $Verify) -or ($Apply -and !$Manifest -and !$Restore)) {
    throw 'Use -Manifest or -Restore, with at most one of -Apply or -Verify.'
}
$win = [Environment]::GetFolderPath('Windows')
$install = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Rime\weasel-0.17.4'
$server = Join-Path $install 'WeaselServer.exe'
$archives = Join-Path $install 'stall-backups'
$elevated = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$original = @{
    'WeaselServer.exe' = '13FEFC8D79D1FF2A94FB1AE47CCE157F99421B81077BE64D92996688FEE8CA11'
    'weaselx64.dll' = 'D249D6FE55412BB3E78FAF70E1183FE64B2C1B96E72371D065E7D77DE18ABAA7'
    'weasel.dll' = '3A94C9AF92EE1CF5C704A41881F27ADBC7E73EB73CDF50EA6DA734492530378E'
    'WeaselWatch.exe' = 'absent'
    'WeaselStack.exe' = 'absent'
}
$dests = [ordered]@{
    'WeaselWatch.exe' = Join-Path $install 'WeaselWatch.exe'
    'WeaselStack.exe' = Join-Path $install 'WeaselStack.exe'
    'weaselx64.dll' = Join-Path $install 'weaselx64.dll'
    'weasel.dll' = Join-Path $install 'weasel.dll'
    'System32-weasel.dll' = Join-Path $win 'System32\weasel.dll'
    'SysWOW64-weasel.dll' = Join-Path $win 'SysWOW64\weasel.dll'
    'WeaselServer.exe' = $server
}
function Assert-RegularPath([string]$Path) {
    $p = [IO.Path]::GetFullPath($Path)
    while ($p) {
        if (Test-Path -LiteralPath $p) {
            $info = Get-Item -Force -LiteralPath $p
            if (($info.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $info.LinkType -eq 'HardLink') {
                throw "Linked path refused: $p"
            }
        }
        $p = [IO.Path]::GetDirectoryName($p)
    }
}
function Assert-Content([string]$Path, [string]$Expected) {
    Assert-RegularPath $Path
    if ($Expected -notmatch '^[0-9A-F]{64}$' -or
        (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Expected) {
        throw "Unexpected file: $Path"
    }
}
function Get-RegisteredTsf([Microsoft.Win32.RegistryView]$View) {
    $key = [Microsoft.Win32.RegistryKey]::OpenBaseKey('ClassesRoot', $View)
    try {
        $tip = $key.OpenSubKey('CLSID\{A3F4CDED-B1E9-41EE-9CA6-7B4D0DE6CB0A}\InprocServer32')
        if (-not $tip) { throw "Missing TSF registration in $View" }
        try { return [IO.Path]::GetFullPath($tip.GetValue('')) }
        finally { $tip.Dispose() }
    } finally { $key.Dispose() }
}
function Get-DesktopServer {
    $sid = (Get-Process -Id $PID).SessionId
    Get-Process -Name WeaselServer -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $sid }
}
function Start-WeaselImage([switch]$Quit) {
    # WinMain compares the entire argument string. Windows PowerShell 5.1
    # Start-Process -ArgumentList can append a space, turning /quit into a restart.
    $info = [Diagnostics.ProcessStartInfo]::new($server)
    # Let the desktop launch the long-lived server without inheriting the
    # installer's redirected console handles. Only the quit helper has args.
    $info.UseShellExecute = -not $Quit
    $info.CreateNoWindow = $Quit.IsPresent
    $info.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
    $info.WorkingDirectory = $install
    if ($Quit) { $info.Arguments = '/quit' }
    return [Diagnostics.Process]::Start($info)
}
function Restart-DesktopServer([int]$PreviousId) {
    if ($elevated) { throw 'Restart the IME from a regular desktop shell.' }
    $current = @(Get-DesktopServer)
    if ($current.Count -gt 1 -or ($current.Count -eq 1 -and $current[0].Path -ne $server)) {
        throw 'Unexpected desktop server after host update.'
    }
    if ($current.Count -eq 1 -and $current[0].Id -eq $PreviousId) {
        $stop = Start-WeaselImage -Quit
        try {
            if (-not $stop.WaitForExit(10000)) { throw 'The /quit helper did not exit. No process was forced to quit.' }
            if ($stop.ExitCode -ne 0) { throw "The /quit helper failed, exit $($stop.ExitCode)." }
        } finally { $stop.Dispose() }
        if (-not $current[0].WaitForExit(15000)) {
            throw 'The original server is still running. No process was forced to quit.'
        }
    }
    if (-not (Get-DesktopServer)) {
        $launched = Start-WeaselImage
        try {
            if ($launched.WaitForExit(2500) -and -not (Get-DesktopServer)) { throw 'Server startup failed.' }
        } finally { $launched.Dispose() }
    }
    $active = @(Get-DesktopServer)
    if ($active.Count -ne 1 -or $active[0].Path -ne $server -or $active[0].Id -eq $PreviousId) {
        throw 'The new server process could not be confirmed.'
    }
    Write-Output "Desktop server running. PID $($active[0].Id)"
}

function Get-ImageDigest([string]$Path) {
    Assert-RegularPath $Path
    if (![IO.File]::Exists($Path)) {
        if (Test-Path -LiteralPath $Path) { throw "Unexpected directory $Path" }
        return 'absent'
    }
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash
}

function Confirm-Image([string]$Path, [string]$Hash) {
    if ((Get-ImageDigest $Path) -ne $Hash) { throw "Unexpected image $Path" }
}

function Confirm-Machine([string]$Path, [string]$Name) {
    $machine = if ($Name -eq 'weasel.dll') { 0x014c } else { 0x8664 }
    $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($Path))
    try {
        $reader.BaseStream.Position = 60
        $reader.BaseStream.Position = $reader.ReadUInt32()
        if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne $machine) {
            throw "Wrong PE architecture for $Name"
        }
    } finally { $reader.Dispose() }
}

function Get-StallPlan {
    if ((Get-RegisteredTsf Registry64) -ne $dests['System32-weasel.dll'] -or
        (Get-RegisteredTsf Registry32) -ne $dests['SysWOW64-weasel.dll']) {
        throw 'Unexpected TSF installation'
    }
    Assert-Content (Join-Path $install 'rime.dll') '9AECF84F7A016B21E5EBE52180FD15521342F92F9BB9F4C0733B79B17D25104D'
    Assert-Content (Join-Path $install 'WinSparkle.dll') 'F3C86101E041DB5476C4D491AB1175BFAC22A26CE41046551B283AD74DF27718'
    Assert-RegularPath $archives

    if ($Manifest) {
        Assert-Content $Manifest $Digest
        $release = [IO.File]::ReadAllText($Manifest) | ConvertFrom-Json
        if ($release.reproduced -isnot [bool] -or !$release.reproduced -or
            $release.verified -isnot [bool] -or !$release.verified -or
            $release.report -notmatch '^[a-z0-9_-][a-z0-9_.-]*\.(md|txt|json)$') {
            throw 'A reproduction and validated release report are required.'
        }
        $base = Split-Path -Parent $Manifest
        $report = Join-Path $base $release.report
        Assert-RegularPath $report
        if (!(Test-Path -LiteralPath $report -PathType Leaf) -or (Get-Item -LiteralPath $report).Length -eq 0) {
            throw 'Missing validation report.'
        }
    } elseif ($Restore) {
        $base = Join-Path $archives $Restore
        $journal = Join-Path $base 'install.json'
        Assert-RegularPath $journal
        $records = [IO.File]::ReadAllText($journal) | ConvertFrom-Json
    }
    foreach ($key in $dests.Keys) {
        $file = switch ($key) {
            'System32-weasel.dll' { 'weaselx64.dll' }
            'SysWOW64-weasel.dll' { 'weasel.dll' }
            default { $key }
        }
        $source = $null
        $before = $original[$file]
        $after = $before
        $actual = Get-ImageDigest $dests[$key]
        if ($Manifest) {
            $after = $release.sha256.$file
            if ($after -isnot [string]) { throw "Invalid release hash for $file" }
            $source = Join-Path $base $file
            Assert-Content $source $after
            Confirm-Machine $source $file
        } elseif ($Restore) {
            $record = @($records | Where-Object Name -eq $key)
            if ($record.Count -ne 1 -or $record[0].Before -ne $after -or
                $record[0].After -notmatch '^[0-9a-f]{64}$') { throw "Invalid recovery entry for $key" }
            $source = Join-Path $base $key
            Confirm-Image $source $after
            # Accept an incomplete swap or a repeated rollback, never a third image.
            if ($actual -ne $after -and $actual -ne $record[0].After -and $actual -ne 'absent') {
                throw "Unrelated update at $key"
            }
            $before = $actual
        }
        if ($Verify) { $before = $after }
        if ($actual -ne $before) { throw "Unexpected hash for $key ($actual)" }
        [pscustomobject]@{ Name=$key; Path=$dests[$key]; Source=$source; Before=$before; After=$after }
    }
}

function Set-StallImage($Item, [string]$Archive, [switch]$Reverse) {
    $path = $Item.Path
    $source = $Item.Source
    $before = $Item.Before
    $after = $Item.After
    $prefix = 'retired-'
    if ($Reverse) {
        $source = Join-Path $Archive $Item.Name
        $before, $after = $after, $before
        $prefix = 'failed-'
    }
    if ($before -eq $after) { return }
    Confirm-Image $path $before
    $retired = Join-Path $Archive ($prefix + $Item.Name)
    if ($after -eq 'absent') {
        [IO.File]::Move($path, $retired)
    } else {
        $stage = $path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
        Assert-Content $source $after
        [IO.File]::Copy($source, $stage, $false)
        try {
            Assert-Content $stage $after
            if ($before -eq 'absent') {
                [IO.File]::Move($stage, $path)
            } else {
                try {
                    [IO.File]::Replace($stage, $path, $retired)
                } catch {
                    if ([IO.File]::Exists($retired)) {
                        if (![IO.File]::Exists($path)) { [IO.File]::Move($retired, $path) }
                        throw
                    }
                    # Some mapped TSF images can be renamed but not replaced.
                    Assert-Content $stage $after
                    Assert-Content $path $before
                    [IO.File]::Move($path, $retired)
                    try { [IO.File]::Move($stage, $path) }
                    catch {
                        if (![IO.File]::Exists($path)) { [IO.File]::Move($retired, $path) }
                        throw
                    }
                }
            }
        } finally {
            if ([IO.File]::Exists($stage)) { [IO.File]::Delete($stage) }
        }
    }
    Confirm-Image $path $after
}

function Invoke-StallSwap($Plan, [string]$Archive) {
    if (Test-Path -LiteralPath $Archive) { throw 'Backup collision' }
    [IO.Directory]::CreateDirectory($Archive) | Out-Null
    Assert-RegularPath $Archive
    $status = Join-Path $Archive 'result.txt'
    $attempted = -1
    try {
        foreach ($item in $Plan) {
            $copy = Join-Path $Archive $item.Name
            if ($item.Before -ne 'absent') { [IO.File]::Copy($item.Path, $copy, $false) }
            Confirm-Image $copy $item.Before
        }
        $kind = if ($Restore) { 'restore.json' } else { 'install.json' }
        $journal = $Plan | Select-Object Name,Before,After | ConvertTo-Json
        [IO.File]::WriteAllText((Join-Path $Archive $kind), $journal)
        foreach ($item in $Plan) {
            $attempted++
            Set-StallImage $item $Archive
        }
        foreach ($item in $Plan) { Confirm-Image $item.Path $item.After }
        [IO.File]::WriteAllText($status, 'OK')
    } catch {
        $errors = @("Swap failed: $_")
        for ($i=$attempted; $i -ge 0; $i--) {
            $item = $Plan[$i]
            try {
                if ((Get-ImageDigest $item.Path) -eq $item.After) {
                    Set-StallImage $item $Archive -Reverse
                }
                Confirm-Image $item.Path $item.Before
            } catch { $errors += "Recovery failed for $($item.Name): $_" }
        }
        [IO.File]::WriteAllLines($status, [string[]]$errors)
        throw
    }
}

function Save-ProfileSnapshot([string]$Token) {
    $target = Join-Path $env:LOCALAPPDATA "Weasel\StallBackups\$Token"
    if (Test-Path -LiteralPath $target) { throw 'Snapshot collision' }
    $profileRoot = (Get-ItemProperty HKCU:\Software\Rime\Weasel).RimeUserDir
    [IO.Directory]::CreateDirectory($target) | Out-Null
    $files = @(Get-ChildItem -LiteralPath $profileRoot -Filter '*.custom.yaml' -File)
    $files += Get-Item -LiteralPath (Join-Path $profileRoot 'build\moran.schema.yaml')
    $checks = foreach ($file in $files) {
        $hash = Get-ImageDigest $file.FullName
        $copy = Join-Path $target $file.Name
        [IO.File]::Copy($file.FullName, $copy, $false)
        Assert-Content $copy $hash
        "$hash  $($file.Name)"
    }
    [IO.File]::WriteAllLines((Join-Path $target 'SHA256SUMS'), [string[]]$checks)
    Write-Output "Read-only recovery copy of user settings: $target"
}

function Confirm-DesktopServer {
    $active = @(Get-DesktopServer)
    if ($active.Count -ne 1 -or $active[0].Path -ne $server) { throw 'Unexpected desktop host' }
    $paths = @($active[0].Modules | Select-Object -ExpandProperty FileName)
    $core = Join-Path $install 'rime.dll'
    if ($paths -notcontains $core) { throw 'Expected core is not loaded.' }
    $profileRoot = (Get-ItemProperty HKCU:\Software\Rime\Weasel).RimeUserDir
    $plugin = Join-Path $profileRoot 'lua\msime_native_v3.dll'
    Assert-Content $plugin 'B80A0BFA214F79CD3973A9E1BFDEF64425038AFECE15F9723D7E34B5071D295F'
    [pscustomobject]@{
        PID = $active[0].Id; Image = $active[0].Path; Core = $core
        Responding = $active[0].Responding
        MSIMEv3Loaded = $paths -contains $plugin
    }
    if ($paths -notcontains $plugin) { Write-Warning 'MSIME not yet loaded. Recheck after opening a Moran session.' }
}

if ($MyInvocation.InvocationName -eq '.') { return }
if ($Manifest) {
    $Manifest = (Resolve-Path -LiteralPath $Manifest).ProviderPath
    if (!$Worker) { $Digest = Get-ImageDigest $Manifest }
}
$plan = @(Get-StallPlan)
if ($plan.Count -ne 7) { throw 'Incomplete host plan' }
if ($Worker) {
    if (!$elevated -or !$Apply) { throw 'Missing elevated apply context' }
    $lock = [Threading.Mutex]::new($false, 'Global\WeaselStallInstall-v1')
    try {
        if (!$lock.WaitOne(0)) { throw 'Another installation is active' }
        try { Invoke-StallSwap $plan (Join-Path $archives $Worker) }
        finally { $lock.ReleaseMutex() }
    } finally { $lock.Dispose() }
    exit 0
}
if (!$Apply) {
    $plan | Select-Object Name,Before,After
    if ($Verify) { Confirm-DesktopServer }
    Write-Output 'Read-only verification passed. No files or processes changed.'
    return
}
if ($elevated) { throw 'Start in a regular desktop shell for an unelevated IME restart.' }
$running = @(Get-DesktopServer)
if ($running.Count -gt 1 -or ($running.Count -eq 1 -and $running[0].Path -ne $server) -or
    (!$Restore -and !$running.Count)) { throw 'Unexpected desktop host' }
if (!$Restore) { Confirm-DesktopServer }
$previousId = if ($running.Count) { $running[0].Id } else { -1 }
$token = 'stall-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N').Substring(0,8)
$archive = Join-Path $archives $token
if (!$Restore) { Save-ProfileSnapshot $token }
$arguments = @('-NoLogo','-NoProfile','-NonInteractive','-File',('"' + $PSCommandPath + '"'),'-Apply','-Worker',$token)
if ($Restore) { $arguments += @('-Restore', $Restore) }
else { $arguments += @('-Manifest', ('"' + $Manifest + '"'), '-Digest', $Digest) }
$windowsPowerShell = Join-Path $win 'System32\WindowsPowerShell\v1.0\powershell.exe'
Write-Output "Host backup: $archive"
$swap = Start-Process -FilePath $windowsPowerShell -Verb RunAs -ArgumentList $arguments -WindowStyle Hidden -Wait -PassThru
$statusFile = Join-Path $archive 'result.txt'
if ($swap.ExitCode -ne 0 -or ![IO.File]::Exists($statusFile) -or [IO.File]::ReadAllText($statusFile) -ne 'OK') {
    if ([IO.File]::Exists($statusFile)) { Get-Content -LiteralPath $statusFile }
    throw "Check backup and installation. Worker exit: $($swap.ExitCode)"
}
if (!$Restore) { Write-Output "Rollback: .\scripts\Install-StallBuild.ps1 -Restore $token -Apply" }
foreach ($item in $plan) {
    Confirm-Image $item.Path $item.After
    Confirm-Image (Join-Path $archive $item.Name) $item.Before
}
try {
    Restart-DesktopServer $previousId
    Confirm-DesktopServer
} catch {
    if ($Restore) { throw }
    $failure=$_.Exception.Message
    Write-Warning "Server verification failed. Restoring $token. $failure"
    & $PSCommandPath -Restore $token -Apply
    throw "Update failed. Restored the previous binaries. $failure"
}
Write-Output 'Existing applications may retain the previous TSF until their next launch.'
