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

#include <renderer/functions.h>
#include <renderer/vulkan/functions.h>

#include <gxm/functions.h>
#include <renderer/vulkan/gxm_to_vulkan.h>
#ifdef __APPLE__
#include <renderer/vulkan/triangle_fan.h>
#endif

#include <config/state.h>
#include <spdlog/fmt/bin_to_hex.h>

#include <util/log.h>

#include <cmath>

namespace renderer::vulkan {

void set_uniform_buffer(VKContext &context, MemState &mem, const ShaderProgram *program, const bool vertex_shader, const int block_num, const int size, Ptr<uint8_t> data) {
    auto offset = program->uniform_buffer_data_offsets.at(block_num);
    if (offset == static_cast<std::uint32_t>(-1)) {
        return;
    }

    const uint32_t data_size_upload = std::min<uint32_t>(size, program->uniform_buffer_sizes.at(block_num) * 4);
    if (context.state.features.enable_memory_mapping) {
        if (context.state.mapping_method == MappingMethod::DoubleBuffer) {
            // we must always cover everything as some small part of the buffer may get changed only
            context.state.buffer_trapping.access_buffer(data.address(), data_size_upload, mem, false, true);
        }

        const uint64_t buffer_address = context.state.get_matching_device_address(mem, data.address());
        if (vertex_shader) {
            context.curr_vert_ublock.set_buffer_address(block_num, buffer_address);
        } else {
            context.curr_frag_ublock.set_buffer_address(block_num, buffer_address);
        }
    } else {
        const uint32_t offset_start_upload = offset * 4;

        if (vertex_shader) {
            if (!context.vertex_uniform_storage_allocated) {
                // Allocate a region for it. Don't worry though, when the shader program is changed
                context.vertex_uniform_stream_ring_buffer.allocate(program->max_total_uniform_buffer_storage * 4);
                context.vertex_uniform_storage_allocated = true;
            }

            context.vertex_uniform_stream_ring_buffer.copy(context.prerender_cmd, data_size_upload, data.get(mem), offset_start_upload);
        } else {
            if (!context.fragment_uniform_storage_allocated) {
                // Allocate a region for it. Don't worry though, when the shader program is changed
                context.fragment_uniform_stream_ring_buffer.allocate(program->max_total_uniform_buffer_storage * 4);
                context.fragment_uniform_storage_allocated = true;
            }

            context.fragment_uniform_stream_ring_buffer.copy(context.prerender_cmd, data_size_upload, data.get(mem), offset_start_upload);
        }
    }
}

void mid_scene_flush(VKContext &context, const SceGxmNotification notification) {
    // two cases :
    // notification.addr is 0: this means that the mid scene flush must be used as a barrier in the renderpass
    // notification.addr is not 0: this means the app is waiting for this part to be finished to re-use the resources

    // Note: however, when testing, the barrier inside a pipeline does not work (or not entirely, depending on the GPU)
    // maybe because I'm writing using buffer device addresses, not sure...
    // so for the time being always restart the render pass
    // const bool restart_render_pass = notification.address.address() != 0;
    const bool restart_render_pass = true;

    if (restart_render_pass && context.in_renderpass)
        context.stop_render_pass();

    // in case there is no notification, this will happen in the render pass
    vk::MemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eVertexAttributeRead,
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eVertexShader, vk::PipelineStageFlagBits::eVertexInput,
        vk::DependencyFlags(), barrier, {}, {});

    if (restart_render_pass) {
        // a notification waits for this part of the scene
        context.stop_recording(notification.address.address() != 0);
        context.start_recording();
    }
}

static uint32_t attribute_byte_size(const SceGxmVertexAttribute &attribute) {
    return gxm::attribute_format_size(static_cast<SceGxmAttributeFormat>(attribute.format)) * attribute.componentCount;
}

// the size of one component as the pipeline fetches it, see get_vertex_input_state
static uint32_t attribute_component_size(const SceGxmVertexAttribute &attribute, const shader::usse::AttributeInformation &info) {
    if (!info.regformat)
        return gxm::attribute_format_size(static_cast<SceGxmAttributeFormat>(attribute.format));

    switch (info.gxm_type) {
    case SCE_GXM_PARAMETER_TYPE_U8:
    case SCE_GXM_PARAMETER_TYPE_S8:
    case SCE_GXM_PARAMETER_TYPE_C10:
        return 1;
    case SCE_GXM_PARAMETER_TYPE_U16:
    case SCE_GXM_PARAMETER_TYPE_S16:
    case SCE_GXM_PARAMETER_TYPE_F16:
        return 2;
    default:
        return 4;
    }
}

// the bytes of a vertex the pipeline reads for an attribute: a matrix input is fetched as several vec4
// from the shader's component count, which can be larger than the one of the descriptor
static uint32_t attribute_fetch_size(const SceGxmVertexAttribute &attribute, const shader::usse::AttributeInformation &info) {
    uint32_t size = attribute_byte_size(attribute);
    if (info.regformat) {
        uint32_t component_count = info.component_count;
        if (info.gxm_type == SCE_GXM_PARAMETER_TYPE_C10)
            component_count = (component_count * 10 + 7) / 8;
        const uint32_t component_size = attribute_component_size(attribute, info);
        const uint32_t fetched = component_count > 4 ? (component_count + 3) / 4 * 4 * component_size : component_count * component_size;
        size = std::max(size, fetched);
    }
    return size;
}

bool get_repacked_stream_layout(const SceGxmVertexProgram &program, uint32_t stream_index, std::vector<uint32_t> &offsets, uint32_t &stride) {
    const VertexProgram *vkvert = program.renderer_data.get();
    const uint32_t src_stride = program.streams[stream_index].stride;
    // a stream with a stride of 0 repeats its first element, which a repacked stream would not
    if (src_stride == 0)
        return false;
#ifdef __APPLE__
    // Metal also needs strides to be multiples of 4
    bool aligned = src_stride % 4 == 0;
#else
    bool aligned = true;
#endif
    bool used = false;
    for (const SceGxmVertexAttribute &attribute : program.attributes) {
        if (attribute.streamIndex != stream_index || !vkvert->attribute_infos.contains(attribute.regIndex))
            continue;

        used = true;
        const shader::usse::AttributeInformation &info = vkvert->attribute_infos.at(attribute.regIndex);
        const uint32_t component_size = attribute_component_size(attribute, info);
        if (component_size > 1 && (attribute.offset % component_size != 0 || src_stride % component_size != 0))
            aligned = false;
    }
    if (!used || aligned)
        return false;

    offsets.assign(program.attributes.size(), 0);
    stride = 0;
    for (size_t i = 0; i < program.attributes.size(); i++) {
        const SceGxmVertexAttribute &attribute = program.attributes[i];
        if (attribute.streamIndex != stream_index || !vkvert->attribute_infos.contains(attribute.regIndex))
            continue;
        offsets[i] = stride;
        // room for an rgb attribute fetched as rgba
        stride += align(attribute_fetch_size(attribute, vkvert->attribute_infos.at(attribute.regIndex)), 4) + 4;
    }
    return true;
}

static bool has_repacked_stream(const SceGxmVertexProgram &program) {
    std::vector<uint32_t> offsets;
    uint32_t stride;
    for (uint32_t stream_index = 0; stream_index < program.streams.size() && stream_index < SCE_GXM_MAX_VERTEX_STREAMS; stream_index++) {
        if (get_repacked_stream_layout(program, stream_index, offsets, stride))
            return true;
    }
    return false;
}

