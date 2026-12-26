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
#include <renderer/profile.h>
#include <renderer/shaders.h>
#include <renderer/types.h>

#include <renderer/gl/state.h>
#include <renderer/gl/types.h>

#include <util/log.h>

#include <shader/spirv_recompiler.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <iomanip>
#include <memory>
#include <set>
#include <string_view>
#include <thread>
#include <vector>

namespace renderer::gl {
// AMD reads every sampler of a SPIR-V program from the 2D texture bound to its unit, and draws black
// what a SPIR-V program stores through shader interlock (RX 9070 XT): such programs are built from GLSL there
static bool needs_fallback_glsl_on_amd(const SceGxmProgram &program, const FeatureState &features) {
    if (program.is_fragment() && program.is_frag_color_used() && features.should_use_shader_interlock())
        return true;
    const auto parameters = program.program_parameters();
    for (uint32_t i = 0; i < program.parameter_count; i++) {
        if (parameters[i].category == SCE_GXM_PARAMETER_CATEGORY_SAMPLER && parameters[i].is_sampler_cube())
            return true;
    }
    return false;
}

static bool spirv_fallback_glsl_on_amd(const std::vector<uint32_t> &code) {
    constexpr uint32_t OP_TYPE_IMAGE = 25;
    constexpr uint32_t DIM_CUBE = 3;
    constexpr uint32_t OP_BEGIN_INVOCATION_INTERLOCK = 5364;
    // the instructions start after the 5 words of the header
    for (size_t i = 5; i < code.size();) {
        const uint32_t word_count = code[i] >> 16;
        if (word_count == 0)
            break;
        const uint32_t opcode = code[i] & 0xFFFF;
        if ((opcode == OP_TYPE_IMAGE && i + 3 < code.size() && code[i + 3] == DIM_CUBE) || opcode == OP_BEGIN_INVOCATION_INTERLOCK)
            return true;
        i += word_count;
    }
    return false;
}

// The shaders of a program built from GLSL in place of SPIR-V, kept apart from the SPIR-V shaders
// of the other programs that use the same gxp
static Sha256Hash get_glsl_fallback_hash(Sha256Hash hash) {
    hash[0] ^= 0x5C;
    hash[31] ^= 0xC5;
    return hash;
}

// Report the compilation log of a shader. This blocks until the driver is done with it,
// so it must only be called once the owning program is known to have finished linking.
static void log_shader_error(GLuint shader, const char *type_str) {
    GLint is_compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &is_compiled);
    if (is_compiled != GL_FALSE)
        return;

    GLint log_length = 0;
    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length);
    if (log_length > 1) {
        std::vector<GLchar> log;
        log.resize(log_length);
        glGetShaderInfoLog(shader, log_length, nullptr, log.data());

        LOG_ERROR("Failed to compile {} shader: {}", type_str, log.data());
    } else {
        LOG_ERROR("Failed to compile {} shader", type_str);
    }
}

// When defer_check is set, no status query is performed. Every query other than
// GL_COMPLETION_STATUS_ARB blocks until the driver is done, which is exactly what
// asynchronous compilation is trying to avoid. Errors are then surfaced at link time.
static SharedGLObject compile_glsl(GLenum type, const std::string &source, bool defer_check) {
    R_PROFILE(__func__);

    SharedGLObject shader = std::make_shared<GLObject>();
    if (!shader->init(glCreateShader(type), glDeleteShader)) {
        return SharedGLObject();
    }

    const GLchar *source_glchar = source.c_str();
    const GLint length = static_cast<GLint>(source.length());
    glShaderSource(shader->get(), 1, &source_glchar, &length);

    glCompileShader(shader->get());

    if (defer_check) {
        return shader;
    }

    GLint is_compiled = GL_FALSE;
    glGetShaderiv(shader->get(), GL_COMPILE_STATUS, &is_compiled);
    if (!is_compiled) {
        GLint log_length = 0;
        glGetShaderiv(shader->get(), GL_INFO_LOG_LENGTH, &log_length);
        if (log_length > 1) {
            std::vector<GLchar> log(log_length);
            glGetShaderInfoLog(shader->get(), log_length, nullptr, log.data());
            LOG_ERROR("{}", log.data());
        }
        assert(is_compiled != GL_FALSE);
        return SharedGLObject();
    }

    return shader;
}

static SharedGLObject compile_spirv(GLenum type, const std::vector<std::uint32_t> &source, bool defer_check) {
    R_PROFILE(__func__);

    SharedGLObject shader = std::make_shared<GLObject>();
    if (!shader->init(glCreateShader(type), glDeleteShader)) {
        return SharedGLObject();
    }

    const GLchar *source_glchar = reinterpret_cast<const GLchar *>(source.data());
    const GLint length = static_cast<GLint>(source.size() * sizeof(std::uint32_t));

    GLuint need_compile[1] = { shader->get() };
    const char *shader_entry = (type == GL_VERTEX_SHADER) ? "main_vs" : (type == GL_GEOMETRY_SHADER ? "main_gs" : "main_fs");

    glShaderBinary(1, need_compile, GL_SHADER_BINARY_FORMAT_SPIR_V_ARB, source_glchar, length);
    glSpecializeShaderARB(need_compile[0], shader_entry, 0, nullptr, nullptr);

    if (defer_check) {
        return shader;
    }

    GLint is_compiled = GL_FALSE;
    glGetShaderiv(shader->get(), GL_COMPILE_STATUS, &is_compiled);
    if (!is_compiled) {
        GLint log_length = 0;
        glGetShaderiv(shader->get(), GL_INFO_LOG_LENGTH, &log_length);
        if (log_length > 1) {
            std::vector<GLchar> log(log_length);
            glGetShaderInfoLog(shader->get(), log_length, nullptr, log.data());
            LOG_ERROR("{}", log.data());
        }
        assert(is_compiled != GL_FALSE);
        return SharedGLObject();
    }

    return shader;
}

