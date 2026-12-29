add_executable(tstool tstool.cpp)
target_link_libraries(tstool PRIVATE tscore)
install(TARGETS tstool RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
