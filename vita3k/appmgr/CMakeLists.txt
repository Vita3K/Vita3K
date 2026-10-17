add_library(
    appmgr
    STATIC
    include/appmgr/functions.h
    include/appmgr/state.h
    include/appmgr/types.h
    src/appmgr.cpp
    src/launch_option.cpp
)

target_include_directories(appmgr PUBLIC include)
target_include_directories(appmgr PRIVATE ../modules/include ../module/include)
target_link_libraries(appmgr PUBLIC ctrl config cpu display emuenv gxm io kernel mem net ngs np packages renderer threads touch util vfs)
