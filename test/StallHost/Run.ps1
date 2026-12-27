#requires -Version 7.2
# For each isolated host, use the same v3 core, static schema and clean dictionaries.
param([ValidateRange(1,100000)][int]$Rounds=100,[ValidateRange(0,86400)][int]$SoakSeconds=0,[string]$ProfileDir="$env:APPDATA\Rime",
      [string]$Boost="$PSScriptRoot\..\..\..\weasel\deps\boost_1_84_0",
      [string]$Sdk="C:\Program Files (x86)\Windows Kits\10",
      [string]$SdkVersion='10.0.26100.0',[switch]$KeepFixture)
$ErrorActionPreference='Stop'
$PSNativeCommandUseErrorActionPreference=$true
$repo=(Resolve-Path "$PSScriptRoot\..\..").Path
$vc="$repo\build\vc"
$inc="$Sdk\Include\$SdkVersion"
$save=$env:Path,$env:INCLUDE,$env:LIB,$env:TEMP,$env:TMP
$parent=(Get-Item $env:TEMP).FullName
try {
  $env:Path="$vc\bin\Hostx64\x64;$env:Path"
  $env:INCLUDE="$vc\include;$vc\atlmfc\include;$inc\ucrt;$inc\shared;$inc\um;$inc\winrt"
  $env:LIB="$vc\lib\x64;$vc\atlmfc\lib\x64;$Sdk\Lib\$SdkVersion\um\x64;$Sdk\Lib\$SdkVersion\ucrt\x64"
  foreach($base in "$repo\build\baseline",$repo) {
    if ($SoakSeconds -and $base -ne $repo) { continue }
    $root=Join-Path $parent ("stall-host-"+[guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory $root | Out-Null
    Push-Location $root
    try {
      Write-Host "Host libraries: $base   Fixture: $root"
      New-Item -ItemType Directory temp,user,shared,logs,user\dist\msime | Out-Null
      New-Item -ItemType File stall-temp | Out-Null
      $env:TEMP=$env:TMP="$root\temp"
      $boostLib=Get-ChildItem "$Boost\stage\lib\libboost_*-vc143-mt-s-x64-1_84.lib" | Select-Object -ExpandProperty FullName
      cl.exe /nologo /EHsc /MT /O2 /Z7 /std:c++17 /utf-8 /DUNICODE /D_UNICODE /DRIME_IMPORTS /DBOOST_ALL_NO_LIB /I"$base\include" /I"$Boost" /I"$base\librime\src" "$PSScriptRoot\Host.cpp" /link /OPT:NOREF /OPT:NOICF /DEBUG:FULL "/LIBPATH:$base\msbuild\Release\x64" RimeWithWeasel.lib WeaselUI.lib WeaselIPC.lib WeaselIPCServer.lib "$base\lib64\rime.lib" @boostLib imm32.lib usp10.lib d2d1.lib dwrite.lib d3d11.lib dxgi.lib dcomp.lib shcore.lib version.lib shell32.lib advapi32.lib gdi32.lib user32.lib uuid.lib ole32.lib oleaut32.lib
      Copy-Item "$base\output\rime.dll" .
      foreach($sub in 'build','lua','opencc','dist\msime\models') {
        Copy-Item -LiteralPath "$ProfileDir\$sub" -Destination "user\$sub" -Recurse
      }
      Copy-Item "$ProfileDir\*.gram" user
      Copy-Item 'C:\Program Files\Rime\weasel-0.17.4\data\opencc' shared -Recurse
      $schema=Get-Content user\build\moran.schema.yaml -Raw
      $schema=$schema.Replace($ProfileDir.Replace('\','/'),"$root\user".Replace('\','/'))
      foreach($asset in 'lua/msime_native_v3.dll','dist/msime/models/rerank-6x256.safetensors','dist/msime/models/rerank-8x448.safetensors'){
        if(!$schema.Contains("$root/user/$asset".Replace('\','/')) -or !(Test-Path "user/$asset") -or $schema -match 'personal_path:'){throw 'Unexpected schema'}
      }
      Set-Content user\build\moran.schema.yaml $schema -Encoding utf8NoBOM
      # The fixture already contains deployed dictionaries, never trigger a rebuild.
      Set-Content user\user.yaml @("var:", "  last_build_time: $([DateTimeOffset]::UtcNow.ToUnixTimeSeconds()+60)") -Encoding utf8NoBOM
      & .\Host.exe $Rounds $SoakSeconds
    } finally {
      Pop-Location
      $env:TEMP,$env:TMP=$save[3],$save[4]
      if(!$KeepFixture){
        $d=Get-Item -LiteralPath $root
        if($d.Parent.FullName -ne $parent -or $d.LinkType -or $d.Name -notmatch '^stall-host-[0-9a-f]{32}$'){throw 'unexpected temporary path'}
        Remove-Item -LiteralPath $d.FullName -Recurse -Force
      }
    }
  }
} finally {
  $env:Path,$env:INCLUDE,$env:LIB,$env:TEMP,$env:TMP=$save
}
