[CmdletBinding()]
param(
  [string]$Vc = "$PSScriptRoot\..\..\build\vc",
  [string]$Sdk = "${env:ProgramFiles(x86)}\Windows Kits\10",
  [string]$Version = "10.0.26100.0"
)
$ErrorActionPreference = 'Stop'
foreach ($arch in 'x64','x86') {
  $out = Join-Path $PSScriptRoot "build\$arch"
  New-Item -ItemType Directory -Force -Path $out | Out-Null
  Push-Location -LiteralPath $out
  try {
    $flags = @(
      '/nologo', '/std:c++17', '/O2', '/MT', '/EHsc', '/W4', '/Zi', '/utf-8', '/X',
      "/I$PSScriptRoot\..\..\include", "/I$Vc\include",
      "/I$Sdk\Include\$Version\ucrt", "/I$Sdk\Include\$Version\shared", "/I$Sdk\Include\$Version\um",
      "$PSScriptRoot\TraceTest.cpp", '/FeWeaselServer.exe', '/link', '/DEBUG:FULL', '/INCREMENTAL:NO',
      "/LIBPATH:$Vc\lib\$arch", "/LIBPATH:$Sdk\Lib\$Version\ucrt\$arch", "/LIBPATH:$Sdk\Lib\$Version\um\$arch"
    )
    & "$Vc\bin\Hostx64\$arch\cl.exe" @flags
    if ($LASTEXITCODE) { throw "TraceTest build failed ($arch)" }
  } finally {
    Pop-Location
  }
}
