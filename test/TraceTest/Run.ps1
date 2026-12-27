# Requires PowerShell 7. Dedicated mapping, no connection to the user service.
$ErrorActionPreference='Stop'
$PSNativeCommandUseErrorActionPreference=$true
$root=(Resolve-Path "$PSScriptRoot\..\..").Path
& "$root\scripts\Build-WeaselWatch.ps1" -Test
& "$PSScriptRoot\Build.ps1"
foreach($arch in 'x64','x86'){
  & "$PSScriptRoot\build\$arch\WeaselServer.exe" --self-test
}
$out=Join-Path "$root\build" ("capture-"+[guid]::NewGuid().ToString('N'))
$watch=Start-Process -FilePath "$root\build\observer\WeaselWatch.exe" -ArgumentList ('"'+$out+'"') -WindowStyle Hidden -PassThru
Start-Sleep -Milliseconds 400
if($watch.HasExited){throw 'Test observer unavailable'}
$stop=[Threading.EventWaitHandle]::OpenExisting('Local\WeaselTiming.Test.v1.stop')
try {
  & "$PSScriptRoot\build\x64\WeaselServer.exe" --drive all all
  & "$PSScriptRoot\build\x86\WeaselServer.exe" --drive tsf.edit_wait 8000
} finally {
  [void]$stop.Set()
  $stop.Dispose()
  if(!$watch.WaitForExit(10000) -or $watch.ExitCode){throw 'Test observer did not exit normally'}
}
$events=Get-Content "$out\stall-*.jsonl" | ConvertFrom-Json
$completed=@($events | Where-Object kind -eq complete)
if($completed.Count -ne 21){throw "Missing completion records in $out"}
foreach($case in $completed | Where-Object ms -ge 7500) {
  $samples=@($events | Where-Object {$_.id -eq $case.id -and $_.stack.ok})
  if($samples.Count -ne 2 -or $samples.threshold -notcontains 500 -or $samples.threshold -notcontains 2000){
    throw "Missing stack for $($case.stage)"
  }
  $mid=[DateTimeOffset]::FromUnixTimeMilliseconds($case.at+4000).ToString('o')
  $rows=@(& "$root\scripts\Get-WeaselStall.ps1" -Directory $out -At $mid -Seconds 0)
  if($rows.Id -notcontains $case.id){throw 'Lookup missed overlapping wait'}
}
Write-Output "PASS $($completed.Count) delayed operations, both captures for every 8s case. $out"
