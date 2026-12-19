cmake_minimum_required(VERSION 3.20)
project(FoldedIndexTests CXX)
enable_testing()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
get_filename_component(WEASEL_ROOT "../.." ABSOLUTE)
set(RIME_SOURCE "${WEASEL_ROOT}/librime" CACHE PATH "librime source under test")
set(RIME_BUILD "" CACHE PATH "Matching -DBUILD_SHARED_LIBS=OFF librime build")
set(RIME_DEPS "${WEASEL_ROOT}/deps/rime-x64" CACHE PATH "Static dependencies")
option(BENCHMARK_ONLY "Build only the cross-version timing probe" OFF)

# Db and UserDictionary are internal C++ classes, not exported by the DLL.
function(index_executable name source)
  add_executable(${name} ${source})
  target_compile_options(${name} PRIVATE /utf-8 /EHsc)
  target_compile_definitions(${name} PRIVATE GLOG_NO_ABBREVIATED_SEVERITIES
    GLOG_EXPORT= GLOG_NO_EXPORT= "GLOG_DEPRECATED=__declspec(deprecated)")
  target_include_directories(${name} PRIVATE "${RIME_SOURCE}/src"
    "${RIME_BUILD}/src" "${RIME_SOURCE}/include"
    "${RIME_DEPS}/include" "${WEASEL_ROOT}/deps/boost_1_84_0")
  target_link_directories(${name} PRIVATE "${RIME_DEPS}/lib"
    "${WEASEL_ROOT}/deps/boost_1_84_0/stage/lib")
  target_link_libraries(${name} PRIVATE "${RIME_BUILD}/lib/Release/librime.lib"
    glog leveldb marisa opencc yaml-cpp dbghelp)
endfunction()

index_executable(folded_bench folded_bench.cc)
if(NOT BENCHMARK_ONLY)
  index_executable(folded_test folded_test.cc)
  add_test(NAME folded-index COMMAND folded_test)
endif()
