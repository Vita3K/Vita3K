// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#undef st_atime
#undef st_ctime
#undef st_mtime

#include <util/tracy.h>
#include <util/types.h>

typedef enum SceIoMode {
    SCE_O_RDONLY = 0x0001, //!< Read-only
    SCE_O_WRONLY = 0x0002, //!< Write-only
    SCE_O_RDWR = (SCE_O_RDONLY | SCE_O_WRONLY), //!< Read/Write
    SCE_O_NBLOCK = 0x0004, //!< Non blocking
    SCE_O_DIROPEN = 0x0008, //!< Internal use for ::sceIoDopen
    SCE_O_RDLOCK = 0x0010, //!< Read locked (non-shared)
    SCE_O_WRLOCK = 0x0020, //!< Write locked (non-shared)
    SCE_O_APPEND = 0x0100, //!< Append
    SCE_O_CREAT = 0x0200, //!< Create
    SCE_O_TRUNC = 0x0400, //!< Truncate
    SCE_O_EXCL = 0x0800, //!< Exclusive create
    SCE_O_SCAN = 0x1000, //!< Scan type
    SCE_O_RCOM = 0x2000, //!< Remote command entry
    SCE_O_NOBUF = 0x4000, //!< Number device buffer
    SCE_O_NOWAIT = 0x8000, //!< Asynchronous I/O
    SCE_O_FDEXCL = 0x01000000, //!< Exclusive access
    SCE_O_PWLOCK = 0x02000000, //!< Power control lock
    SCE_O_FGAMEDATA = 0x40000000 //!< Gamedata access
} SceIoMode;

typedef enum SceIoAccessMode {
    SCE_S_IXUSR = 000100, //!< User execute permission
    SCE_S_IWUSR = 000200, //!< User write permission
    SCE_S_IRUSR = 000400, //!< User read permission
    SCE_S_IRWXU = 000700, //!< User access rights mask

    SCE_S_IXGRP = 000000, //!< Group execute permission
    SCE_S_IWGRP = 000000, //!< Group write permission
    SCE_S_IRGRP = 000000, //!< Group read permission
    SCE_S_IRWXG = 000000, //!< Group access rights mask

    SCE_S_IXSYS = 000001, //!< System execute permission
    SCE_S_IWSYS = 000002, //!< System write permission
    SCE_S_IRSYS = 000004, //!< System read permission
    SCE_S_IRWXS = 000007, //!< System access rights mask

    SCE_S_IXOTH = 000001, //!< Others execute permission
    SCE_S_IWOTH = 000002, //!< Others write permission
    SCE_S_IROTH = 000004, //!< Others read permission
    SCE_S_IRWXO = 000007, //!< Others access rights mask

    SCE_S_ISVTX = 000000, //!< Sticky
    SCE_S_ISGID = 000000, //!< Set GID
    SCE_S_ISUID = 000000, //!< Set UID

    SCE_S_IFDIR = 0010000, //!< Directory
    SCE_S_IFREG = 0020000, //!< Regular file
    SCE_S_IFLNK = 0040000, //!< Symbolic link
    SCE_S_IFMT = 0170000, //!< Format bits mask
} SceIoAccessMode;

// The bits a create or mkdir mode may hold. The system level bit makes owner read and system read and
// write give a read only entry instead of a system one when the caller runs at a system access level,
// and nothing reads the ignored bits.
#define SCE_S_CREATE_PERMISSIONS 0777
#define SCE_S_CREATE_SYSTEM_LEVEL 0x10000
#define SCE_S_CREATE_IGNORED 0xF00000
#define SCE_S_CREATE_MASK (SCE_S_CREATE_PERMISSIONS | SCE_S_CREATE_SYSTEM_LEVEL | SCE_S_CREATE_IGNORED)

