find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets Network)
set(CMAKE_AUTOMOC ON)
if(TSE_WITH_FFMPEG)
  find_package(FFmpeg 6.1 QUIET COMPONENTS avcodec avutil swscale)
endif()

# Everything but main(), so that the test can use it as well
add_library(TsEditSenderUi STATIC
  src/AnalysisPage.cpp
  src/AnalysisPage.h
  src/Channel.cpp
  src/Channel.h
  src/Document.cpp
  src/Document.h
  src/EditorPage.cpp
  src/EditorPage.h
  src/FramePreview.cpp
  src/FramePreview.h
  src/MainWindow.cpp
  src/MainWindow.h
  src/MediaLibrary.cpp
  src/MediaLibrary.h
  src/MediaPanel.cpp
  src/MediaPanel.h
  src/Monitor.cpp
  src/Monitor.h
  src/PlotView.cpp
  src/PlotView.h
  src/RateBox.cpp
  src/RateBox.h
  src/SenderPage.cpp
  src/SenderPage.h
  src/Theme.cpp
  src/Theme.h
  src/TimelineView.cpp
  src/TimelineView.h
  src/Util.h
  src/WriteDialog.cpp
  src/WriteDialog.h)
target_include_directories(TsEditSenderUi PUBLIC src)
target_link_libraries(TsEditSenderUi PUBLIC tscore Qt6::Widgets Qt6::Network)
if(FFmpeg_FOUND)
  message(STATUS "Pictures in the editor: FFmpeg ${FFmpeg_VERSION}")
  target_compile_definitions(TsEditSenderUi PRIVATE TSE_WITH_FFMPEG)
  target_link_libraries(TsEditSenderUi PRIVATE FFmpeg::avcodec FFmpeg::swscale FFmpeg::avutil)
else()
  message(STATUS "Pictures in the editor: no, FFmpeg was not found")
endif()

add_executable(TsEditSender WIN32 src/main.cpp)
target_compile_definitions(TsEditSender PRIVATE TSE_VERSION="${PROJECT_VERSION}")
target_link_libraries(TsEditSender PRIVATE TsEditSenderUi)
install(TARGETS TsEditSender RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
