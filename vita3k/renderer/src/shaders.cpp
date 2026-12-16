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

#include <renderer/shaders.h>

#include <renderer/vulkan/state.h>

#include <gxm/functions.h>
#include <gxm/types.h>
#include <renderer/color_store.h>
#include <renderer/state.h>
#include <renderer/types.h>
#include <shader/gxp_parser.h>
#include <shader/spirv_recompiler.h>
#include <util/fs.h>
#include <util/log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace renderer {

// What the translation of a program depends on in the format of a texture
static uint8_t get_texture_key(SceGxmTextureFormat format) {
    // how a sample becomes its low byte depends on the sign and the swizzle, which say the type and count too
    if (shader::has_low_byte_halves(format))
        return static_cast<uint8_t>(0x80 | (gxm::get_base_format(format) == SCE_GXM_TEXTURE_BASE_FORMAT_S16 ? 8 : 0) | (format & SCE_GXM_TEXTURE_SWIZZLE_MASK) >> 12);
    return static_cast<uint8_t>(shader::get_texture_component_type(format)) << 3 | shader::get_texture_component_count(format);
}

// The hash of the shader translated from a program for its textures. Each texture changes a byte of its own,
// and one with four 8 bit components, which most have, changes nothing.
static Sha256Hash get_shader_hash(const Sha256Hash &program_hash, const SceGxmTextureFormat *textures, const TextureInfo &textures_used) {
    Sha256Hash hash = program_hash;
    for (size_t i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++) {
        if (textures_used[i])
            hash[i] ^= get_texture_key(textures[i]) ^ get_texture_key(SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR);
    }
    return hash;
}

// The shader of a program that reads its surface declares the format of the image. The key of U8U8U8U8 is 0.
static uint8_t get_surface_key(const SceGxmProgram &program, SceGxmColorFormat format) {
    if (!program.is_frag_color_used())
        return 0;
    const uint32_t base_format = gxm::get_base_format(format);
    return static_cast<uint8_t>((base_format >> 28) | ((base_format >> 23) & 3) << 4);
}

static Sha256Hash get_shader_hash(const SceGxmProgram &program, const shader::Hints &hints, const TextureInfo &textures_used) {
    Sha256Hash hash = get_shader_hash(sha256(&program, program.size), program.is_vertex() ? hints.vertex_textures : hints.fragment_textures, textures_used);
    if (program.is_fragment())
        hash[SCE_GXM_MAX_TEXTURE_UNITS + 1] ^= get_surface_key(program, hints.color_format);
    return hash;
}

void update_shader_hashes(Context &context, const MemState &mem) {
    const ShaderProgram &vertex = *context.record.vertex_program.get(mem)->renderer_data;
    const SceGxmFragmentProgram &fragment_program = *context.record.fragment_program.get(mem);
    const ShaderProgram &fragment = *fragment_program.renderer_data;
    context.shader_hints.color_format = static_cast<SceGxmColorFormat>(get_image_format(context.record.color_surface.colorFormat));
    context.record.vertex_program_hash = get_shader_hash(vertex.hash, context.shader_hints.vertex_textures, vertex.textures_used);
    context.record.fragment_program_hash = get_shader_hash(fragment.hash, context.shader_hints.fragment_textures, fragment.textures_used);
    context.record.fragment_program_hash[SCE_GXM_MAX_TEXTURE_UNITS + 1] ^= get_surface_key(*fragment_program.program.get(mem), context.shader_hints.color_format);
}

Sha256Hash get_depth_variant_hash(const Sha256Hash &hash, bool replacement) {
    Sha256Hash variant = hash;
    // The textures change the bytes before this one, and the format of the surface the next one
    variant[SCE_GXM_MAX_TEXTURE_UNITS] ^= replacement ? 1 : 0;
    return variant;
}

