#Requires -Version 7.2
# Build native Release targets without installing or registering any components.
[CmdletBinding()]
param(
  [switch]$Baseline,
  [ValidateSet('x64','x86')][string[]]$Arch = @('x64','x86'),
  [string]$VC = "$PSScriptRoot\..\build\vc",
  [string]$Sdk = "${env:ProgramFiles(x86)}\Windows Kits\10",
  [string]$SdkVersion = '10.0.26100.0',
  [string]$Dependencies = "$PSScriptRoot\..\..\weasel",
  [string]$HostDir = 'D:\Experiments\IMEBench\moran-v3\package\host',
  [int]$Jobs = 6
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$vc = (Resolve-Path $VC).Path
$deps = (Resolve-Path $Dependencies).Path
$boost = (Resolve-Path "$deps\deps\boost_1_84_0").Path
$root = $repo
if ($Baseline) {
  $root = "$repo\build\baseline"
  New-Item -ItemType Directory -Force $root | Out-Null
  git -C $repo archive 5ab1567ec090cb4e740d66a6b4ff7f2f47413cfb -o "$root\baseline.tar" include lib lib64 output/Win32 librime WeaselIPC WeaselIPCServer WeaselServer WeaselTSF WeaselUI RimeWithWeasel test/TestAsyncUI resource
  tar -xf "$root\baseline.tar" -C $root
  git -C "$repo\librime" archive dc156d0c3e714e3e91a8ed8935f1b09a7478372e -o "$root\core.tar" src include
  tar -xf "$root\core.tar" -C "$root\librime"
}
$gen = "$root\build\host"
New-Item -ItemType Directory -Force $gen | Out-Null
@'
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings><dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">True/PM</dpiAware></windowsSettings>
  </application>
</assembly>
'@ | Set-Content "$gen\dpi.manifest"
@'
cmake_minimum_required(VERSION 3.20)
project(StallBuild LANGUAGES CXX RC)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${ROOT}/output")
add_compile_definitions(UNICODE _UNICODE WIN32 BOOST_ALL_NO_LIB)
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/Gy;/Z7>")
# MSVC 14.51 /OPT:REF discards the ATL _AtlWinModule initializer in the isolated server test.
add_link_options(/DEBUG:FULL /OPT:NOREF /OPT:NOICF /INCREMENTAL:NO)
include_directories("${ROOT}/include" "${BOOST_ROOT}" "${ROOT}/librime/src" "${ROOT}/librime/include")
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(bits 64)
  set(WEASEL_PLATFORM x64 CACHE STRING "" FORCE)
  set(sfx x64)
  set(libpath lib64)
else()
  set(bits 32)
  set(WEASEL_PLATFORM Win32 CACHE STRING "" FORCE)
  set(libpath lib)
endif()
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${ROOT}/msbuild/Release/${WEASEL_PLATFORM}")
set(version VERSION_MAJOR=0 VERSION_MINOR=18 VERSION_PATCH=0 PRODUCT_VERSION=0.18.0.1 FILE_VERSION=0.18.0.1)
file(GLOB libs "${BOOST_ROOT}/stage/lib/libboost_*-vc143-mt-s-x${bits}-1_84.lib")
link_libraries(${libs})
foreach(component WeaselIPC WeaselIPCServer WeaselUI RimeWithWeasel WeaselTSF WeaselServer)
  file(GLOB code "${ROOT}/${component}/*.cpp")
  if(component STREQUAL "WeaselTSF")
    add_library(WeaselTSF SHARED ${code} dpi.manifest "${ROOT}/WeaselTSF/WeaselTSF.rc" "${ROOT}/WeaselTSF/WeaselTSF.def")
    set_target_properties(WeaselTSF PROPERTIES OUTPUT_NAME "weasel${sfx}")
    target_compile_definitions(WeaselTSF PRIVATE _WINDOWS _USRDLL WEASELTSF_EXPORTS)
    if(bits EQUAL 64)
      target_compile_definitions(WeaselTSF PRIVATE "$<$<COMPILE_LANGUAGE:RC>:WIN64>")
    endif()
    target_link_libraries(WeaselTSF PRIVATE WeaselIPC WeaselUI imm32 usp10 d2d1 dwrite d3d11 dxgi dcomp shcore version)
  elseif(component STREQUAL "WeaselServer")
    if(bits EQUAL 32)
      continue()
    endif()
    add_executable(WeaselServer WIN32 ${code} dpi.manifest "${ROOT}/WeaselServer/WeaselServer.rc")
    target_compile_definitions(WeaselServer PRIVATE _WINDOWS STRICT)
    target_link_libraries(WeaselServer PRIVATE RimeWithWeasel WeaselIPCServer WeaselIPC WeaselUI "${ROOT}/lib64/rime.lib" "${ROOT}/lib64/WinSparkle.lib" imm32 usp10 d2d1 dwrite d3d11 dxgi dcomp shcore version)
  else()
    add_library(${component} STATIC ${code})
    target_compile_definitions(${component} PRIVATE _LIB)
  endif()
  target_compile_definitions(${component} PRIVATE ${version})
  target_include_directories(${component} PRIVATE "$<$<COMPILE_LANGUAGE:RC>:${ROOT}/${component}>")
  if(EXISTS "${ROOT}/${component}/stdafx.h" AND NOT component STREQUAL "WeaselUI")
    target_precompile_headers(${component} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${ROOT}/${component}/stdafx.h>")
  endif()
endforeach()
enable_testing()
set(WEASEL_TEST_TSF_MODULE ON CACHE BOOL "")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test")
add_subdirectory("${ROOT}/test/TestAsyncUI" suite)
'@ | Set-Content "$gen\CMakeLists.txt"
$save = $env:Path,$env:INCLUDE,$env:LIB
try {
  foreach ($target in $Arch) {
    $env:Path = "$vc\bin\Hostx64\$target;$sdk\bin\$SdkVersion\x64;$($save[0])"
    $kit = "$sdk\Include\$SdkVersion"
    $env:INCLUDE = "$vc\include;$vc\atlmfc\include;$kit\ucrt;$kit\shared;$kit\um;$kit\winrt"
    $env:LIB = "$vc\lib\$target;$vc\atlmfc\lib\$target;$sdk\Lib\$SdkVersion\um\$target;$sdk\Lib\$SdkVersion\ucrt\$target"
    if($target -eq 'x64') {
      Copy-Item "$HostDir\rime.dll" "$root\output\rime.dll"
      $exports = dumpbin.exe /nologo /exports "$root\output\rime.dll" | ForEach-Object {
        if ($_ -match '^\s*\d+\s+\w+\s+[0-9a-f]{8}\s+(\S+)') { $Matches[1] }
      }
      if ($exports.Count -lt 700) {throw 'Incomplete v3 rime exports'}
      @('LIBRARY rime.dll','EXPORTS') + $exports | Set-Content "$gen\rime.def" -Encoding ascii
      lib.exe /nologo /machine:x64 "/def:$gen\rime.def" "/out:$gen\rime.lib"
      Copy-Item "$gen\rime.lib" "$root\lib64\rime.lib"
    } else {
      Copy-Item "$deps\output\Win32\rime.dll" "$root\output\Win32\rime.dll"
      Copy-Item "$deps\lib\rime.lib" "$root\lib\rime.lib"
    }
    $build = "$gen\$target"
    cmake -S $gen -B $build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DROOT:PATH=$root" "-DBOOST_ROOT:PATH=$boost" "-DCMAKE_CXX_COMPILER=cl.exe"
    cmake --build $build --parallel $Jobs
    ctest --test-dir $build --output-on-failure
    if (!$Baseline -and $target -eq 'x64') {
      & "$PSScriptRoot\Build-WeaselWatch.ps1" -VC $vc -SDK $sdk -Version $SdkVersion
    }
  }
} finally {
  $env:Path,$env:INCLUDE,$env:LIB = $save
}
