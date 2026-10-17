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

#include <mem/functions.h>
#include <mem/ptr.h>
#include <mem/shared_memory.h>
#include <mem/state.h>
#include <mem/util.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
// clang-format off
#include <Windows.h>
#include <Psapi.h>
// clang-format on
#endif

// A two page block with the page after it unmapped
struct GuestCopyTest : testing::Test {
    MemState mem;
    Address block = 0;
    Address end = 0;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        block = alloc(mem, 2 * GUEST_PAGE_SIZE, "block");
        const Address after = alloc(mem, GUEST_PAGE_SIZE, "after");
        ASSERT_EQ(after, block + 2 * GUEST_PAGE_SIZE);
        deallocate(mem, after);
        end = block + 2 * GUEST_PAGE_SIZE;
    }

    void TearDown() override {
        deinit_mem(mem);
    }

    char *host(Address addr) {
        return Ptr<char>(addr).get(mem);
    }
};

TEST_F(GuestCopyTest, secondary_mspace_reports_empty_after_free) {
    Address heap = 0;
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::create, 0, block, 2 * GUEST_PAGE_SIZE, 0, heap), GuestMspaceStatus::success);
    Address result = 0;
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::is_empty, heap, 0, 0, 0, result), GuestMspaceStatus::success);
    EXPECT_EQ(result, 1u);
    Address allocation = 0;
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::malloc, heap, 0, 64, 0, allocation), GuestMspaceStatus::success);
    ASSERT_NE(allocation, 0u);
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::is_empty, heap, 0, 0, 0, result), GuestMspaceStatus::success);
    EXPECT_EQ(result, 0u);
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::free, heap, allocation, 0, 0, result), GuestMspaceStatus::success);
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::is_empty, heap, 0, 0, 0, result), GuestMspaceStatus::success);
    EXPECT_EQ(result, 1u);
    ASSERT_EQ(guest_mspace_op(mem, GuestMspaceOp::destroy, heap, 0, 0, 0, result), GuestMspaceStatus::success);
}

TEST(MemoryProtection, partial_unprotect_preserves_the_next_external_mapping) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    std::vector<uint8_t> storage(4 * size);
    uint8_t *const first = storage.data() + (size - reinterpret_cast<uintptr_t>(storage.data()) % size) % size;
    uint8_t *const second = first + 2 * size;
    ASSERT_TRUE(add_external_mapping(mem, pages, size, first));
    ASSERT_TRUE(add_external_mapping(mem, pages + size, size, second));

    int calls = 0;
    ASSERT_TRUE(add_protect(mem, pages, 2 * size, MemPerm::ReadOnly, [&calls](Address, bool) {
        ++calls;
        return true;
    }));
    remove_protect(mem, pages, size);
    *Ptr<uint8_t>(pages).get(mem) = 1;
    EXPECT_EQ(calls, 0);
    *Ptr<uint8_t>(pages + size).get(mem) = 2;
    EXPECT_EQ(calls, 1);

    EXPECT_TRUE(remove_external_mapping(mem, second, size));
    EXPECT_TRUE(remove_external_mapping(mem, first, size));
    deallocate(mem, pages);
    deinit_mem(mem);
}

TEST(MemoryProtection, writable_external_mapping_changes_alias_generation) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const uint32_t size = mem.host_page_size;
    const Address page = alloc(mem, size, "page", size);
    std::vector<uint8_t> storage(2 * size);
    uint8_t *const external = storage.data() + (size - reinterpret_cast<uintptr_t>(storage.data()) % size) % size;
    const uint64_t before = writable_memory_alias_generation(mem);
    ASSERT_TRUE(map_external_memory(mem, page, size, external, {}, true));
    EXPECT_TRUE(has_writable_memory_alias(mem, page, size));
    const uint64_t mapped = writable_memory_alias_generation(mem);
    EXPECT_NE(mapped, before);

    std::vector<uint8_t> overlay_storage(2 * size);
    uint8_t *const overlay = overlay_storage.data() + (size - reinterpret_cast<uintptr_t>(overlay_storage.data()) % size) % size;
    ASSERT_TRUE(add_external_mapping(mem, page, size, overlay));
    EXPECT_FALSE(remove_external_mapping(mem, external, size));
    EXPECT_TRUE(has_writable_memory_alias(mem, page, size));
    EXPECT_EQ(writable_memory_alias_generation(mem), mapped);
    ASSERT_TRUE(remove_external_mapping(mem, overlay, size));

    ASSERT_TRUE(remove_external_mapping(mem, external, size));
    EXPECT_FALSE(has_writable_memory_alias(mem, page, size));
    EXPECT_NE(writable_memory_alias_generation(mem), mapped);
    deallocate(mem, page);
    deinit_mem(mem);
}

