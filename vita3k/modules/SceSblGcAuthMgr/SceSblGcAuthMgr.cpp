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

#include <io/io.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <array>
#include <cstdint>
#include <span>

bool verify_npdrm_gc_auth_signature_160(std::span<const uint8_t, 40> signature, std::span<const uint8_t, 20> digest);

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Auth1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Auth2) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Auth3) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Auth4) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Auth5) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160BroadCastDecrypt) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160BroadCastEncrypt) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160GetKeys) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Init) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160Shutdown) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160UniCastDecrypt) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB160UniCastEncrypt) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Auth1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Auth2) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Auth3) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Auth4) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Auth5) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224GetKeys) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Init) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrAdhocBB224Shutdown) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrGetMediaIdType01) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrMsSaveBBCipherFinal) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrMsSaveBBCipherInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrMsSaveBBCipherUpdate) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrMsSaveBBMacFinal) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrMsSaveBBMacInit) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrMsSaveBBMacUpdate) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrPcactActivation) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrPcactGetChallenge) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrPkgVry) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrPsmactCreateC1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrPsmactVerifyR1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrSclkGetData1) {
    return UNIMPLEMENTED();
}

EXPORT(int, _sceSblGcAuthMgrSclkSetData2) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblGcAuthMgrPsmactForDriver_39222A58) {
    return UNIMPLEMENTED();
}

EXPORT(int, SceSblGcAuthMgrPkgForDriver_E459A9A8, Ptr<const uint8_t> hash_ptr, Ptr<const uint8_t> signature_ptr) {
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller || !caller->cpu)
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    if (!hash_ptr || !signature_ptr)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);

    std::array<uint8_t, 20> digest{};
    std::array<uint8_t, 40> signature{};
    if (!read_guest_memory(caller->cpu->mem, hash_ptr.address(), digest.data(), static_cast<uint32_t>(digest.size()))
        || !read_guest_memory(caller->cpu->mem, signature_ptr.address(), signature.data(), static_cast<uint32_t>(signature.size())))
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);

    const bool verified = verify_npdrm_gc_auth_signature_160(
        std::span<const uint8_t, 40>(signature), std::span<const uint8_t, 20>(digest));
    if (!verified)
        LOG_WARN("{}: fixed-160 package signature rejected", export_name);

    return verified ? 0 : RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
}
