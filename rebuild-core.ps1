param([Parameter(Mandatory)][string]$RimeDeps,[Parameter(Mandatory)][string]$BoostRoot,[ValidateSet('x64','Win32')][string]$Arch='x64')
$ErrorActionPreference='Stop'
$out=Join-Path $PSScriptRoot "build-$Arch"
$env:RIME_PLUGINS='lua octagram'
& cmake -S "$PSScriptRoot/librime" -B $out -G 'Visual Studio 17 2022' -A $Arch '-DBUILD_STATIC=ON' '-DBUILD_TEST=ON' '-DBUILD_TOOLS=OFF' '-DBUILD_MERGED_PLUGINS=ON' '-DBoost_NO_BOOST_CMAKE=ON' "-DBOOST_ROOT=$BoostRoot" "-DCMAKE_PREFIX_PATH=$RimeDeps" '-DCMAKE_POLICY_VERSION_MINIMUM=3.5' '-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /W3 /GR /EHsc /utf-8 /MP6' '-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /W3 /utf-8 /MP6'
if($LASTEXITCODE){throw 'Configure failed'}
& cmake --build $out --config Release --target rime_test --parallel 3
if($LASTEXITCODE){throw 'Build failed'}
Copy-Item "$out/bin/Release/rime.dll" "$out/test/Release/rime.dll" -Force
& ctest --test-dir $out -C Release --output-on-failure
if($LASTEXITCODE){throw 'Test failure'}
Get-FileHash "$out/bin/Release/rime.dll"