TEST(MemoryProtection, shared_views_remain_independent_when_one_is_unmapped) {
    MemState source;
    MemState client;
    ASSERT_TRUE(init(source, true));
    ASSERT_TRUE(init(client, true));
    const uint32_t size = source.host_page_size;
    const Address source_page = alloc(source, size, "source", size);
    const Address client_page = alloc(client, size, "client", size);
    auto backing = SharedMemory::create(size);
    ASSERT_TRUE(backing);
    std::shared_ptr<SharedMemoryView> source_view(backing->map(true));
    std::shared_ptr<SharedMemoryView> client_view(backing->map(true));
    ASSERT_TRUE(source_view);
    ASSERT_TRUE(client_view);
    ASSERT_TRUE(map_external_memory(source, source_page, size, source_view->data(), source_view, true, true));
    ASSERT_TRUE(map_external_memory(client, client_page, size, client_view->data(), client_view, true));
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION old_backing{};
    ASSERT_TRUE(VirtualQuery(source.memory.get() + source_page, &old_backing, sizeof(old_backing)));
    EXPECT_EQ(old_backing.State, MEM_RESERVE);
    ASSERT_TRUE(VirtualQuery(client.memory.get() + client_page, &old_backing, sizeof(old_backing)));
    EXPECT_EQ(old_backing.State, MEM_COMMIT);
#endif

    std::vector<uint8_t> overlay_storage(2 * size);
    uint8_t *const overlay = overlay_storage.data() + (size - reinterpret_cast<uintptr_t>(overlay_storage.data()) % size) % size;
    EXPECT_FALSE(add_external_mapping(source, source_page, size, overlay));

    int calls = 0;
    ASSERT_TRUE(add_protect(client, client_page, size, MemPerm::ReadOnly, [&calls](Address, bool) {
        ++calls;
        return true;
    }));
    *Ptr<uint8_t>(source_page).get(source) = 42;
    EXPECT_EQ(*Ptr<uint8_t>(client_page).get(client), 42);
    EXPECT_EQ(calls, 0);
    EXPECT_TRUE(has_writable_memory_alias(client, client_page, size));
    *Ptr<uint8_t>(client_page).get(client) = 71;
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(*Ptr<uint8_t>(source_page).get(source), 71);

    ASSERT_TRUE(remove_external_mapping(source, source_view->data(), size));
#ifdef _WIN32
    ASSERT_TRUE(VirtualQuery(source.memory.get() + source_page, &old_backing, sizeof(old_backing)));
    EXPECT_EQ(old_backing.State, MEM_COMMIT);
#endif
    EXPECT_EQ(*Ptr<uint8_t>(source_page).get(source), 71);
    ASSERT_TRUE(add_external_mapping(source, source_page, size, overlay));
    ASSERT_TRUE(remove_external_mapping(source, overlay, size));
    deallocate(source, source_page);
    deinit_mem(source);
    source_view.reset();
    backing.reset();
    *Ptr<uint8_t>(client_page).get(client) = 99;
    EXPECT_EQ(*Ptr<uint8_t>(client_page).get(client), 99);
    ASSERT_TRUE(remove_external_mapping(client, client_view->data(), size));
    deallocate(client, client_page);
    deinit_mem(client);
}

