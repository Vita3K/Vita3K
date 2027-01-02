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

#include <module/module.h>

#include <../SceLibKernel/SceLibKernel.h>

#include <cpu/state.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>
#include <util/log.h>
#include <util/tracy.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>

#include <v3kprintf.h>

TRACY_MODULE_NAME(SceSysclibForDriver);

VAR_EXPORT(_stack_chk_guard) {
    return make_stack_chk_guard(mem, preferred_addresses);
}

EXPORT(int, __aeabi_idiv, SceInt numerator, SceInt denominator) {
    TRACY_FUNC(__aeabi_idiv, numerator, denominator);
    if (denominator == 0) {
        int result = 0;
        if (numerator > 0) {
            result = INT32_MAX;
        }
        if (numerator < 0) {
            result = INT32_MIN;
        }
        return result;
    }
    return numerator / denominator;
}

EXPORT(int, __aeabi_lcmp) {
    return UNIMPLEMENTED();
}

EXPORT(std::div_t, __aeabi_idivmod, SceInt numerator, SceInt denominator) {
    TRACY_FUNC(__aeabi_idivmod, numerator, denominator);
    if (denominator == 0) {
        const SceInt quotient = numerator > 0 ? INT32_MAX : numerator < 0 ? INT32_MIN
                                                                          : 0;
        return std::div_t{ .quot = quotient, .rem = 0 };
    }
    if (numerator == INT32_MIN && denominator == -1)
        return std::div_t{ .quot = INT32_MIN, .rem = 0 };
    return std::div(numerator, denominator);
}

EXPORT(std::lldiv_t, __aeabi_ldivmod, SceInt64 numerator, SceInt64 denominator) {
    TRACY_FUNC(__aeabi_ldivmod, numerator, denominator);
    if (numerator == INT64_MIN && denominator == -1)
        return std::lldiv_t{ .quot = INT64_MIN, .rem = 0 };
    const SceInt64 quotient = denominator == 0
        ? CALL_EXPORT(__sce_aeabi_ldiv0, numerator)
        : numerator / denominator;
    return std::lldiv_t{ .quot = quotient, .rem = numerator - quotient * denominator };
}

EXPORT(int, __aeabi_lmul) {
    return UNIMPLEMENTED();
}

EXPORT(SceUInt, __aeabi_uidiv, SceUInt a, SceUInt b) {
    TRACY_FUNC(__aeabi_uidiv, a, b);
    if (b == 0) {
        SceUInt result = 0;
        if (a != 0) {
            result = UINT32_MAX;
        }
        return result;
    }
    return a / b;
}

EXPORT(std::div_t, __aeabi_uidivmod, SceInt numerator, SceInt denominator) {
    TRACY_FUNC(__aeabi_uidivmod, numerator, denominator);
    if (denominator == 0) {
        if (numerator == 0)
            return std::div_t{ .quot = 0, .rem = 0 };
        else
            return std::div_t{ .quot = std::bit_cast<int32_t>(UINT32_MAX), .rem = 0 };
    }
    if (numerator > 0 && denominator > 0) {
        return std::div(numerator, denominator);
    }
    uint32_t unom = std::bit_cast<uint32_t>(numerator);
    uint32_t udev = std::bit_cast<uint32_t>(denominator);
    uint32_t uquot = unom / udev;
    uint32_t urem = unom % udev;
    std::div_t res{ .quot = std::bit_cast<int32_t>(uquot), .rem = std::bit_cast<int32_t>(urem) };
    return res;
}

EXPORT(std::lldiv_t, __aeabi_uldivmod, SceInt64 numerator, SceInt64 denominator) {
    TRACY_FUNC(__aeabi_uldivmod, numerator, denominator);
    if (denominator == 0) {
        if (numerator == 0)
            return std::lldiv_t{ .quot = 0, .rem = 0 };
        else
            return std::lldiv_t{ .quot = std::bit_cast<int64_t>(UINT64_MAX), .rem = 0 };
    }
    if (numerator > 0 && denominator > 0) {
        return std::lldiv(numerator, denominator);
    }
    uint64_t unom = std::bit_cast<uint64_t>(numerator);
    uint64_t udev = std::bit_cast<uint64_t>(denominator);
    uint64_t uquot = unom / udev;
    uint64_t urem = unom % udev;
    std::lldiv_t res{ .quot = std::bit_cast<int64_t>(uquot), .rem = std::bit_cast<int64_t>(urem) };
    return res;
}

