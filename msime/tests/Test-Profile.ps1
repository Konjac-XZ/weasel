#requires -Version 5.1
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Stage, [Parameter(Mandatory)][string]$TestRoot)
Set-StrictMode -Version Latest
$ErrorActionPreference='Stop'
$root = Join-Path ([IO.Path]::GetFullPath($TestRoot)) ([guid]::NewGuid().ToString('N'))
$target = Join-Path $root 'moran.custom.yaml'
$lua = Join-Path $root 'lua'
[IO.Directory]::CreateDirectory($lua) | Out-Null
$src = @(
    'patch:'
    '  "engine/filters/@before 4": lua_filter@*msime_filter_v2@msime'
    '  "engine/processors/@after 0": lua_processor@*msime_history*processor'
    '  msime/budget_ms: 8 # old budget'
    "  msime/native_module: 'old # it''s/lua/msime_native_v2.dll'  # old module"
    '  msime/model_8m: "old # weights/8m" # old model'
    '  msime/contextual_words: true'
    '  msime/personal_path: ''retain-me'''
)
[IO.File]::WriteAllLines($target, $src, [Text.UTF8Encoding]::new($false))
[IO.File]::WriteAllText((Join-Path $lua 'moran_blocked_candidates.lua'), 'return {}')
$old = (Get-FileHash -LiteralPath $target).Hash
$installer = Join-Path $Stage 'activate.ps1'
function Test-CompiledProfile([string]$Directory) {
    . $installer -UserDir $Directory
    $build = Join-Path $Directory 'build'
    [IO.Directory]::CreateDirectory($build) | Out-Null
    $compiled = Join-Path $build 'moran.schema.yaml'
    $schema = @(
        'engine:'
        '  filters:'
        '    - "lua_filter@*msime_filter_v2@msime"'
        '  processors:'
        '    - "lua_processor@*msime_history*processor"'
        'msime:'
        '  budget_ms: 8'
        '  native_module: "old # it''s/lua/msime_native_v2.dll"'
        '  model_8m: "old # weights/8m"'
    )
    [IO.File]::WriteAllLines($compiled, $schema)
    Assert-DeployedProfile ([IO.File]::ReadAllBytes($target))
    [IO.File]::WriteAllText($compiled, [IO.File]::ReadAllText($compiled).Replace('budget_ms: 8','budget_ms: 10'))
    $failed = $false
    try { Assert-DeployedProfile ([IO.File]::ReadAllBytes($target)) }
    catch { $failed = $_.Exception.Message -like '*Unexpected deployed setting: budget_ms*' }
    if (-not $failed) { throw 'Deployment check accepted a different budget' }
}
Test-CompiledProfile $root
if ((Get-FileHash -LiteralPath $target).Hash -ne $old) { throw 'Dry-run wrote configuration' }
# A partial deployment with an unrelated file must not overwrite it.
$conflict = Join-Path $lua 'msime_filter_v3.lua'
[IO.File]::WriteAllText($conflict, 'other')
$rejected = $false
try { & $installer -UserDir $root -Apply } catch { $rejected = $_.Exception.Message -like '*Different file*' }
if (-not $rejected -or [IO.File]::ReadAllText($conflict) -ne 'other') { throw 'Conflict not protected' }
[IO.File]::Delete($conflict)
& $installer -UserDir $root -Apply
$text = [IO.File]::ReadAllText($target)
foreach ($field in @('msime_filter_v3','msime_history_v3','msime_native_v3','msime/dual: true','msime/async: true',
                     'msime/prefill: true','msime/adaptive_review: true','msime/continuous_context: true',
                     'msime/budget_ms: 10 # old budget','msime/fast_cold_context: 8','retain-me',
                     "msime_native_v3.dll'  # old module","rerank-6x256.safetensors' # old model")) {
    if (-not $text.Contains($field)) { throw "Missing property: $field" }
}
$backups = @(Get-ChildItem (Join-Path $root 'dist/msime/backups') -Directory)
if ($backups.Count -ne 1) { throw 'Expected one backup' }
$backup = $backups[0].FullName
$deployed = [IO.File]::ReadAllBytes($target)
[IO.File]::AppendAllText($target, '#changed')
$rejected = $false
try { & $installer -UserDir $root -Apply -RestoreFrom $backup } catch { $rejected = $_.Exception.Message -like '*changed since*' }
if (-not $rejected) { throw 'Restore did not detect a concurrent config edit' }
[IO.File]::WriteAllBytes($target, $deployed)
& $installer -UserDir $root -Apply -RestoreFrom $backup
if ((Get-FileHash -LiteralPath $target).Hash -ne $old) { throw 'Restored bytes differ' }
Write-Output 'Profile dry run, conflict, switch, concurrent edit protection and restore passed'