TEST(MemoryProtection, copy_on_write_views_remain_private_after_protection) {
    MemState source;
    MemState client;
    ASSERT_TRUE(init(source, true));
    ASSERT_TRUE(init(client, true));
    const uint32_t page_size = source.host_page_size;
    const uint32_t size = 2 * page_size;
    const Address source_address = alloc(source, size, "source", page_size);
    const Address client_address = alloc(client, size, "client", page_size);
    ASSERT_NE(source_address, 0u);
    ASSERT_NE(client_address, 0u);
    auto backing = SharedMemory::create(size);
    ASSERT_TRUE(backing);
    auto initializer = backing->map(true);
    ASSERT_TRUE(initializer);
    initializer->data()[0] = 1;
    initializer->data()[page_size] = 2;
    initializer.reset();
    std::shared_ptr<SharedMemoryView> source_view(backing->map(true, true));
    std::shared_ptr<SharedMemoryView> client_view(backing->map(true, true));
    ASSERT_TRUE(source_view);
    ASSERT_TRUE(client_view);
    ASSERT_TRUE(map_external_memory(source, source_address, size, source_view->data(), source_view, true, true, true));
    ASSERT_TRUE(map_external_memory(client, client_address, size, client_view->data(), client_view, true, true, true));
    EXPECT_EQ(*Ptr<uint8_t>(source_address).get(source), 1);
    EXPECT_EQ(*Ptr<uint8_t>(client_address).get(client), 1);
    EXPECT_EQ(*Ptr<uint8_t>(source_address + page_size).get(source), 2);
    EXPECT_EQ(*Ptr<uint8_t>(client_address + page_size).get(client), 2);
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION old_backing{};
    ASSERT_TRUE(VirtualQuery(source.memory.get() + source_address, &old_backing, sizeof(old_backing)));
    EXPECT_EQ(old_backing.State, MEM_RESERVE);
    ASSERT_TRUE(VirtualQuery(client.memory.get() + client_address, &old_backing, sizeof(old_backing)));
    EXPECT_EQ(old_backing.State, MEM_RESERVE);
    PSAPI_WORKING_SET_EX_INFORMATION pages[2]{};
    pages[0].VirtualAddress = Ptr<uint8_t>(source_address + page_size).get(source);
    pages[1].VirtualAddress = Ptr<uint8_t>(client_address + page_size).get(client);
    ASSERT_TRUE(K32QueryWorkingSetEx(GetCurrentProcess(), pages, sizeof(pages)));
    ASSERT_TRUE(pages[0].VirtualAttributes.Valid);
    ASSERT_TRUE(pages[1].VirtualAttributes.Valid);
    EXPECT_TRUE(pages[0].VirtualAttributes.Shared);
    EXPECT_TRUE(pages[1].VirtualAttributes.Shared);
#endif

    int calls = 0;
    ASSERT_TRUE(add_protect(client, client_address, page_size, MemPerm::ReadOnly, [&calls](Address, bool) {
        ++calls;
        return true;
    }));
    *Ptr<uint8_t>(source_address).get(source) = 3;
    EXPECT_EQ(*Ptr<uint8_t>(client_address).get(client), 1);
    *Ptr<uint8_t>(client_address).get(client) = 4;
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(*Ptr<uint8_t>(source_address).get(source), 3);
#ifdef _WIN32
    pages[0].VirtualAddress = Ptr<uint8_t>(source_address).get(source);
    pages[1].VirtualAddress = Ptr<uint8_t>(client_address).get(client);
    ASSERT_TRUE(K32QueryWorkingSetEx(GetCurrentProcess(), pages, sizeof(pages)));
    ASSERT_TRUE(pages[0].VirtualAttributes.Valid);
    ASSERT_TRUE(pages[1].VirtualAttributes.Valid);
    EXPECT_FALSE(pages[0].VirtualAttributes.Shared);
    EXPECT_FALSE(pages[1].VirtualAttributes.Shared);
#endif
    ASSERT_TRUE(add_protect(client, client_address, page_size, MemPerm::None, [](Address, bool) { return true; }));
    remove_protect(client, client_address, page_size);
    *Ptr<uint8_t>(client_address).get(client) = 7;
    EXPECT_EQ(*Ptr<uint8_t>(source_address).get(source), 3);

    ASSERT_TRUE(add_protect(client, client_address + page_size, page_size, MemPerm::None, [](Address, bool) { return true; }));
    remove_protect(client, client_address + page_size, page_size);
    *Ptr<uint8_t>(client_address + page_size).get(client) = 5;
    EXPECT_EQ(*Ptr<uint8_t>(source_address + page_size).get(source), 2);
    *Ptr<uint8_t>(source_address + page_size).get(source) = 6;
    EXPECT_EQ(*Ptr<uint8_t>(client_address + page_size).get(client), 5);

    ASSERT_TRUE(add_protect(client, client_address, size, MemPerm::None, [](Address, bool) { return true; }));
    ASSERT_TRUE(remove_external_mapping(source, source_view->data(), size));
    ASSERT_TRUE(remove_external_mapping(client, client_view->data(), size));
#ifdef _WIN32
    ASSERT_TRUE(VirtualQuery(client.memory.get() + client_address, &old_backing, sizeof(old_backing)));
    EXPECT_EQ(old_backing.State, MEM_COMMIT);
#endif
    EXPECT_EQ(*Ptr<uint8_t>(client_address).get(client), 7);
    EXPECT_EQ(*Ptr<uint8_t>(client_address + page_size).get(client), 5);
    deallocate(source, source_address);
    deallocate(client, client_address);
    deinit_mem(source);
    deinit_mem(client);
}

