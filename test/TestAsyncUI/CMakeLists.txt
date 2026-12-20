cmake_minimum_required(VERSION 3.20)
project(WeaselAsyncTests LANGUAGES CXX)
enable_testing()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
get_filename_component(WEASEL_ROOT "../.." ABSOLUTE)
set(BOOST_ROOT "${WEASEL_ROOT}/deps/boost_1_84_0" CACHE PATH "Boost source tree")
set(WEASEL_PLATFORM x64 CACHE STRING "Existing MSBuild output platform")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/rime/build_config.h" "#pragma once\n")
add_executable(TestAsyncUI TestAsyncUI.cpp)
target_compile_definitions(TestAsyncUI PRIVATE UNICODE _UNICODE RIME_IMPORTS)
target_compile_definitions(TestAsyncUI PRIVATE
  WEASEL_TEST_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_include_directories(TestAsyncUI PRIVATE
  "${WEASEL_ROOT}/include" "${BOOST_ROOT}" "${WEASEL_ROOT}/librime/src"
  "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_include_directories(TestAsyncUI PRIVATE "${WEASEL_ROOT}/WeaselIPCServer")
target_link_directories(TestAsyncUI PRIVATE "${BOOST_ROOT}/stage/lib")
if(WEASEL_PLATFORM STREQUAL "Win32")
  set(RIME_LIBRARY "${WEASEL_ROOT}/lib/rime.lib")
  set(RIME_DLL "${WEASEL_ROOT}/output/Win32/rime.dll")
else()
  set(RIME_LIBRARY "${WEASEL_ROOT}/lib64/rime.lib")
  set(RIME_DLL "${WEASEL_ROOT}/output/rime.dll")
endif()
foreach(component RimeWithWeasel WeaselUI WeaselIPC WeaselIPCServer)
  target_link_libraries(TestAsyncUI PRIVATE
    "${WEASEL_ROOT}/msbuild/Release/${WEASEL_PLATFORM}/${component}.lib")
endforeach()
target_link_libraries(TestAsyncUI PRIVATE "${RIME_LIBRARY}" imm32 usp10 d2d1
  dwrite d3d11 dxgi dcomp shcore version shell32 advapi32 gdi32 user32 uuid ole32)
target_compile_options(TestAsyncUI PRIVATE /utf-8 /W4 /EHsc)
add_custom_command(TARGET TestAsyncUI POST_BUILD COMMAND ${CMAKE_COMMAND} -E
  copy_if_different "${RIME_DLL}" "$<TARGET_FILE_DIR:TestAsyncUI>/rime.dll")
add_test(NAME async-ui COMMAND TestAsyncUI "${CMAKE_CURRENT_BINARY_DIR}/fixture")
set_tests_properties(async-ui PROPERTIES TIMEOUT 60)

add_executable(TestTsfEdits TestTsfEdits.cpp
  "${WEASEL_ROOT}/WeaselTSF/EditSession.cpp"
  "${WEASEL_ROOT}/WeaselTSF/ThreadMgrEventSink.cpp"
  "${WEASEL_ROOT}/WeaselTSF/TextEditSink.cpp"
  "${WEASEL_ROOT}/WeaselTSF/KeyEventSink.cpp")
target_compile_definitions(TestTsfEdits PRIVATE UNICODE _UNICODE)
target_include_directories(TestTsfEdits PRIVATE
  "${WEASEL_ROOT}/include" "${WEASEL_ROOT}/WeaselTSF" "${BOOST_ROOT}")
target_link_directories(TestTsfEdits PRIVATE "${BOOST_ROOT}/stage/lib")
target_link_libraries(TestTsfEdits PRIVATE
  "${WEASEL_ROOT}/msbuild/Release/${WEASEL_PLATFORM}/WeaselIPC.lib"
  "${WEASEL_ROOT}/msbuild/Release/${WEASEL_PLATFORM}/WeaselUI.lib"
  imm32 usp10 d2d1 dwrite d3d11 dxgi dcomp shcore version shell32 advapi32
  gdi32 user32 uuid ole32 oleaut32)
target_compile_options(TestTsfEdits PRIVATE /utf-8 /EHsc)
add_test(NAME tsf-edits COMMAND TestTsfEdits)

add_executable(TestCandidateList TestCandidateList.cpp
  "${WEASEL_ROOT}/WeaselTSF/CandidateList.cpp")
target_compile_definitions(TestCandidateList PRIVATE UNICODE _UNICODE)
target_include_directories(TestCandidateList PRIVATE
  "${WEASEL_ROOT}/include" "${WEASEL_ROOT}/WeaselTSF" "${BOOST_ROOT}")
target_link_directories(TestCandidateList PRIVATE "${BOOST_ROOT}/stage/lib")
target_link_libraries(TestCandidateList PRIVATE
  "${WEASEL_ROOT}/msbuild/Release/${WEASEL_PLATFORM}/WeaselIPC.lib"
  "${WEASEL_ROOT}/msbuild/Release/${WEASEL_PLATFORM}/WeaselUI.lib"
  imm32 usp10 d2d1 dwrite d3d11 dxgi dcomp shcore version shell32 advapi32
  gdi32 user32 uuid ole32 oleaut32)
target_compile_options(TestCandidateList PRIVATE /utf-8 /EHsc)
add_test(NAME tsf-candidate-list COMMAND TestCandidateList)
set_tests_properties(tsf-edits tsf-candidate-list PROPERTIES TIMEOUT 30)

add_executable(TestCompartment TestCompartment.cpp)
target_compile_definitions(TestCompartment PRIVATE UNICODE _UNICODE)
target_include_directories(TestCompartment PRIVATE "${WEASEL_ROOT}/WeaselTSF")
target_compile_options(TestCompartment PRIVATE /utf-8 /EHsc)
target_link_libraries(TestCompartment PRIVATE uuid ole32 oleaut32)
add_test(NAME tsf-compartment COMMAND TestCompartment)
set_tests_properties(tsf-compartment PROPERTIES TIMEOUT 30)

option(WEASEL_TEST_TSF_MODULE "Test the matching TSF DLL built by MSBuild" OFF)
if(WEASEL_TEST_TSF_MODULE)
  if(WEASEL_PLATFORM STREQUAL "Win32")
    set(TSF_MODULE "${WEASEL_ROOT}/output/weasel.dll")
  else()
    set(TSF_MODULE "${WEASEL_ROOT}/output/weasel${WEASEL_PLATFORM}.dll")
  endif()
  add_executable(TestTsfLifetime TestTsfLifetime.cpp)
  target_compile_options(TestTsfLifetime PRIVATE /utf-8 /EHsc)
  target_link_libraries(TestTsfLifetime PRIVATE ole32 uuid)
  add_test(NAME tsf-lifetime COMMAND TestTsfLifetime "${TSF_MODULE}")
  set_tests_properties(tsf-lifetime PROPERTIES TIMEOUT 30)
endif()

# Opt-in microbenchmark. The DLL and plugin workload are intentionally absent.
add_executable(AsyncQueueBenchmark EXCLUDE_FROM_ALL QueueBenchmark.cpp)
target_compile_definitions(AsyncQueueBenchmark PRIVATE UNICODE _UNICODE RIME_IMPORTS)
target_include_directories(AsyncQueueBenchmark PRIVATE "${WEASEL_ROOT}/include")
target_compile_options(AsyncQueueBenchmark PRIVATE /utf-8 /W4 /EHsc)
target_link_libraries(AsyncQueueBenchmark PRIVATE user32)
