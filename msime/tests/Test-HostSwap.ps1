#requires -Version 5.1
# Exercise the production transaction using six disposable files only.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$TestRoot)
$homeDir = $PSScriptRoot
. (Join-Path $homeDir '..\Activate-Weasel.ps1')
$area = Join-Path ([IO.Path]::GetFullPath($TestRoot)) ([guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($area) | Out-Null
$changes = @(foreach ($i in 1..6) {
    $old = Join-Path $area "$i.original"
    $new = Join-Path $area "$i.replacement"
    [IO.File]::WriteAllText($old, "old image $i")
    [IO.File]::WriteAllText($new, "new image $i")
    [pscustomobject]@{
        Name="$i.bin"; Path=$old; Source=$new
        Before=(Get-FileHash $old).Hash; After=(Get-FileHash $new).Hash
    }
})
$backup = Join-Path $area 'success'
Invoke-HostSwap $changes $backup
$undo = @(foreach ($v in $changes) {
    Assert-Content $v.Path $v.After
    Assert-Content (Join-Path $backup $v.Name) $v.Before
    [pscustomobject]@{Name=$v.Name; Path=$v.Path; Source=(Join-Path $backup $v.Name); Before=$v.After; After=$v.Before}
})
Invoke-HostSwap $undo (Join-Path $area 'restore')
foreach ($v in $changes) { Assert-Content $v.Path $v.Before }
Write-Output 'Install and restore passed'
Invoke-HostSwap $changes[0..2] (Join-Path $area 'first-three')
foreach ($i in 3..5) { $undo[$i].Before = $undo[$i].After }
Invoke-HostSwap $undo (Join-Path $area 'mixed-restore')
foreach ($v in $changes) { Assert-Content $v.Path $v.Before }
Write-Output 'Restore of a partially updated directory passed'
foreach ($reason in 'bad_digest','in_use') {
    $item = $changes[2]
    $digest = $item.After
    $handle = $null
    if ($reason -eq 'bad_digest') {
        $item.After = '0' * 64
    } else {
        $handle = [IO.File]::Open($item.Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
    }
    $failed = $false
    $destination = Join-Path $area $reason
    try { Invoke-HostSwap $changes $destination } catch { $failed = $true }
    finally {
        if ($handle) { $handle.Dispose() }
        $item.After = $digest
    }
    if (-not $failed) { throw "Expected rejection: $reason" }
    foreach ($v in $changes) { Assert-Content $v.Path $v.Before }
    Assert-Content (Join-Path $destination 'failed-1.bin') $changes[0].After
    Write-Output "Rollback passed for $reason"
}
