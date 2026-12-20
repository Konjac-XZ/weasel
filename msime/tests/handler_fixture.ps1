#requires -Version 5.1
# Build from the exact production host libraries, run against disposable data.
[CmdletBinding()]
param(
  [Parameter(Mandatory)][string]$TestRoot,
  [Parameter(Mandatory)][string]$HostBuild,
  [Parameter(Mandatory)][string]$Pool,
  [Parameter(Mandatory)][string]$Core,
  [Parameter(Mandatory)][string]$Stage,
  [string]$BoostRoot = (Join-Path $PSScriptRoot '..\..\deps\boost_1_84_0'),
  [string]$CMake = 'C:\Program Files\CMake\bin\cmake.exe',
  [ValidateRange(1,20)][int]$Runs = 1
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$encoding = [Text.UTF8Encoding]::new($false)
$HostBuild = (Resolve-Path -LiteralPath $HostBuild).Path
$Pool = (Resolve-Path -LiteralPath $Pool).Path
$Core = (Resolve-Path -LiteralPath $Core).Path
$Stage = (Resolve-Path -LiteralPath $Stage).Path
$BoostRoot = (Resolve-Path -LiteralPath $BoostRoot).Path
$area = Join-Path ([IO.Path]::GetFullPath($TestRoot)) ([guid]::NewGuid().ToString('N'))
$user = Join-Path $area 'user'
$shared = Join-Path $area 'shared'
$lib = Join-Path $area 'lib'
Write-Output "Isolated run: $area"
foreach ($dir in @($user,$shared,$lib,"$area\logs","$area\temp","$area\local","$area\profile","$area\roaming")) {
  [IO.Directory]::CreateDirectory($dir) | Out-Null
}
foreach ($name in 'RimeWithWeasel','WeaselUI','WeaselIPC','WeaselIPCServer') {
  [IO.File]::Copy("$HostBuild\msbuild\Release\x64\$name.lib","$lib\$name.lib")
}
[IO.File]::Copy("$HostBuild\lib64\rime.lib", "$lib\rime.lib")
[IO.File]::Copy("$PSScriptRoot\handler_fixture.cpp", "$area\handler_fixture.cpp")
$cmakeInput = @'
cmake_minimum_required(VERSION 3.20)
project(HandlerFixture LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/rime/build_config.h" "#pragma once\n")
add_executable(handler_fixture handler_fixture.cpp)
target_include_directories(handler_fixture PRIVATE "${HOST_BUILD}/include" "${BOOST_ROOT}" "${HOST_BUILD}/librime/src" "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_definitions(handler_fixture PRIVATE UNICODE _UNICODE RIME_IMPORTS)
target_compile_options(handler_fixture PRIVATE /utf-8 /W4 /EHsc)
target_link_directories(handler_fixture PRIVATE "${BOOST_ROOT}/stage/lib" "${CMAKE_CURRENT_SOURCE_DIR}/lib")
target_link_libraries(handler_fixture PRIVATE RimeWithWeasel WeaselUI WeaselIPC WeaselIPCServer rime imm32 usp10 d2d1 dwrite d3d11 dxgi dcomp shcore version shell32 advapi32 gdi32 user32 uuid ole32)
'@
[IO.File]::WriteAllText("$area\CMakeLists.txt",$cmakeInput,$encoding)
& $CMake -S $area -B "$area\cmake" -G 'Visual Studio 17 2022' -A x64 "-DBOOST_ROOT:PATH=$BoostRoot" "-DHOST_BUILD:PATH=$HostBuild" *> "$area\cmake.log"
if ($LASTEXITCODE) { Get-Content "$area\cmake.log" -Tail 18; throw 'CMake failed' }
& $CMake --build "$area\cmake" --config Release --parallel 1 *> "$area\compile.log"
if ($LASTEXITCODE) { Get-Content "$area\compile.log" -Tail 18; throw 'Build failed' }
$exeDir = Join-Path $area 'cmake\Release'
[IO.File]::Copy($Core,"$exeDir\rime.dll")
Write-Output ("Rime " + (Get-FileHash "$exeDir\rime.dll").Hash)
Write-Output ("Host " + (Get-FileHash "$lib\RimeWithWeasel.lib").Hash)

# The pool is read-only. Exclude databases and mutable application files.
foreach ($sub in 'build','lua','opencc') {
  Copy-Item -LiteralPath "$Pool\u\$sub" -Destination "$user\$sub" -Recurse
}
foreach ($file in (Get-ChildItem -LiteralPath "$Pool\u" -Filter '*.gram' -File)) {
  [IO.File]::Copy($file.FullName,(Join-Path $user $file.Name))
}
Copy-Item -LiteralPath "$Pool\s\opencc" -Destination "$shared\opencc" -Recurse
$assets = 0
foreach ($line in [IO.File]::ReadAllLines("$Stage\SHA256SUMS")) {
  if ($line -notmatch '^([a-f0-9]{64})  (lua/msime_(?:history_v3\.lua|filter_v3\.lua|native_v3\.dll)|dist/msime/models/rerank-(?:6x256|8x448)\.safetensors)$') { continue }
  $digest = $Matches[1]
  $relative = $Matches[2]
  $dest = Join-Path $user $relative
  [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest)) | Out-Null
  [IO.File]::Copy((Join-Path $Stage $relative),$dest)
  if ((Get-FileHash -LiteralPath $dest).Hash -ne $digest) { throw "Mismatch $relative" }
  $assets++
}
if ($assets -ne 5) { throw 'Incomplete staged plugin' }
Write-Output ("Plugin " + (Get-FileHash "$user\lua\msime_native_v3.dll").Hash)
$schemaPath = Join-Path $user 'build\moran.schema.yaml'
$text = [IO.File]::ReadAllText($schemaPath)
$text = $text.Replace('lua_filter@*msime_filter@msime','lua_filter@*handler_probe@msime')
$text = [regex]::Replace($text, '(?m)^    - "?lua_processor@\*msime_history(?:_v\d+)?\*processor"?\r?\n','')
$text = [regex]::Replace($text, '(?m)^    - "?ascii_composer"?\r?$', @'
    - observe_host
    - ascii_composer
    - "lua_processor@*msime_history_v3*processor"
'@)
$module = "$user\lua\msime_native_v3.dll".Replace('\','/').Replace("'","''")
$settings = @"
msime:
  async: true
  dual: true
  budget_ms: 10
  fast_cold_context: 8
  prefill: true
  adaptive_review: true
  continuous_context: true
  contextual_words: true
  debug: true
  scan_limit: 32
  native_module: '$module'

"@
$text = [regex]::Replace($text, '(?m)^msime:\r?\n(?:  [^\r\n]*\r?\n)+', [Text.RegularExpressions.MatchEvaluator]{param($m) $settings})
foreach ($field in @('observe_host','handler_probe@msime','msime_history_v3*processor',$module)) {
  if (-not $text.Contains($field)) { throw "Missing $field" }
}
[IO.File]::WriteAllText($schemaPath,$text,$encoding)
[IO.File]::WriteAllText("$user\build\weasel.yaml",'show_notifications: false',$encoding)
[IO.File]::WriteAllText("$area\isolated-msime-fixture",'test only',$encoding)
$probe = @'
local M = require("msime_filter_v3")
local init = M.init
function M.init(env)
  init(env)
  local ctx = env.engine.context
  local function sample(current, key)
    if key ~= "test_sample" then return end
    local n = env.msime_native
    local large = n.async_stats(env.msime_async)
    local small = n.fast_stats(env.msime_handles[1])
    current:set_property("test_small_prefill", tostring(small.prefill_completed))
    current:set_property("test_large_prefill", tostring(large.prefill_completed))
    current:set_property("test_context", (env.msime_dependency or {}).context or "<none>")
    current:set_property("test_limit", tostring(env.msime_context_limit))
    current:set_property("test_completed", tostring(large.completed))
    current:set_property("test_cancelled", tostring(large.cancelled))
  end
  table.insert(env.msime_connections, ctx.property_update_notifier:connect(sample))
end
return M
'@
[IO.File]::WriteAllText("$user\lua\handler_probe.lua",$probe,$encoding)

for ($i = 0; $i -lt $Runs; $i++) {
  # Keep learned data as evidence and start with an empty dictionary each time.
  if ($i -gt 0) {
    foreach ($db in (Get-ChildItem -LiteralPath $user -Directory)) {
      if ($db.Name -notlike '*.userdb' -and $db.Name -ne 'msime-data') { continue }
      if ($db.Parent.FullName -ne $user -or ($db.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Unexpected data path in scratch directory'
      }
      Rename-Item -LiteralPath $db.FullName -NewName "$($db.Name).run-$i"
    }
  }
  [IO.File]::WriteAllText("$user\user.yaml","var: { last_build_time: 2147483647 }",$encoding)
  $start = [Diagnostics.ProcessStartInfo]::new("$exeDir\handler_fixture.exe")
  $start.Arguments = '"' + $area + '"'
  $start.UseShellExecute = $false
  $start.CreateNoWindow = $true
  $start.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
  $start.WorkingDirectory = $area
  $start.EnvironmentVariables['APPDATA'] = "$area\roaming"
  $start.EnvironmentVariables['LOCALAPPDATA'] = "$area\local"
  $start.EnvironmentVariables['USERPROFILE'] = "$area\profile"
  $start.EnvironmentVariables['TEMP'] = "$area\temp"
  $start.EnvironmentVariables['TMP'] = "$area\temp"
  $start.RedirectStandardOutput = $true
  $start.RedirectStandardError = $true
  $process = [Diagnostics.Process]::Start($start)
  $output = $process.StandardOutput.ReadToEndAsync()
  $errors = $process.StandardError.ReadToEndAsync()
  if (-not $process.WaitForExit(60000)) { $process.Kill(); throw 'Isolated fixture stalled' }
  $log = $output.Result + $errors.Result
  [IO.File]::WriteAllText("$area\fixture-$i.log",$log,$encoding)
  Write-Output $log
  if ($process.ExitCode -ne 0) { throw "Test process exited $($process.ExitCode)" }
}