static std::vector<uint8_t> repack_stream(const SceGxmVertexProgram &program, uint32_t stream_index, const uint8_t *src, uint32_t src_size, const std::vector<uint32_t> &offsets, uint32_t stride) {
    const VertexProgram *vkvert = program.renderer_data.get();
    const uint32_t src_stride = program.streams[stream_index].stride;
    const uint32_t vertex_count = (src_size + src_stride - 1) / src_stride;

    std::vector<uint8_t> dst(static_cast<size_t>(vertex_count) * stride, 0);
    for (size_t i = 0; i < program.attributes.size(); i++) {
        const SceGxmVertexAttribute &attribute = program.attributes[i];
        if (attribute.streamIndex != stream_index || !vkvert->attribute_infos.contains(attribute.regIndex))
            continue;
        const uint32_t size = attribute_fetch_size(attribute, vkvert->attribute_infos.at(attribute.regIndex));
        for (uint32_t v = 0; v < vertex_count; v++) {
            const uint32_t src_offset = v * src_stride + attribute.offset;
            if (src_offset >= src_size)
                break;
            memcpy(&dst[static_cast<size_t>(v) * stride + offsets[i]], src + src_offset, std::min(size, src_size - src_offset));
        }
    }
    return dst;
}

// when needed, how many descriptor of the given size we allocate for each frame at once
static constexpr uint32_t DESCRIPTOR_PACK_SIZE = 64;

static vk::DescriptorSet retrieve_descriptor(VKContext &context, bool is_vertex, uint16_t textures_count) {
    if (textures_count == 0)
        return context.empty_set;

    VKState &state = context.state;
    FrameDescriptor &frame_descriptor = is_vertex ? state.frame().vert_descriptors[textures_count - 1] : state.frame().frag_descriptors[textures_count - 1];
    if (frame_descriptor.descriptors_idx < frame_descriptor.sets.size())
        return frame_descriptor.sets[frame_descriptor.descriptors_idx++];

    // we have no more frame descriptor available, create a bunch of new one for this specific layout
    vk::DescriptorPoolSize pool_size{
        .type = vk::DescriptorType::eCombinedImageSampler,
        .descriptorCount = textures_count * DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING
    };

    vk::DescriptorPoolCreateInfo descriptor_pool_info{
        .maxSets = DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING
    };
    descriptor_pool_info.setPoolSizes(pool_size);

    vk::DescriptorPool descriptor_pool = state.device.createDescriptorPool(descriptor_pool_info);
    state.frame_descriptor_pools.push_back(descriptor_pool);

    // allocate all the descriptor sets
    const vk::DescriptorSetLayout set_layout = is_vertex ? state.pipeline_cache.vertex_textures_layout[textures_count] : state.pipeline_cache.fragment_textures_layout[textures_count];
    std::vector<vk::DescriptorSetLayout> layouts(DESCRIPTOR_PACK_SIZE * MAX_FRAMES_RENDERING, set_layout);
    vk::DescriptorSetAllocateInfo descr_set_info{
        .descriptorPool = descriptor_pool
    };
    descr_set_info.setSetLayouts(layouts);
    auto descriptor_sets = state.device.allocateDescriptorSets(descr_set_info);

    // distribute them among all frames
    for (int frame_idx = 0; frame_idx < MAX_FRAMES_RENDERING; frame_idx++) {
        FrameObject &frame_object = state.frames[frame_idx];
        FrameDescriptor &frame_descr = is_vertex ? frame_object.vert_descriptors[textures_count - 1] : frame_object.frag_descriptors[textures_count - 1];

        // insert DESCRIPTOR_PACK_SIZE in each frame descriptor
        auto descr_it = descriptor_sets.begin() + frame_idx * DESCRIPTOR_PACK_SIZE;
        frame_descr.sets.insert(frame_descr.sets.end(), descr_it, descr_it + DESCRIPTOR_PACK_SIZE);
    }

    return frame_descriptor.sets[frame_descriptor.descriptors_idx++];
}

static void prepare_texture_views(VKContext &context, const ShaderProgram &program, bool is_vertex) {
    auto &textures = is_vertex ? context.vertex_textures : context.fragment_textures;
    auto &cube_textures = is_vertex ? context.vertex_cube_textures : context.fragment_cube_textures;
    for (uint16_t unit = 0; unit < program.texture_count; ++unit) {
        vk::ImageView view;
        if (program.textures_used[unit] && program.cube_textures[unit] != cube_textures[unit] && textures[unit].sampler)
            view = context.state.texture_cache.retrieve_texture_view(context, textures[unit].imageView, program.cube_textures.test(unit));
        auto &prepared_view = context.compatible_texture_views[unit + (is_vertex ? SCE_GXM_MAX_TEXTURE_UNITS : 0)];
        if (prepared_view != view) {
            prepared_view = view;
            if (is_vertex)
                context.last_vert_texture_count = ~0;
            else
                context.last_frag_texture_count = ~0;
        }
        if (!view)
            continue;
        const auto &texture = context.bound_textures[unit + (is_vertex ? SCE_GXM_MAX_TEXTURE_UNITS : 0)];
        LOG_WARN_ONCE("Using {} for shader {}: stage={}, unit={}, address=0x{:08X}, size={}x{}, format=0x{:08X}, mip count={}",
            program.cube_textures[unit] ? "a 2D texture replicated across cube faces" : "the first cube face as a 2D texture",
            hex_string(program.hash), is_vertex ? "vertex" : "fragment", unit, texture.data_addr << 2,
            gxm::get_width(texture), gxm::get_height(texture), static_cast<uint32_t>(gxm::get_format(texture)), texture.true_mip_count());
    }
}

