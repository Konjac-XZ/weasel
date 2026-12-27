# Run from an x64 or x86 VS developer shell. The sampler is always x64.
param([Parameter(Mandatory)][string]$Sampler)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false  # Check negative cases via JSON.
$samplerPath = (Resolve-Path -LiteralPath $Sampler).Path
$dir = Join-Path $PSScriptRoot "../build/stack-test/$([guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $dir | Out-Null
$test = $plain = $null
Push-Location $dir
try {
    # Load only a fake marker DLL, never the installed IME or a personal app.
    @'
#include <windows.h>
extern "C" __declspec(dllexport) void SampleWait() { Sleep(15000); }
'@ | Set-Content -Encoding ascii -Path marker.cpp
    @'
#include <windows.h>
int main(int argc, char**) {
  if (argc == 1) { Sleep(15000); return 0; }
  HMODULE module = LoadLibraryW(L".\\weasel.dll");
  if (!module) return 1;
  auto wait = reinterpret_cast<void(*)()>(GetProcAddress(module, "SampleWait"));
  if (!wait) return 2;
  wait();
  return 0;
}
'@ | Set-Content -Encoding ascii -Path host.cpp
    & cl.exe /nologo /MT /Zi /LD marker.cpp /Fe:weasel.dll /link /debug /incremental:no
    if ($LASTEXITCODE) { throw 'marker build failed' }
    & cl.exe /nologo /MT /Zi host.cpp /link /debug /incremental:no
    if ($LASTEXITCODE) { throw 'host build failed' }
    $plain = Start-Process -FilePath "$PWD/host.exe" -WindowStyle Hidden -PassThru
    $test = Start-Process -FilePath "$PWD/host.exe" -ArgumentList marker -WindowStyle Hidden -PassThru
    Start-Sleep -Milliseconds 200
    $tid = $test.Threads[0].Id
    $plainTid = $plain.Threads[0].Id
    $denied = & $samplerPath $plain.Id $plainTid | ConvertFrom-Json
    if ($denied.error -ne 'no_weasel') { throw 'unrelated process not rejected' }
    $denied = & $samplerPath $test.Id $plainTid | ConvertFrom-Json
    if ($denied.error -ne 'thread_mismatch') { throw 'unrelated thread not rejected' }
    foreach ($i in 1..3) {
        $sample = & $samplerPath $test.Id $tid | ConvertFrom-Json
        if (!$sample.ok -or !($sample.frames -match '^weasel\.dll[+!]') -or
            !($sample.frames -match '^host\.exe[+!]')) {
            throw "missing test frames: $($sample | ConvertTo-Json -Compress)"
        }
        $sample | ConvertTo-Json -Compress
    }
} finally {
    foreach ($child in @($test, $plain)) {
        if ($child -and !$child.HasExited) { $child.Kill() }
    }
    Pop-Location
}
