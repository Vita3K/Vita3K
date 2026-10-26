add_library(
	sdl-frontend
	STATIC
	include/sdl-frontend/functions.h
	include/sdl-frontend/main_window.h
	include/sdl-frontend/state.h
	include/sdl-frontend/font_renderer.h
	src/app_selector.cpp
	src/initial_setup.cpp
	src/main_window.cpp
	src/session.cpp
	src/ui_utils.cpp
)
target_include_directories(sdl-frontend PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_include_directories(sdl-frontend PUBLIC include)
target_link_libraries(sdl-frontend PUBLIC emuenv)
target_link_libraries(sdl-frontend PRIVATE app audio config ctrl dialog ime motion renderer touch util SDL3::SDL3 sdl)
target_link_libraries(sdl-frontend PRIVATE app audio config ctrl dialog ime motion overlay renderer touch util SDL3::SDL3 sdl)