EXPORT(int, __aeabi_ulcmp) {
    return UNIMPLEMENTED();
}

EXPORT(int, __memcpy_chk) {
    return UNIMPLEMENTED();
}

EXPORT(int, __memmove_chk) {
    return UNIMPLEMENTED();
}

EXPORT(int, __memset_chk) {
    return UNIMPLEMENTED();
}

EXPORT(int, __kstack_chk_fail) {
    return UNIMPLEMENTED();
}

EXPORT(int, __strncat_chk) {
    return UNIMPLEMENTED();
}

EXPORT(int, __strncpy_chk) {
    return UNIMPLEMENTED();
}

EXPORT(int, look_ctype_table) {
    return UNIMPLEMENTED();
}

EXPORT(int, kmemchr) {
    return UNIMPLEMENTED();
}

EXPORT(int, kmemcmp, Ptr<const void> left, Ptr<const void> right, SceSize size) {
    TRACY_FUNC(kmemcmp, left, right, size);
    if (size == 0)
        return 0;

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("kmemcmp: unknown thread {}", thread_id);
        return 0;
    }

    int result = 0;
    if (!left || !right || !compare_guest_memory(thread->cpu->mem, left.address(), right.address(), size, false, result)) {
        LOG_ERROR("kmemcmp: invalid guest memory ranges {} and {} of size {}",
            log_hex(left.address()), log_hex(right.address()), log_hex(size));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return 0;
    }
    return result;
}

EXPORT(Ptr<void>, kmemcpy, Ptr<void> dst, Ptr<const void> src, SceSize size) {
    TRACY_FUNC(kmemcpy, dst, src, size);
    if (dst.address() == src.address() || size == 0)
        return dst;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("kmemcpy: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        std::memcpy(dst.get(mem), src.get(mem), size);
    else if (!copy_guest_memory(mem, dst.address(), src.address(), size)) {
        LOG_ERROR("kmemcpy: invalid or overlapping secondary memory ranges");
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return dst;
}

EXPORT(int, kmemmove) {
    return UNIMPLEMENTED();
}

EXPORT(Ptr<void>, kmemset, Ptr<void> dst, int val, SceSize size) {
    TRACY_FUNC(kmemset, dst, val, size);
    if (!size)
        return dst;
    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("kmemset: unknown thread {}", thread_id);
        return {};
    }
    MemState &mem = thread->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem))
        std::memset(dst.get(mem), val, size);
    else if (!fill_guest_memory(mem, dst.address(), static_cast<uint8_t>(val), size)) {
        LOG_ERROR("kmemset: invalid secondary memory range at {} of size {}", log_hex(dst.address()), log_hex(size));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }
    return dst;
}