static void draw_bind_descriptors(VKContext &context, MemState &mem) {
    VKState &state = context.state;

    std::array<vk::DescriptorSet, 4> descriptors;
    descriptors[0] = context.global_set;
    descriptors[1] = context.rendertarget_set;

    const auto &vertex_program = *context.record.vertex_program.get(mem)->renderer_data;
    const auto &fragment_program = *context.record.fragment_program.get(mem)->renderer_data;
    const uint16_t vertex_textures_count = vertex_program.texture_count;
    const uint16_t fragment_texture_count = fragment_program.texture_count;

    for (uint32_t i = 0; i < fragment_texture_count; i++) {
        if (fragment_program.textures_used[i] && !context.fragment_textures[i].sampler && !fragment_program.cube_textures[i])
            LOG_WARN_ONCE("Fragment texture {} is unbound for shader {}; using the default white 2D texture",
                i, hex_string(fragment_program.hash));
    }

    vk::PipelineLayout pipeline_layout = state.pipeline_cache.pipeline_layouts[vertex_textures_count][fragment_texture_count];

    // try to use last descriptor if it still matches
    bool need_vert_descr = (vertex_textures_count != context.last_vert_texture_count)
        || vertex_program.cube_textures != context.last_vert_cube_textures;
    bool need_frag_descr = (fragment_texture_count != context.last_frag_texture_count)
        || fragment_program.cube_textures != context.last_frag_cube_textures;

    context.last_vert_texture_count = vertex_textures_count;
    context.last_frag_texture_count = fragment_texture_count;
    context.last_vert_cube_textures = vertex_program.cube_textures;
    context.last_frag_cube_textures = fragment_program.cube_textures;

    {
        if (need_vert_descr) {
            context.last_vert_texture_descriptor = retrieve_descriptor(context, true, vertex_textures_count);
        }
        descriptors[2] = context.last_vert_texture_descriptor;

        if (need_frag_descr) {
            context.last_frag_texture_descriptor = retrieve_descriptor(context, false, fragment_texture_count);
        }
        descriptors[3] = context.last_frag_texture_descriptor;
    }

    // bind textures
    std::array<vk::WriteDescriptorSet, 16> write_descrs;
    std::array<vk::DescriptorImageInfo, 16> image_infos;
    // some default sampler in case a slot has never been set and we read a slot with higher idx
    vk::DescriptorImageInfo default_image_info{
        .sampler = context.state.default_image.sampler,
        .imageView = context.state.default_image.view,
        .imageLayout = vk::ImageLayout::eGeneral
    };
    const vk::DescriptorImageInfo default_cube_info{
        .sampler = context.state.default_cube_image.sampler,
        .imageView = context.state.default_cube_image.view,
        .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal
    };

    // vertex
    if (need_vert_descr) {
        for (uint32_t i = 0; i < vertex_textures_count; i++) {
            write_descrs[i] = vk::WriteDescriptorSet{
                .dstSet = descriptors[2],
                .dstBinding = i,
                .dstArrayElement = 0,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            };
            const auto prepared_view = context.compatible_texture_views[SCE_GXM_MAX_TEXTURE_UNITS + i];
            const bool compatible_view = vertex_program.cube_textures[i] != context.vertex_cube_textures[i] && prepared_view;
            if (context.vertex_textures[i].sampler && vertex_program.textures_used[i]
                && vertex_program.cube_textures[i] != context.vertex_cube_textures[i] && !compatible_view) {
                const auto &texture = context.bound_textures[SCE_GXM_MAX_TEXTURE_UNITS + i];
                LOG_ERROR_ONCE("Vertex texture {} has the wrong view type for shader {}: expected cube={}, bound cube={}, GXM type=0x{:08X}, address=0x{:08X}, size={}x{}, format=0x{:08X}, mip count={}",
                    i, hex_string(vertex_program.hash), vertex_program.cube_textures.test(i), context.vertex_cube_textures.test(i),
                    static_cast<uint32_t>(texture.texture_type()), texture.data_addr << 2,
                    gxm::get_width(texture), gxm::get_height(texture), static_cast<uint32_t>(gxm::get_format(texture)), texture.true_mip_count());
            }
            const auto &fallback = vertex_program.cube_textures[i] ? default_cube_info : default_image_info;
            if (!context.vertex_textures[i].sampler && vertex_program.cube_textures[i])
                LOG_WARN_ONCE("Vertex cube texture {} is unbound for shader {}; using the default white cube",
                    i, hex_string(vertex_program.hash));
            image_infos[i] = context.vertex_textures[i].sampler ? context.vertex_textures[i] : fallback;
            if (context.vertex_textures[i].sampler && compatible_view) {
                image_infos[i].imageView = prepared_view;
                image_infos[i].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
            write_descrs[i].setImageInfo(image_infos[i]);
        }
        state.device.updateDescriptorSets(vertex_textures_count, write_descrs.data(), 0, nullptr);
    }

    // fragment
    if (need_frag_descr) {
        for (uint32_t i = 0; i < fragment_texture_count; i++) {
            write_descrs[i] = vk::WriteDescriptorSet{
                .dstSet = descriptors[3],
                .dstBinding = i,
                .dstArrayElement = 0,
                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            };
            const auto prepared_view = context.compatible_texture_views[i];
            const bool compatible_view = fragment_program.cube_textures[i] != context.fragment_cube_textures[i] && prepared_view;
            if (context.fragment_textures[i].sampler && fragment_program.textures_used[i]
                && fragment_program.cube_textures[i] != context.fragment_cube_textures[i] && !compatible_view) {
                const auto &texture = context.bound_textures[i];
                LOG_ERROR_ONCE("Fragment texture {} has the wrong view type for shader {}: expected cube={}, bound cube={}, GXM type=0x{:08X}, address=0x{:08X}, size={}x{}, format=0x{:08X}, mip count={}",
                    i, hex_string(fragment_program.hash), fragment_program.cube_textures.test(i), context.fragment_cube_textures.test(i),
                    static_cast<uint32_t>(texture.texture_type()), texture.data_addr << 2,
                    gxm::get_width(texture), gxm::get_height(texture), static_cast<uint32_t>(gxm::get_format(texture)), texture.true_mip_count());
            }
            const auto &fallback = fragment_program.cube_textures[i] ? default_cube_info : default_image_info;
            if (!context.fragment_textures[i].sampler && fragment_program.cube_textures[i])
                LOG_WARN_ONCE("Fragment cube texture {} is unbound for shader {}; using the default white cube",
                    i, hex_string(fragment_program.hash));
            image_infos[i] = context.fragment_textures[i].sampler ? context.fragment_textures[i] : fallback;
            if (context.fragment_textures[i].sampler && compatible_view) {
                image_infos[i].imageView = prepared_view;
                image_infos[i].imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            }
            write_descrs[i].setImageInfo(image_infos[i]);
        }
        state.device.updateDescriptorSets(fragment_texture_count, write_descrs.data(), 0, nullptr);
    }

    const uint32_t dynamic_offset_count = state.features.enable_memory_mapping ? 2U : 4U;
    const uint32_t dynamic_offsets[] = {
        // GXMRenderVertUniformBlock
        context.vertex_info_uniform_buffer.data_offset,
        // GXMRenderFragUniformBlock
        context.fragment_info_uniform_buffer.data_offset,
        // vertex ssbo
        context.vertex_uniform_stream_ring_buffer.data_offset,
        // fragment ssbo
        context.fragment_uniform_stream_ring_buffer.data_offset
    };

    context.render_cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, pipeline_layout, 0,
        descriptors.size(), descriptors.data(), dynamic_offset_count, dynamic_offsets);
}