TEST(MemoryProtection, adjacent_copy_on_write_and_shared_views_keep_their_modes) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const uint32_t size = mem.host_page_size;
    const Address address = alloc(mem, 2 * size, "adjacent views", size);
    ASSERT_NE(address, 0u);
    const auto copy_backing = SharedMemory::create(size);
    const auto shared_backing = SharedMemory::create(size);
    ASSERT_TRUE(copy_backing);
    ASSERT_TRUE(shared_backing);
    std::shared_ptr<SharedMemoryView> private_view(copy_backing->map(true, true));
    std::shared_ptr<SharedMemoryView> shared_view(shared_backing->map(true));
    const auto copy_observer = copy_backing->map(true);
    const auto shared_observer = shared_backing->map(true);
    ASSERT_TRUE(private_view);
    ASSERT_TRUE(shared_view);
    ASSERT_TRUE(copy_observer);
    ASSERT_TRUE(shared_observer);
    ASSERT_TRUE(map_external_memory(mem, address, size, private_view->data(), private_view, true, true, true));
    ASSERT_TRUE(map_external_memory(mem, address + size, size, shared_view->data(), shared_view, true, true));
    ASSERT_TRUE(add_protect(mem, address, 2 * size, MemPerm::None, [](Address, bool) { return true; }));
    remove_protect(mem, address, 2 * size);
    *Ptr<uint8_t>(address).get(mem) = 11;
    *Ptr<uint8_t>(address + size).get(mem) = 22;
    EXPECT_EQ(copy_observer->data()[0], 0);
    EXPECT_EQ(shared_observer->data()[0], 22);
    ASSERT_TRUE(remove_external_mapping(mem, shared_view->data(), size));
    ASSERT_TRUE(remove_external_mapping(mem, private_view->data(), size));
    deallocate(mem, address);
    deinit_mem(mem);
}

TEST_F(GuestCopyTest, string_ends_on_the_last_mapped_byte) {
    std::strcpy(host(end - 4), "abc");
    char copy[0x20];
    EXPECT_EQ(strncpy_from_guest(mem, copy, end - 4, sizeof(copy)), 3);
    EXPECT_STREQ(copy, "abc");
}

TEST_F(GuestCopyTest, string_crosses_a_page) {
    std::memcpy(host(block + GUEST_PAGE_SIZE - 3), "abcdef", 7);
    char copy[0x20];
    EXPECT_EQ(strncpy_from_guest(mem, copy, block + GUEST_PAGE_SIZE - 3, sizeof(copy)), 6);
    EXPECT_STREQ(copy, "abcdef");
}

TEST_F(GuestCopyTest, string_runs_into_an_unmapped_page) {
    std::memset(host(end - 4), 'a', 4);
    char copy[0x20];
    EXPECT_EQ(strncpy_from_guest(mem, copy, end - 4, sizeof(copy)), -1);
}

TEST_F(GuestCopyTest, string_without_a_terminator_in_max) {
    std::memset(host(block), 'a', 16);
    char copy[8];
    EXPECT_EQ(strncpy_from_guest(mem, copy, block, sizeof(copy)), 8);
    EXPECT_EQ(std::memcmp(copy, "aaaaaaaa", 8), 0);
}

TEST_F(GuestCopyTest, string_in_the_null_pages) {
    char copy[8];
    EXPECT_EQ(strncpy_from_guest(mem, copy, 0x10, sizeof(copy)), -1);
}

TEST_F(GuestCopyTest, copy_from_guest_needs_every_byte) {
    std::memset(host(end - 8), 0x55, 8);
    char copy[16];
    std::memset(copy, 0, sizeof(copy));
    EXPECT_FALSE(copy_from_guest(mem, copy, end - 8, sizeof(copy)));
    EXPECT_EQ(copy[0], 0);
    EXPECT_TRUE(copy_from_guest(mem, copy, end - 8, 8));
    EXPECT_EQ(copy[7], 0x55);
}

TEST_F(GuestCopyTest, copy_to_guest_writes_up_to_the_unmapped_page) {
    char data[16];
    std::memset(data, 0x66, sizeof(data));
    EXPECT_FALSE(copy_to_guest(mem, end - 8, data, sizeof(data)));
    EXPECT_EQ(host(end - 1)[0], 0x66);
    EXPECT_TRUE(copy_to_guest(mem, block + GUEST_PAGE_SIZE - 4, data, 8));
    EXPECT_EQ(host(block + GUEST_PAGE_SIZE + 3)[0], 0x66);
}

TEST_F(GuestCopyTest, unmapped_pages_keep_their_contents) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, size, "pages", size);
    const uint32_t value = 0x12345678;
    ASSERT_TRUE(copy_to_guest(mem, pages, &value, sizeof(value)));

    unmap_from_guest(mem, pages, size);
    EXPECT_FALSE(is_valid_addr_len(mem, pages, size));
    EXPECT_FALSE(copy_to_guest(mem, pages, &value, sizeof(value)));

    map_to_guest(mem, pages, size, MemPerm::ReadWrite);
    uint32_t read = 0;
    EXPECT_TRUE(copy_from_guest(mem, &read, pages, sizeof(read)));
    EXPECT_EQ(read, value);
    deallocate(mem, pages);
}

