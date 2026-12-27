#requires -Version 7.0
<#
.SYNOPSIS
Time synthetic key-down/up pairs on the installed x64 core in a temporary profile.
.DESCRIPTION
No TSF, UI, IPC or live learning databases are used. Default mixed workload
includes Shift, editing, space selections and English input. Use -Long 300
-Keys 600 -Rounds 1 for one long composition and complete backspacing.
-SeedLength primes a prefix before the clock starts. -DisableMSIME is a
control for reranking and personal scoring. -TraceLua loads the development
Lua scripts and trace DLL with a private ring. Requires MinGW-w64 g++ on PATH.
#>
param(
  [string]$ProfileDir = "$env:APPDATA\Rime",
  [string]$InstallDir = 'C:\Program Files\Rime\weasel-0.17.4',
  [string]$RimeHeaders = "$ProfileDir\dist\msime\runtime-1.17.0\dist\include",
  [int]$Rounds = 5,
  [int]$Keys = 10000,
  [int]$Long = 0,
  [int]$SeedLength = 0,
  [switch]$DisableMSIME,
  [switch]$TraceLua,
  [switch]$KeepFixture
)
$ErrorActionPreference='Stop'
$temporary = (Get-Item -LiteralPath $env:TEMP).FullName
$root = Join-Path $temporary ("weasel-stall-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $root | Out-Null
Write-Host "Isolated replay $root"
Push-Location $root
try {
  $repo = (Resolve-Path "$PSScriptRoot\..\..").Path
  $flags = @('-std=c++17','-O2','-static',"-I$root","-I$repo\include","-I$RimeHeaders")
  if ($TraceLua) {
    $flags += '-DWEASEL_TRACE_TEST'
    $ring = 'WeaselTiming.Replay.' + [guid]::NewGuid().ToString('N')
    $header = Get-Content "$repo\include\WeaselTrace.h" -Raw
    if (!$header.Contains('WeaselTiming.Test.v1')) {throw 'Unknown test ring'}
    Set-Content WeaselTrace.h $header.Replace('WeaselTiming.Test.v1',$ring)
  }
  & g++.exe @flags "$PSScriptRoot\Replay.cpp" -o Replay.exe
  if ($LASTEXITCODE) {throw 'Build failed'}
  New-Item -ItemType Directory -Path u,s,logs | Out-Null
  # Copy only static assets. Both LevelDB and SQLite are born empty in this run.
  New-Item -ItemType Directory -Path u\dist\msime | Out-Null
  foreach ($sub in 'build','lua','opencc','dist\msime\models') {
    Copy-Item -LiteralPath "$ProfileDir\$sub" -Destination "u\$sub" -Recurse
  }
  Copy-Item "$ProfileDir\*.gram" u
  Copy-Item "$InstallDir\rime.dll" .
  Copy-Item "$InstallDir\data\opencc" s -Recurse
  if ($TraceLua) {
    Copy-Item "$repo\msime\lua\msime_filter.lua" u\lua\msime_filter_v3.lua -Force
    Copy-Item "$repo\msime\lua\msime_history_v3.lua" u\lua\msime_history_v3.lua -Force
    & g++.exe @flags -shared "$repo\msime\trace\WeaselLuaTrace.cpp" -o u\lua\msime_trace_v1.dll
    if ($LASTEXITCODE) {throw 'Trace DLL build failed'}
  }
  $schema = Get-Content u\build\moran.schema.yaml -Raw -Encoding utf8
  $schema = $schema.Replace($ProfileDir.Replace('\','/'), "$root\u".Replace('\','/'))
  $staticPaths = @('lua/msime_native_v3.dll','dist/msime/models/rerank-6x256.safetensors',
    'dist/msime/models/rerank-8x448.safetensors')
  if ($schema -match 'personal_path:') { throw 'Explicit personal database path' }
  foreach ($file in $staticPaths) {
    $copy = "$root/u/$file".Replace('\','/')
    if (!$schema.Contains($copy) -or !(Test-Path -LiteralPath $copy -PathType Leaf)) {
      throw "Expected isolated v3 asset $file"
    }
    Get-FileHash -LiteralPath $copy | Select-Object Hash, Path
  }
  Get-FileHash -LiteralPath .\rime.dll | Select-Object Hash, Path
  Set-Content u\build\moran.schema.yaml $schema -Encoding utf8NoBOM
  & .\Replay.exe $Rounds $Keys $Long $SeedLength ([int]$DisableMSIME.IsPresent)
  if ($LASTEXITCODE) {throw 'Replay failed'}
} finally {
  Pop-Location
  if (!$KeepFixture) {
    $fixture = Get-Item -LiteralPath $root
    if ($fixture.Parent.FullName -ne $temporary -or $fixture.LinkType -or
        $fixture.Name -notmatch '^weasel-stall-[a-f0-9]{32}$') {
      throw "Unexpected fixture directory $root"
    }
    Remove-Item -LiteralPath $fixture.FullName -Recurse -Force
  }
}