// Issue the link without waiting for it. No status query is performed here.
static SharedGLObject link_program(const SharedGLObject &frag_shader, const SharedGLObject &vert_shader, const SharedGLObject &geom_shader = SharedGLObject()) {
    SharedGLObject program = std::make_shared<GLObject>();
    if (!program->init(glCreateProgram(), glDeleteProgram)) {
        return SharedGLObject();
    }

    glAttachShader(program->get(), frag_shader->get());
    glAttachShader(program->get(), vert_shader->get());
    if (geom_shader)
        glAttachShader(program->get(), geom_shader->get());
    glLinkProgram(program->get());

    return program;
}

// Collect the result of a link that is known to be complete. Blocking queries are fine here.
static bool finalize_program(const PendingProgram &pending) {
    const GLuint program = pending.program->get();

    GLint is_linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &is_linked);

    if (is_linked == GL_FALSE) {
        GLint log_length = 0;
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &log_length);
        if (log_length > 1) {
            std::vector<GLchar> log(log_length);
            glGetProgramInfoLog(program, log_length, nullptr, log.data());
            LOG_ERROR("{}\n", log.data());
        }

        // The shader status checks were skipped when the compilation was issued,
        // so this is our first chance to tell whether a shader is at fault.
        log_shader_error(pending.frag_shader->get(), "fragment");
        log_shader_error(pending.vert_shader->get(), "vertex");
    }

    glDetachShader(program, pending.frag_shader->get());
    glDetachShader(program, pending.vert_shader->get());
    if (pending.geom_shader)
        glDetachShader(program, pending.geom_shader->get());

    return is_linked != GL_FALSE;
}

// Link and wait for the result, for the paths where blocking is acceptable.
static SharedGLObject link_program_sync(ProgramCache &program_cache, const SharedGLObject &frag_shader, const SharedGLObject &vert_shader, const ProgramHashes &hashes, const SharedGLObject &geom_shader = SharedGLObject()) {
    SharedGLObject program = link_program(frag_shader, vert_shader, geom_shader);
    if (!program) {
        return SharedGLObject();
    }

    const PendingProgram pending{ hashes, program, frag_shader, vert_shader, geom_shader };
    if (!finalize_program(pending)) {
        program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
        return SharedGLObject();
    }

    program_cache[hashes] = { program, ProgramStatus::Ready };

    return program;
}

static SharedGLObject get_or_compile_source(GLState &renderer, ShaderCache &cache, const Sha256Hash &hash, GLenum type, const ShaderTranslation &source, bool spirv) {
    // A job started before the SPIR-V setting changed neither reuses nor leaves objects of its format
    // in the caches, which only hold the current one
    const bool cacheable = spirv == renderer.shader_cache_spirv;
    if (cacheable) {
        const auto cached = cache.find(hash);
        if (cached != cache.end() && cached->second)
            return cached->second;
    }

    SharedGLObject obj = spirv ? compile_spirv(type, source.spirv, false) : compile_glsl(type, source.glsl, false);
    if (cacheable)
        cache[hash] = obj;
    renderer.shaders_count_compiled++;
    return obj;
}

void GLState::poll_pending_programs() {
    if (compile_worker && !worker_programs.empty()) {
        for (const uint64_t id : compile_worker->take_done()) {
            const auto it = worker_programs.find(id);
            if (it == worker_programs.end())
                continue;

            // The driver has it in its cache now, so this is cheap
            const WorkerProgram &job = it->second;
            const SharedGLObject frag = get_or_compile_source(*this, fragment_shader_cache, std::get<0>(job.hashes), GL_FRAGMENT_SHADER, *job.frag, job.spirv);
            const SharedGLObject vert = get_or_compile_source(*this, vertex_shader_cache, std::get<1>(job.hashes), GL_VERTEX_SHADER, *job.vert, job.spirv);
            if (!frag || !vert || !link_program_sync(program_cache, frag, vert, job.hashes)) {
                LOG_CRITICAL("Failed to link program");
                program_cache[job.hashes] = { SharedGLObject(), ProgramStatus::Failed };
            }

            worker_programs.erase(it);
        }
    }

    if (pending_programs.empty())
        return;

    for (auto it = pending_programs.begin(); it != pending_programs.end();) {
        GLint completed = GL_FALSE;
        glGetProgramiv(it->program->get(), GL_COMPLETION_STATUS_ARB, &completed);

        if (completed == GL_FALSE) {
            ++it;
            continue;
        }

        if (finalize_program(*it)) {
            program_cache[it->hashes] = { it->program, ProgramStatus::Ready };
        } else {
            LOG_CRITICAL("Failed to link program asynchronously");
            // Keep the entry around so that we do not retry this program every single draw.
            program_cache[it->hashes] = { SharedGLObject(), ProgramStatus::Failed };
        }

        it = pending_programs.erase(it);
    }
}

void GLState::shader_translate_thread() {
    // The render thread can wait for this one
    mark_renderer_thread();
    while (true) {
        ShaderTranslateRequest *request = nullptr;

        {
            std::unique_lock<std::mutex> lock(shader_translate_queue_mutex);
            shader_translate_queue_cond.wait(lock, [this] {
                return shader_translate_abort || !shader_translate_queue.empty();
            });

            if (shader_translate_abort)
                return;

            request = shader_translate_queue.front();
            shader_translate_queue.pop_front();
        }

        // Nothing here touches GL: this is the gxp -> GLSL/SPIR-V recompilation only,
        // which is also what the vulkan backend already runs on its worker threads.
        bool ok = false;
        if (request->spirv) {
            request->target->spirv = load_spirv_shader(*request->program, request->features, false, request->hints, request->maskupdate,
                shaders_path, shaders_log_path, request->shader_version + "spv", request->use_shader_cache);
            ok = !request->target->spirv.empty();
        } else {
            request->target->glsl = load_glsl_shader(*request->program, request->features, request->hints, request->maskupdate,
                shaders_path, shaders_log_path, request->shader_version, request->use_shader_cache);
            ok = !request->target->glsl.empty();
        }

        // Publishes the generated source to the render thread.
        request->target->status.store(ok ? ShaderStatus::Ready : ShaderStatus::Failed, std::memory_order_release);

        request->refcount->fetch_sub(1, std::memory_order_release);
        delete request;
    }
}

