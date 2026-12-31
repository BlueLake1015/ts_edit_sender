# Everything about transport streams. No Qt and no other library.
add_library(tscore STATIC
  include/tscore/Clock.h
  include/tscore/EsParser.h
  include/tscore/FileSource.h
  include/tscore/PacketFormat.h
  include/tscore/PacketSource.h
  include/tscore/Psi.h
  include/tscore/Sender.h
  include/tscore/Time.h
  include/tscore/Timeline.h
  include/tscore/TsIndex.h
  include/tscore/TsPacket.h
  include/tscore/TsReader.h
  src/Clock.cpp
  src/BitReader.h
  src/EsParser.cpp
  src/VideoHeaders.cpp
  src/FileRate.cpp
  src/FileSource.cpp
  src/PacketFormat.cpp
  src/PacketSource.cpp
  src/PesTools.h
  src/ReceiverModel.h
  src/Psi.cpp
  src/Sender.cpp
  src/TimelinePlan.cpp
  src/TimelineSource.cpp
  src/TsIndex.cpp
  src/TsPacket.cpp
  src/TsReader.cpp)
target_include_directories(tscore PUBLIC include)
target_link_libraries(tscore PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(tscore PUBLIC ws2_32 winmm)
endif()