// The permissions of a writable entry, also the mode the internal creates pass
#define IO_MODE_WRITABLE (SCE_S_IRUSR | SCE_S_IWUSR | SCE_S_IRSYS | SCE_S_IWSYS)
// The permissions of a read only entry
#define IO_MODE_READ_ONLY (SCE_S_IRUSR | SCE_S_IRSYS | SCE_S_IWSYS)
// The permissions of an entry on a read only mount, which the system can't write either
#define IO_MODE_MOUNT_READ_ONLY (SCE_S_IRUSR | SCE_S_IRSYS)

// The longest path a call copies from the guest
#define IO_PATH_COPY_MAX 0x400

// The size of a directory, one cluster
#define IO_DIRECTORY_SIZE 0x8000

// The fields a chstat changes
#define SCE_CST_MODE 0x0001
#define SCE_CST_SIZE 0x0004
#define SCE_CST_CT 0x0008
#define SCE_CST_AT 0x0010
#define SCE_CST_MT 0x0020

// The dates an entry can hold
#define IO_DATE_YEAR_MIN 1980
#define IO_DATE_YEAR_MAX 2107
#define IO_DATE_MONTH_MAX 12
#define IO_DATE_DAY_MAX 31
#define IO_DATE_HOUR_MAX 23
#define IO_DATE_MINUTE_MAX 59
#define IO_DATE_SECOND_MAX 59

enum SceIoFileMode {
    SCE_SO_IXOTH = 0x0001, //!< Hidden execute permission
    SCE_SO_IWOTH = 0x0002, //!< Hidden write permission
    SCE_SO_IROTH = 0x0004, //!< Hidden read permission
    SCE_SO_IFLNK = 0x0008, //!< Symbolic link
    SCE_SO_IFDIR = 0x0010, //!< Directory
    SCE_SO_IFREG = 0x0020, //!< Regular file
    SCE_SO_IFMT = 0x0038, //!< Format mask
};

enum SceIoSeekMode {
    SCE_SEEK_SET, //!< Starts from the begin of the file
    SCE_SEEK_CUR, //!< Starts from current position
    SCE_SEEK_END //!< Starts from the end of the file
};

template <>
inline std::string to_debug_str<SceIoSeekMode>(const MemState &mem, SceIoSeekMode type) {
    switch (type) {
    case SCE_SEEK_SET: return "SCE_SEEK_SET";
    case SCE_SEEK_CUR: return "SCE_SEEK_CUR";
    case SCE_SEEK_END: return "SCE_SEEK_END";
    }
    return std::to_string(type);
}

struct SceIoStat {
    SceMode st_mode; //!< One or more ::SceIoAccessMode
    unsigned int st_attr; //!< One or more ::SceIoFileMode
    SceOff st_size; //!< Size of the file in bytes
    SceDateTime st_ctime; //!< Creation time
    SceDateTime st_atime; //!< Last access time
    SceDateTime st_mtime; //!< Last modification time
    unsigned int st_private[6]; //!< Device-specific data
};

struct SceIoDirent {
    SceIoStat d_stat;
    char d_name[256];
    SceUIntPtr d_private;
    int dummy;
};

// The answer to the free space query, 0x18 bytes, or 0x28 with the volume fields
struct SceIoDevInfo {
    SceInt64 max_size;
    SceInt64 free_size;
    SceSize cluster_size;
    // 0 in the long answer, the 0xFF fill in the short one
    SceUInt32 unused;
    SceUInt32 serial;
    char label[11];
    char end;
};
static_assert(sizeof(SceIoDevInfo) == 0x28);

