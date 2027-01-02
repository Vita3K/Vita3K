add_library(
	app
	STATIC
	include/app/functions.h
	include/app/session_controller.h
	include/app/discord.h
	include/app/state.h
	src/app_init.cpp
	src/app.cpp
	src/savedata_identity.cpp
	src/apps_list.cpp
	src/discord.cpp
	src/session_controller.cpp
	src/user.cpp
)

target_include_directories(app PUBLIC include)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(app PUBLIC emuenv mem)
if(USE_DISCORD_RICH_PRESENCE)
  target_link_libraries(app PUBLIC discord-rpc)
endif()
target_link_libraries(app PRIVATE appmgr audio bgm_player camera cheat config ctrl dialog display gdbstub gxm ime io mem modules motion net ngs np patch vfs regmgr renderer touch SDL3::SDL3 pugixml::pugixml compat packages http v3kn)
if(WIN32)
	target_link_libraries(app PRIVATE dwmapi)
endif()

if (LINUX)
    find_package(X11 REQUIRED)
    target_link_libraries(app PRIVATE ${X11_LIBRARIES})

    # Where the static assets are installed, for prefixes other than /usr and /usr/local
    include(GNUInstallDirs)
    target_compile_definitions(app PRIVATE "VITA3K_INSTALL_DATADIR=\"${CMAKE_INSTALL_FULL_DATADIR}/Vita3K\"")
endif()