// Asynchronous counterpart of get_or_compile_shader. The expensive recompilation is handed
// to a worker thread, and the GL object is only created here, on the render thread, once the
// generated source is available.
static SharedGLObject get_or_translate_shader(GLState &renderer, const SceGxmProgram *program, std::atomic<uint32_t> *refcount,
    const FeatureState &shader_features, const std::string &version,
    const Sha256Hash &hash, ShaderCache &cache, const GLenum type, const shader::Hints &hints,
    bool shader_cache, bool spirv, bool maskupdate, bool &is_translating) {
    is_translating = false;

    const auto cached = cache.find(hash);
    if (cached != cache.end()) {
        // A null entry means we already tried and failed.
        return cached->second;
    }

    const bool use_spirv = renderer.features.spirv_shader && spirv;
    // The setting can change while a translation is in flight, so the format is part of the key
    const auto translation_key = std::make_pair(hash, use_spirv);

    std::shared_ptr<ShaderTranslation> entry;
    {
        // Lock ordering is always shader_translations_mutex then shader_translate_queue_mutex.
        std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);

        const auto it = renderer.shader_translations.find(translation_key);
        if (it == renderer.shader_translations.end()) {
            entry = std::make_shared<ShaderTranslation>();
            renderer.shader_translations.emplace(translation_key, entry);

            auto *request = new ShaderTranslateRequest();
            request->target = entry;
            request->program = program;
            request->refcount = refcount;
            request->is_vertex = (type == GL_VERTEX_SHADER);
            request->maskupdate = maskupdate;
            request->spirv = use_spirv;
            request->use_shader_cache = shader_cache;
            request->features = shader_features;
            request->shader_version = version;
            request->hints = hints;
            if (hints.attributes)
                request->attributes = *hints.attributes;
            request->hints.attributes = &request->attributes;

            // Tell SceGxm that it must not destroy the program under our feet.
            refcount->fetch_add(1, std::memory_order_relaxed);
            renderer.enqueue_shader_translation(request);

            is_translating = true;
            return SharedGLObject();
        }

        entry = it->second;
    }

    const ShaderStatus status = entry->status.load(std::memory_order_acquire);
    if (status == ShaderStatus::Translating) {
        is_translating = true;
        return SharedGLObject();
    }

    SharedGLObject obj;
    if (status == ShaderStatus::Ready) {
        obj = use_spirv ? compile_spirv(type, entry->spirv, renderer.defer_gl_status_checks)
                        : compile_glsl(type, entry->glsl, renderer.defer_gl_status_checks);
        renderer.shaders_count_compiled++;
    } else {
        LOG_CRITICAL("Failed to translate shader:\n{}", hex_string(hash));
    }

    cache.emplace(hash, obj);

    {
        std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);
        renderer.shader_translations.erase(translation_key);
    }

    return obj;
}

// A shader compiled right away must not be translated next to a worker doing the same: both go
// through the same cache file. Wait for that worker and drop its result, the caller translates again.
static void wait_for_translation(GLState &renderer, const Sha256Hash &hash, bool use_spirv) {
    const auto key = std::make_pair(hash, use_spirv);
    std::shared_ptr<ShaderTranslation> entry;
    {
        std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);
        const auto it = renderer.shader_translations.find(key);
        if (it == renderer.shader_translations.end())
            return;
        entry = it->second;
    }

    while (entry->status.load(std::memory_order_acquire) == ShaderStatus::Translating)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);
    renderer.shader_translations.erase(key);
}

// Same as get_or_translate_shader, but keeps the source for the compile worker instead of
// creating the GL shader object.
static std::shared_ptr<const ShaderTranslation> get_translated_source(GLState &renderer, const SceGxmProgram *program, std::atomic<uint32_t> *refcount,
    const FeatureState &shader_features, const std::string &version,
    const Sha256Hash &hash, const GLenum type, const shader::Hints &hints, bool shader_cache, bool spirv, bool maskupdate, bool &is_translating) {
    is_translating = false;

    // Translations of the other format are not interchangeable, so the format is part of the key
    const auto key = std::make_pair(hash, spirv);
    auto &sources = renderer.shader_sources[type == GL_VERTEX_SHADER];
    const auto cached = sources.find(key);
    if (cached != sources.end())
        return cached->second;

    std::shared_ptr<ShaderTranslation> entry;
    {
        std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);

        const auto it = renderer.shader_translations.find(key);
        if (it == renderer.shader_translations.end()) {
            entry = std::make_shared<ShaderTranslation>();
            renderer.shader_translations.emplace(key, entry);

            auto *request = new ShaderTranslateRequest();
            request->target = entry;
            request->program = program;
            request->refcount = refcount;
            request->is_vertex = (type == GL_VERTEX_SHADER);
            request->maskupdate = maskupdate;
            request->spirv = spirv;
            request->use_shader_cache = shader_cache;
            request->features = shader_features;
            request->shader_version = version;
            request->hints = hints;
            if (hints.attributes)
                request->attributes = *hints.attributes;
            request->hints.attributes = &request->attributes;

            refcount->fetch_add(1, std::memory_order_relaxed);
            renderer.enqueue_shader_translation(request);

            is_translating = true;
            return nullptr;
        }

        entry = it->second;
    }

    const ShaderStatus status = entry->status.load(std::memory_order_acquire);
    if (status == ShaderStatus::Translating) {
        is_translating = true;
        return nullptr;
    }

    if (status != ShaderStatus::Ready) {
        LOG_CRITICAL("Failed to translate shader:\n{}", hex_string(hash));
        entry = nullptr;
    }
    sources.emplace(key, entry);

    {
        std::lock_guard<std::mutex> guard(renderer.shader_translations_mutex);
        renderer.shader_translations.erase(key);
    }

    return entry;
}