TEST(MemoryProtection, protection_crosses_into_external_mapping) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    std::vector<uint8_t> storage(2 * size);
    uint8_t *const external = storage.data() + (size - reinterpret_cast<uintptr_t>(storage.data()) % size) % size;
    ASSERT_TRUE(add_external_mapping(mem, pages + size, size, external));

    int calls = 0;
    ASSERT_TRUE(add_protect(mem, pages, 2 * size, MemPerm::ReadOnly, [&calls](Address, bool) {
        ++calls;
        return true;
    }));
    *Ptr<uint8_t>(pages + size).get(mem) = 1;
    EXPECT_EQ(calls, 1);
    *Ptr<uint8_t>(pages).get(mem) = 2;
    EXPECT_EQ(calls, 1);

    remove_protect(mem, pages, 2 * size);
    EXPECT_TRUE(remove_external_mapping(mem, external, size));
    deallocate(mem, pages);
    deinit_mem(mem);
}

TEST(MemoryProtection, protection_crosses_out_of_external_mapping) {
    MemState mem;
    ASSERT_TRUE(init(mem, true));
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    std::vector<uint8_t> storage(2 * size);
    uint8_t *const external = storage.data() + (size - reinterpret_cast<uintptr_t>(storage.data()) % size) % size;
    ASSERT_TRUE(add_external_mapping(mem, pages, size, external));

    int calls = 0;
    ASSERT_TRUE(add_protect(mem, pages, 2 * size, MemPerm::ReadOnly, [&calls](Address, bool) {
        ++calls;
        return true;
    }));
    *Ptr<uint8_t>(pages + size).get(mem) = 1;
    EXPECT_EQ(calls, 1);
    *Ptr<uint8_t>(pages).get(mem) = 2;
    EXPECT_EQ(calls, 1);

    remove_protect(mem, pages, 2 * size);
    EXPECT_TRUE(remove_external_mapping(mem, external, size));
    deallocate(mem, pages);
    deinit_mem(mem);
}

TEST_F(GuestCopyTest, allocation_is_not_mapped_until_asked) {
    const Address pages = allocate(mem, block, 0 - block, GUEST_PAGE_SIZE, 0, "pages");
    ASSERT_NE(pages, 0U);
    EXPECT_FALSE(is_valid_addr(mem, pages));
    map_to_guest(mem, pages, GUEST_PAGE_SIZE, MemPerm::ReadWrite);
    EXPECT_TRUE(is_valid_addr_len(mem, pages, GUEST_PAGE_SIZE));
    deallocate(mem, pages);
    EXPECT_FALSE(is_valid_addr(mem, pages));
}

TEST_F(GuestCopyTest, allocate_at_refuses_a_size_past_the_address_space) {
    EXPECT_EQ(allocate_at(mem, 0x90000002, 0xFFFFFFFF, "wraps"), 0u);
    EXPECT_EQ(allocate_at(mem, 0xFFFFF000, 2 * GUEST_PAGE_SIZE, "past the end"), 0u);
    const Address last = allocate_at(mem, 0xFFFFF000, GUEST_PAGE_SIZE, "last page");
    EXPECT_EQ(last, 0xFFFFF000u);
    deallocate(mem, last);
}