// vertex count is only used with double buffer mapping
// base_index: smallest index of the draw when its indices were rebased on it (copy path only): per-vertex
// streams then start at that vertex instead of vertex 0.
// Returns false when a stream is too big for its ring: the draw must be skipped, as a cut stream
// would make the vertex fetch read past the buffer.
static bool bind_vertex_streams(VKContext &context, MemState &mem, uint32_t instance_count, uint32_t max_index, uint32_t base_index = 0) {
    GxmRecordState &state = context.record;
    const SceGxmVertexProgram &vertex_program = *state.vertex_program.get(mem);
    VertexProgram *vkvert = vertex_program.renderer_data.get();

    int max_stream_idx = -1;

    for (const auto &attribute : vkvert->attribute_bindings) {
        max_stream_idx = std::max<int>(max_stream_idx, attribute.stream_index);
    }
    max_stream_idx++;

    // with memory mapping, the streams the GPU cannot fetch in place are copied like without it
    uint32_t repacked_streams = 0;
    if (context.state.features.enable_memory_mapping) {
        std::vector<uint32_t> offsets;
        uint32_t stride;
        for (int i = 0; i < max_stream_idx; i++) {
            if (state.vertex_streams[i].data && get_repacked_stream_layout(vertex_program, i, offsets, stride))
                repacked_streams |= 1u << i;
        }
    }

    const bool is_double_buffer = context.state.mapping_method == MappingMethod::DoubleBuffer;
    if (is_double_buffer || repacked_streams) {
        for (int i = 0; i < max_stream_idx; i++)
            state.vertex_streams[i].size = 0;

        // same as in SceGxm.cpp
        for (const SceGxmVertexAttribute &attribute : vertex_program.attributes) {
            const SceGxmAttributeFormat attribute_format = static_cast<SceGxmAttributeFormat>(attribute.format);
            size_t attribute_size = gxm::attribute_format_size(attribute_format) * attribute.componentCount;
            // a copied stream must hold everything the pipeline fetches, which is more for a matrix input
            if ((repacked_streams & (1u << attribute.streamIndex)) && vkvert->attribute_infos.contains(attribute.regIndex))
                attribute_size = attribute_fetch_size(attribute, vkvert->attribute_infos.at(attribute.regIndex));
            const SceGxmVertexStream &stream = vertex_program.streams[attribute.streamIndex];
            const SceGxmIndexSource index_source = static_cast<SceGxmIndexSource>(stream.indexSource);
            const size_t data_passed_length = gxm::is_stream_instancing(index_source) ? ((instance_count - 1) * stream.stride) : (max_index * stream.stride);
            const size_t data_length = attribute.offset + data_passed_length + attribute_size;
            state.vertex_streams[attribute.streamIndex].size = std::max<size_t>(state.vertex_streams[attribute.streamIndex].size, data_length);
        }

        for (int i = 0; i < max_stream_idx; i++) {
            const bool is_repacked = repacked_streams & (1u << i);
            if (!state.vertex_streams[i].data || !(is_double_buffer || is_repacked))
                continue;
            const Address data = state.vertex_streams[i].data.address();
            const uint32_t size = static_cast<uint32_t>(state.vertex_streams[i].size);
            // handle_draw() only looked at the first vertex
            finish_writes_to(context.state, mem, data, data + size);
            if (!is_repacked) {
                // on the PS Vita, shader stores are used most of the time to write to a vertex buffer
                const auto *uploaded = context.state.buffer_trapping.access_buffer(data, size, mem, context.state.has_shader_store);
                if (&mem != context.state.mem && uploaded->size < state.vertex_streams[i].size)
                    return false;
            }
        }
    }

    if (max_stream_idx == 0)
        return true;

    // bit i is set when stream i was copied into the ring
    uint32_t uploaded = 0;
    // bit i is set when stream i is read in place
    uint32_t mapped = 0;
    bool fits = true;
    for (int i = 0; i < max_stream_idx; i++) {
        if (state.vertex_streams[i].data) {
            if (context.state.features.enable_memory_mapping && !(repacked_streams & (1u << i))) {
                auto [buffer, offset] = context.state.get_matching_mapping(mem, state.vertex_streams[i].data.cast<void>());
                if (!buffer)
                    return false;

                // the draw fetches its vertices from base_index, see draw
                if (base_index != 0 && !gxm::is_stream_instancing(static_cast<SceGxmIndexSource>(vertex_program.streams[i].indexSource)))
                    offset += base_index * vertex_program.streams[i].stride;

                context.vertex_stream_offsets[i] = offset;
                context.vertex_stream_buffers[i] = buffer;
                mapped |= 1u << i;
            } else {
                // with memory mapping the ring is only needed for the repacked streams
                if (!context.vertex_stream_ring_buffer.handle())
                    context.vertex_stream_ring_buffer.create();

                const uint8_t *stream = state.vertex_streams[i].data.get(mem);
                uint32_t stream_size = state.vertex_streams[i].size;
                if (base_index != 0 && !gxm::is_stream_instancing(static_cast<SceGxmIndexSource>(vertex_program.streams[i].indexSource))) {
                    const uint32_t skip = static_cast<uint32_t>(std::min<uint64_t>(static_cast<uint64_t>(base_index) * vertex_program.streams[i].stride, stream_size));
                    stream += skip;
                    stream_size -= skip;
                }
                // attributes that are not aligned for the GPU are moved to an aligned layout
                std::vector<uint8_t> repacked;
                std::vector<uint32_t> repacked_offsets;
                uint32_t repacked_stride;
                const bool is_repacked = get_repacked_stream_layout(vertex_program, i, repacked_offsets, repacked_stride);
                if (is_repacked) {
                    repacked = repack_stream(vertex_program, i, stream, stream_size, repacked_offsets, repacked_stride);
                    stream = repacked.data();
                    stream_size = static_cast<uint32_t>(repacked.size());
                }
                if (stream_size > context.vertex_stream_ring_buffer.max_request()) {
                    LOG_ERROR("Vertex stream {} of {} bytes does not fit in the vertex ring, skipping the draw", i, stream_size);
                    fits = false;
                } else {
                    if (context.vertex_stream_ring_buffer.allocate(context.prerender_cmd, stream_size, stream, false)) {
                        uploaded |= 1u << i;
                    } else {
                        LOG_ERROR("The vertex ring is full of work not submitted yet, skipping the draw");
                        fits = false;
                    }
                }
                // the ring may have been replaced by a larger buffer (RingBuffer::grow)
                context.vertex_stream_buffers[i] = context.vertex_stream_ring_buffer.handle();
                context.vertex_stream_offsets[i] = context.vertex_stream_ring_buffer.data_offset;
            }
        }
    }

    if (!fits)
        return false;

    for (int i = 0; i < max_stream_idx; i++) {
        if ((uploaded | mapped) & (1u << i))
            continue;
        // a stream no attribute reads still needs a valid buffer: the one it was bound to may be a
        // ring replaced by a larger one (RingBuffer::grow) and already destroyed. This is done once
        // every stream is uploaded, as an upload may replace the ring.
        if (context.state.features.enable_memory_mapping) {
            // the ring may not exist, and the guest memory it was bound to may have been unmapped
            context.vertex_stream_buffers[i] = context.state.default_buffer.buffer;
            context.vertex_stream_offsets[i] = 0;
        } else {
            context.vertex_stream_buffers[i] = context.vertex_stream_ring_buffer.handle();
        }
    }

    context.render_cmd.bindVertexBuffers(0, max_stream_idx, context.vertex_stream_buffers, context.vertex_stream_offsets);
    for (int i = 0; i < max_stream_idx; i++) {
        state.vertex_streams[i].data = nullptr;
        state.vertex_streams[i].size = 0;
    }
    return true;
}

struct OrderedMaskIndices {
    vk::Buffer buffer;
    uint32_t offset;
    uint32_t count;
};

