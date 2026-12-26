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

#include <ngs/system.h>
#include <util/log.h>

#include <atomic>

#include <util/vector_utils.h>

namespace ngs {
bool deliver_data(const MemState &mem, const std::vector<Voice *> &voice_queue, Voice *source, const uint8_t output_port,
    const VoiceProduct &data_to_deliver) {
    if (!data_to_deliver.data) {
        return false;
    }

    // [vita3k-ngs] routing table is host-side, keyed by the guest voice address
    if (!source->rack || output_port >= MAX_OUTPUT_PORT)
        return false;
    auto table = source->rack->patch_table_for(Ptr<Voice>(source, mem), mem);
    if (!table)
        return false;

    for (auto &patch_ptr : (*table)[output_port]) {
        Patch *patch = patch_ptr.get(mem);

        if (!patch || !patch->is_active())
            continue;

        Voice *dest = patch->dest.get(mem);
        if (!dest || !std::ranges::contains(voice_queue, dest))
            continue;

        auto dest_mutex = dest->mutex();
        if (!dest_mutex)
            continue;
        const std::lock_guard<std::mutex> guard(*dest_mutex);
        dest->inputs.receive(mem, patch, data_to_deliver);
    }

    return true;
}
} // namespace ngs
