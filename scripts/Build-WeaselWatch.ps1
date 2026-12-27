[CmdletBinding()]
param([string]$VC="$PSScriptRoot\..\build\vc",
      [string]$SDK="C:\Program Files (x86)\Windows Kits\10",
      [string]$Version="10.0.26100.0",[switch]$Test)
$ErrorActionPreference='Stop'
$root=(Resolve-Path "$PSScriptRoot\..").Path
$out=if($Test){"$root\build\observer"}else{"$root\output"}
New-Item -ItemType Directory -Force $out,"$root\build\observer" | Out-Null
$oldPath=$env:Path
$oldInc=$env:INCLUDE
$oldLib=$env:LIB
try {
    $env:Path="$VC\bin\Hostx64\x64;$env:Path"
    $env:INCLUDE="$root\include;$VC\include;$SDK\Include\$Version\ucrt;$SDK\Include\$Version\shared;$SDK\Include\$Version\um"
    $env:LIB="$VC\lib\x64;$SDK\Lib\$Version\ucrt\x64;$SDK\Lib\$Version\um\x64"
    $flags=@('/nologo','/std:c++17','/O2','/MT','/EHsc','/Z7','/W4','/utf-8')
    if($Test){$flags+='/DWEASEL_TRACE_TEST'}
    foreach($name in 'WeaselWatch','WeaselStack'){
        cl.exe @flags "$PSScriptRoot\$name.cpp" "/Fo:$root\build\observer\$name.obj" "/Fe:$out\$name.exe" /link /DEBUG:FULL /INCREMENTAL:NO dbghelp.lib advapi32.lib
        if($LASTEXITCODE){throw "Failed to build $name"}
    }
} finally {
    $env:Path=$oldPath
    $env:INCLUDE=$oldInc
    $env:LIB=$oldLib
}
