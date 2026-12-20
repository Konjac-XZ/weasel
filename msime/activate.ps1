#requires -Version 5.1
# Run from a staged package. The old DLL, weights, Lua and history stay in place.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$UserDir,
    [string]$RestoreFrom,
    [switch]$Apply,
    [switch]$Deploy
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = (Get-Item -LiteralPath $UserDir -ErrorAction Stop).FullName.TrimEnd('\')
$config = Join-Path $root 'moran.custom.yaml'
$utf8 = [Text.UTF8Encoding]::new($false, $true)

function Get-Digest([string]$File) {
    return (Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash
}
function Get-ContentDigest([byte[]]$Content) {
    $stream = [IO.MemoryStream]::new($Content)
    try { return (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash }
    finally { $stream.Dispose() }
}

function Split-ProfileValue([string]$Text) {
    # Only the flat, single-line scalar settings owned by this installer.
    # A space and # within a quoted path are part of the value.
    $m = [regex]::Match($Text, '^[ \t]*(?<value>''(?:[^'']|'''')*''|"(?:[^"\\]|\\.)*"|(?![''"])\S.*?)(?<comment>[ \t]+#.*)?[ \t]*$')
    if (-not $m.Success) { throw 'Expected a single-line MSIME setting.' }
    $scalar = $m.Groups['value'].Value
    if ($scalar.StartsWith("'")) {
        $scalar = $scalar.Substring(1, $scalar.Length - 2).Replace("''","'")
    } elseif ($scalar.StartsWith('"')) {
        $scalar = ConvertFrom-Json -InputObject $scalar
    }
    [pscustomobject]@{ Value=$scalar; Comment=$m.Groups['comment'].Value }
}

function Assert-DeployedProfile([byte[]]$Expected) {
    $wanted = $utf8.GetString($Expected)
    $schema = [IO.File]::ReadAllText((Join-Path $root 'build/moran.schema.yaml'), $utf8)
    foreach ($ref in [regex]::Matches($wanted,'lua_(?:filter@\*msime_filter(?:_v\d+)?@msime|processor@\*msime_history(?:_v\d+)?\*processor)')) {
        if (-not $schema.Contains($ref.Value)) { throw "Missing deployed filter or processor: $($ref.Value)" }
    }
    $block = [regex]::Match($schema, '(?m)^msime:\r?\n(?:  [^\r\n]+(?:\r?\n|$))+')
    if (-not $block.Success) { throw 'Deployed configuration has no MSIME section.' }
    $setting = '(?m)^  msime/(async|dual|model_8m|model_25m|native_module|budget_ms|prefill|adaptive_review|continuous_context|fast_cold_context):[ \t]*([^\r\n]+)'
    foreach ($row in [regex]::Matches($wanted, $setting)) {
        $name = $row.Groups[1].Value
        $expectedValue = (Split-ProfileValue $row.Groups[2].Value).Value
        $found = [regex]::Match($block.Value, ('(?m)^  ' + $name + ':[ \t]*([^\r\n]+)'))
        if (-not $found.Success -or (Split-ProfileValue $found.Groups[1].Value).Value -ne $expectedValue) {
            throw "Unexpected deployed setting: $name"
        }
    }
}

function Invoke-ProfileDeploy([byte[]]$Expected) {
    $info = [Diagnostics.ProcessStartInfo]::new($deployer)
    $info.Arguments = '/deploy'
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
    $info.WorkingDirectory = [IO.Path]::GetDirectoryName($deployer)
    $process = [Diagnostics.Process]::Start($info)
    try {
        $process.WaitForExit()
        if ($process.ExitCode -ne 0) { throw "Deployment failed, exit $($process.ExitCode)" }
    } finally { $process.Dispose() }
    # Older deployers can also return zero on a failed Rime schema build.
    Assert-DeployedProfile $Expected
}

function Assert-LocalPath([string]$File) {
    $path = [IO.Path]::GetFullPath($File)
    if (-not $path.StartsWith("$root\", [StringComparison]::OrdinalIgnoreCase)) {
        throw "Path outside the specified profile: $path"
    }
    while ($path -and $path -ne $root) {
        if (Test-Path -LiteralPath $path) {
            $item = Get-Item -LiteralPath $path -Force
            if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or $item.LinkType -eq 'HardLink') {
                throw "Refusing to modify a linked file or directory: $path"
            }
        }
        $path = [IO.Path]::GetDirectoryName($path)
    }
}

function Set-ProfileFile([string]$File, [byte[]]$Content, [string]$Expected) {
    Assert-LocalPath $File
    $temp = $File + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
    [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($File)) | Out-Null
    try {
        [IO.File]::WriteAllBytes($temp, $Content)
        if ($Expected) {
            if ((Get-Digest $File) -ne $Expected) { throw "File changed concurrently: $File" }
            [IO.File]::Replace($temp, $File, [NullString]::Value)
        } else {
            [IO.File]::Move($temp, $File)
        }
    } finally {
        [IO.File]::Delete($temp)
    }
}

if ($Deploy) {
    if (-not $Apply) { throw 'Use -Deploy together with -Apply.' }
    $installedProfile = [Microsoft.Win32.Registry]::GetValue('HKEY_CURRENT_USER\Software\Rime\Weasel','RimeUserDir','')
    if (-not $installedProfile) { $installedProfile = Join-Path $env:APPDATA 'Rime' }
    if ([IO.Path]::GetFullPath($installedProfile).TrimEnd('\') -ne $root) {
        throw 'Deployment can only update the registered desktop Rime profile.'
    }
    $server = Get-Process -Name WeaselServer | Where-Object { $_.SessionId -eq (Get-Process -Id $PID).SessionId } | Select-Object -First 1
    if (-not $server) { throw 'No WeaselServer in this desktop session.' }
    $deployer = Join-Path ([IO.Path]::GetDirectoryName($server.Path)) 'WeaselDeployer.exe'
    if (-not [IO.File]::Exists($deployer)) { throw "Missing $deployer" }
    $active = @($server.Modules | Where-Object { $_.ModuleName -like 'msime_native*.dll' })
    if ($active.Count -and -not ($active | Where-Object {
        [IO.Path]::GetDirectoryName($_.FileName) -eq (Join-Path $root 'lua')
    })) { throw 'The active MSIME plugin belongs to a different profile.' }
}
Assert-LocalPath $config
$initial = Get-Digest $config
$original = [IO.File]::ReadAllBytes($config)
$files = @()
if ($RestoreFrom) {
    $restore = (Get-Item -LiteralPath $RestoreFrom).FullName
    $before = Join-Path $restore 'moran.custom.yaml'
    Assert-LocalPath $before
    Assert-LocalPath (Join-Path $restore 'switch.sha256')
    $mark = [IO.File]::ReadAllLines((Join-Path $restore 'switch.sha256'))
    if ($mark.Length -ne 2 -or $mark[1] -ne $initial -or $mark[0] -ne (Get-Digest $before)) {
        throw 'Profile or backup changed since this switch. Preserve later edits and merge manually.'
    }
    $next = [IO.File]::ReadAllBytes($before)
} else {
    $digests = @{}
    foreach ($line in [IO.File]::ReadAllLines((Join-Path $PSScriptRoot 'SHA256SUMS'))) {
        if ($line -match '^([a-fA-F0-9]{64})  (.+)$') { $digests[$Matches[2]] = $Matches[1] }
    }
    $files = @('lua/msime_filter_v3.lua','lua/msime_native_v3.dll','lua/msime_history_v3.lua',
               'dist/msime/models/rerank-6x256.safetensors','dist/msime/models/rerank-8x448.safetensors')
    foreach ($file in $files) {
        $dest = Join-Path $root $file
        Assert-LocalPath $dest
        if ((Get-Digest (Join-Path $PSScriptRoot $file)) -ne $digests[$file]) { throw "Package mismatch: $file" }
        if ([IO.File]::Exists($dest) -and (Get-Digest $dest) -ne $digests[$file]) {
            throw "Different file already present. It will not be overwritten: $dest"
        }
    }
    if (-not [IO.File]::Exists((Join-Path $root 'lua/moran_blocked_candidates.lua'))) {
        throw 'This package needs the Moran blocked-candidate module.'
    }
    $text = $utf8.GetString($original)
    $filter = [regex]'lua_filter@\*msime_filter(?:_v[23])?@msime\b'
    if ($filter.Matches($text).Count -ne 1) { throw 'Expected one existing Moran MSIME filter.' }
    $text = $filter.Replace($text, 'lua_filter@*msime_filter_v3@msime')
    $processor = [regex]'lua_processor@\*msime_history(?:_v[23])?\*processor\b'
    if ($processor.Matches($text).Count -ne 1) { throw 'Expected one existing MSIME history processor.' }
    $text = $processor.Replace($text, 'lua_processor@*msime_history_v3*processor')
    $nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
    $path = $root.Replace('\','/').Replace("'","''")
    $values = [ordered]@{
        async = 'true'
        dual = 'true'
        budget_ms = '10'
        fast_cold_context = '8'
        prefill = 'true'
        adaptive_review = 'true'
        continuous_context = 'true'
        native_module = "'$path/lua/msime_native_v3.dll'"
        model_8m = "'$path/dist/msime/models/rerank-6x256.safetensors'"
        model_25m = "'$path/dist/msime/models/rerank-8x448.safetensors'"
    }
    $anchor = [regex]'(?m)^  msime/native_module:[^\r\n]*'
    if ($anchor.Matches($text).Count -ne 1) { throw 'Expected a flat msime/native_module entry under patch.' }
    foreach ($key in $values.Keys) {
        $entry = "  msime/$key" + ': ' + $values[$key]
        $pattern = [regex]("(?m)^  msime/" + $key + ':([^\r\n]*)')
        $hits = $pattern.Matches($text)
        if ($hits.Count -gt 1) { throw "Duplicate setting: $key" }
        if ($hits.Count) {
            $entry += (Split-ProfileValue $hits[0].Groups[1].Value).Comment
            $text = $text.Remove($hits[0].Index, $hits[0].Length).Insert($hits[0].Index, $entry)
        } else {
            $text = $text.Insert($anchor.Match($text).Index, $entry + $nl)
        }
    }
    $text = $text.Replace('msime 4M integration','msime dual integration')
    $next = $utf8.GetBytes($text)
}

if (-not $Apply) {
    Write-Output "Validated profile: $root. Dry run only."
    return
}
$backup = Join-Path $root ('dist/msime/backups/rerank-v3-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
Assert-LocalPath $backup
if (Test-Path -LiteralPath $backup) { throw "Existing backup directory: $backup" }
[IO.Directory]::CreateDirectory($backup) | Out-Null
[IO.File]::WriteAllBytes((Join-Path $backup 'moran.custom.yaml'), $original)
if ((Get-Digest (Join-Path $backup 'moran.custom.yaml')) -ne $initial) { throw 'Backup mismatch.' }
$nextHash = Get-ContentDigest $next
[IO.File]::WriteAllLines((Join-Path $backup 'switch.sha256'), [string[]]@($initial, $nextHash), $utf8)
Write-Output "Backup: $backup"
foreach ($file in $files) {
    $dest = Join-Path $root $file
    if (-not [IO.File]::Exists($dest)) {
        Set-ProfileFile $dest ([IO.File]::ReadAllBytes((Join-Path $PSScriptRoot $file))) ''
    }
    if ((Get-Digest $dest) -ne $digests[$file]) { throw "Installed file mismatch: $file" }
}
Set-ProfileFile $config $next $initial
if ((Get-Digest $config) -ne $nextHash) { throw "Profile changed concurrently. Backup: $backup" }
if ($Deploy) {
    try { Invoke-ProfileDeploy $next }
    catch {
        $reason = $_
        Set-ProfileFile $config $original $nextHash
        try { Invoke-ProfileDeploy $original }
        catch { throw "Deployment failed: $reason. Recovery also failed: $_. Backup: $backup" }
        throw "Deployment failed: $reason. Restored the previous profile. Backup: $backup"
    }
}