static void add_to_manifest(GLState &renderer, const ShadersHash &program) {
    if (std::ranges::find(renderer.shaders_cache_hashs, program) == renderer.shaders_cache_hashs.end()) {
        renderer.shaders_cache_hashs.push_back(program);
        renderer.shaders_cache_hashs_dirty = true;
    }
}

// The hashes compile_program uses for a program of the manifest
static ProgramHashes get_program_hashes(const ShadersHash &program) {
    const bool depth_replacement = (program.flags & ShadersHash::GL_DEPTH_REPLACEMENT) != 0;
    return ProgramHashes(get_depth_variant_hash(program.frag, depth_replacement), get_depth_variant_hash(program.vert, depth_replacement));
}

// Shaders built once the game used the mask or disabled one side are stored under another
// version, which the next launch must start with to find them.
static void restore_shader_variants(GLState &renderer) {
    const std::string prefix = fmt::format("v{}", shader::CURRENT_VERSION);
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(renderer.shaders_path, ec)) {
        const std::string name = entry.path().filename().string();
        const size_t dash = name.find('-');
        if (!name.starts_with(prefix) || dash == std::string::npos || dash < prefix.size())
            continue;
        const std::string_view tag(name.data() + prefix.size(), dash - prefix.size());
        if (!std::ranges::all_of(tag, [](char c) { return c >= 'a' && c <= 'z'; }))
            continue;
        if (renderer.features.use_mask_bit && tag.find("nm") == std::string_view::npos)
            renderer.mask_used = true;
        if (tag.find("ns") == std::string_view::npos)
            renderer.side_disable_used = true;
    }
    renderer.update_shader_version();
}

