add_library(
	touch
	STATIC
	include/touch/functions.h
	include/touch/state.h
	include/touch/touch.h
	src/touch.cpp
)

target_include_directories(touch PUBLIC include)
target_link_libraries(touch PUBLIC emuenv)
target_link_libraries(touch PRIVATE config dialog ctrl display renderer SDL3::SDL3)
if(ANDROID)
	target_link_libraries(touch PRIVATE android)
endif()
