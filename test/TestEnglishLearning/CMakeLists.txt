cmake_minimum_required(VERSION 3.20)
project(EnglishLearningTests CXX)
set(CMAKE_CXX_STANDARD 17)
get_filename_component(WEASEL_ROOT "../.." ABSOLUTE)
set(RIME_BUILD "${WEASEL_ROOT}/build/sentence-release/rime-x64" CACHE PATH "Core build")
foreach(target english_api_smoke candidate_replay)
  add_executable(${target} ${target}.cc)
  target_compile_definitions(${target} PRIVATE RIME_IMPORTS)
  target_compile_options(${target} PRIVATE /utf-8 /EHsc)
  target_include_directories(${target} PRIVATE "${WEASEL_ROOT}/librime/src")
  target_link_libraries(${target} PRIVATE "${RIME_BUILD}/src/Release/rime.lib")
endforeach()
add_custom_target(copy_test_core ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:english_api_smoke>"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
  "${RIME_BUILD}/bin/Release/rime.dll" "$<TARGET_FILE_DIR:english_api_smoke>/rime.dll")
add_dependencies(english_api_smoke copy_test_core)
add_dependencies(candidate_replay copy_test_core)