Sha256Hash get_blend_variant_hash(const Sha256Hash &hash, uint32_t shader_blend, SceGxmColorFormat color_format) {
    if (shader_blend == 0)
        return hash;
    std::array<uint8_t, 41> key{};
    std::copy(hash.begin(), hash.end(), key.begin());
    memcpy(&key[32], &shader_blend, sizeof(shader_blend));
    const uint32_t base_format = static_cast<uint32_t>(gxm::get_base_format(color_format));
    memcpy(&key[36], &base_format, sizeof(base_format));
    key.back() = 2;
    return sha256(key.data(), key.size());
}

Sha256Hash get_iterator_variant_hash(const Sha256Hash &hash, bool vita_iterators) {
    if (!vita_iterators)
        return hash;
    std::array<uint8_t, 33> key{};
    std::copy(hash.begin(), hash.end(), key.begin());
    key.back() = 3;
    return sha256(key.data(), key.size());
}

Sha256Hash get_line_variant_hash(const Sha256Hash &hash, bool vita_lines) {
    if (!vita_lines)
        return hash;
    std::array<uint8_t, 33> key{};
    std::copy(hash.begin(), hash.end(), key.begin());
    key.back() = 4;
    return sha256(key.data(), key.size());
}

Sha256Hash get_vita_depth_variant_hash(const Sha256Hash &hash, bool vita_depth) {
    if (!vita_depth)
        return hash;
    std::array<uint8_t, 33> key{};
    std::copy(hash.begin(), hash.end(), key.begin());
    key.back() = 5;
    return sha256(key.data(), key.size());
}

// The shader cache of a game holds:
// - hashs.dat, the manifest: the programs the game used, with either backend
// - gxp-<hash>.dat, the records: what each shader was translated from
// - the shaders each backend generated from them, and the vulkan pipeline cache
// Only the generated shaders depend on the backend, its features and the translator version.
static constexpr const char *MANIFEST_NAME = "hashs.dat";
static constexpr uint32_t MANIFEST_MAGIC = 0x4D435356; // VSCM
static constexpr uint32_t MANIFEST_VERSION = 3;
static constexpr uint32_t RECORD_MAGIC = 0x52435356; // VSCR
static constexpr uint32_t RECORD_VERSION = 1;
// no generated shader of this backend is in the cache
static constexpr uint32_t NO_FEATURES = ~0u;

struct ManifestHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t translator_version;
    std::array<uint32_t, 2> features;
    uint32_t reserved;
    uint64_t count;
};
static_assert(sizeof(ManifestHeader) == 32);

static fs::path get_record_path(const fs::path &shader_cache_path, const Sha256Hash &hash) {
    return shader_cache_path / fmt::format("gxp-{}.dat", hex_string(hash));
}

static bool is_record(const std::string &file_name) {
    return file_name.starts_with("gxp-") && file_name.ends_with(".dat");
}

// Whether the backend generated the file, see load_shader_generic and the pipeline cache.
// OpenGL tags its version with the per-pixel tests the shaders have (v24nm-, v24nsspv-, ...).
static bool is_generated_by(Backend backend, const std::string &file_name) {
    if (backend == Backend::Vulkan)
        return file_name.starts_with(fmt::format("vk{}-", shader::CURRENT_VERSION)) || file_name.starts_with(fmt::format("pipeline-cache-vk{}", shader::CURRENT_VERSION));

    const std::string version = fmt::format("v{}", shader::CURRENT_VERSION);
    if (!file_name.starts_with(version))
        return false;
    const size_t dash = file_name.find('-', version.size());
    return dash != std::string::npos && std::all_of(file_name.begin() + version.size(), file_name.begin() + dash, [](char c) { return c >= 'a' && c <= 'z'; });
}

