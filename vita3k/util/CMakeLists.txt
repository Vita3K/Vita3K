add_library(
	util
	STATIC
	src/android_driver.cpp
	src/archive_utils.cpp
	src/fs_utils.cpp
	src/hash.cpp
	src/instrset_detect.cpp
	src/logging.cpp
	src/net_utils.cpp
	src/string_utils.cpp
	src/syscon_nvs.cpp
	src/sysinfo.cpp
	src/thread.cpp
	src/tracy.cpp
	src/vita_theme_utils.cpp
)

# vc_runtime_checker.cpp is directly added from the main CMakeList (for some reason adding it here doesn't work)

target_include_directories(util PUBLIC include)
target_link_libraries(util PUBLIC fmt spdlog http mem)
target_link_libraries(util PRIVATE 7zip libcurl crypto SDL3::SDL3)
if(WIN32)
	target_link_libraries(util PRIVATE wlanapi ole32 oleaut32)
endif()
if(APPLE)
	target_sources(util PRIVATE src/net_utils_macos.mm)
	target_link_libraries(util PRIVATE "-framework CoreWLAN" "-framework Foundation")
endif()
if(ANDROID)
	target_link_libraries(util PUBLIC emuenv android xxHash::xxhash)
	target_link_libraries(util PRIVATE adrenotools)
endif()
target_compile_definitions(util PRIVATE $<$<CONFIG:Debug,RelWithDebInfo>:TRACY_ENABLE>)

if(NOT ANDROID)
	add_executable(
		util-tests
		tests/intrusive_list_tests.cpp
	)

	target_include_directories(util-tests PRIVATE include)
	target_link_libraries(util-tests PRIVATE googletest)
	add_test(NAME util COMMAND util-tests)
endif()
