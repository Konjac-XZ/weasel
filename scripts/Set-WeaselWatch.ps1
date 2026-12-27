# On-demand. No installation, service restart, global keyboard hook or startup entry.
[CmdletBinding()]
param([Parameter(Mandatory)][ValidateSet('Start','Stop','Status')][string]$Action,
      [string]$Bin='C:\Program Files\Rime\weasel-0.17.4')
$ErrorActionPreference='Stop'
$name='Local\WeaselTiming.v1.stop'
$stop=$null
try {
    $active=[Threading.EventWaitHandle]::TryOpenExisting($name,[ref]$stop)
    if ($Action -eq 'Status') { return $active }
    if ($Action -eq 'Stop') {
        if ($active) { [void]$stop.Set() }
        return
    }
    if ($active) { return }
    $exe=(Get-Item -LiteralPath (Join-Path $Bin 'WeaselWatch.exe')).FullName
    if (!(Test-Path -LiteralPath (Join-Path $Bin 'WeaselStack.exe') -PathType Leaf)) { throw 'Missing stack helper.' }
    $observer=Start-Process -FilePath $exe -WindowStyle Hidden -PassThru
    for ($i=0;$i -lt 40;$i++) {
        if ($observer.HasExited) { throw "Observer exited ($($observer.ExitCode))." }
        if ([Threading.EventWaitHandle]::TryOpenExisting($name,[ref]$stop)) { return $observer.Id }
        Start-Sleep -Milliseconds 50
    }
    throw 'Observer not ready.'
} finally { if ($stop) { $stop.Dispose() } }
