#Requires -Version 7.2
# A = original, B = original with trace producer, C = candidate, C_Off = candidate without observer.
param(
  [string]$VC = "$PSScriptRoot\..\..\build\vc",
  [string]$Boost = "$PSScriptRoot\..\..\..\weasel\deps\boost_1_84_0",
  [string]$Sdk = "${env:ProgramFiles(x86)}\Windows Kits\10",
  [string]$SdkVersion = '10.0.26100.0',
  [ValidateSet('x64','x86')][string]$Arch = 'x64'
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$repo = (Resolve-Path "$PSScriptRoot\..\..").Path
$stage = Join-Path "$PSScriptRoot\build" ([guid]::NewGuid().ToString('N'))
$original = '5ab1567ec090cb4e740d66a6b4ff7f2f47413cfb'
$vc = (Resolve-Path $VC).Path
$boost = (Resolve-Path $Boost).Path
$bits = if ($Arch -eq 'x64') { 64 } else { 32 }
$flags = @('/nologo','/O2','/MT','/EHsc','/std:c++17','/utf-8','/DUNICODE',
           '/D_UNICODE','/DBOOST_ALL_NO_LIB','/I.')
$libs = 'thread','serialization','wserialization' | ForEach-Object {
  "libboost_$_-vc143-mt-s-x$bits-1_84.lib"
}
function Invoke-Probe([string]$Name, [string]$Mode) {
  $out = "$PWD\$Name.log"
  $err = "$PWD\$Name.err"
  $p = Start-Process -FilePath "$PWD\probe.exe" -WindowStyle Hidden -PassThru -ArgumentList $Mode -RedirectStandardOutput $out -RedirectStandardError $err
  if (!$p.WaitForExit(60000)) {
    $p.Kill()
    throw "$Name timed out"
  }
  Write-Output "$Name ($Arch)"
  Get-Content $out, $err
  if ($p.ExitCode) { throw "$Name failed ($($p.ExitCode))" }
}
$save = $env:Path, $env:INCLUDE, $env:LIB
New-Item -ItemType Directory -Path $stage | Out-Null
Push-Location $stage
try {
  $env:Path = "$vc\bin\Hostx64\$Arch;$env:Path"
  $inc = "$sdk\Include\$SdkVersion"
  $env:INCLUDE = "$vc\include;$inc\ucrt;$inc\shared;$inc\um;$boost"
  $env:LIB = "$vc\lib\$Arch;$sdk\Lib\$SdkVersion\ucrt\$Arch;$sdk\Lib\$SdkVersion\um\$Arch;$boost\stage\lib"
  $files = 'include/PipeChannel.h','WeaselIPC/PipeChannel.cpp','WeaselIPC/stdafx.h','WeaselIPC/targetver.h'
  foreach ($file in $files) {
    git -C $repo show "${original}:$file" | Set-Content (Split-Path $file -Leaf)
  }
  & cl.exe @flags "$PSScriptRoot\StallPipe.cpp" PipeChannel.cpp @libs /Fe:probe.exe
  Invoke-Probe A --baseline
  Copy-Item probe.exe original.exe
  # Give the benchmark a private test mapping, distinct from the real observer.
  $trace = Get-Content "$repo\include\WeaselTrace.h" -Raw
  if (!$trace.Contains('WeaselTiming.Test.v1')) { throw 'unexpected trace mapping' }
  $trace.Replace('WeaselTiming.Test.v1',"WeaselTiming.Test.$([guid]::NewGuid())") |
      Set-Content WeaselTrace.h
  $flags += '/DWEASEL_TRACE_TEST'
  # B is A plus the producer spans, retaining both old peer-read barriers.
  $header = Get-Content PipeChannel.h -Raw
  $header = $header.Replace('#include <windows.h>','#include <windows.h>' + [Environment]::NewLine + '#include <WeaselTrace.h>')
  $header = $header.Replace('return _ReceiveResponse();','trace::Mark("rpc.written"); return _ReceiveResponse();')
  $header = $header.Replace('_TyRes result;', 'trace::Span read("pipe.read"); _TyRes result;')
  $header | Set-Content PipeChannel.h
  $impl = Get-Content PipeChannel.cpp -Raw
  $impl = $impl.Replace('DWORD lwritten;', 'DWORD lwritten; { trace::Span write("pipe.write");')
  $impl = $impl.Replace('::FlushFileBuffers(pipe);','} trace::Span flush("pipe.flush"); ::FlushFileBuffers(pipe);')
  $impl | Set-Content PipeChannel.cpp
  & cl.exe @flags /DSTALL_DIAGNOSTIC_ONLY "$PSScriptRoot\StallPipe.cpp" PipeChannel.cpp @libs /Fe:probe.exe
  Invoke-Probe B --traced
  foreach ($file in $files) { Copy-Item "$repo\$file" . -Force }
  & cl.exe @flags "$PSScriptRoot\StallPipe.cpp" PipeChannel.cpp @libs /Fe:probe.exe
  Invoke-Probe C --traced
  Invoke-Probe C_Off --repeat
  foreach ($sender in 'probe','original') {
    $receiver=if($sender -eq 'probe'){'original'}else{'probe'}
    $token=[guid]::NewGuid().ToString('N')
    $server=Start-Process -FilePath "$PWD\$receiver.exe" -ArgumentList "--listen $token" -WindowStyle Hidden -PassThru
    $client=Start-Process -FilePath "$PWD\$sender.exe" -ArgumentList "--client $token" -WindowStyle Hidden -PassThru
    try {
      if(!$client.WaitForExit(15000) -or !$server.WaitForExit(15000) -or $client.ExitCode -or $server.ExitCode){throw 'Mixed IPC failed'}
      Write-Output "$sender -> $receiver 1000 mixed replies passed"
    } finally {
      foreach($proc in $client,$server){if(!$proc.HasExited){$proc.Kill()}}
    }
  }
} finally {
  Pop-Location
  $env:Path, $env:INCLUDE, $env:LIB = $save
  Write-Output "Results: $stage"
}
