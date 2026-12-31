add_executable(tscore_tests Standard.h Standard.cpp TestStream.h TestStream.cpp tests.cpp)
target_link_libraries(tscore_tests PRIVATE tscore)
# One test for each group, so that "ctest -j" runs them side by side
foreach(group packets reader formats scan codecs layers clock clocks recovery cut join merge splice passthrough rate channels vbr control standard tables encrypted intervals parts slow gaps splicepoint)
  add_test(NAME ${group} COMMAND tscore_tests ${group})
  set_tests_properties(${group} PROPERTIES TIMEOUT 60)
endforeach()

if(TARGET TsEditSenderUi)
  add_executable(ui_tests TestStream.h TestStream.cpp ui_tests.cpp)
  target_link_libraries(ui_tests PRIVATE TsEditSenderUi)
  add_test(NAME ui COMMAND ui_tests)
  add_test(NAME ui_rates COMMAND ui_tests rates)
  set_tests_properties(ui ui_rates PROPERTIES TIMEOUT 60)
  if(NOT WIN32)
    set_tests_properties(ui ui_rates PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  endif()
endif()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_FOUND) # do the projects of Visual Studio have the same files as CMake?
  add_test(NAME vs_projects COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/scripts/make_vs_projects.py --check)
endif()