enum SceFiosErrorCode {
    SCE_FIOS_OK = 0,
    SCE_FIOS_IN_PROGRESS = 1,
    SCE_FIOS_ERROR_UNIMPLEMENTED = 0x80820000,
    SCE_FIOS_ERROR_CANT_ALLOCATE_OP = 0x80820001,
    SCE_FIOS_ERROR_CANT_ALLOCATE_FH = 0x80820002,
    SCE_FIOS_ERROR_CANT_ALLOCATE_DH = 0x80820003,
    SCE_FIOS_ERROR_CANT_ALLOCATE_CHUNK = 0x80820004,
    SCE_FIOS_ERROR_BAD_PATH = 0x80820005,
    SCE_FIOS_ERROR_BAD_PTR = 0x80820006,
    SCE_FIOS_ERROR_BAD_OFFSET = 0x80820007,
    SCE_FIOS_ERROR_BAD_SIZE = 0x80820008,
    SCE_FIOS_ERROR_BAD_IOVCNT = 0x80820009,
    SCE_FIOS_ERROR_BAD_OP = 0x8082000A,
    SCE_FIOS_ERROR_BAD_FH = 0x8082000B,
    SCE_FIOS_ERROR_BAD_DH = 0x8082000C,
    SCE_FIOS_ERROR_BAD_ALIGNMENT = 0x8082000D,
    SCE_FIOS_ERROR_NOT_A_FILE = 0x8082000E,
    SCE_FIOS_ERROR_NOT_A_DIRECTORY = 0x8082000F,
    SCE_FIOS_ERROR_EOF = 0x80820010,
    SCE_FIOS_ERROR_TIMEOUT = 0x80820011,
    SCE_FIOS_ERROR_CANCELLED = 0x80820012,
    SCE_FIOS_ERROR_ACCESS = 0x80820013,
    SCE_FIOS_ERROR_DECOMPRESSION = 0x80820014,
    SCE_FIOS_ERROR_READ_ONLY = 0x80820015,
    SCE_FIOS_ERROR_WRITE_ONLY = 0x80820016,
    SCE_FIOS_ERROR_MEDIA_GONE = 0x80820017,
    SCE_FIOS_ERROR_PATH_TOO_LONG = 0x80820018,
    SCE_FIOS_ERROR_TOO_MANY_OVERLAYS = 0x80820019,
    SCE_FIOS_ERROR_BAD_OVERLAY = 0x8082001A,
    SCE_FIOS_ERROR_BAD_ORDER = 0x8082001B,
    SCE_FIOS_ERROR_BAD_INDEX = 0x8082001C,
    SCE_FIOS_ERROR_EVENT_NOT_HANDLED = 0x8082001D,
    SCE_FIOS_ERROR_BUSY = 0x8082001E,
    SCE_FIOS_ERROR_BAD_ARCHIVE = 0x8082001F,
    SCE_FIOS_ERROR_BAD_RESOLVE_TYPE = 0x80820020,
    SCE_FIOS_ERROR_BAD_FLAGS = 0x80820021,
    SCE_FIOS_ERROR_UNKNOWN = 0x80820022,
    SCE_FIOS_ERROR_ALREADY_EXISTS = 0x80820023
};

enum SceFiosOverlayType : uint8_t {
    SCE_FIOS_OVERLAY_TYPE_OPAQUE,
    SCE_FIOS_OVERLAY_TYPE_TRANSLUCENT,
    SCE_FIOS_OVERLAY_TYPE_NEWER,
    SCE_FIOS_OVERLAY_TYPE_WRITABLE
};

enum SceFiosOverlayLimits {
    SCE_FIOS_OVERLAY_MAX_OVERLAYS = 64,
    SCE_FIOS_OVERLAY_POINT_MAX = 292
};

struct SceFiosProcessOverlay {
    SceFiosOverlayType type;
    uint8_t order;
    int16_t src_size;
    int16_t dst_size;
    SceUID process_id;
    uint32_t reserved;
    char dst[SCE_FIOS_OVERLAY_POINT_MAX];
    char src[SCE_FIOS_OVERLAY_POINT_MAX];
};

static_assert(offsetof(SceFiosProcessOverlay, src) == 308);

struct FiosOverlay {
    SceUID id;
    SceFiosOverlayType type;
    uint8_t order;
    SceUID process_id;
    std::string dst;
    std::string src;
};
