add_library(
	display
	STATIC
	include/display/state.h
	include/display/types.h
	include/display/guest_frame.h
	include/display/process_frames.h
	include/display/functions.h
	src/display.cpp
	src/frame.cpp
)

target_include_directories(display PUBLIC include)
target_link_libraries(display PUBLIC emuenv kernel)
target_link_libraries(display PRIVATE cheat ctrl touch renderer dialog motion)