// Removes the generated files: all of them, or the ones of a backend. Returns false if one was left.
static bool remove_generated_shaders(const fs::path &shader_cache_path, std::optional<Backend> backend) {
    std::error_code ec;
    bool removed = true;
    for (const auto &entry : fs::directory_iterator(shader_cache_path, ec)) {
        const std::string name = fs_utils::path_to_utf8(entry.path().filename());
        if (name == MANIFEST_NAME || is_record(name))
            continue;
        if (backend && !is_generated_by(*backend, name))
            continue;
        std::error_code remove_ec;
        fs::remove_all(entry.path(), remove_ec);
        if (remove_ec) {
            LOG_ERROR("Could not remove the shader {}: {}", fs_utils::path_to_utf8(entry.path()), remove_ec.message());
            removed = false;
        }
    }
    return removed;
}

static void reset_shaders_cache(State &renderer) {
    std::error_code ec;
    fs::remove_all(renderer.shaders_path, ec);
    fs::remove_all(renderer.shaders_log_path, ec);
    renderer.shaders_cache_features = { NO_FEATURES, NO_FEATURES };
}

bool get_shaders_cache_hashs(State &renderer) {
    renderer.shaders_cache_hashs.clear();
    renderer.shaders_cache_features = { NO_FEATURES, NO_FEATURES };
    renderer.generated_shaders_stale = false;

    // Caches of the previous layout have a manifest for each backend and no record
    if (fs::exists(renderer.shaders_path / "hashs-gl.dat") || fs::exists(renderer.shaders_path / "hashs-vk.dat")) {
        LOG_WARN("The shader cache has an older layout, recreating it");
        reset_shaders_cache(renderer);
        return false;
    }

    std::ifstream manifest(renderer.shaders_path / MANIFEST_NAME, std::ios::in | std::ios::binary);
    if (!manifest.is_open()) {
        // A session that ended before writing it can have left shaders, made with features that are not known
        renderer.generated_shaders_stale = !remove_generated_shaders(renderer.shaders_path, renderer.current_backend);
        return false;
    }

    ManifestHeader header{};
    manifest.read(reinterpret_cast<char *>(&header), sizeof(header));
    if (!manifest || header.magic != MANIFEST_MAGIC || header.version != MANIFEST_VERSION) {
        LOG_WARN("The shader cache manifest is corrupted or of another version, recreating the cache");
        manifest.close();
        reset_shaders_cache(renderer);
        return false;
    }

    for (uint64_t i = 0; i < header.count; i++) {
        ShadersHash hash;
        manifest.read(reinterpret_cast<char *>(hash.frag.data()), sizeof(Sha256Hash));
        manifest.read(reinterpret_cast<char *>(hash.vert.data()), sizeof(Sha256Hash));
        manifest.read(reinterpret_cast<char *>(&hash.flags), sizeof(uint32_t));
        if (!manifest)
            break;
        renderer.shaders_cache_hashs.push_back(hash);
    }
    manifest.close();

    // The records stay valid, the shaders are generated from them again when precompiling
    bool changed = renderer.shaders_cache_hashs.size() != header.count;
    if (header.translator_version != shader::CURRENT_VERSION) {
        LOG_WARN("Current version of cache: {}, is outdated, regenerating the shaders.", header.translator_version);
        remove_generated_shaders(renderer.shaders_path, std::nullopt);
        std::error_code ec;
        fs::remove_all(renderer.shaders_log_path, ec);
        header.features = { NO_FEATURES, NO_FEATURES };
        changed = true;
    }

    const size_t backend = static_cast<size_t>(renderer.current_backend);
    const uint32_t features_mask = renderer.get_features_mask();
    if (header.features[backend] != features_mask) {
        if (header.features[backend] != NO_FEATURES)
            LOG_WARN("Incompatible GPU features enabled, regenerating the shaders");
        // A manifest without the features of this backend does not mean it has no shader: a session that ended
        // before writing it leaves some, and the other backend then writes the manifest. Their features are not known.
        const bool removed = remove_generated_shaders(renderer.shaders_path, renderer.current_backend);
        if (removed) {
            header.features[backend] = features_mask;
            changed = true;
        } else {
            // the shaders left have the same names as the ones generated with the current features
            LOG_ERROR("The shaders made with other GPU features could not all be removed, the shader cache is not used");
            renderer.generated_shaders_stale = true;
        }
    }
    renderer.shaders_cache_features = header.features;

    if (changed)
        save_shaders_cache_hashs(renderer, renderer.shaders_cache_hashs);

    if (renderer.current_backend == Backend::Vulkan) {
        // Read the pipeline cache
        dynamic_cast<vulkan::VKState &>(renderer).pipeline_cache.read_pipeline_cache();
    }

    return !renderer.generated_shaders_stale && !renderer.shaders_cache_hashs.empty();
}

