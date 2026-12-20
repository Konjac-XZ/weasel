#requires -Version 5.1
[CmdletBinding()]
param(
    [string]$ModelDir,
    [string]$StageDir = (Join-Path $PSScriptRoot 'target\stage-v3'),
    # Used only to render absolute paths in the example. Nothing is installed.
    [string]$DeployDir,
    [switch]$Offline
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$target = Join-Path $PSScriptRoot 'target'
$manifest = Join-Path $PSScriptRoot 'Cargo.toml'
$models = [ordered]@{
    'rerank-6x256.safetensors' = '6582643F0AA6F28D07717D752B20ADF09F92AE240C6813BC48E35C016DF64DFE'
    'rerank-8x448.safetensors' = '94F76E88F8A3FCA46C8B1E704F189CE32FEDD24D1EA281508733EE3CAB986B84'
}
$release = 'https://github.com/metasequoiaime/chinese-ime-lm/releases/download/rerank-v2-safetensors'
$utf8 = [Text.UTF8Encoding]::new($false)

function Get-PackagePath([string]$Path) {
    $absolute = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path)
    return [IO.Path]::GetFullPath($absolute).TrimEnd('\', '/')
}

function Assert-PlainPath([string]$Path, [switch]$CargoArtifact) {
    # Inspect every existing component, including the leaf and the target directory.
    $current = $Path
    while ($current -and $current -ne $PSScriptRoot) {
        if (Test-Path -LiteralPath $current) {
            $item = Get-Item -LiteralPath $current -Force
            # Cargo hardlinks its final output to its internal artifact on Windows.
            if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
                (-not $CargoArtifact -and $item.LinkType -eq 'HardLink')) {
                throw "Refusing a linked build or staging path: $current"
            }
        }
        $current = [IO.Path]::GetDirectoryName($current)
    }
}

function Assert-ModelDigest([string]$Path) {
    $expected = $models[[IO.Path]::GetFileName($Path)]
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $expected) {
        throw "Unexpected SHA256 for $Path"
    }
}

function Get-DependencyNotices {
    # Read the actual license texts from the locked Cargo sources. Limit the
    # dependency graph to the host so offline builds need no wasm-only crates.
    $hostLine = & rustc -vV | Where-Object { $_ -like 'host: *' }
    if ($LASTEXITCODE -ne 0 -or -not $hostLine) { throw 'Cannot determine Rust host.' }
    $oldEncoding = [Console]::OutputEncoding
    try {
        [Console]::OutputEncoding = $utf8
        $json = & cargo metadata --locked --offline --format-version 1 --filter-platform $hostLine.Substring(6) --manifest-path $manifest
        if ($LASTEXITCODE -ne 0) { throw 'Cannot resolve dependency licenses.' }
    } finally {
        [Console]::OutputEncoding = $oldEncoding
    }
    $graph = $json | ConvertFrom-Json
    $parts = foreach ($pkg in $graph.packages) {
        if (-not $pkg.source) { continue }
        $dir = [IO.Path]::GetDirectoryName($pkg.manifest_path)
        $found = $false
        "$($pkg.name) $($pkg.version) ($($pkg.license))"
        foreach ($file in 'LICENSE-MIT', 'LICENSE', 'LICENSE-UNICODE', 'NOTICE') {
            $path = Join-Path $dir $file
            if ([IO.File]::Exists($path)) {
                [IO.File]::ReadAllText($path)
                $found = $true
            }
        }
        if (-not $found) { throw "Missing dependency license for $($pkg.name)" }
    }
    return $parts -join [Environment]::NewLine
}