TEST_F(GuestCopyTest, read_only_pages_take_no_copy_to_guest) {
    const Address pages = allocate(mem, block, 0 - block, GUEST_PAGE_SIZE, 0, "pages");
    map_to_guest(mem, pages, GUEST_PAGE_SIZE, MemPerm::ReadOnly);
    EXPECT_TRUE(is_valid_addr_len(mem, pages, GUEST_PAGE_SIZE));
    EXPECT_FALSE(is_writable_addr_len(mem, pages, GUEST_PAGE_SIZE));

    const uint32_t value = 0x12345678;
    EXPECT_FALSE(copy_to_guest(mem, pages, &value, sizeof(value)));
    uint32_t read = 1;
    EXPECT_TRUE(copy_from_guest(mem, &read, pages, sizeof(read)));
    EXPECT_EQ(read, 0U);
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, a_protection_holds_again_after_a_remap) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    const Address tracked = pages + size;
    bool called = false;
    ASSERT_TRUE(add_protect(mem, tracked, size, MemPerm::ReadOnly, [&called](Address, bool write) {
        called = write;
        return true;
    }));

    unmap_from_guest(mem, pages, 2 * size);
    EXPECT_FALSE(called);

    map_to_guest(mem, pages, 2 * size, MemPerm::ReadWrite);
    // The page with no protection is open again
    *host(pages) = 1;
    EXPECT_FALSE(called);
    EXPECT_TRUE(is_protecting(mem, tracked));
    // A store to the tracked page faults and runs the callback
    *host(tracked) = 1;
    EXPECT_TRUE(called);
    EXPECT_FALSE(is_protecting(mem, tracked));
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, write_guest_ends_a_protection_like_a_store) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    bool written = false;
    ASSERT_TRUE(add_protect(mem, pages, size, MemPerm::ReadOnly, [&written](Address, bool write) {
        written = write;
        return true;
    }));

    // A read goes through a protection that only holds stores back
    uint32_t value = 1;
    EXPECT_TRUE(read_guest(mem, &value, pages + size - 2, sizeof(value)));
    EXPECT_EQ(value, 0u);
    EXPECT_TRUE(is_protecting(mem, pages));

    value = 0x12345678;
    EXPECT_TRUE(write_guest(mem, pages + size - 2, &value, sizeof(value)));
    EXPECT_TRUE(written);
    EXPECT_FALSE(is_protecting(mem, pages));
    value = 0;
    EXPECT_TRUE(read_guest(mem, &value, pages + size - 2, sizeof(value)));
    EXPECT_EQ(value, 0x12345678u);
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, read_guest_ends_a_protection_with_no_access_like_a_load) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, size, "pages", size);
    int loads = 0;
    int resolved = 0;
    const ProtectCallback callback = [&loads](Address, bool write) {
        loads += !write;
        return true;
    };
    // The resolve callback runs with no lock held, so it may call into mem
    const ProtectResolveCallback resolve = [&](Address, bool) {
        resolved += !is_protecting(mem, pages);
    };
    ASSERT_TRUE(add_protect(mem, pages, size, MemPerm::None, callback, resolve));

    uint32_t value = 1;
    EXPECT_TRUE(read_guest(mem, &value, pages, sizeof(value)));
    EXPECT_EQ(value, 0u);
    EXPECT_EQ(loads, 1);
    EXPECT_EQ(resolved, 1);
    EXPECT_FALSE(is_protecting(mem, pages));
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, read_guest_and_write_guest_refuse_what_is_not_mapped_to_the_guest) {
    const Address pages = allocate(mem, 0x90000000, 0x100000, 2 * GUEST_PAGE_SIZE, 0, "pages");
    ASSERT_NE(pages, 0u);
    uint32_t value = 0;
    EXPECT_FALSE(read_guest(mem, &value, pages, sizeof(value)));
    map_to_guest(mem, pages, GUEST_PAGE_SIZE, MemPerm::ReadOnly);
    EXPECT_TRUE(read_guest(mem, &value, pages, sizeof(value)));
    // A host tool writes what the guest may only read
    value = 0x12345678;
    EXPECT_TRUE(write_guest(mem, pages, &value, sizeof(value)));
    value = 0;
    EXPECT_TRUE(read_guest(mem, &value, pages, sizeof(value)));
    EXPECT_EQ(value, 0x12345678u);
    // Not across the end of what is mapped, and not the null pages
    EXPECT_FALSE(read_guest(mem, &value, pages + GUEST_PAGE_SIZE - 2, sizeof(value)));
    EXPECT_FALSE(write_guest(mem, pages + GUEST_PAGE_SIZE - 2, &value, sizeof(value)));
    EXPECT_FALSE(read_guest(mem, &value, 0x20, sizeof(value)));
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, next_allocation_walks_the_allocations_in_address_order) {
    // Nothing in a memory state with no memory, like the one of no running game
    MemState no_memory;
    MemAllocation none;
    EXPECT_FALSE(next_allocation(no_memory, 0, none));

    const Address first = allocate_at(mem, 0x90000000, 2 * GUEST_PAGE_SIZE, "first");
    const Address second = allocate_at(mem, 0x90004000, GUEST_PAGE_SIZE, "second");
    ASSERT_NE(first, 0u);
    ASSERT_NE(second, 0u);

    MemAllocation allocation;
    ASSERT_TRUE(next_allocation(mem, first, allocation));
    EXPECT_EQ(allocation.address, first);
    EXPECT_EQ(allocation.size, 2 * GUEST_PAGE_SIZE);
    // Past its start the next one comes
    ASSERT_TRUE(next_allocation(mem, first + 1, allocation));
    EXPECT_EQ(allocation.address, second);
    EXPECT_EQ(allocation.size, GUEST_PAGE_SIZE);
    EXPECT_FALSE(next_allocation(mem, second + GUEST_PAGE_SIZE, allocation));
    deallocate(mem, second);
    deallocate(mem, first);
}