void save_shaders_cache_hashs(State &renderer, std::vector<ShadersHash> &shaders_cache_hashs) {
    fs::create_directories(renderer.shaders_path);
    std::ofstream manifest(renderer.shaders_path / MANIFEST_NAME, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!manifest.is_open())
        return;

    // keep what the other backend generated valid
    ManifestHeader header{
        .magic = MANIFEST_MAGIC,
        .version = MANIFEST_VERSION,
        .translator_version = shader::CURRENT_VERSION,
        .features = renderer.shaders_cache_features,
        .reserved = 0,
        .count = shaders_cache_hashs.size(),
    };
    if (!renderer.generated_shaders_stale)
        header.features[static_cast<size_t>(renderer.current_backend)] = renderer.get_features_mask();
    manifest.write(reinterpret_cast<const char *>(&header), sizeof(header));

    for (const auto &hash : shaders_cache_hashs) {
        manifest.write(reinterpret_cast<const char *>(hash.frag.data()), sizeof(Sha256Hash));
        manifest.write(reinterpret_cast<const char *>(hash.vert.data()), sizeof(Sha256Hash));
        manifest.write(reinterpret_cast<const char *>(&hash.flags), sizeof(uint32_t));
    }
}

// Written once, by whichever backend translates the shader first, and again if it cannot be read.
// Workers of the same backend can translate two variants of a shader at the same time, so the file
// is written aside and then moved.
static void save_shader_record(const fs::path &shader_cache_path, const Sha256Hash &hash, const SceGxmProgram &program, const shader::Hints &hints, bool maskupdate) {
    const fs::path path = get_record_path(shader_cache_path, hash);
    if (fs::exists(path) && load_shader_record(shader_cache_path, hash))
        return;

    std::string data;
    const auto append = [&data](const void *value, size_t size) {
        data.append(reinterpret_cast<const char *>(value), size);
    };
    const auto append_u32 = [&](uint32_t value) {
        append(&value, sizeof(value));
    };

    append_u32(RECORD_MAGIC);
    append_u32(RECORD_VERSION);
    append_u32(maskupdate ? 1 : 0);
    append_u32(static_cast<uint32_t>(hints.color_format));
    // The textures the program does not use are not part of the hash, which is checked when the record is loaded
    const TextureInfo textures_used = gxp::get_textures_used(program);
    for (const auto &textures : { hints.vertex_textures, hints.fragment_textures }) {
        for (size_t i = 0; i < SCE_GXM_MAX_TEXTURE_UNITS; i++)
            append_u32(static_cast<uint32_t>(textures_used[i] ? textures[i] : SCE_GXM_TEXTURE_FORMAT_U8U8U8U8_ABGR));
    }
    const uint32_t attribute_count = hints.attributes ? static_cast<uint32_t>(hints.attributes->size()) : 0;
    append_u32(attribute_count);
    if (attribute_count > 0)
        append(hints.attributes->data(), attribute_count * sizeof(SceGxmVertexAttribute));
    append_u32(program.size);
    append(&program, program.size);

    const fs::path temp_path = fs::path(path).concat(fmt::format(".{}.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id())));
    if (!fs_utils::dump_data(temp_path, data.data(), static_cast<std::streamsize>(data.size())))
        return;

    std::error_code ec;
    fs::rename(temp_path, path, ec);
    if (ec)
        fs::remove(temp_path, ec);
}

std::unique_ptr<ShaderRecord> load_shader_record(const fs::path &shader_cache_path, const Sha256Hash &hash) {
    std::ifstream file(get_record_path(shader_cache_path, hash), std::ios::in | std::ios::binary);
    if (!file.is_open())
        return nullptr;

    const auto read_u32 = [&file]() {
        uint32_t value = 0;
        file.read(reinterpret_cast<char *>(&value), sizeof(value));
        return value;
    };

    if (read_u32() != RECORD_MAGIC || read_u32() != RECORD_VERSION)
        return nullptr;

    auto record = std::make_unique<ShaderRecord>();
    record->maskupdate = read_u32() != 0;
    record->hints.color_format = static_cast<SceGxmColorFormat>(read_u32());
    for (SceGxmTextureFormat &format : record->hints.vertex_textures)
        format = static_cast<SceGxmTextureFormat>(read_u32());
    for (SceGxmTextureFormat &format : record->hints.fragment_textures)
        format = static_cast<SceGxmTextureFormat>(read_u32());

    // a vertex program has at most one attribute per register
    const uint32_t attribute_count = read_u32();
    if (!file || attribute_count > 0x1000)
        return nullptr;
    record->attributes.resize(attribute_count);
    file.read(reinterpret_cast<char *>(record->attributes.data()), attribute_count * sizeof(SceGxmVertexAttribute));
    record->hints.attributes = &record->attributes;

    const uint32_t program_size = read_u32();
    if (!file || program_size < sizeof(SceGxmProgram) || program_size > 0x1000000)
        return nullptr;
    record->program.resize(program_size);
    file.read(reinterpret_cast<char *>(record->program.data()), program_size);
    if (!file || record->get_program().size != program_size || get_shader_hash(record->get_program(), record->hints, TextureInfo().set()) != hash) {
        LOG_WARN("The shader record {} is corrupted", hex_string(hash));
        return nullptr;
    }

    return record;
}

void save_untranslated_shader_record(const fs::path &shader_cache_path, const SceGxmProgram &program, const shader::Hints &hints, bool maskupdate) {
    fs::create_directories(shader_cache_path);
    save_shader_record(shader_cache_path, get_shader_hash(program, hints, gxp::get_textures_used(program)), program, hints, maskupdate);
}

template <typename R>
static R load_shader_generic(const fs::path &shader_path) {
    R source;
    std::ifstream is(shader_path, std::ifstream::binary | std::ifstream::ate);
    if (!is)
        return source;

    const auto end_pos = is.tellg();
    if (end_pos <= 0)
        return source;

    const std::size_t read_size = static_cast<std::size_t>(end_pos);
    source.resize((read_size + sizeof(typename R::value_type) - 1) / sizeof(typename R::value_type));
    is.seekg(0, std::ifstream::beg);
    if (!is.read(reinterpret_cast<char *>(source.data()), static_cast<std::streamsize>(read_size)))
        source.clear();

    return source;
}

static shader::GeneratedShader load_shader_generic(shader::Target target, const SceGxmProgram &program, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shaderlog_path, const char *shader_type_str, const std::string &shader_version, bool shader_cache) {
    // TODO: no need to recompute the hash here
    const Sha256Hash hash = get_shader_hash(program, hints, gxp::get_textures_used(program));
    Sha256Hash variant_hash = get_depth_variant_hash(hash, hints.gl_depth_replacement);
    if (program.is_fragment())
        variant_hash = get_line_variant_hash(get_iterator_variant_hash(get_blend_variant_hash(variant_hash, hints.shader_blend, hints.color_format), hints.vita_iterators), hints.vita_lines);
    if (program.is_fragment())
        variant_hash = get_vita_depth_variant_hash(variant_hash, hints.vita_depth);
    const std::string hash_text = hex_string(variant_hash);
    // Set Shader Hash with Version
    const std::string hash_hex_ver = fmt::format("{}-{}", shader_version, hash_text);
    const auto get_shader_path = [&](const char *ext) {
        return shader_cache_path / fmt::format("{}.{}", hash_hex_ver, ext);
    };
    const auto get_shaderlog_path = [&](const char *ext) {
        return shaderlog_path / fmt::format("{}.{}", hash_hex_ver, ext);
    };

    const auto shader_path = get_shader_path(shader_type_str);
    if (shader_cache) {
        if (target == shader::Target::GLSLOpenGL) {
            std::string source = load_shader_generic<std::string>(shader_path);
            if (!source.empty()) {
                return { source, std::vector<uint32_t>() };
            }
        } else {
            std::vector<uint32_t> source = load_shader_generic<std::vector<uint32_t>>(get_shader_path("spv"));
            if (!source.empty())
                return { "", source };
        }
    }

    LOG_INFO("Generating {} shader {}", shader_type_str, hash_text);

    fs::create_directories(shaderlog_path);

    auto shader_log_path = get_shaderlog_path("gxp");

    // Dump gxp binary
    fs_utils::dump_data(shader_log_path, &program, program.size);
    const auto write_data_with_ext = [&](const std::string &ext, const std::string &data) {
        fs::path out_path;
        if (ext == shader_type_str) {
            out_path = shader_path;
        } else {
            out_path = shader_log_path;
            out_path.replace_extension(ext);
        }
        fs_utils::dump_data(out_path, data.c_str(), data.size());
        return true;
    };

    shader::GeneratedShader source = shader::convert_gxp(program, hash_text, features, target, hints, maskupdate, false, write_data_with_ext);

    // Copy shader generate to shaders cache
    const auto shaders_cache_path = fs::path(shader_cache_path);
    fs::create_directories(shaders_cache_path);

    // so that the other backend can generate it too
    save_shader_record(shader_cache_path, hash, program, hints, maskupdate);

    if (target != shader::Target::GLSLOpenGL) {
        const auto shader_dst_path = get_shader_path("spv");
        fs_utils::dump_data(shader_dst_path, source.spirv.data(), sizeof(uint32_t) * source.spirv.size());
    }

    return source;
}

std::string load_glsl_shader(const SceGxmProgram &program, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache) {
    SceGxmProgramType program_type = program.get_type();

    auto shader_type_to_str = [](SceGxmProgramType type) {
        return (type == SceGxmProgramType::Vertex) ? "vert" : ((type == SceGxmProgramType::Fragment) ? "frag" : "unknown");
    };

    const char *shader_type_str = shader_type_to_str(program_type);

    return load_shader_generic(shader::Target::GLSLOpenGL, program, features, hints, maskupdate, shader_cache_path, shader_log_path, shader_type_str, shader_version, shader_cache).glsl;
}

std::vector<uint32_t> load_spirv_shader(const SceGxmProgram &program, const FeatureState &features, bool is_vulkan, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache) {
    const shader::Target target = is_vulkan ? shader::Target::SpirVVulkan : shader::Target::SpirVOpenGL;
    auto shader_type_to_str = [](SceGxmProgramType type) {
        return (type == SceGxmProgramType::Vertex) ? "vert.spv.txt" : ((type == SceGxmProgramType::Fragment) ? "frag.spv.txt" : "unknown.spv.txt");
    };
    const char *shader_type_str = shader_type_to_str(program.get_type());

    return load_shader_generic(target, program, features, hints, maskupdate, shader_cache_path, shader_log_path, shader_type_str, shader_version, shader_cache).spirv;
}

std::string pre_load_shader_glsl(const fs::path &shader_path) {
    return load_shader_generic<std::string>(shader_path);
}

std::vector<uint32_t> pre_load_shader_spirv(const fs::path &shader_path) {
    return load_shader_generic<std::vector<uint32_t>>(shader_path);
}

} // namespace renderer
