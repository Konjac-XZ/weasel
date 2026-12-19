# Folded user dictionary regression and benchmark

Use a static librime build to exercise the same internal C++ database classes as
the DLL. From the Weasel root in PowerShell with Visual Studio CMake on PATH,
run the following commands. The test creates isolated temporary dictionaries in
its working directory.

```powershell
$arch = 'x64'   # or Win32
$dep = if ($arch -eq 'x64') { 'rime-x64' } else { 'rime-x86' }
$src = "$pwd/librime"
$core = "$pwd/build/folded-core-$arch"
$tests = "$pwd/build/folded-tests-$arch"
cmake -E env 'RIME_PLUGINS=' cmake -S $src -B $core -G 'Visual Studio 17 2022' -A $arch `
  -DBUILD_STATIC=ON -DBUILD_SHARED_LIBS=OFF -DBUILD_TEST=OFF `
  -DBoost_NO_BOOST_CMAKE=ON "-DBOOST_ROOT=$pwd/deps/boost_1_84_0" `
  "-DCMAKE_PREFIX_PATH=$pwd/deps/$dep" '-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /W3 /GR /EHsc /utf-8 /MP4'
cmake --build $core --config Release --target rime-static
cmake -S test/TestFoldedIndex -B $tests -G 'Visual Studio 17 2022' -A $arch `
  "-DRIME_SOURCE=$src" "-DRIME_BUILD=$core" "-DRIME_DEPS=$pwd/deps/$dep"
cmake --build $tests --config Release
ctest --test-dir $tests -C Release --output-on-failure
& "$tests/Release/folded_bench.exe"
```

The regression compares exact matches, predictions, ordering, original keys,
dynamic weights, and lengths against fresh full scans of LevelDB and TextDb.
It counts scans independently of the reference queries. It also exercises
shared readers, pending writes, rollback, deletion, replacement, and reopening.

To benchmark the previous implementation, point `$src` at that source revision,
use fresh output directories, and pass `-DBENCHMARK_ONLY=ON` to the test project.
Run the same benchmark binary target for each revision. Times are microseconds.
Each backend starts with 50,000 synthetic records. Each of 100 iterations reads
a one-letter prefix (1,924 matches), checks the same prefix in exact mode,
learns a word, and reads a prefix matching that word. `full_scans` counts the
initial scan and these iterations. Cold timings include the first lookup and
14 more first lookups after reopening. Opening the DB itself, the candidate
translator, Lua, and the UI are outside the timed region.
