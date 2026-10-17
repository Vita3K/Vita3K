set(SOURCE_LIST
	include/kernel/state.h
	include/kernel/codec_engine_block.h
	include/kernel/types.h
	include/kernel/scheduler.h
	include/kernel/thread/lightweight.h
	include/kernel/thread/thread_delay.h
	include/kernel/thread/thread_end.h
	include/kernel/thread/thread_info.h
	include/kernel/thread/thread_state.h
	include/kernel/thread/wait.h
	include/kernel/sync_primitives.h
	include/kernel/relocation.h
	include/kernel/object_store.h
	include/kernel/process_local_storage.h
	include/kernel/aimgr.h
	include/kernel/idstorage.h
	include/kernel/update_buffer.h
	include/kernel/update_mgr.h
	include/kernel/update_package.h
	include/kernel/update_service_sm.h
	include/kernel/debugger.h
	include/kernel/load_self.h
	include/kernel/callback.h
	include/kernel/power.h
	include/kernel/memory.h
	include/kernel/sysmem_state.h
	include/kernel/multiple_events.h
	src/kernel.cpp
	src/lightweight.cpp
	src/scheduler.cpp
	src/thread.cpp
	src/debugger.cpp
	src/load_self.cpp
	src/sync_primitives.cpp
	src/relocation.cpp
	src/aimgr.cpp
	src/idstorage.cpp
	src/update_buffer.cpp
	src/update_package.cpp
	src/update_service_sm.cpp
	src/callback.cpp
	src/memory.cpp
	src/multiple_events.cpp
)

add_library(
	kernel
	STATIC
	${SOURCE_LIST}
)

target_include_directories(kernel PUBLIC include ${CMAKE_CURRENT_SOURCE_DIR}/../emuenv/include)
if(MSVC)
	# Visual Studio IntelliSense needs imported includes in AdditionalIncludeDirectories.
	set_target_properties(kernel PROPERTIES NO_SYSTEM_FROM_IMPORTED TRUE)
endif()
target_link_libraries(kernel PUBLIC rtc cpu mem util nids)
target_link_libraries(kernel PRIVATE SDL3::SDL3 miniz vita-toolchain crypto)
if(TRACY_ENABLE_ON_CORE_COMPONENTS)
	target_link_libraries(kernel PRIVATE tracy)
endif()
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCE_LIST})