TEST_F(GuestCopyTest, remove_protect_keeps_the_parts_outside_the_range) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 3 * size, "pages", size);
    int calls = 0;
    ASSERT_TRUE(add_protect(mem, pages, 3 * size, MemPerm::ReadOnly, [&calls](Address, bool) {
        calls++;
        return true;
    }));

    remove_protect(mem, pages + size, size);
    EXPECT_TRUE(is_protecting(mem, pages));
    EXPECT_FALSE(is_protecting(mem, pages + size));
    EXPECT_TRUE(is_protecting(mem, pages + 2 * size));
    // The middle page is open and its store runs no callback
    *host(pages + size) = 1;
    EXPECT_EQ(calls, 0);

    // A store to each part left faults and ends only that part
    *host(pages) = 1;
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(is_protecting(mem, pages + 2 * size));
    *host(pages + 2 * size) = 1;
    EXPECT_EQ(calls, 2);
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, remove_protect_keeps_each_callback_once_in_each_part) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 3 * size, "pages", size);
    int calls = 0;
    // Protect all of it and open the middle again and again, like an app that toggles a page
    constexpr int cycles = 10;
    for (int cycle = 0; cycle < cycles; cycle++) {
        ASSERT_TRUE(add_protect(mem, pages, 3 * size, MemPerm::ReadOnly, [&calls](Address, bool) {
            calls++;
            return true;
        }));
        remove_protect(mem, pages + size, size);
    }

    // Each protection is in the first part once
    *host(pages) = 1;
    EXPECT_EQ(calls, cycles);
    *host(pages + 2 * size) = 1;
    EXPECT_EQ(calls, 2 * cycles);
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, remove_protect_keeps_a_protection_that_starts_inside_a_page) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    int calls = 0;
    // The last byte of the first page and the first byte of the second one
    ASSERT_TRUE(add_protect(mem, pages + size - 1, 2, MemPerm::ReadOnly, [&calls](Address, bool) {
        calls++;
        return true;
    }));

    remove_protect(mem, pages, size);
    EXPECT_FALSE(is_protecting(mem, pages + size - 1));
    EXPECT_TRUE(is_protecting(mem, pages + size));
    *host(pages + size - 1) = 1;
    EXPECT_EQ(calls, 0);
    // The second page still has the callback
    *host(pages + size) = 1;
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(is_protecting(mem, pages + size));
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, remove_external_mapping_keeps_the_protections_outside_it) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 3 * size, "pages", size);
    int calls = 0;
    ASSERT_TRUE(add_protect(mem, pages, 3 * size, MemPerm::ReadOnly, [&calls](Address, bool) {
        calls++;
        return true;
    }));

    remove_external_mapping(mem, reinterpret_cast<uint8_t *>(host(pages + size)), size);
    EXPECT_TRUE(is_protecting(mem, pages));
    EXPECT_FALSE(is_protecting(mem, pages + size));
    EXPECT_TRUE(is_protecting(mem, pages + 2 * size));
    *host(pages + size) = 1;
    EXPECT_EQ(calls, 0);
    // The pages around the mapping still have the callback
    *host(pages) = 1;
    *host(pages + 2 * size) = 1;
    EXPECT_EQ(calls, 2);
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, the_end_of_a_protection_keeps_unmapped_pages_closed) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    ASSERT_TRUE(add_protect(mem, pages, 2 * size, MemPerm::ReadOnly, [](Address, bool) { return true; }));
    unmap_from_guest(mem, pages + size, size);

    // A write to the first page ends the protection of both
    notify_write_access(reinterpret_cast<uint8_t *>(host(pages)));
    EXPECT_FALSE(is_protecting(mem, pages + size));
    EXPECT_DEATH_IF_SUPPORTED(*host(pages + size) = 1, "");

    // A new protection of the first page doesn't open the second either
    ASSERT_TRUE(add_protect(mem, pages, size, MemPerm::ReadOnly, [](Address, bool) { return true; }));
    EXPECT_DEATH_IF_SUPPORTED(*host(pages + size) = 1, "");
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, a_protection_rounded_over_another_merges_with_it) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    int calls = 0;
    const auto count = [&calls](Address, bool) {
        calls++;
        return true;
    };
    ASSERT_TRUE(add_protect(mem, pages + size, size, MemPerm::ReadOnly, count));
    // Two bytes, rounded out to both pages
    ASSERT_TRUE(add_protect(mem, pages + size - 1, 2, MemPerm::ReadOnly, count));

    // One store ends both, since they are one protection now
    *host(pages + size) = 1;
    EXPECT_EQ(calls, 2);
    EXPECT_FALSE(is_protecting(mem, pages));
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, an_empty_protection_protects_nothing) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, 2 * size, "pages", size);
    int empty_calls = 0;
    const auto count_empty = [&empty_calls](Address, bool) {
        empty_calls++;
        return true;
    };
    int calls = 0;
    const auto count = [&calls](Address, bool) {
        calls++;
        return true;
    };
    // No bytes, one inside a page and one at the start of the next
    ASSERT_TRUE(add_protect(mem, pages + 1, 0, MemPerm::None, count_empty));
    ASSERT_TRUE(add_protect(mem, pages + size, 0, MemPerm::None, count_empty));
    EXPECT_FALSE(is_protecting(mem, pages));
    ASSERT_TRUE(add_protect(mem, pages + size, size, MemPerm::ReadOnly, count));

    *host(pages) = 1;
    *host(pages + size) = 1;
    EXPECT_EQ(empty_calls, 0);
    EXPECT_EQ(calls, 1);
    deallocate(mem, pages);
}

