#requires -Version 5.1
# Upgrade only the matching 0.18.0 installation. No registration changes.
[CmdletBinding()]
param(
    [switch]$Apply,
    [ValidatePattern('^v3-[0-9a-f]{32}$')][string]$Restore,
    [ValidatePattern('^v3-[0-9a-f]{32}$')][string]$Worker
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitProcess) { throw 'Use 64-bit PowerShell.' }
$win = [Environment]::GetFolderPath('Windows')
$install = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Rime\weasel-0.18.0'
$server = Join-Path $install 'WeaselServer.exe'
$archives = Join-Path $install 'msime-backups'
$elevated = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
$original = @{
    'WeaselServer.exe' = 'C63230F18724E4ECCD09B231A1535AE48906385B75ECDE557C30BD39D5912433'
    'rime.dll' = 'E0FFBA586D493FBABC75714E470576EB0A5E4AFF74A3B8DF5ABC07CCE5BE6F67'
    'weaselx64.dll' = '902405789EAE325E1AB94D5DE809FF2EBCCE44AFA3F726D9D2D1C3FF26D19E92'
    'weasel.dll' = '141293CC16E10B1562825DEF7C3515B483FB0463579D4BB081690192877CD5D3'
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
function Get-HostPlan {
    $new = @{}
    foreach ($line in [IO.File]::ReadAllLines((Join-Path $PSScriptRoot 'SHA256SUMS'))) {
        if ($line -match '^([a-f0-9]{64})  (WeaselServer\.exe|rime\.dll|weaselx64\.dll|weasel\.dll)$') {
            if ($new.ContainsKey($Matches[2])) { throw 'Duplicate host checksum' }
            $new[$Matches[2]] = $Matches[1]
        }
    }
    if ($new.Count -ne 4) { throw 'Missing host checksums' }
    $dests = [ordered]@{
        'WeaselServer.exe' = $server
        'rime.dll' = (Join-Path $install 'rime.dll')
        'weaselx64.dll' = (Join-Path $install 'weaselx64.dll')
        'weasel.dll' = (Join-Path $install 'weasel.dll')
        'System32-weasel.dll' = (Join-Path $win 'System32\weasel.dll')
        'SysWOW64-weasel.dll' = (Join-Path $win 'SysWOW64\weasel.dll')
    }
    if ((Get-RegisteredTsf Registry64) -ne $dests['System32-weasel.dll'] -or
        (Get-RegisteredTsf Registry32) -ne $dests['SysWOW64-weasel.dll']) {
        throw 'Unrecognized TSF installation'
    }
    Assert-Content (Join-Path $install 'WinSparkle.dll') 'F3C86101E041DB5476C4D491AB1175BFAC22A26CE41046551B283AD74DF27718'
    Assert-RegularPath $archives
    foreach ($key in $dests.Keys) {
        $file = switch ($key) {
            'System32-weasel.dll' { 'weaselx64.dll' }
            'SysWOW64-weasel.dll' { 'weasel.dll' }
            default { $key }
        }
        $source = Join-Path $PSScriptRoot $file
        $before = $original[$file]
        $after = $new[$file]
        if ($Restore) {
            $source = Join-Path (Join-Path $archives $Restore) $key
            $before, $after = $after, $before
            # Recover a transaction interrupted partway through the swap.
            # Leave already restored files alone, while rejecting any third version.
            Assert-RegularPath $dests[$key]
            if ((Get-FileHash -LiteralPath $dests[$key] -Algorithm SHA256).Hash -eq $after) {
                $before = $after
            }
        }
        Assert-Content $source $after
        Assert-Content $dests[$key] $before
        [pscustomobject]@{ Name=$key; Path=$dests[$key]; Source=$source; Before=$before; After=$after }
    }
}

# Make a separate copy of each original before trying any replacement.
# File.Replace keeps the destination ACL. Keep the old mapped image on the
# same volume under the admin-owned backup directory for surviving clients.
function Set-HostImage($Item, [string]$Archive, [bool]$Reverse) {
    $from = $Item.Source
    $before = $Item.Before
    $after = $Item.After
    $suffix = 'retired-'
    if ($Reverse) {
        $from = Join-Path $Archive $Item.Name
        $before, $after = $after, $before
        $suffix = 'failed-'
    }
    $retired = Join-Path $Archive ($suffix + $Item.Name)
    $staged = $Item.Path + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
    Assert-Content $from $after
    [IO.File]::Copy($from, $staged, $false)
    try {
        Assert-Content $staged $after
        Assert-Content $Item.Path $before
        try {
            [IO.File]::Replace($staged, $Item.Path, $retired)
        } catch {
            # On some file systems ReplaceFile cannot replace a mapped image.
            # Retry by renaming only the verified target, never forcing a close.
            if ([IO.File]::Exists($retired) -and -not [IO.File]::Exists($Item.Path)) {
                [IO.File]::Move($retired, $Item.Path)
            }
            if ([IO.File]::Exists($retired)) { throw }
            Assert-Content $staged $after
            Assert-Content $Item.Path $before
            [IO.File]::Move($Item.Path, $retired)
            try { [IO.File]::Move($staged, $Item.Path) }
            catch {
                if (-not [IO.File]::Exists($Item.Path)) { [IO.File]::Move($retired, $Item.Path) }
                throw
            }
        }
    } finally {
        if ([IO.File]::Exists($staged)) { [IO.File]::Delete($staged) }
    }
}
function Invoke-HostSwap($Plan, [string]$Archive) {
    if (Test-Path -LiteralPath $Archive) { throw 'Backup name collision' }
    [IO.Directory]::CreateDirectory($Archive) | Out-Null
    Assert-RegularPath $Archive
    $status = Join-Path $Archive 'result.txt'
    $report = [Collections.Generic.List[string]]::new()
    try {
        foreach ($item in $Plan) {
            $copy = Join-Path $Archive $item.Name
            [IO.File]::Copy($item.Path, $copy, $false)
            Assert-Content $copy $item.Before
            $report.Add($item.Before + '  ' + $item.Name)
        }
        [IO.File]::WriteAllLines((Join-Path $Archive 'SHA256SUMS'), $report)
        foreach ($item in $Plan) {
            if ($item.Before -ne $item.After) { Set-HostImage $item $Archive $false }
            Assert-Content $item.Path $item.After
        }
        [IO.File]::WriteAllText($status, 'OK')
    } catch {
        $report.Add("Update error: $_")
        for ($i=$Plan.Count-1; $i -ge 0; $i--) {
            $item = $Plan[$i]
            try {
                $observed = (Get-FileHash -LiteralPath $item.Path -Algorithm SHA256).Hash
                if ($observed -eq $item.After -and $item.Before -ne $item.After) { Set-HostImage $item $Archive $true }
                Assert-Content $item.Path $item.Before
            } catch { $report.Add("Rollback error for $($item.Name): $_") }
        }
        [IO.File]::WriteAllLines($status, $report)
        throw
    }
}
# A dot-sourced test can exercise the file transaction in an isolated folder.
# No paths, registry entries or processes are changed by importing the helpers.
if ($MyInvocation.InvocationName -eq '.') { return }
$plan = @(Get-HostPlan)
if ($plan.Count -ne 6) { throw 'Host plan must contain exactly six files' }
if ($Worker) {
    if (-not $elevated -or -not $Apply) { throw 'Missing administrator token' }
    Invoke-HostSwap $plan (Join-Path $archives $Worker)
    exit 0
}
if (-not $Apply) {
    $plan | Select-Object Name, Path, Before, After
    Write-Output 'Dry run passed. No files or processes were changed.'
    return
}
if ($elevated) { throw 'Launch this script from a normal desktop shell so the IME restarts unelevated.' }
$running = @(Get-DesktopServer)
if ($running.Count -gt 1 -or ($running.Count -eq 1 -and $running[0].Path -ne $server) -or
    (-not $Restore -and $running.Count -eq 0)) { throw 'Expected one matching desktop server' }
$previousId = if ($running.Count) { $running[0].Id } else { -1 }
$token = 'v3-' + [guid]::NewGuid().ToString('N')
$archive = Join-Path $archives $token
$arguments = @('-NoLogo','-NoProfile','-NonInteractive','-File',('"' + $PSCommandPath + '"'),'-Apply','-Worker',$token)
if ($Restore) { $arguments += @('-Restore', $Restore) }
$windowsPowerShell = Join-Path $win 'System32\WindowsPowerShell\v1.0\powershell.exe'
Write-Output "Target backup: $archive"
$swap = Start-Process -FilePath $windowsPowerShell -Verb RunAs -ArgumentList $arguments -WindowStyle Hidden -Wait -PassThru
$statusFile = Join-Path $archive 'result.txt'
if ($swap.ExitCode -ne 0 -or -not [IO.File]::Exists($statusFile) -or [IO.File]::ReadAllText($statusFile) -ne 'OK') {
    if ([IO.File]::Exists($statusFile)) { Get-Content -LiteralPath $statusFile }
    throw "Check the installation and backup. Worker exit: $($swap.ExitCode)"
}
foreach ($item in $plan) {
    Assert-Content $item.Path $item.After
    Assert-Content (Join-Path $archive $item.Name) $item.Before
}
if ($Restore) {
    Write-Output "Restored and verified all six originals. Files backed up before restoration are in $archive"
} else {
    Write-Output "Verified all six files. Restore with -Apply -Restore $token"
}
# No user application is stopped. Restart only the IME server, unelevated.
Restart-DesktopServer $previousId
