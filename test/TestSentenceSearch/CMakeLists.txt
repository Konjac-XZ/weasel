cmake_minimum_required(VERSION 3.20)
project(SentenceSearchTests CXX)
enable_testing()
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
get_filename_component(WEASEL_ROOT "../.." ABSOLUTE)
set(RIME_BUILD "${WEASEL_ROOT}/build/sentence-release/rime-x64" CACHE PATH "Core build")
set(RIME_DEPS "${WEASEL_ROOT}/deps/rime-x64" CACHE PATH "Static dependencies")
set(TABLE_FIXTURE "" CACHE FILEPATH "Optional existing .table.bin for differential tests")

add_executable(packed_search_test packed_search_test.cc
  "${WEASEL_ROOT}/librime/src/rime/gear/poet.cc")
target_compile_definitions(packed_search_test PRIVATE RIME_IMPORTS)

# TableQuery is internal to the DLL. Compile its exact production implementation
# into the test, while loading the real read-only table via the DLL.
file(READ "${WEASEL_ROOT}/librime/src/rime/dict/table.cc" table_source)
string(FIND "${table_source}" "TableAccessor::TableAccessor" first)
string(FIND "${table_source}" "// string Table::GetString_v1" last)
math(EXPR length "${last}-${first}")
string(SUBSTRING "${table_source}" ${first} ${length} query_source)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/table_query_under_test.cc"
  "#include <rime/dict/table.h>\n#include <algorithm>\nnamespace rime {\n${query_source}\n}\n")
add_executable(table_query_differential table_query_differential.cc
  "${CMAKE_CURRENT_BINARY_DIR}/table_query_under_test.cc")
foreach(target packed_search_test table_query_differential)
  target_compile_options(${target} PRIVATE /utf-8 /EHsc)
  target_compile_definitions(${target} PRIVATE GLOG_NO_ABBREVIATED_SEVERITIES
    GLOG_EXPORT= GLOG_NO_EXPORT= "GLOG_DEPRECATED=__declspec(deprecated)")
  target_include_directories(${target} PRIVATE "${WEASEL_ROOT}/librime/src"
    "${RIME_BUILD}/src" "${WEASEL_ROOT}/librime/include"
    "${RIME_DEPS}/include" "${WEASEL_ROOT}/deps/boost_1_84_0")
  target_link_libraries(${target} PRIVATE "${RIME_BUILD}/src/Release/rime.lib"
    "${RIME_DEPS}/lib/glog.lib" dbghelp)
  add_custom_command(TARGET ${target} POST_BUILD COMMAND ${CMAKE_COMMAND} -E
    copy_if_different "${RIME_BUILD}/bin/Release/rime.dll" "$<TARGET_FILE_DIR:${target}>/rime.dll")
endforeach()
add_test(NAME packed-search COMMAND packed_search_test)
if(TABLE_FIXTURE)
  add_test(NAME table-query COMMAND table_query_differential "${TABLE_FIXTURE}")
endif()