TEST_F(GuestCopyTest, the_null_pages_are_no_guest_memory) {
    EXPECT_FALSE(is_valid_addr(mem, 4));
    EXPECT_DEATH_IF_SUPPORTED(*host(4) = 1, "");
}

TEST_F(GuestCopyTest, notify_write_access_runs_protection_callback_before_preserving_byte) {
    auto *const byte = reinterpret_cast<uint8_t *>(host(block));
    *byte = 0x89;
    bool callback_called = false;
    bool callback_was_write = false;
    ASSERT_TRUE(add_protect(mem, block, GUEST_PAGE_SIZE, MemPerm::None,
        [&](Address, bool write) {
            callback_called = true;
            callback_was_write = write;
            return true;
        }));

    notify_write_access(byte);
    EXPECT_TRUE(callback_called);
    EXPECT_TRUE(callback_was_write);
    EXPECT_FALSE(is_protecting(mem, block));

    const uint8_t value = *byte;
    *byte = value;
    EXPECT_EQ(*byte, 0x89);
}

// The same block in page table mode, with its second page backed by other host memory
struct SplitBackingTest : testing::Test {
    MemState mem;
    Address block = 0;
    Address second = 0;
    std::array<uint8_t, GUEST_PAGE_SIZE> other{};

    void SetUp() override {
        ASSERT_TRUE(init(mem, true));
        block = alloc(mem, 2 * GUEST_PAGE_SIZE, "block");
        second = block + GUEST_PAGE_SIZE;
        // A table entry is the host base the guest address is added to
        mem.page_table[second / GUEST_PAGE_SIZE] = reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(other.data()) - second);
    }

    void TearDown() override {
        deinit_mem(mem);
    }

    uint8_t *host(Address addr) {
        return Ptr<uint8_t>(addr).get(mem);
    }
};

TEST_F(SplitBackingTest, run_ends_at_the_other_memory) {
    EXPECT_EQ(host_run_len(mem, block, 2 * GUEST_PAGE_SIZE), GUEST_PAGE_SIZE);
    EXPECT_EQ(host_run_len(mem, block + 16, 2 * GUEST_PAGE_SIZE - 16), GUEST_PAGE_SIZE - 16);
    EXPECT_EQ(host_run_len(mem, second, GUEST_PAGE_SIZE), GUEST_PAGE_SIZE);
    EXPECT_EQ(host_run_len(mem, block, 8), 8u);
}

TEST_F(SplitBackingTest, copies_across_the_boundary) {
    const std::array<uint8_t, 8> data = { 1, 2, 3, 4, 5, 6, 7, 8 };
    EXPECT_TRUE(copy_to_guest(mem, second - 4, data.data(), data.size()));
    EXPECT_EQ(host(second - 1)[0], 4);
    EXPECT_EQ(other[0], 5);
    EXPECT_EQ(other[3], 8);
    std::array<uint8_t, 8> back{};
    EXPECT_TRUE(copy_from_guest(mem, back.data(), second - 4, back.size()));
    EXPECT_EQ(back, data);
}

TEST_F(SplitBackingTest, string_across_the_boundary) {
    std::memcpy(host(second - 3), "abc", 3);
    std::memcpy(other.data(), "def", 4);
    char copy[0x20];
    EXPECT_EQ(strncpy_from_guest(mem, copy, second - 3, sizeof(copy)), 6);
    EXPECT_STREQ(copy, "abcdef");
}

TEST_F(SplitBackingTest, an_external_mapping_takes_the_memory_and_gives_it_back) {
    const uint32_t size = mem.host_page_size;
    const Address pages = alloc(mem, size, "pages", size);
    std::vector<uint8_t> storage(2 * size);
    // The first host page boundary in it
    uint8_t *const external = storage.data() + (size - reinterpret_cast<uintptr_t>(storage.data()) % size) % size;
    uint32_t value = 0x12345678;
    ASSERT_TRUE(write_guest(mem, pages, &value, sizeof(value)));

    // The mapping starts with what the pages had and takes what is written from then on
    add_external_mapping(mem, pages, size, external);
    EXPECT_EQ(std::memcmp(external, &value, sizeof(value)), 0);
    value = 0x9ABCDEF0;
    ASSERT_TRUE(write_guest(mem, pages, &value, sizeof(value)));
    EXPECT_EQ(std::memcmp(external, &value, sizeof(value)), 0);

    // The pages have it once the mapping is gone
    remove_external_mapping(mem, external, size);
    value = 0;
    EXPECT_TRUE(read_guest(mem, &value, pages, sizeof(value)));
    EXPECT_EQ(value, 0x9ABCDEF0u);
    EXPECT_EQ(std::memcmp(host(pages), &value, sizeof(value)), 0);
    deallocate(mem, pages);
}