EXPORT(int, rshift) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksnprintf, Ptr<char> s, SceSize n, Ptr<const char> format, module::vargs args) {
    // TODO: add args to tracy func
    TRACY_FUNC(ksnprintf, s, n, format);

    const ThreadStatePtr thread = emuenv.kernel.get_thread(thread_id);
    if (!thread || !thread->cpu)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = thread->cpu->mem;
    if (!format.valid(mem) || (n && !s.valid(mem)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return utils::snprintf(s.get(mem), n, format.get(mem), *(thread->cpu), mem, args);
}

EXPORT(int, kstrchr) {
    return UNIMPLEMENTED();
}

EXPORT(int, kstrcmp) {
    return UNIMPLEMENTED();
}

EXPORT(int, strlcat) {
    return UNIMPLEMENTED();
}

EXPORT(int, strlcpy) {
    return UNIMPLEMENTED();
}

EXPORT(int, kstrlen, const char *s) {
    TRACY_FUNC(kstrlen, s);
    if (!s) {
        return 0; // Handle null pointer
    }
    return strlen(s);
}

EXPORT(Ptr<char>, kstrncat, Ptr<char> dst, Ptr<const char> src, SceSize size) {
    TRACY_FUNC(kstrncat, dst, src, size);
    if (size == 0)
        return dst;

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("kstrncat: unknown thread {}", thread_id);
        return {};
    }
    if (!dst || !src) {
        LOG_ERROR("kstrncat: invalid guest memory ranges dst={} src={} size={}",
            log_hex(dst.address()), log_hex(src.address()), log_hex(size));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }

    auto &mem = thread->cpu->mem;
    constexpr SceSize buffer_size = 256;
    std::array<char, buffer_size> buffer{};
    const auto page_remaining = [](const Address address) {
        return static_cast<SceSize>(STANDARD_PAGE_SIZE - (address % STANDARD_PAGE_SIZE));
    };
    const auto invalid_address = [&]() {
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return Ptr<char>{};
    };

    SceSize dst_length = 0;
    while (true) {
        if (dst_length > std::numeric_limits<Address>::max() - dst.address()) {
            LOG_ERROR("kstrncat: destination address overflow for {}", log_hex(dst.address()));
            return invalid_address();
        }
        const Address address = dst.address() + dst_length;
        const SceSize chunk_size = std::min(buffer_size, page_remaining(address));
        if (!read_guest_memory(mem, address, buffer.data(), chunk_size)) {
            LOG_ERROR("kstrncat: invalid destination string at {}", log_hex(dst.address()));
            return invalid_address();
        }
        if (const auto *nul = static_cast<const char *>(std::memchr(buffer.data(), '\0', chunk_size))) {
            dst_length += static_cast<SceSize>(nul - buffer.data());
            break;
        }
        if (chunk_size > std::numeric_limits<SceSize>::max() - dst_length) {
            LOG_ERROR("kstrncat: destination string is too long at {}", log_hex(dst.address()));
            return invalid_address();
        }
        dst_length += chunk_size;
    }

    SceSize src_offset = 0;
    while (src_offset < size) {
        if (src_offset > std::numeric_limits<Address>::max() - src.address()) {
            LOG_ERROR("kstrncat: source address overflow for {}", log_hex(src.address()));
            return invalid_address();
        }
        const Address source_address = src.address() + src_offset;
        const SceSize chunk_size = std::min({ size - src_offset, buffer_size, page_remaining(source_address) });
        if (!read_guest_memory(mem, source_address, buffer.data(), chunk_size)) {
            LOG_ERROR("kstrncat: invalid source range {} of size {}", log_hex(src.address()), log_hex(size));
            return invalid_address();
        }

        const auto *nul = static_cast<const char *>(std::memchr(buffer.data(), '\0', chunk_size));
        const SceSize copy_size = nul ? static_cast<SceSize>(nul - buffer.data()) : chunk_size;
        if (copy_size > std::numeric_limits<SceSize>::max() - dst_length
            || dst_length + copy_size > std::numeric_limits<Address>::max() - dst.address()) {
            LOG_ERROR("kstrncat: destination address overflow for {}", log_hex(dst.address()));
            return invalid_address();
        }
        if (copy_size && !write_guest_memory(mem, dst.address() + dst_length, buffer.data(), copy_size)) {
            LOG_ERROR("kstrncat: invalid destination range {}", log_hex(dst.address()));
            return invalid_address();
        }
        dst_length += copy_size;
        src_offset += copy_size;
        if (nul)
            break;
    }

    if (dst_length > std::numeric_limits<Address>::max() - dst.address()) {
        LOG_ERROR("kstrncat: destination terminator address overflow for {}", log_hex(dst.address()));
        return invalid_address();
    }
    const char nul = '\0';
    if (!write_guest_memory(mem, dst.address() + dst_length, &nul, sizeof(nul))) {
        LOG_ERROR("kstrncat: invalid destination terminator at {}", log_hex(dst.address()));
        return invalid_address();
    }
    return dst;
}

EXPORT(int, kstrncmp, Ptr<const char> left, Ptr<const char> right, SceSize size) {
    TRACY_FUNC(kstrncmp, left, right, size);
    if (size == 0)
        return 0;

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("kstrncmp: unknown thread {}", thread_id);
        return 0;
    }

    int result = 0;
    if (!left || !right || !compare_guest_memory(thread->cpu->mem, left.address(), right.address(), size, true, result)) {
        LOG_ERROR("kstrncmp: invalid guest memory ranges {} and {} of size {}",
            log_hex(left.address()), log_hex(right.address()), log_hex(size));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return 0;
    }
    return result;
}

