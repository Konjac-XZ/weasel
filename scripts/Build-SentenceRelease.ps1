param([switch]$PackageOnly)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$work = Join-Path $root 'build/sentence-release'
New-Item -ItemType Directory -Force $work | Out-Null
$cmake = 'C:\Program Files\CMake\bin\cmake.exe'
$msbuild = 'C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe'
$nsis = Join-Path $root 'deps/nsis-portable/nsis-3.11/makensis.exe'
$python = 'D:\Datasets\ime-long-sentence-1000\.venv\Scripts\python.exe'
$baseVersion = '0.18.0'
$buildNumber = 1
$version = "$baseVersion.$buildNumber"
$major, $minor, $patch = $baseVersion.Split('.')
function Invoke-Checked([string]$Exe, [string[]]$Arguments, [string]$Log) {
  & $Exe @Arguments *> (Join-Path $work $Log)
  if ($LASTEXITCODE -ne 0) { throw "$Exe failed; see $work/$Log" }
}
Push-Location $root
try {
  if (!$PackageOnly) {
    # Invalidate earlier success before any output or source is rebuilt.
    foreach ($name in @('tested-payload.json','dataset-validation.json')) {
      if (Test-Path "$work/$name") { Remove-Item -LiteralPath "$work/$name" }
    }
    foreach ($arch in @('x64','Win32')) {
      $dep = if ($arch -eq 'x64') { 'rime-x64' } else { 'rime-x86' }
      $core = Join-Path $work "rime-$arch"
      Invoke-Checked $cmake @('-S',"$root/librime",'-B',$core,'-G','Visual Studio 17 2022','-A',$arch,
        '-DBUILD_STATIC=ON','-DBUILD_TEST=OFF','-DBUILD_TOOLS=OFF','-DBUILD_MERGED_PLUGINS=ON',
        '-DBoost_NO_BOOST_CMAKE=ON',"-DBOOST_ROOT=$root/deps/boost_1_84_0",
        "-DCMAKE_PREFIX_PATH=$root/deps/$dep",'-DCMAKE_POLICY_VERSION_MINIMUM=3.5',
        '-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /W3 /GR /EHsc /utf-8 /MP8',
        '-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /W3 /utf-8 /MP8') "configure-$arch.log"
      Invoke-Checked $cmake @('--build',$core,'--config','Release','--target','rime','--parallel','8') "core-$arch.log"
      $destination = if ($arch -eq 'x64') { "$root/output" } else { "$root/output/Win32" }
      $libdir = if ($arch -eq 'x64') { "$root/lib64" } else { "$root/lib" }
      Copy-Item "$core/bin/Release/rime.dll" "$destination/rime.dll" -Force
      Copy-Item "$core/src/Release/rime.lib" "$libdir/rime.lib" -Force
      Invoke-Checked $msbuild @('weasel.sln','/m:8','/t:Build','/p:Configuration=Release',"/p:Platform=$arch",
        "/p:VERSION_MAJOR=$major","/p:VERSION_MINOR=$minor","/p:VERSION_PATCH=$patch",
        "/p:PRODUCT_VERSION=$version","/p:FILE_VERSION=$version") "weasel-$arch.log"
      $tests = Join-Path $work "tests-$arch"
      Invoke-Checked $cmake @('-S',"$root/test/TestSentenceSearch",'-B',$tests,'-A',$arch,
        "-DRIME_BUILD=$core","-DRIME_DEPS=$root/deps/$dep",
        '-DTABLE_FIXTURE=D:/Datasets/ime-long-sentence-1000/results/baseline-20261023/user/build/moran.extended.table.bin') "test-configure-$arch.log"
      Invoke-Checked $cmake @('--build',$tests,'--config','Release','--parallel','8') "test-build-$arch.log"
      Invoke-Checked $cmake @('--build',$tests,'--config','Release','--target','RUN_TESTS') "test-run-$arch.log"
      $async = Join-Path $work "async-$arch"
      Invoke-Checked $cmake @('-S',"$root/test/TestAsyncUI",'-B',$async,'-A',$arch,"-DWEASEL_PLATFORM=$arch") "async-configure-$arch.log"
      Invoke-Checked $cmake @('--build',$async,'--config','Release','--parallel','8') "async-build-$arch.log"
      Invoke-Checked $cmake @('--build',$async,'--config','Release','--target','RUN_TESTS') "async-run-$arch.log"
    }
    Invoke-Checked $python @("$root/scripts/Check-SentencePackage.py",'seal') 'seal.log'
  } else {
    # Packaging is deliberately separate, after frozen-dataset validation.
    foreach ($arch in @('x64','Win32')) {
      foreach ($log in @("test-run-$arch.log","async-run-$arch.log")) {
        if (!(Test-Path "$work/$log") -or !(Select-String -Quiet -Path "$work/$log" -Pattern '100% tests passed')) {
          throw "Missing successful validation: $log"
        }
      }
    }
    Invoke-Checked $python @("$root/scripts/Check-SentencePackage.py",'check') 'package-validation.log'
    Push-Location "$root/output"
    try {
      Invoke-Checked $nsis @('/V3',"/DWEASEL_VERSION=$baseVersion","/DWEASEL_BUILD=$buildNumber",
        "/DPRODUCT_VERSION=$version-sentence-local-$(Get-Date -Format yyyyMMdd)",'install.nsi') 'installer.log'
    } finally { Pop-Location }
  }
} finally { Pop-Location }
