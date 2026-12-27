# Times without an offset are interpreted in Beijing time.
[CmdletBinding()]
param(
  [Parameter(Mandatory)][string]$At,
  [ValidateRange(0,3600)][int]$Seconds=5,
  [string]$Directory="$env:LOCALAPPDATA\Weasel\Timing",
  [switch]$IncludeContext
)
$ErrorActionPreference='Stop'
if ($At -notmatch '(Z|[+-]\d\d:\d\d)$') { $At += ' +08:00' }
$center=[DateTimeOffset]::Parse($At,[Globalization.CultureInfo]::InvariantCulture).ToUnixTimeMilliseconds()
$offset=[TimeSpan]::FromHours(8)
$from=$center-1000L*$Seconds
$to=$center+1000L*$Seconds
if (!(Test-Path -LiteralPath $Directory)) { return }
$found=foreach($file in Get-ChildItem -LiteralPath $Directory -Filter 'stall-*.jsonl' -File) {
  # The observer keeps its active log open for writing.
  try {
    $stream=[IO.File]::Open($file.FullName,[IO.FileMode]::Open,[IO.FileAccess]::Read,
        ([IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete))
  } catch [IO.FileNotFoundException] { continue }
  try {
    $reader=[IO.StreamReader]::new($stream)
    while ($null -ne ($line=$reader.ReadLine())) {
    if ($line -notmatch '^\{"at":(\d+)') { continue }
    $start=[long]$Matches[1]
    if ($start -gt $to) { continue }
    if ($start -lt $from -and ($line -notmatch '"ms":([\d.]+)' -or
        $start+[double]::Parse($Matches[1],[Globalization.CultureInfo]::InvariantCulture) -lt $from)) { continue }
    try { $event=ConvertFrom-Json -InputObject $line -ErrorAction Stop } catch {continue}
    if (!$IncludeContext -and $event.kind -eq 'context') { continue }
    [pscustomobject]@{
      Beijing=[DateTimeOffset]::FromUnixTimeMilliseconds($start).ToOffset($offset).ToString('yyyy-MM-dd HH:mm:ss.fff')
      Id=$event.id
      Stage=if($event.stack){"stack.$($event.threshold)"}elseif($event.dropped){"dropped.$($event.dropped)"}else{$event.stage}
      Kind=$event.kind
      Ms=$event.ms
      PID=if($event.stack){$event.stack.pid}else{$event.pid}
      TID=if($event.stack){$event.stack.tid}else{$event.tid}
      Peer=$event.peer
      Session=$event.session
      Parent=$event.parent
      Pending=$event.pending
      Frames=if($event.stack.ok){$event.stack.frames -join ' > '}else{$event.stack.error}
    }
    }
  } finally { $stream.Dispose() }
}
$found | Sort-Object Beijing,Id,Stage