static OrderedMaskIndices prepare_ordered_mask_indices(VKContext &context, SceGxmPrimitiveType type,
    SceGxmIndexFormat format, Ptr<void> indices, size_t count, MemState &mem) {
    const size_t primitive_count = count > 2 ? count - 2 : 0;
    const uint32_t index_size = format == SCE_GXM_INDEX_FORMAT_U16 ? 2 : 4;
    if (primitive_count > std::numeric_limits<uint32_t>::max() / (3 * index_size)) {
        LOG_ERROR("Masked framebuffer fetch index expansion is too large: {} indices", count);
        throw std::runtime_error("Masked framebuffer fetch index expansion exceeds buffer limits");
    }
    const uint32_t output_count = static_cast<uint32_t>(primitive_count * 3);
    if (!output_count)
        return { nullptr, 0, 0 };

    std::vector<vk::BufferCopy> copies;
    copies.reserve(output_count);
    for (size_t primitive = 0; primitive < primitive_count; ++primitive) {
        // Keep the first (provoking) vertex while correcting alternating strip winding.
        const std::array<size_t, 3> vertices = type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN
            ? std::array<size_t, 3>{ 0, primitive + 1, primitive + 2 }
            : std::array<size_t, 3>{ primitive, primitive + 1 + (primitive & 1), primitive + 2 - (primitive & 1) };
        for (const auto vertex : vertices)
            copies.push_back({ vertex * index_size, copies.size() * index_size, index_size });
    }

    if (!context.state.features.enable_memory_mapping) {
        const auto *source = indices.cast<uint8_t>().get(mem);
        vkutil::Buffer expanded(output_count * index_size);
        expanded.init_buffer(vk::BufferUsageFlagBits::eIndexBuffer, vkutil::vma_mapped_alloc);
        auto *destination = static_cast<uint8_t *>(expanded.mapped_data);
        for (const auto &copy : copies)
            memcpy(destination + copy.dstOffset, source + copy.srcOffset, index_size);
        context.state.allocator.flushAllocation(expanded.allocation, 0, VK_WHOLE_SIZE);
        const auto buffer = expanded.buffer;
        context.state.frame().destroy_queue.add_buffer(expanded);
        return { buffer, 0, output_count };
    }

    if (context.state.mapping_method == MappingMethod::DoubleBuffer) {
        const auto *uploaded = context.state.buffer_trapping.access_buffer(indices.address(), count * index_size, mem);
        if (&mem != context.state.mem && uploaded->size < count * index_size)
            return { nullptr, 0, 0 };
    }
    const auto [source, source_offset] = context.state.get_matching_mapping(mem, indices);
    if (!source)
        return { nullptr, 0, 0 };
    for (auto &copy : copies)
        copy.srcOffset += source_offset;

    if (context.in_renderpass)
        context.stop_render_pass();
    const vk::MemoryBarrier source_barrier{
        .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer,
        {}, source_barrier, {}, {});
    vkutil::Buffer expanded(output_count * index_size);
    expanded.init_buffer(vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eIndexBuffer);
    context.render_cmd.copyBuffer(source, expanded.buffer, copies);
    const vk::MemoryBarrier index_barrier{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eIndexRead
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eVertexInput,
        {}, index_barrier, {}, {});
    const auto buffer = expanded.buffer;
    context.state.frame().destroy_queue.add_buffer(expanded);
    return { buffer, 0, output_count };
}

static void framebuffer_fetch_barrier(VKContext &context) {
    const vk::MemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eInputAttachmentRead
    };
    context.render_cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eFragmentShader,
        vk::DependencyFlagBits::eByRegion, barrier, {}, {});
}