EXPORT(Ptr<char>, kstrncpy, Ptr<char> dst, Ptr<const char> src, SceSize size) {
    TRACY_FUNC(kstrncpy, dst, src, size);
    if (size == 0)
        return dst;

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("kstrncpy: unknown thread {}", thread_id);
        return {};
    }

    if (!dst || !src) {
        LOG_ERROR("kstrncpy: invalid guest memory ranges dst={} src={} size={}",
            log_hex(dst.address()), log_hex(src.address()), log_hex(size));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return {};
    }

    auto &mem = thread->cpu->mem;
    std::array<char, 256> buffer{};
    bool terminated = false;
    for (uint32_t offset = 0; offset < size;) {
        const uint32_t chunk_size = std::min<uint32_t>(size - offset, static_cast<uint32_t>(buffer.size()));
        if (!terminated) {
            if (!read_guest_memory(mem, src.address() + offset, buffer.data(), chunk_size)) {
                LOG_ERROR("kstrncpy: invalid source range {} of size {}", log_hex(src.address()), log_hex(size));
                thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
                return {};
            }
            if (auto *nul = static_cast<char *>(std::memchr(buffer.data(), '\0', chunk_size))) {
                std::memset(nul, 0, static_cast<size_t>(buffer.data() + chunk_size - nul));
                terminated = true;
            }
        } else {
            std::memset(buffer.data(), 0, chunk_size);
        }

        if (!write_guest_memory(mem, dst.address() + offset, buffer.data(), chunk_size)) {
            LOG_ERROR("kstrncpy: invalid destination range {} of size {}", log_hex(dst.address()), log_hex(size));
            thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
            return {};
        }
        offset += chunk_size;
    }
    return dst;
}

EXPORT(SceSize, strnlen, Ptr<const char> str, SceSize max_size) {
    TRACY_FUNC(strnlen, str, max_size);
    if (max_size == 0)
        return 0;

    const auto thread = emuenv.kernel.get_thread(thread_id);
    if (!thread) {
        LOG_ERROR("strnlen: unknown thread {}", thread_id);
        return 0;
    }
    if (!str) {
        LOG_ERROR("strnlen: null guest string with maximum size {}", log_hex(max_size));
        thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
        return 0;
    }

    std::array<char, 256> buffer{};
    for (SceSize offset = 0; offset < max_size;) {
        const SceSize chunk_size = std::min<SceSize>(max_size - offset, static_cast<SceSize>(buffer.size()));
        if (!read_guest_memory(thread->cpu->mem, str.address() + offset, buffer.data(), chunk_size)) {
            LOG_ERROR("strnlen: invalid guest memory range {} of size {}", log_hex(str.address()), log_hex(max_size));
            thread->exit(static_cast<SceInt32>(SCE_KERNEL_ERROR_ILLEGAL_ADDR));
            return 0;
        }
        if (const auto *nul = static_cast<const char *>(std::memchr(buffer.data(), '\0', chunk_size)))
            return offset + static_cast<SceSize>(nul - buffer.data());
        offset += chunk_size;
    }
    return max_size;
}

EXPORT(int, kstrrchr) {
    return UNIMPLEMENTED();
}

EXPORT(int, kstrstr) {
    return UNIMPLEMENTED();
}

EXPORT(int, kstrtol) {
    return UNIMPLEMENTED();
}

EXPORT(int, kstrtoll) {
    return UNIMPLEMENTED();
}

EXPORT(int, kstrtoul) {
    return UNIMPLEMENTED();
}

EXPORT(int, ktolower) {
    return UNIMPLEMENTED();
}

EXPORT(int, ktoupper) {
    return UNIMPLEMENTED();
}

EXPORT(int, kvsnprintf) {
    return UNIMPLEMENTED();
}