$stage = Get-PackagePath $StageDir
if (-not $stage.StartsWith("$target\", [StringComparison]::OrdinalIgnoreCase) -or
    $stage.Substring($target.Length + 1) -match '^(release|debug|build|package|doc|tmp)(\\|$)|:|[. ](\\|$)') {
    throw "StageDir must be a dedicated directory below $target"
}
$assets = @('lua/msime_filter_v3.lua', 'lua/msime_history_v3.lua', 'README.md', 'UPSTREAM.md',
            'VALIDATION.md', 'LICENSE', 'activate.ps1')
$files = $assets + @('lua/msime_native_v3.dll', 'msime.patch.example.yaml',
                     'LICENSE.Apache-2.0', 'NOTICE', 'THIRD-PARTY-NOTICES.txt')
foreach ($name in $models.Keys) { $files += "dist/msime/models/$name" }
$binary = Join-Path $target 'release\msime_native.dll'
Assert-PlainPath $binary -CargoArtifact
foreach ($file in ($files + 'SHA256SUMS')) {
    Assert-PlainPath (Join-Path $stage $file)
}
$root = if ($DeployDir) { (Get-PackagePath $DeployDir).Replace('\', '/').Replace("'", "''") }
        else { '<RIME_USER_DIR>' }
$example = @"
# In the existing filter list replace lua_filter@*msime_filter@msime
# with lua_filter@*msime_filter_v3@msime at the same position.
# Change the history processor to lua_processor@*msime_history_v3*processor.
patch:
  msime/async: true
  msime/dual: true
  msime/budget_ms: 10
  msime/fast_cold_context: 8
  msime/prefill: true
  msime/adaptive_review: true
  msime/continuous_context: true
  msime/native_module: '$root/lua/msime_native_v3.dll'
  msime/model_8m: '$root/dist/msime/models/rerank-6x256.safetensors'
  msime/model_25m: '$root/dist/msime/models/rerank-8x448.safetensors'
"@

if ($ModelDir) {
    $ModelDir = Get-PackagePath $ModelDir
    foreach ($name in $models.Keys) { Assert-ModelDigest (Join-Path $ModelDir $name) }
} elseif ($Offline) {
    throw 'Offline staging requires -ModelDir containing the released 8M and 25M weights.'
}

$arguments = @('build', '--locked', '--release', '--manifest-path', $manifest, '--target-dir', $target)
if ($Offline) { $arguments += '--offline' }
& cargo @arguments
if ($LASTEXITCODE -ne 0 -or -not [IO.File]::Exists($binary)) { throw 'Native module build failed.' }

# Prepare and verify all artifacts before publishing the manifest. Never recurse over the
# destination, overwrite a user schema or change the existing sentence-model.safetensors.
$temp = Join-Path $target ('package-' + [Guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($temp) | Out-Null
try {
    [IO.File]::Copy($binary, (Join-Path $temp 'msime_native_v3.dll'))
    foreach ($asset in $assets) {
        $source = if ($asset -eq 'lua/msime_filter_v3.lua') { 'lua/msime_filter.lua' } else { $asset }
        [IO.File]::Copy((Join-Path $PSScriptRoot $source), (Join-Path $temp ([IO.Path]::GetFileName($asset))))
    }
    [IO.File]::WriteAllText((Join-Path $temp 'THIRD-PARTY-NOTICES.txt'), (Get-DependencyNotices), $utf8)
    [IO.File]::Copy((Join-Path $PSScriptRoot 'vendor\chinese-ime-lm\LICENSE'), (Join-Path $temp 'LICENSE.Apache-2.0'))
    [IO.File]::WriteAllText((Join-Path $temp 'msime.patch.example.yaml'), $example, $utf8)

    # Preserve the original notice and each model's embedded training attribution.
    $notice = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'NOTICE'))
    $notice += [Environment]::NewLine + 'MSIME Rime adapter with a locally modified chinese-ime-lm inference backend'
    foreach ($name in $models.Keys) {
        $weight = Join-Path $temp $name
        $url = "$release/$name"
        if ($ModelDir) {
            [IO.File]::Copy((Join-Path $ModelDir $name), $weight)
        } else {
            & curl.exe -q --fail --location --proto '=https' --retry 2 --output $weight $url
            if ($LASTEXITCODE -ne 0) { throw "Model download failed: $name" }
        }
        Assert-ModelDigest $weight
        $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($weight))
        try {
            $header = [Text.Encoding]::UTF8.GetString($reader.ReadBytes([int]$reader.ReadUInt64()))
            $metadata = ($header | ConvertFrom-Json).__metadata__
        } finally { $reader.Dispose() }
        $notice += @"


Weights ($($metadata.license)) from $url
$($metadata.attribution)
"@
    }
    [IO.File]::WriteAllText((Join-Path $temp 'NOTICE'), $notice, $utf8)

    $lines = foreach ($file in $files) {
        $source = Join-Path $temp ([IO.Path]::GetFileName($file))
        (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash.ToLowerInvariant() + '  ' + $file
    }
    [IO.File]::WriteAllLines((Join-Path $temp 'SHA256SUMS'), [string[]]$lines, $utf8)
    foreach ($file in ($files + 'SHA256SUMS')) {
        $dest = Join-Path $stage $file
        Assert-PlainPath $dest
        [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest)) | Out-Null
        $source = Join-Path $temp ([IO.Path]::GetFileName($file))
        if ([IO.File]::Exists($dest)) {
            [IO.File]::Replace($source, $dest, [NullString]::Value)
        } else {
            [IO.File]::Move($source, $dest)
        }
    }
    Write-Output "Staged package: $stage"
} finally {
    # Only remove files in the scratch directory created by this invocation.
    foreach ($file in ($files + 'SHA256SUMS')) {
        [IO.File]::Delete((Join-Path $temp ([IO.Path]::GetFileName($file))))
    }
    [IO.Directory]::Delete($temp)
}