void draw(VKContext &context, SceGxmPrimitiveType type, SceGxmIndexFormat format,
    Ptr<void> indices, size_t count, uint32_t instance_count, MemState &mem, const Config &config, int32_t base_vertex) {
    if (!count || !instance_count)
        return;
    const SceGxmFragmentProgram &gxm_fragment_program = *context.record.fragment_program.get(mem);

    void *indices_ptr = indices.get(mem);
    context.check_for_macroblock_change(true);
    prepare_texture_views(context, *context.record.vertex_program.get(mem)->renderer_data, true);
    prepare_texture_views(context, *gxm_fragment_program.renderer_data, false);
    context.state.surface_cache.perform_pending_casts(context,
        context.record.vertex_program.get(mem)->renderer_data->texture_count,
        gxm_fragment_program.renderer_data->texture_count);

    const bool maskupdate = gxm_fragment_program.is_maskupdate;
    const SceGxmProgram &fragment_program_gxp = *gxm_fragment_program.program.get(mem);
    const bool uses_framebuffer_fetch = !maskupdate && fragment_program_gxp.is_frag_color_used()
        && context.record.front_side_fragment_program_mode != SCE_GXM_FRAGMENT_PROGRAM_DISABLED && gxm_fragment_program.is_enabled;
    const bool masked_fetch = uses_framebuffer_fetch && context.state.features.should_use_shader_interlock()
        && context.state.features.use_mask_bit && context.render_target->mask_may_reject;
    const bool ordered_fetch = masked_fetch && !context.state.support_rasterized_order_access;
    if (context.shader_hints.masked_framebuffer_fetch != masked_fetch) {
        context.shader_hints.masked_framebuffer_fetch = masked_fetch;
        context.refresh_pipeline = true;
    }
    std::optional<OrderedMaskIndices> ordered_indices;
    if (ordered_fetch && (type == SCE_GXM_PRIMITIVE_TRIANGLE_STRIP || type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN)) {
        ordered_indices = prepare_ordered_mask_indices(context, type, format, indices, count, mem);
        type = SCE_GXM_PRIMITIVE_TRIANGLES;
    }
#ifdef __APPLE__
    // Metal has no native triangle-fan support. MoltenVK supports it through portability extensions but their
    // implementation does it via a GPU index-expansion that ends the current render pass on every fan draw.
    // On games that frequently use triangle fans (ex. Disgaea 3), this is very costly.
    // Thus, we will expand the fan to triangles ourselves (on CPU) and give MVK a plain triangle list
    // If other GPUs end up having this problem (unlikely but mali/adreno?) then it should be a FeatureState var instead of an ifdef
    const size_t fan_index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;
    const bool is_fan = ((type == SCE_GXM_PRIMITIVE_TRIANGLE_FAN) && (count >= 3));
    // expanded list should fit into the 64mb index ring buffer and oversized fans fall back to MVK's method
    const bool expand_fan_for_metal = is_fan && (count - 2) <= MiB(64) / (3 * fan_index_size);
    if (expand_fan_for_metal)
        type = SCE_GXM_PRIMITIVE_TRIANGLES;
#endif
    if (masked_fetch)
        LOG_INFO_ONCE("Using late-tested framebuffer fetch for rejecting GXM masks; programmable blending is ordered per primitive when rasterization-order attachment access is unavailable");

    // Disabled fragment programs use a mask-testing shader even when the mask cannot reject fragments.
    const bool mask_test = context.state.features.use_mask_bit && context.render_target->mask_may_reject;
    const bool disabled_fragment_mask = context.state.features.use_mask_bit && !maskupdate
        && (context.record.front_side_fragment_program_mode == SCE_GXM_FRAGMENT_PROGRAM_DISABLED || fragment_program_gxp.has_no_effect());
    if (context.shader_hints.mask_test != mask_test) {
        context.shader_hints.mask_test = mask_test;
        context.refresh_pipeline = true;
    }
    if (context.render_target->mask_clear_pending && (maskupdate || mask_test || disabled_fragment_mask)) {
        if (context.in_renderpass)
            context.stop_render_pass();
        if (!context.render_target->mask.image) {
            context.render_target->ensure_mask();
            // the descriptors written for the scene so far have the default mask
            context.write_rendertarget_descriptors();
        }
        context.clear_mask();
    }

    if (context.in_renderpass && context.in_maskupdate_pass != maskupdate)
        context.stop_render_pass();

    if (!context.in_renderpass)
        context.start_render_pass(true, maskupdate);

    // a draw whose color nothing observes and which leaves depth, stencil and guest memory untouched has no effect,
    // unless its samples are counted (the render pass is started above so the scene still clears)
    const std::optional<VisibilityQuery> visibility = get_visibility_query(context.record, mem);
    if (context.record.skip_color_output && !may_write_depth_stencil(context.record) && !may_store_to_memory(context.record, mem)
        && !visibility) {
        for (auto &stream : context.record.vertex_streams) {
            stream.data = nullptr;
            stream.size = 0;
        }
        context.vertex_uniform_storage_allocated = false;
        context.fragment_uniform_storage_allocated = false;
        return;
    }

    // when we do multiple render pass for one scene (shader interlock or slow macroblock),
    // we need to always load the depth-stencil after the first draw
    if (!maskupdate && context.is_first_scene_draw && (context.state.features.support_shader_interlock || context.state.features.use_mask_bit || context.ignore_macroblock)) {
        // update the render pass to load and store the depth and stencil
        context.current_render_pass = context.state.pipeline_cache.retrieve_render_pass(context.current_color_format, true, true, true, !context.record.color_surface.data, false,
            context.record.color_base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16, &context.current_render_pass_has_raw_attachment);
        context.is_first_scene_draw = false;
    }

    context.state.surface_cache.note_draw_scissor(context.scissor);

    const bool uses_interlock = uses_framebuffer_fetch && context.state.features.support_shader_interlock && !masked_fetch;
    if (!maskupdate && context.state.features.support_shader_interlock
        && uses_interlock != context.last_draw_was_framebuffer_fetch) {
        // restart the render pass to act as a barrier
        context.end_visibility_query();
        context.render_cmd.endRenderPass();
        // the interlock writes of the shader and the attachment accesses of the other kind of pass are not ordered by the render pass dependencies
        const vk::MemoryBarrier pass_barrier{
            .srcAccessMask = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eDepthStencilAttachmentWrite,
            .dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite
                | vk::AccessFlagBits::eInputAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentRead | vk::AccessFlagBits::eDepthStencilAttachmentWrite
        };
        const auto fragment_stages = vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader
            | vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests;
        context.render_cmd.pipelineBarrier(fragment_stages, fragment_stages, vk::DependencyFlags(), pass_barrier, {}, {});

        if (uses_interlock && !context.current_color_base_image->has_storage && context.state.surface_cache.add_storage_to_rendered_surface()) {
            context.refresh_scene_framebuffers();
            context.write_rendertarget_descriptors();
        }

        if (uses_interlock) {
            context.curr_renderpass_info.framebuffer = context.current_shader_interlock_framebuffer;
            context.curr_renderpass_info.renderPass = context.current_shader_interlock_pass;
        } else {
            context.curr_renderpass_info.framebuffer = context.current_framebuffer;
            context.curr_renderpass_info.renderPass = context.current_render_pass;
        }

        context.render_cmd.beginRenderPass(context.curr_renderpass_info, vk::SubpassContents::eInline);
        context.last_draw_was_framebuffer_fetch = uses_interlock;
    }
    // nothing can observe the color when the previous draws did not write any
    if (uses_framebuffer_fetch && (masked_fetch || (context.state.features.direct_fragcolor && !context.record.skip_color_output)))
        framebuffer_fetch_barrier(context);

    const auto depth_format = context.record.depth_stencil_surface.get_format();
    const bool float_depth = gxm::is_float_depth_format(depth_format);
    const bool unclamped_depth = !maskupdate && context.record.viewport_flat && float_depth
        && context.state.support_unclamped_depth
        && context.state.deep_stencil_use == vk::Format::eD32SfloatS8Uint;
    if (context.record.unclamped_depth != unclamped_depth) {
        context.record.unclamped_depth = unclamped_depth;
        context.refresh_pipeline = true;
    }

    // do we need to check for a pipeline change?
    if (context.refresh_pipeline || type != context.last_primitive || context.current_pipeline == nullptr) {
        context.refresh_pipeline = false;
        context.last_primitive = type;

        // We don't want to defer cases where we draw a whole quad over the screen as these draws could be necessary
        // to be able to see anything
        bool can_be_whole_quad = instance_count == 1 && count <= 6;
        vk::Pipeline new_pipeline = context.state.pipeline_cache.retrieve_pipeline(context, type, !can_be_whole_quad, mem);

        if (new_pipeline != context.current_pipeline) {
            context.current_pipeline = new_pipeline;

            if (new_pipeline != nullptr)
                context.render_cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, context.current_pipeline);
        }
    }

    // can happen with asynchronous pipeline compilation
    if (context.current_pipeline == nullptr) {
        context.end_visibility_query();
        if (visibility)
            context.visibility_queries.push_back(*visibility);
        return;
    }

    context.count_visible_samples(visibility);

    if (!maskupdate && context.current_color_surface
        && context.record.front_side_fragment_program_mode != SCE_GXM_FRAGMENT_PROGRAM_DISABLED
        && !fragment_program_gxp.has_no_effect()
        && !(fragment_program_gxp.program_flags & SCE_GXM_PROGRAM_FLAG_OUTPUT_UNDEFINED)) {
        const auto &program = *static_cast<const VKFragmentProgram *>(gxm_fragment_program.renderer_data.get());
        if (program.blending.blendEnable && program.blending.colorWriteMask)
            context.current_color_surface->raw_image_valid = false;
    }

    if (config.log_active_shaders) {
        const std::string hash_text_f = hex_string(context.record.fragment_program_hash);
        const std::string hash_text_v = hex_string(context.record.vertex_program_hash);

        LOG_DEBUG("\nVertex  : {}\nFragment: {}", hash_text_v, hash_text_f);
        LOG_DEBUG("Vertex default uniform buffer: {}\n", spdlog::to_hex(context.ubo_data[0], 16));
        LOG_DEBUG("Fragment default uniform buffer: {}\n", spdlog::to_hex(context.ubo_data[SCE_GXM_REAL_MAX_UNIFORM_BUFFER], 16));
    }

    const bool use_memory_mapping = context.state.features.enable_memory_mapping;

    // update uniforms if needed
    // first update the buffer and texture count
    auto &vert_render_data = context.record.vertex_program.get(mem)->renderer_data;
    auto &frag_render_data = context.record.fragment_program.get(mem)->renderer_data;

    if (use_memory_mapping) {
        context.curr_vert_ublock.set_buffer_count(vert_render_data->buffer_count);
        context.curr_frag_ublock.set_buffer_count(frag_render_data->buffer_count);
    }

    if (context.state.features.use_texture_viewport) {
        context.curr_vert_ublock.set_texture_count(vert_render_data->texture_count);
        context.curr_frag_ublock.set_texture_count(frag_render_data->texture_count);
    }

    auto &vert_ublock = context.curr_vert_ublock.base_block;
    // the surface is twice as large with MSAA and no downscale
    const bool has_msaa = context.render_target->multisample_mode;
    const bool has_downscale = context.record.color_surface.downscale;
    const float units_per_pixel = (has_msaa && !has_downscale) ? 2.0f : ((!has_msaa && has_downscale) ? 0.5f : 1.0f);
    vert_ublock.screen_width = context.render_target->guest_width;
    vert_ublock.screen_height = context.render_target->guest_height;
    // the viewport of Vulkan flips: the shader only shrinks to it, as it is larger by the guard band, and mirrors
    const vk::PhysicalDeviceLimits &limits = context.state.physical_device_properties.limits;
    const renderer::HostViewportLimits viewport_limits{
        .max_size = { static_cast<float>(limits.maxViewportDimensions[0]), static_cast<float>(limits.maxViewportDimensions[1]) },
        .bounds = { limits.viewportBoundsRange[0], limits.viewportBoundsRange[1] }
    };
    const float guard_band = renderer::get_host_guard_band(context.record, *context.render_target, units_per_pixel, context.state.res_multiplier, viewport_limits);
    vert_ublock.viewport_flip = { (context.record.viewport_flat ? 1.0f : context.record.viewport_flip[0]) / guard_band, 1.0f / guard_band, 1.0f, 1.0f };
    vert_ublock.viewport_flag = (context.record.viewport_flat) ? 0.0f : 1.0f;
    vert_ublock.z_offset = context.record.z_offset;
    vert_ublock.z_scale = context.record.z_scale;
    vert_ublock.viewport_x_offset = context.record.viewport_xy[0];
    vert_ublock.viewport_y_offset = context.record.viewport_xy[1];
    vert_ublock.viewport_x_scale = context.record.viewport_xy[2];
    vert_ublock.viewport_y_scale = context.record.viewport_xy[3];
    // without a viewport the positions are in pixels of the render target
    vert_ublock.units_per_pixel = context.record.viewport_flat ? 1.0f : units_per_pixel;
    // without large points the size of a point has to be 1
    const float corner_size = context.state.physical_device_features.largePoints ? static_cast<float>(context.record.line_width) * context.state.res_multiplier : 1.0f;
    // the polygon mode is only for triangles
    const bool draws_corners = context.record.front_polygon_mode == SCE_GXM_POLYGON_MODE_TRIANGLE_POINT && type != SCE_GXM_PRIMITIVE_LINES && type != SCE_GXM_PRIMITIVE_POINTS;
    vert_ublock.corner_size = draws_corners ? corner_size : 0.0f;
    vert_ublock.unclamped_depth = context.record.unclamped_depth ? 1.0f : 0.0f;

    if (context.info_blocks_stale || context.curr_vert_ublock.changed || memcmp(&context.prev_vert_ublock, &vert_ublock, sizeof(vert_ublock)) != 0) {
        // TODO: this intermediate step can be avoided
        context.curr_vert_ublock.copy_to(context.shader_info_temp);
        context.vertex_info_uniform_buffer.allocate(context.prerender_cmd, context.curr_vert_ublock.get_size(), context.shader_info_temp);
        memcpy(&context.prev_vert_ublock, &vert_ublock, sizeof(vert_ublock));
    }

    auto &frag_ublock = context.curr_frag_ublock.base_block;
    frag_ublock.writing_mask = context.record.writing_mask;
    frag_ublock.res_multiplier = context.state.res_multiplier;
    frag_ublock.surface_lod = std::log2(context.state.res_multiplier);
    frag_ublock.use_raw_image = context.current_color_surface && context.current_color_surface->raw_image_valid ? 1.0f : 0.0f;
    if (has_msaa && !has_downscale)
        frag_ublock.res_multiplier *= 2;
    else if (!has_msaa && has_downscale)
        frag_ublock.res_multiplier /= 2;

    frag_ublock.cast_sampler_mask = static_cast<float>(context.curr_frag_ublock.cast_sampler_bits);
    frag_ublock.cast_phase_mask = static_cast<float>(context.curr_frag_ublock.cast_phase_bits);
    frag_ublock.inv_frag_width = 1.0f / static_cast<float>(context.state.scale_size(context.render_target->guest_width));
    frag_ublock.inv_frag_height = 1.0f / static_cast<float>(context.state.scale_size(context.render_target->guest_height));

    if (context.info_blocks_stale || context.curr_frag_ublock.changed || memcmp(&context.prev_frag_ublock, &frag_ublock, sizeof(frag_ublock)) != 0) {
        // TODO: this intermediate step can be avoided
        context.curr_frag_ublock.copy_to(context.shader_info_temp);
        context.fragment_info_uniform_buffer.allocate(context.prerender_cmd, context.curr_frag_ublock.get_size(), context.shader_info_temp);
        memcpy(&context.prev_frag_ublock, &frag_ublock, sizeof(frag_ublock));
    }

    context.info_blocks_stale = false;

    // create, update and bind descriptors (uniforms and textures)
    draw_bind_descriptors(context, mem);

    // Upload index data.
    vk::IndexType index_type = (format == SCE_GXM_INDEX_FORMAT_U16) ? vk::IndexType::eUint16 : vk::IndexType::eUint32;
    const size_t index_size = (format == SCE_GXM_INDEX_FORMAT_U16) ? 2 : 4;

    uint32_t max_index = 0;
    // first vertex copied by the copy path, the indices are rebased on it
    uint32_t min_index = 0;
    // false when the indices or a vertex stream are too big for their ring, the draw is then skipped
    bool draw_fits = true;
    if (use_memory_mapping) {
#ifdef __APPLE__
        // macOS does not yet have memory mapping but it will soon
        // The memory mapping + expansion combo is not wired up because it relies on index_stream_ring_buffer
        // which is explicitly unavailable under memory mapping, so it will need restructuring when that comes
        assert(!expand_fan_for_metal);
#endif
        auto [buffer, offset] = context.state.get_matching_mapping(mem, indices);
        if (!buffer)
            return;
        if (context.state.mapping_method == MappingMethod::DoubleBuffer) {
            TrappedBuffer *trapped_buffer = context.state.buffer_trapping.access_buffer(indices.address(), count * index_size, mem);
            if (&mem != context.state.mem && trapped_buffer->size < count * index_size)
                return;
            if (trapped_buffer->extra == ~0) {
                // store the max element in extra
                if (format == SCE_GXM_INDEX_FORMAT_U16) {
                    const uint16_t *data = &mem != context.state.mem
                        ? reinterpret_cast<const uint16_t *>(trapped_buffer->mapped_location)
                        : indices.cast<uint16_t>().get(mem);
                    trapped_buffer->extra = *std::max_element(&data[0], &data[count]);
                } else {
                    const uint32_t *data = &mem != context.state.mem
                        ? reinterpret_cast<const uint32_t *>(trapped_buffer->mapped_location)
                        : indices.cast<uint32_t>().get(mem);
                    trapped_buffer->extra = *std::max_element(&data[0], &data[count]);
                }
            }
            // the vertices are fetched at index + base_vertex
            max_index = trapped_buffer->extra + static_cast<uint32_t>(std::max(base_vertex, 0));
        }
        const SceGxmVertexProgram &gxm_vertex_program = *context.record.vertex_program.get(mem);
        if (count && has_repacked_stream(gxm_vertex_program)) {
            // The streams copied to be repacked need their size, and are only copied from the first vertex of
            // the draw: the indices are read in place, so the draw is rebased on that vertex instead, and the
            // streams read in place start there too (see bind_vertex_streams).
            // The shader reads the original index when it uses the INDEX semantic, the draw is not rebased then.
            const bool index_used = gxm_vertex_program.program.get(mem)->program_flags & SCE_GXM_PROGRAM_FLAG_INDEX_USED;
            const bool rebase = instance_count == 1 && !index_used;
            uint32_t highest = 0;
            uint32_t lowest = UINT32_MAX;
            const auto scan = [&](const auto *data) {
                for (size_t i = 0; i < count; i++) {
                    highest = std::max<uint32_t>(highest, data[i]);
                    lowest = std::min<uint32_t>(lowest, data[i]);
                }
            };
            if (format == SCE_GXM_INDEX_FORMAT_U16)
                scan(indices.cast<uint16_t>().get(mem));
            else
                scan(indices.cast<uint32_t>().get(mem));
            if (context.state.mapping_method != MappingMethod::DoubleBuffer)
                max_index = highest + static_cast<uint32_t>(std::max(base_vertex, 0));
            // the first vertex fetched, the base vertex is never negative
            if (rebase)
                min_index = lowest + static_cast<uint32_t>(base_vertex);
        }
        context.render_cmd.bindIndexBuffer(buffer, offset, index_type);
    } else if (!ordered_indices) {
#ifdef __APPLE__
        // Expand a triangle fan into a triangle list and stream that instead
        std::vector<uint16_t> fan_indices_u16;
        std::vector<uint32_t> fan_indices_u32;
        if (expand_fan_for_metal) {
            if (format == SCE_GXM_INDEX_FORMAT_U16) {
                fan_indices_u16 = triangle_fan_to_list(static_cast<const uint16_t *>(indices_ptr), count);
                indices_ptr = fan_indices_u16.data();
                count = fan_indices_u16.size();
            } else {
                fan_indices_u32 = triangle_fan_to_list(static_cast<const uint32_t *>(indices_ptr), count);
                indices_ptr = fan_indices_u32.data();
                count = fan_indices_u32.size();
            }
        }
#endif
        if (count && index_size * count > context.index_stream_ring_buffer.max_request()) {
            LOG_ERROR("{} indices do not fit in the index ring, skipping the draw", count);
            draw_fits = false;
        }
        if (count && draw_fits) {
            const size_t index_buffer_size = index_size * count;
            // Copy only the vertex range the draw uses: rebase the indices on the smallest one, so the vertex
            // streams are copied from that vertex instead of vertex 0. A draw using a few vertices at the end of a
            // large buffer otherwise copies the whole buffer, and the ring wraps over data not yet consumed.
            // The shader reads the original index when it uses the INDEX semantic, so the indices are left as they are then.
            const bool index_used = context.record.vertex_program.get(mem)->program.get(mem)->program_flags & SCE_GXM_PROGRAM_FLAG_INDEX_USED;
            if (instance_count == 1 && !index_used) {
                min_index = UINT32_MAX;
                if (format == SCE_GXM_INDEX_FORMAT_U16) {
                    const uint16_t *data = static_cast<const uint16_t *>(indices_ptr);
                    for (size_t i = 0; i < count; i++)
                        min_index = std::min<uint32_t>(min_index, data[i]);
                } else {
                    const uint32_t *data = static_cast<const uint32_t *>(indices_ptr);
                    for (size_t i = 0; i < count; i++)
                        min_index = std::min<uint32_t>(min_index, data[i]);
                }
            }
            bool index_allocated;
            if (min_index == 0) {
                index_allocated = context.index_stream_ring_buffer.allocate(context.prerender_cmd, index_buffer_size, indices_ptr, false);
            } else {
                context.rebased_indices.resize(index_buffer_size);
                if (format == SCE_GXM_INDEX_FORMAT_U16) {
                    const uint16_t *data = static_cast<const uint16_t *>(indices_ptr);
                    uint16_t *out = reinterpret_cast<uint16_t *>(context.rebased_indices.data());
                    for (size_t i = 0; i < count; i++)
                        out[i] = static_cast<uint16_t>(data[i] - min_index);
                } else {
                    const uint32_t *data = static_cast<const uint32_t *>(indices_ptr);
                    uint32_t *out = reinterpret_cast<uint32_t *>(context.rebased_indices.data());
                    for (size_t i = 0; i < count; i++)
                        out[i] = data[i] - min_index;
                }
                index_allocated = context.index_stream_ring_buffer.allocate(context.prerender_cmd, index_buffer_size, context.rebased_indices.data(), false);
            }
            if (index_allocated) {
                context.render_cmd.bindIndexBuffer(context.index_stream_ring_buffer.handle(), context.index_stream_ring_buffer.data_offset, index_type);
            } else {
                LOG_ERROR("The index ring is full of work not submitted yet, skipping the draw");
                draw_fits = false;
            }
        }
    }

    // bind the vertex streams
    if (!draw_fits || !bind_vertex_streams(context, mem, instance_count, max_index, min_index)) {
        context.vertex_uniform_storage_allocated = false;
        context.fragment_uniform_storage_allocated = false;
        return;
    }

    if (guard_band != context.viewport_growth) {
        vk::Viewport viewport = context.viewport;
        viewport.x -= viewport.width * (guard_band - 1.0f) * 0.5f;
        viewport.y -= viewport.height * (guard_band - 1.0f) * 0.5f;
        viewport.width *= guard_band;
        viewport.height *= guard_band;
        context.render_cmd.setViewport(0, viewport);
        context.viewport_growth = guard_band;
    }

    // the viewport may reach past the band, the scissor ends the draw at its pixels
    vk::Rect2D scissor = context.scissor;
    if (std::array<int32_t, 4> band; renderer::get_guard_band_pixels(context.record, units_per_pixel, context.state.res_multiplier, band)) {
        const int64_t left = std::max<int64_t>(scissor.offset.x, band[0]);
        const int64_t top = std::max<int64_t>(scissor.offset.y, band[1]);
        const int64_t right = std::min<int64_t>(static_cast<int64_t>(scissor.offset.x) + scissor.extent.width, band[2]);
        const int64_t bottom = std::min<int64_t>(static_cast<int64_t>(scissor.offset.y) + scissor.extent.height, band[3]);
        scissor = vk::Rect2D{
            { static_cast<int32_t>(left), static_cast<int32_t>(top) },
            { static_cast<uint32_t>(std::max<int64_t>(right - left, 0)), static_cast<uint32_t>(std::max<int64_t>(bottom - top, 0)) }
        };
    }
    if (scissor != context.scissor_set) {
        context.render_cmd.setScissor(0, scissor);
        context.scissor_set = scissor;
    }

    // with memory mapping the indices are not rebased on min_index, the draw is (min_index includes base_vertex there)
    if (use_memory_mapping)
        base_vertex -= static_cast<int32_t>(min_index);

    if (context.state.support_gpu_checkpoints)
        context.render_cmd.setCheckpointNV(context.current_pipeline_checkpoint);
    if (ordered_fetch) {
        if (ordered_indices) {
            count = ordered_indices->count;
            if (count)
                context.render_cmd.bindIndexBuffer(ordered_indices->buffer, ordered_indices->offset, index_type);
        }
        const uint32_t vertices_per_primitive = type == SCE_GXM_PRIMITIVE_POINTS ? 1U
            : type == SCE_GXM_PRIMITIVE_LINES                                    ? 2U
                                                                                 : 3U;
        for (uint32_t instance = 0; instance < instance_count; ++instance) {
            for (size_t first = 0; first + vertices_per_primitive <= count; first += vertices_per_primitive) {
                framebuffer_fetch_barrier(context);
                context.render_cmd.drawIndexed(vertices_per_primitive, 1, static_cast<uint32_t>(first), base_vertex, instance);
            }
        }
    } else {
        context.render_cmd.drawIndexed(count, instance_count, 0, base_vertex, 0);
    }
    if (maskupdate && count && instance_count && context.record.writing_mask < 0.5f)
        context.render_target->mask_may_reject = true;

    if (!maskupdate && count && instance_count) {
        context.scene_has_drawn = true;
        if (context.record.front_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED
            || (context.record.two_sided == SCE_GXM_TWO_SIDED_ENABLED && context.record.back_depth_write_mode == SCE_GXM_DEPTH_WRITE_ENABLED))
            context.scene_wrote_depth = true;
        const auto &area = context.curr_renderpass_info.renderArea;
        if (!context.rendered_area) {
            context.rendered_area = area;
        } else {
            const auto &previous = *context.rendered_area;
            const int32_t x0 = std::min(previous.offset.x, area.offset.x);
            const int32_t y0 = std::min(previous.offset.y, area.offset.y);
            const int32_t x1 = std::max(previous.offset.x + static_cast<int32_t>(previous.extent.width), area.offset.x + static_cast<int32_t>(area.extent.width));
            const int32_t y1 = std::max(previous.offset.y + static_cast<int32_t>(previous.extent.height), area.offset.y + static_cast<int32_t>(area.extent.height));
            context.rendered_area = vk::Rect2D{ { x0, y0 }, { static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0) } };
        }
    }

    context.vertex_uniform_storage_allocated = false;
    context.fragment_uniform_storage_allocated = false;
}

} // namespace renderer::vulkan
