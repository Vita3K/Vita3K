add_library(np
    include/np/trophy/collection.h
    include/np/trophy/context.h
    include/np/trophy/trp_parser.h
    include/np/common.h
    include/np/fake_auth.h
    include/np/functions.h
    include/np/state.h
    src/trophy/collection.cpp
    src/trophy/context.cpp
    src/trophy/trp_parser.cpp
    src/fake_auth.cpp
    src/init.cpp
)

target_include_directories(np PUBLIC include)
target_link_libraries(np PUBLIC mem rtc)
target_link_libraries(np PRIVATE config crypto io util pugixml::pugixml)