void pre_compile_programs(GLState &renderer, const std::vector<ShadersHash> &hashes, bool spirv, const GLState::PrecompileProgress &on_progress) {
    if (!fs::exists(renderer.shaders_path) || fs::is_empty(renderer.shaders_path))
        return;

    restore_shader_variants(renderer);

    // A program cannot mix GLSL and SPIR-V shaders, see compile_program
    const bool use_spirv = renderer.features.spirv_shader && spirv;
    if (use_spirv != renderer.shader_cache_spirv) {
        renderer.fragment_shader_cache.clear();
        renderer.vertex_shader_cache.clear();
        renderer.shader_cache_spirv = use_spirv;
    }

    // same as in compile_program
    FeatureState fragment_features = renderer.features;
    fragment_features.use_mask_bit = renderer.features.use_mask_bit && renderer.mask_used;
    fragment_features.discard_disabled_side = renderer.side_disable_used;

    using Stage = GLState::PrecompileStage;
    const auto report = [&](Stage stage, int done, int total) {
        if (on_progress)
            on_progress(stage, done, total);
    };

    // the programs, compiled ones included
    const int total = static_cast<int>(hashes.size());
    int done = 0;
    std::vector<ShadersHash> missing;
    missing.reserve(hashes.size());

    for (const ShadersHash &hash : hashes) {
        if (renderer.program_cache.contains(get_program_hashes(hash)))
            done++;
        else
            missing.push_back(hash);
    }

    if (missing.empty()) {
        report(Stage::Compiling, done, total);
        return;
    }

    // the shaders of these programs, each one once
    struct ShaderToLoad {
        Sha256Hash program_hash;
        bool depth_replacement;
        GLenum type;
    };
    std::vector<ShaderToLoad> shaders_to_load;
    {
        std::set<Sha256Hash> listed_frag;
        std::set<Sha256Hash> listed_vert;
        const auto list = [&](const Sha256Hash &program_hash, bool depth_replacement, GLenum type) {
            const bool is_vertex = (type == GL_VERTEX_SHADER);
            const ShaderCache &cache = is_vertex ? renderer.vertex_shader_cache : renderer.fragment_shader_cache;
            const Sha256Hash hash = get_depth_variant_hash(program_hash, depth_replacement);
            if (!cache.contains(hash) && (is_vertex ? listed_vert : listed_frag).insert(hash).second)
                shaders_to_load.push_back({ program_hash, depth_replacement, type });
        };
        for (const ShadersHash &hash : missing) {
            const bool depth_replacement = (hash.flags & ShadersHash::GL_DEPTH_REPLACEMENT) != 0;
            list(hash.frag, depth_replacement, GL_FRAGMENT_SHADER);
            list(hash.vert, depth_replacement, GL_VERTEX_SHADER);
        }
    }

    // Kick off all missing shader compilations before querying status so parallel shader compile threads saturate CPU cores
    struct PendingShader {
        Sha256Hash hash;
        SharedGLObject obj;
        GLenum type;
    };
    std::vector<PendingShader> pending_shaders;
    pending_shaders.reserve(shaders_to_load.size());

    auto queue_shader = [&](const Sha256Hash &program_hash, bool depth_replacement, GLenum type) {
        const bool is_vertex = (type == GL_VERTEX_SHADER);
        const Sha256Hash hash = get_depth_variant_hash(program_hash, depth_replacement);

        // same names as in load_shader_generic
        const char *type_str = is_vertex ? "vert" : "frag";
        const std::string hash_hex = hex_string(hash);
        std::string glsl;
        std::vector<uint32_t> spirv_code;
        const auto load = [&](const std::string &version) {
            if (use_spirv)
                spirv_code = pre_load_shader_spirv(renderer.shaders_path / fmt::format("{}spv-{}.spv", version, hash_hex));
            else
                glsl = pre_load_shader_glsl(renderer.shaders_path / fmt::format("{}-{}.{}", version, hash_hex, type_str));
            return !glsl.empty() || !spirv_code.empty();
        };
        bool found = load(renderer.shader_version);
        // vertex shaders are the same in every variant, and a pair built before the variant changed keeps its older file
        if (!found && is_vertex) {
            for (const char *tag : { "nmns", "nm", "ns", "" }) {
                const std::string version = fmt::format("v{}{}", shader::CURRENT_VERSION, tag);
                if (version != renderer.shader_version && (found = load(version)))
                    break;
            }
        }

        if (!found) {
            // Listed by the vulkan renderer, or generated by another version of the translator: translate
            // it again and keep the result for the next launch
            const std::unique_ptr<ShaderRecord> record = load_shader_record(renderer.shaders_path, program_hash);
            if (!record) {
                LOG_WARN("{} shader is not in the cache: {}", type_str, hash_hex);
                return;
            }

            record->hints.gl_depth_replacement = depth_replacement;
            const FeatureState &features = is_vertex ? renderer.features : fragment_features;
            if (use_spirv)
                spirv_code = load_spirv_shader(record->get_program(), features, false, record->hints, record->maskupdate,
                    renderer.shaders_path, renderer.shaders_log_path, renderer.shader_version + "spv", true);
            else
                glsl = load_glsl_shader(record->get_program(), features, record->hints, record->maskupdate,
                    renderer.shaders_path, renderer.shaders_log_path, renderer.shader_version, true);
            if (glsl.empty() && spirv_code.empty())
                return;
        }

        SharedGLObject shader = std::make_shared<GLObject>();
        if (!shader->init(glCreateShader(type), glDeleteShader))
            return;

        if (use_spirv) {
            const GLuint shader_id = shader->get();
            glShaderBinary(1, &shader_id, GL_SHADER_BINARY_FORMAT_SPIR_V_ARB, spirv_code.data(), static_cast<GLsizei>(spirv_code.size() * sizeof(uint32_t)));
            glSpecializeShaderARB(shader_id, is_vertex ? "main_vs" : "main_fs", 0, nullptr, nullptr);
        } else {
            const GLchar *src_ptr = glsl.c_str();
            const GLint src_len = static_cast<GLint>(glsl.length());
            glShaderSource(shader->get(), 1, &src_ptr, &src_len);
            glCompileShader(shader->get());
        }
        if (use_spirv && renderer.spirv_amd_glsl_fallback && spirv_fallback_glsl_on_amd(spirv_code))
            renderer.spirv_glsl_fallback_shaders.insert(hash);
        pending_shaders.push_back({ hash, std::move(shader), type });
    };

    // Loading: read the shaders, or translate them again, and hand them to the driver
    const int load_total = static_cast<int>(shaders_to_load.size());
    report(Stage::Loading, 0, load_total);
    for (int i = 0; i < load_total; i++) {
        if (renderer.render_abort.load(std::memory_order_relaxed))
            return;
        const ShaderToLoad &shader = shaders_to_load[i];
        queue_shader(shader.program_hash, shader.depth_replacement, shader.type);
        report(Stage::Loading, i + 1, load_total);
    }

    // Compiling: link the programs. Counted in programs, the link also waits for the shaders, whose
    // compilation is checked once the links are done so that it does not hold them back
    const int compile_total = static_cast<int>(missing.size());
    int compiled = 0;
    report(Stage::Compiling, 0, compile_total);

    for (auto &pending : pending_shaders) {
        if (pending.type == GL_FRAGMENT_SHADER)
            renderer.fragment_shader_cache.emplace(pending.hash, pending.obj);
        else
            renderer.vertex_shader_cache.emplace(pending.hash, pending.obj);
    }

    // Kick off all program links before querying link status
    struct PendingLink {
        ShadersHash hash;
        SharedGLObject program;
        SharedGLObject frag;
        SharedGLObject vert;
    };
    std::vector<PendingLink> pending_links;
    pending_links.reserve(missing.size());
    // AMD does the work of the link in glLinkProgram itself: the links issued so far are counted as
    // each new one is issued, otherwise the count would only move once they all are.
    // Without parallel compilation, each link is waited for before the next one is issued.
    std::vector<bool> link_finished;
    link_finished.reserve(missing.size());
    size_t links_finished = 0;
    const auto poll_links = [&]() {
        size_t newly = 0;
        for (size_t i = 0; i < pending_links.size(); i++) {
            if (link_finished[i])
                continue;
            GLint completed = GL_TRUE;
            // the link status waits for the link to finish
            if (renderer.support_parallel_shader_compile)
                glGetProgramiv(pending_links[i].program->get(), GL_COMPLETION_STATUS_ARB, &completed);
            else
                glGetProgramiv(pending_links[i].program->get(), GL_LINK_STATUS, &completed);
            if (renderer.support_parallel_shader_compile && completed == GL_FALSE)
                continue;
            link_finished[i] = true;
            newly++;
        }
        links_finished += newly;
        compiled += static_cast<int>(newly);
        report(Stage::Compiling, compiled, compile_total);
        return newly;
    };

    for (const ShadersHash &hash : missing) {
        if (renderer.render_abort.load(std::memory_order_relaxed))
            return;

        const ProgramHashes program_hashes = get_program_hashes(hash);
        // built from GLSL when they are first drawn, see compile_program
        if (renderer.spirv_glsl_fallback_shaders.contains(std::get<0>(program_hashes)) || renderer.spirv_glsl_fallback_shaders.contains(std::get<1>(program_hashes))) {
            report(Stage::Compiling, ++compiled, compile_total);
            continue;
        }
        const auto frag_it = renderer.fragment_shader_cache.find(std::get<0>(program_hashes));
        const auto vert_it = renderer.vertex_shader_cache.find(std::get<1>(program_hashes));
        if (frag_it == renderer.fragment_shader_cache.end() || vert_it == renderer.vertex_shader_cache.end()) {
            report(Stage::Compiling, ++compiled, compile_total);
            continue;
        }

        SharedGLObject program = std::make_shared<GLObject>();
        if (!program->init(glCreateProgram(), glDeleteProgram)) {
            report(Stage::Compiling, ++compiled, compile_total);
            continue;
        }

        glAttachShader(program->get(), frag_it->second->get());
        glAttachShader(program->get(), vert_it->second->get());
        glLinkProgram(program->get());
        pending_links.push_back({ hash, std::move(program), frag_it->second, vert_it->second });
        link_finished.push_back(false);
        poll_links();
    }

    while (links_finished < pending_links.size()) {
        if (renderer.render_abort.load(std::memory_order_relaxed))
            return;
        if (poll_links() == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    for (auto &pending : pending_links) {
        if (renderer.render_abort.load(std::memory_order_relaxed))
            return;

        GLint is_linked = GL_FALSE;
        glGetProgramiv(pending.program->get(), GL_LINK_STATUS, &is_linked);
        if (is_linked != GL_FALSE) {
            glDetachShader(pending.program->get(), pending.frag->get());
            glDetachShader(pending.program->get(), pending.vert->get());
            renderer.program_cache[get_program_hashes(pending.hash)] = { std::move(pending.program), ProgramStatus::Ready };
            renderer.programs_count_pre_compiled++;
        } else {
            GLint log_length = 0;
            glGetProgramiv(pending.program->get(), GL_INFO_LOG_LENGTH, &log_length);
            if (log_length > 1) {
                std::vector<GLchar> log(log_length);
                glGetProgramInfoLog(pending.program->get(), log_length, nullptr, log.data());
                LOG_ERROR("{}\n", log.data());
            }
        }
    }

    // drop the shaders that failed, they are compiled again when drawn
    for (auto &pending : pending_shaders) {
        GLint is_compiled = GL_FALSE;
        glGetShaderiv(pending.obj->get(), GL_COMPILE_STATUS, &is_compiled);
        if (is_compiled)
            continue;
        GLint log_length = 0;
        glGetShaderiv(pending.obj->get(), GL_INFO_LOG_LENGTH, &log_length);
        if (log_length > 1) {
            std::vector<GLchar> log(log_length);
            glGetShaderInfoLog(pending.obj->get(), log_length, nullptr, log.data());
            LOG_ERROR("{}", log.data());
        }
        ShaderCache &cache = pending.type == GL_FRAGMENT_SHADER ? renderer.fragment_shader_cache : renderer.vertex_shader_cache;
        cache.erase(pending.hash);
    }
    report(Stage::Compiling, compile_total, compile_total);
}

static SharedGLObject get_or_compile_shader(const SceGxmProgram *program, const FeatureState &features, const Sha256Hash &hash,
    ShaderCache &cache, const GLenum type, const shader::Hints &hints, bool shader_cache, bool spirv, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, uint32_t &shaders_count_compiled, bool defer_check) {
    const auto cached = cache.find(hash);
    if (cached == cache.end()) {
        SharedGLObject obj = nullptr;

        // Need to compile new one and add it to cache
        if (features.spirv_shader && spirv) {
            obj = compile_spirv(type, load_spirv_shader(*program, features, false, hints, maskupdate, shader_cache_path, shader_log_path, shader_version + "spv", shader_cache), defer_check);
        } else {
            obj = compile_glsl(type, load_glsl_shader(*program, features, hints, maskupdate, shader_cache_path, shader_log_path, shader_version, shader_cache), defer_check);
        }

        cache.emplace(hash, obj);

        shaders_count_compiled++;

        return obj;
    }

    return cached->second;
}

// A program that started compiling for a draw that could be dropped, and is now needed by one that
// cannot be. Gives up after a while, the draw is then dropped like the others.
static void wait_for_program(GLState &renderer, const ProgramHashes &hashes) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto it = renderer.program_cache.find(hashes);
        if (it == renderer.program_cache.end() || it->second.status != ProgramStatus::Compiling)
            return;

        renderer.poll_pending_programs();

        const auto again = renderer.program_cache.find(hashes);
        if (again == renderer.program_cache.end() || again->second.status != ProgramStatus::Compiling)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// The geometry shader giving the fragment shader taking these inputs the corners of the triangles, what it computes
// the depth of a Vita from, or both
static SharedGLObject get_vita_iterator_shader(GLState &renderer, const std::vector<uint32_t> &locations, bool corners, bool depth, bool window_depth, bool spirv) {
    // the inputs it passes on, then what it adds for them
    std::vector<uint32_t> key = locations;
    key.push_back(~0U - (corners ? 1U : 0U) - (depth ? 2U : 0U));
    SharedGLObject &shader = renderer.vita_iterator_shaders[{ key, window_depth, spirv }];
    if (!shader) {
        if (corners)
            LOG_INFO_ONCE("Interpolating the inputs of triangles as the Vita does, with a geometry shader");
        if (depth)
            LOG_INFO_ONCE("Computing the depth of triangles as the Vita does, with a geometry shader");
        const shader::GeneratedShader source = shader::create_vita_iterator_geometry_shader(locations, corners, depth, window_depth, false, spirv ? shader::Target::SpirVOpenGL : shader::Target::GLSLOpenGL);
        shader = spirv ? compile_spirv(GL_GEOMETRY_SHADER, source.spirv, false) : compile_glsl(GL_GEOMETRY_SHADER, source.glsl, false);
    }
    return shader;
}

// The geometry shader turning the lines into quads for the fragment shader taking these inputs to pick their pixels from
static SharedGLObject get_vita_line_shader(GLState &renderer, const std::vector<uint32_t> &locations, bool with_corners, bool window_depth, bool spirv) {
    SharedGLObject &shader = renderer.vita_line_shaders[{ locations, with_corners, window_depth, spirv }];
    if (!shader) {
        LOG_INFO_ONCE("Drawing lines as the Vita does, with a geometry shader");
        const shader::GeneratedShader source = shader::create_vita_line_geometry_shader(locations, with_corners, window_depth, spirv ? shader::Target::SpirVOpenGL : shader::Target::GLSLOpenGL);
        shader = spirv ? compile_spirv(GL_GEOMETRY_SHADER, source.spirv, false) : compile_glsl(GL_GEOMETRY_SHADER, source.glsl, false);
    }
    return shader;
}

SharedGLObject compile_program(GLState &renderer, GLContext &context, const GxmRecordState &state, const FeatureState &features, const MemState &mem,
    bool shader_cache, bool spirv, bool maskupdate, bool *is_compiling) {
    R_PROFILE(__func__);

    if (is_compiling)
        *is_compiling = false;

    // A program cannot mix GLSL and SPIR-V shaders, so the stage objects of the other format are
    // dropped when the setting changes. Programs that are linked already stay valid.
    const bool use_spirv = features.spirv_shader && spirv;
    if (use_spirv != renderer.shader_cache_spirv) {
        renderer.fragment_shader_cache.clear();
        renderer.vertex_shader_cache.clear();
        renderer.shader_cache_spirv = use_spirv;
    }

    assert(state.fragment_program);
    assert(state.vertex_program);

    // Non-const because the asynchronous path takes a reference on compile_threads_on,
    // which SceGxm waits on before destroying a program. Same as the vulkan backend.
    SceGxmVertexProgram &vertex_program_gxm = *state.vertex_program.get(mem);
    SceGxmFragmentProgram &fragment_program_gxm = *state.fragment_program.get(mem);

    GLFragmentProgram &fragment_program = *reinterpret_cast<GLFragmentProgram *>(
        fragment_program_gxm.renderer_data.get());

    // the shaders which blend are variants of the fragment program, the draw says whether its one does (see draw)
    const uint32_t shader_blend = context.shader_hints.shader_blend;
    // A program with one of the geometry shaders of high accuracy is built from GLSL, which is what the render tests
    // check against a Vita: given as SPIR-V, such a program draws nothing on AMD (RX 9070 XT). On AMD so is a variant
    // which blends, as it stores through shader interlock too, whatever its gxp does
    const bool vita_geometry = context.shader_hints.vita_iterators || context.shader_hints.vita_lines || context.shader_hints.vita_depth;
    const bool glsl_fallback = use_spirv
        && (vita_geometry
            || (renderer.spirv_amd_glsl_fallback
                && (needs_fallback_glsl_on_amd(*fragment_program_gxm.program.get(mem), features) || needs_fallback_glsl_on_amd(*vertex_program_gxm.program.get(mem), features)
                    || (shader_blend && features.should_use_shader_interlock()))));
    const bool program_spirv = use_spirv && !glsl_fallback;

    Sha256Hash fragment_hash = get_blend_variant_hash(get_depth_variant_hash(state.fragment_program_hash, context.shader_hints.gl_depth_replacement), shader_blend, state.color_surface.colorFormat);
    // and so are those which interpolate from the corners of the triangle, with a geometry shader
    const bool vita_iterators = context.shader_hints.vita_iterators;
    fragment_hash = get_iterator_variant_hash(fragment_hash, vita_iterators);
    // and those which pick the pixels of lines
    const bool vita_lines = context.shader_hints.vita_lines;
    fragment_hash = get_line_variant_hash(fragment_hash, vita_lines);
    // and those which write the depth of a Vita
    const bool vita_depth = context.shader_hints.vita_depth;
    fragment_hash = get_vita_depth_variant_hash(fragment_hash, vita_depth);
    Sha256Hash vertex_hash = get_depth_variant_hash(state.vertex_program_hash, context.shader_hints.gl_depth_replacement);
    if (glsl_fallback) {
        fragment_hash = get_glsl_fallback_hash(fragment_hash);
        vertex_hash = get_glsl_fallback_hash(vertex_hash);
    }
    const ProgramHashes hashes(fragment_hash, vertex_hash);
    // the manifest is shared with the vulkan renderer, so the depth variant is a flag there
    const ShadersHash manifest_entry{ state.fragment_program_hash, state.vertex_program_hash,
        context.shader_hints.gl_depth_replacement ? ShadersHash::GL_DEPTH_REPLACEMENT : 0u };

    // Draws with effects that cannot be dropped wait for their program instead of being skipped while
    // it compiles: mask updates, stores to guest memory and passes that only write depth or stencil
    const bool synchronous = maskupdate || may_store_to_memory(state, mem) || (state.skip_color_output && may_write_depth_stencil(state));
    if (synchronous)
        wait_for_program(renderer, hashes);

    // First pass, trying to find the program, since link is costly
    const ProgramCache::const_iterator cached = renderer.program_cache.find(hashes);
    if (cached != renderer.program_cache.end()) {
        if (cached->second.status == ProgramStatus::Compiling && is_compiling)
            *is_compiling = true;

        return cached->second.status == ProgramStatus::Ready ? cached->second.program : SharedGLObject();
    }

    // No... It doesn't exist. Now we try to find each object. If it doesn't exist then we can kind
    // of compile it again.

    // update the hints
    context.shader_hints.color_format = state.color_surface.colorFormat;
    context.shader_hints.attributes = &vertex_program_gxm.attributes;

    // the fragment shaders skip the per-pixel tests that may discard until the game needs them
    FeatureState fragment_features = features;
    fragment_features.use_mask_bit = features.use_mask_bit && renderer.mask_used;
    fragment_features.discard_disabled_side = renderer.side_disable_used;

    const bool use_async = renderer.use_async_compilation && !synchronous;
    const bool defer_check = renderer.defer_gl_status_checks && !synchronous;

    SharedGLObject fragment_shader;
    SharedGLObject vertex_shader;

    // the worker links a vertex and a fragment shader only
    CompileWorker *compile_worker = use_async && !vita_iterators && !vita_lines && !vita_depth ? renderer.get_compile_worker() : nullptr;
    if (compile_worker) {
        bool frag_translating = false;
        bool vert_translating = false;

        auto frag_source = get_translated_source(renderer, fragment_program_gxm.program.get(mem), &fragment_program_gxm.compile_threads_on, fragment_features, renderer.shader_version,
            fragment_hash, GL_FRAGMENT_SHADER, context.shader_hints, shader_cache, program_spirv, maskupdate, frag_translating);
        auto vert_source = get_translated_source(renderer, vertex_program_gxm.program.get(mem), &vertex_program_gxm.compile_threads_on, features, renderer.shader_version,
            vertex_hash, GL_VERTEX_SHADER, context.shader_hints, shader_cache, program_spirv, false, vert_translating);

        if (frag_translating || vert_translating) {
            if (is_compiling)
                *is_compiling = true;
            return SharedGLObject();
        }

        if (!frag_source || !vert_source) {
            renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
            return SharedGLObject();
        }

        add_to_manifest(renderer, manifest_entry);

        const uint64_t id = renderer.next_worker_job++;
        renderer.worker_programs[id] = { hashes, frag_source, vert_source, program_spirv };
        renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Compiling };
        compile_worker->submit({ id, std::move(frag_source), std::move(vert_source), program_spirv });

        if (is_compiling)
            *is_compiling = true;
        return SharedGLObject();
    }

    if (use_async) {
        // Both are requested before bailing out, so that they are translated in parallel
        // instead of one draw apart.
        bool frag_translating = false;
        bool vert_translating = false;

        fragment_shader = get_or_translate_shader(renderer, fragment_program_gxm.program.get(mem), &fragment_program_gxm.compile_threads_on, fragment_features, renderer.shader_version,
            fragment_hash, renderer.fragment_shader_cache, GL_FRAGMENT_SHADER, context.shader_hints,
            shader_cache, program_spirv, maskupdate, frag_translating);

        vertex_shader = get_or_translate_shader(renderer, vertex_program_gxm.program.get(mem), &vertex_program_gxm.compile_threads_on, features, renderer.shader_version,
            vertex_hash, renderer.vertex_shader_cache, GL_VERTEX_SHADER, context.shader_hints,
            shader_cache, program_spirv, false, vert_translating);

        if (frag_translating || vert_translating) {
            // Deliberately not cached as Compiling: the next draw has to run the lookup above
            // again to notice that a worker is done.
            if (is_compiling)
                *is_compiling = true;

            return SharedGLObject();
        }
    } else {
        wait_for_translation(renderer, fragment_hash, program_spirv);
        wait_for_translation(renderer, vertex_hash, program_spirv);

        fragment_shader = get_or_compile_shader(fragment_program_gxm.program.get(mem), fragment_features, fragment_hash, renderer.fragment_shader_cache,
            GL_FRAGMENT_SHADER, context.shader_hints, shader_cache, program_spirv, maskupdate, renderer.shaders_path, renderer.shaders_log_path, renderer.shader_version, renderer.shaders_count_compiled, defer_check);

        vertex_shader = get_or_compile_shader(vertex_program_gxm.program.get(mem), features, vertex_hash, renderer.vertex_shader_cache,
            GL_VERTEX_SHADER, context.shader_hints, shader_cache, program_spirv, false, renderer.shaders_path, renderer.shaders_log_path, renderer.shader_version, renderer.shaders_count_compiled, defer_check);
    }

    if (!fragment_shader) {
        LOG_CRITICAL("Error in get/compile fragment vertex shader:\n{}", hex_string(fragment_hash));
        renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
        return SharedGLObject();
    }

    if (!vertex_shader) {
        LOG_CRITICAL("Error in get/compiled vertex shader:\n{}", hex_string(vertex_hash));
        renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
        return SharedGLObject();
    }

    SharedGLObject geometry_shader;
    if (vita_iterators || vita_depth) {
        geometry_shader = get_vita_iterator_shader(renderer, vita_iterators ? fragment_program.vita_iterator_locations : fragment_program.input_locations,
            vita_iterators, vita_depth, context.shader_hints.gl_depth_replacement, program_spirv);
        if (!geometry_shader) {
            LOG_CRITICAL("Error in the geometry shader giving the corners of the triangles or their depth");
            renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
            return SharedGLObject();
        }
    } else if (vita_lines) {
        // with the corners of the triangle the inputs are interpolated over, when the fragment shader takes them
        geometry_shader = get_vita_line_shader(renderer, fragment_program.input_locations, !fragment_program.vita_iterator_locations.empty(), context.shader_hints.gl_depth_replacement, program_spirv);
        if (!geometry_shader) {
            LOG_CRITICAL("Error in the geometry shader drawing the lines");
            renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
            return SharedGLObject();
        }
    }

    // Save shader cache haches
    add_to_manifest(renderer, manifest_entry);

    if (!defer_check) {
        // Without GL_ARB_parallel_shader_compile there is no way to poll the link, so it has
        // to be waited on. The translation was still done off the render thread.
        return link_program_sync(renderer.program_cache, fragment_shader, vertex_shader, hashes, geometry_shader);
    }

    SharedGLObject program = link_program(fragment_shader, vertex_shader, geometry_shader);
    if (!program) {
        renderer.program_cache[hashes] = { SharedGLObject(), ProgramStatus::Failed };
        return SharedGLObject();
    }

    // Mark it as in flight and let the render thread pick the result up later.
    // The shaders are kept alive by the pending entry until then.
    renderer.program_cache[hashes] = { program, ProgramStatus::Compiling };
    renderer.pending_programs.push_back({ hashes, program, fragment_shader, vertex_shader, geometry_shader });

    if (is_compiling)
        *is_compiling = true;

    return SharedGLObject();
}
} // namespace renderer::gl
