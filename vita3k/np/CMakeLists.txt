add_library(np
    include/np/trophy/collection.h
    include/np/trophy/context.h
    include/np/trophy/progress_files.h
    include/np/trophy/trp_parser.h
    include/np/trophy/trophy_mount.h
    include/np/common.h
    include/np/functions.h
    include/np/state.h
    src/trophy/collection.cpp
    src/trophy/context.cpp
    src/trophy/progress_files.cpp
    src/trophy/trp_parser.cpp
    src/init.cpp
)

target_include_directories(np PUBLIC include)
target_link_libraries(np PUBLIC mem rtc)
target_link_libraries(np PRIVATE io util pugixml::pugixml)
