add_library(packages STATIC
            src/appmeta.cpp
            src/authmgr.cpp
            src/ebootparam.cpp
            src/exfat.cpp
            src/license.cpp
            src/npdrm.cpp
            src/pkg.cpp
            src/pup.cpp
            src/savedata.cpp
            src/sce_utils.cpp
            src/sfo.cpp
            src/vci.cpp
            include/packages/exfat.h
            include/packages/authmgr.h
            include/packages/license.h
            include/packages/functions.h
            include/packages/ebootparam.h
            include/packages/pkg.h
            include/packages/npdrm.h
            include/packages/savedata.h
            include/packages/sce_types.h
            include/packages/sfo.h
            include/packages/vci.h
)
target_include_directories(packages PUBLIC include)
target_link_libraries(packages PUBLIC emuenv util pfsmgr)
target_link_libraries(packages PRIVATE config crypto emuenv FAT16 io kernel miniz libzRIF vfs vita-toolchain)
