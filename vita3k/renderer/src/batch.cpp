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

#include <renderer/commands.h>
#include <renderer/driver_functions.h>
#include <renderer/functions.h>
#include <renderer/state.h>
#include <renderer/types.h>

#include <renderer/vulkan/types.h>

#include <array>
#include <config/state.h>
#include <display/state.h>
#include <functional>
#include <mem/functions.h>
#include <mem/state.h>
#include <overlay/display_manager.h>
#include <overlay/shader_precompile_progress.h>
#include <util/log.h>

#include <memory>
#include <optional>
#include <thread>

#ifdef TRACY_ENABLE
#include <tracy/Tracy.hpp>
#include <util/tracy.h>
#endif

struct FeatureState;

namespace renderer {
Command *generic_command_allocate() {
    return new Command;
}

void generic_command_free(Command *cmd) {
    delete cmd;
}

void complete_command(State &state, CommandHelper &helper, const int code) {
    auto lock = std::unique_lock(state.command_finish_one_mutex);
    helper.complete(code);
    state.command_finish_one.notify_all();
}

bool is_cmd_ready(MemState &mem, CommandList &command_list) {
    // we check if the cmd starts with a WaitSyncObject and if this is the case if it is ready
    if (!command_list.first || command_list.first->opcode != CommandOpcode::WaitSyncObject)
        return true;

    SceGxmSyncObject *sync = reinterpret_cast<Ptr<SceGxmSyncObject> *>(&command_list.first->data[0])->get(mem);
    const uint32_t timestamp = *reinterpret_cast<uint32_t *>(&command_list.first->data[sizeof(uint32_t)]);

    return sync->state().timestamp_current >= timestamp;
}

static renderer::SyncWaitResult wait_cmd(MemState &mem, CommandList &command_list) {
    // we assume here that the cmd starts with a WaitSyncObject

    SceGxmSyncObject *sync = reinterpret_cast<Ptr<SceGxmSyncObject> *>(&command_list.first->data[0])->get(mem);
    const uint32_t timestamp = *reinterpret_cast<uint32_t *>(&command_list.first->data[sizeof(uint32_t)]);

    // wait 500 micro seconds and then return in case should_display is set to true
    return renderer::wishlist(sync, timestamp, 500);
}

// Commands that neither signal the guest nor use guest memory queued work writes
static bool can_run_before_completions(CommandOpcode opcode) {
    switch (opcode) {
    case CommandOpcode::Draw:
    case CommandOpcode::SetState:
    case CommandOpcode::SetContext:
    case CommandOpcode::SyncSurfaceData:
    case CommandOpcode::WaitSyncObject:
    case CommandOpcode::NewFrame:
    case CommandOpcode::DestroySyncObject:
        return true;
    default:
        return false;
    }
}

static void process_batch(renderer::State &state, const FeatureState &features, MemState &mem, Config &config, CommandList &command_list) {
#ifdef TRACY_ENABLE
    TRACY_FUNC_COMMANDS(process_batch);
    if (_tracy_activation_state) {
        size_t cmd_count = 0;
        for (Command *c = command_list.first; c != nullptr; c = c->next) {
            cmd_count++;
        }
        ZoneTextF("Commands: %zu", cmd_count);
    }
#endif

    using CommandHandlerFunc = decltype(cmd_handle_set_context);

    const static std::map<CommandOpcode, CommandHandlerFunc *> handlers = {
        { CommandOpcode::SetContext, cmd_handle_set_context },
        { CommandOpcode::SyncSurfaceData, cmd_handle_sync_surface_data },
        { CommandOpcode::MidSceneFlush, cmd_handle_mid_scene_flush },
        { CommandOpcode::CreateContext, cmd_handle_create_context },
        { CommandOpcode::CreateRenderTarget, cmd_handle_create_render_target },
        { CommandOpcode::MemoryMap, cmd_handle_memory_map },
        { CommandOpcode::MemoryUnmap, cmd_handle_memory_unmap },
        { CommandOpcode::ClearProcessSurfaces, cmd_handle_clear_process_surfaces },
        { CommandOpcode::Draw, cmd_handle_draw },
        { CommandOpcode::TransferCopy, cmd_handle_transfer_copy },
        { CommandOpcode::TransferDownscale, cmd_handle_transfer_downscale },
        { CommandOpcode::TransferFill, cmd_handle_transfer_fill },
        { CommandOpcode::Nop, cmd_handle_nop },
        { CommandOpcode::SetState, cmd_handle_set_state },
        { CommandOpcode::SignalSyncObject, cmd_handle_signal_sync_object },
        { CommandOpcode::WaitSyncObject, cmd_handle_wait_sync_object },
        { CommandOpcode::SignalNotification, cmd_handle_notification },
        { CommandOpcode::SetScreenFilter, cmd_handle_set_screen_filter },
        { CommandOpcode::NewFrame, cmd_new_frame },
        { CommandOpcode::DestroyRenderTarget, cmd_handle_destroy_render_target },
        { CommandOpcode::DestroyContext, cmd_handle_destroy_context },
        { CommandOpcode::DestroySyncObject, cmd_handle_destroy_sync_object }
    };

    // the guest may have written textures since the previous command list
    state.get_texture_cache()->invalidate_hashes();

    if (command_list.context)
        state.context = command_list.context;

    Command *cmd = command_list.first;

    // Take a batch, and execute it. Hope it's not too large
    do {
        if (cmd == nullptr) {
            break;
        }

        if (!can_run_before_completions(cmd->opcode))
            state.completions.run(state, mem, true);

        // draws and state changes neither write guest memory nor let the guest write it in between
        if (cmd->opcode != CommandOpcode::Draw && cmd->opcode != CommandOpcode::SetState)
            state.get_texture_cache()->invalidate_hashes();

        auto handler = handlers.find(cmd->opcode);
        if (handler == handlers.end()) {
            LOG_ERROR("Unimplemented command opcode {}", static_cast<int>(cmd->opcode));
        } else {
            CommandHelper helper(cmd);
            handler->second(state, mem, config, helper, features, command_list.context);
        }

        Command *last_cmd = cmd;
        cmd = cmd->next;

        if (command_list.context) {
            command_list.context->free_func(last_cmd);
        } else {
            generic_command_free(last_cmd);
        }
    } while (true);
}

static size_t process_batches_until_display(renderer::State &state, const FeatureState &features, MemState &mem, Config &config, int64_t max_wait_ms) {
    auto max_time = duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() + max_wait_ms;
    size_t batches_processed = 0;

    while (!state.should_display) {
        if (state.render_abort.load(std::memory_order_relaxed))
            return batches_processed;

        // overlay requested an async present
        if (state.async_flip_requested.load(std::memory_order_relaxed))
            return batches_processed;

        // a request of another thread, such as a screenshot, waits for the render loop
        if (state.render_tasks_pending.load(std::memory_order_relaxed))
            return batches_processed;

        // before the next command, which may wait for the thread that reads
        run_cpu_reads(state);
        state.completions.run(state, mem, false);
        if (!state.completions.has_thread() && !state.completions.empty()) {
            // nothing else to do, so waiting for the GPU costs nothing
            auto next = state.command_buffer_queue.top(1);
            if (!next || !is_cmd_ready(mem, *next))
                state.completions.run(state, mem, true);
        }

        // Wait 3 microseconds for a batch
        // Possible bug: 3 ms may have been meant here, but the loop sees should_display only between waits
        auto cmd_list = state.command_buffer_queue.top(3);
        MemState &batch_mem = cmd_list && cmd_list->address_space
            ? *cmd_list->address_space
            : cmd_list && cmd_list->context && cmd_list->context->address_space
            ? *cmd_list->context->address_space
            : mem;

        if (!cmd_list || !is_cmd_ready(batch_mem, *cmd_list)) {
            // beginning of the game or homebrew not using gxm
            if (state.context == nullptr)
                return batches_processed;

            // keep the old behavior for opengl with vsync as it looks like the new one causes some issues
            if (state.current_backend == Backend::OpenGL && config.current_config.v_sync)
                return batches_processed;

            renderer::SyncWaitResult wait_result = renderer::SyncWaitResult::TimedOut;
            if (cmd_list)
                wait_result = wait_cmd(batch_mem, *cmd_list);
            if (!cmd_list || wait_result != renderer::SyncWaitResult::Ready) {
                if (wait_result == renderer::SyncWaitResult::Shutdown)
                    return batches_processed;

                if (state.async_flip_requested.load(std::memory_order_relaxed))
                    return batches_processed;

                auto curr_time = duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                if (curr_time >= max_time)
                    // display a frame even though the game is not diplaying anything
                    return batches_processed;

                // this mean the command is still not ready, check if we can display it again
                continue;
            }
        }

#ifdef TRACY_ENABLE
        if (TracyIsConnected) {
            TracyPlot("Command Queue Depth", static_cast<int64_t>(state.command_buffer_queue.size()));
        }
#endif

        cmd_list = state.command_buffer_queue.pop();
        if (!cmd_list)
            return batches_processed;
        process_batch(state, features, batch_mem, config, *cmd_list);
        batches_processed++;
    }

    return batches_processed;
}

size_t process_batches(renderer::State &state, const FeatureState &features, MemState &mem, Config &config, int64_t max_wait_ms) {
    const auto batches = process_batches_until_display(state, features, mem, config, max_wait_ms);
    // the game may wait on these notifications while we present
    state.completions.run(state, mem, true);
    return batches;
}

void reset_command_list(CommandList &command_list) {
    command_list.first = nullptr;
    command_list.last = nullptr;
}

// Requests of other threads that need the GL context of the render thread, such as screenshots
static void run_render_tasks(renderer::State &state) {
    std::vector<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> guard(state.render_tasks_mutex);
        tasks.swap(state.render_tasks);
        state.render_tasks_pending = false;
    }
    for (auto &task : tasks)
        task();
}

static void render_loop(renderer::State &state, DisplayState &display, GxmState &gxm, MemState &mem, Config &config) {
    state.render_thread_id = std::this_thread::get_id();
    // the loop has several ways out
    struct ClearThreadId {
        renderer::State &state;
        ~ClearThreadId() { state.render_thread_id = std::thread::id(); }
    } clear_thread_id{ state };

    renderer::mark_renderer_thread();
    if (state.precompile_requested) {
        auto progress_overlay = state.overlay_manager
            ? state.overlay_manager->create<overlay::shader_precompile_progress>()
            : std::shared_ptr<overlay::shader_precompile_progress>();

        if (progress_overlay && !state.precompile_bg_data.empty()) {
            auto bg = std::make_unique<overlay::image_info>(state.precompile_bg_data);
            if (bg->get_data())
                progress_overlay->set_background_image(std::move(bg));
        }

        const int total = static_cast<int>(state.precompile_queue.size());
        state.precompile_total = total;
        const auto precompile_start = std::chrono::steady_clock::now();
        auto stage_start = precompile_start;
        auto last_overlay_update = precompile_start;
        std::optional<renderer::State::PrecompileStage> current_stage;
        double loading_ms = 0;

        if (state.set_current()) {
            state.precompile_shaders(state.precompile_queue, config, [&](renderer::State::PrecompileStage stage, int done, int stage_total) {
                using Stage = renderer::State::PrecompileStage;
                const auto now = std::chrono::steady_clock::now();
                const bool stage_changed = current_stage != stage;
                if (stage_changed) {
                    if (current_stage == Stage::Loading)
                        loading_ms = std::chrono::duration<double, std::milli>(now - stage_start).count();
                    current_stage = stage;
                    stage_start = now;
                }
                // the stages count shaders and links, this is in programs
                if (stage == Stage::Compiling)
                    state.precompile_progress = stage_total > 0 ? static_cast<int>(static_cast<int64_t>(done) * total / stage_total) : total;

                run_render_tasks(state);
                // Show each stage from its start and once it ends, otherwise about once a frame:
                // fast GPUs go through the whole cache in a few frames
                if (progress_overlay && (stage_changed || done == stage_total || now - last_overlay_update >= std::chrono::milliseconds(16))) {
                    progress_overlay->set_progress(stage == Stage::Loading ? overlay::shader_precompile_progress::stage::loading : overlay::shader_precompile_progress::stage::compiling, done, stage_total);
                    state.render_frame(display, gxm, mem);
                    state.swap_window();
                    // after the swap: with v-sync it waits for the next retrace, which must not count as work
                    last_overlay_update = std::chrono::steady_clock::now();
                }
            });
        }
        const auto precompile_end = std::chrono::steady_clock::now();
        const double precompile_ms = std::chrono::duration<double, std::milli>(precompile_end - precompile_start).count();
        LOG_INFO("Processed {} of {} programs to precompile in {:.1f} ms (loading {:.1f} ms, compiling {:.1f} ms)", state.precompile_progress, total, precompile_ms,
            loading_ms, current_stage == renderer::State::PrecompileStage::Compiling ? std::chrono::duration<double, std::milli>(precompile_end - stage_start).count() : 0.0);

        state.precompile_queue.clear();
        state.precompile_complete.store(true, std::memory_order_release);

        if (progress_overlay) {
            if (!state.set_current()) {
                state.done_current();
                return;
            }
            progress_overlay->set_background_only();
            state.render_frame(display, gxm, mem);
            state.swap_window();
        }
    }

    if (!state.precompile_requested
        && state.overlay_manager
        && !state.precompile_bg_data.empty()) {
        auto loading = state.overlay_manager->create<overlay::shader_precompile_progress>();
        if (loading) {
            if (!state.set_current()) {
                state.done_current();
                return;
            }
            auto bg = std::make_unique<overlay::image_info>(state.precompile_bg_data);
            if (bg->get_data())
                loading->set_background_image(std::move(bg));
            loading->set_background_only();
            state.render_frame(display, gxm, mem);
            state.swap_window();
        }
    }
#ifdef TRACY_ENABLE
    uint64_t last_vblank_count = display.vblank_count.load(std::memory_order_relaxed);
    auto last_frame_time = std::chrono::steady_clock::now();
#endif

    auto last_present = std::chrono::steady_clock::now();
    while (!state.render_abort.load(std::memory_order_relaxed)) {
#ifdef TRACY_ENABLE
        ZoneScopedN("Game rendering");
#endif
        if (!state.set_current())
            break;

        size_t batches_processed = process_batches(state, state.features, mem, config, 500);

        if (state.paused.load(std::memory_order_relaxed) && !config.current_config.v_sync)
            std::this_thread::sleep_for(std::chrono::milliseconds(16));

        if (state.render_abort.load(std::memory_order_relaxed))
            break;

        run_render_tasks(state);

        // OpenGL with vsync returns whenever the queue is empty; presenting the same frame again only burns CPU
        if (!state.should_display && !state.async_flip_requested.load(std::memory_order_relaxed)
            && state.current_backend == Backend::OpenGL && config.current_config.v_sync
            && std::chrono::steady_clock::now() - last_present < std::chrono::milliseconds(100)) {
            auto next = state.command_buffer_queue.top(1000);
            // top only waits while the queue is empty, a list waiting on a sync object must be waited on here
            if (next && !is_cmd_ready(mem, *next))
                wait_cmd(mem, *next);
            continue;
        }
        last_present = std::chrono::steady_clock::now();

        if (state.overlay_manager) {
            auto precompile = state.overlay_manager->get<overlay::shader_precompile_progress>();
            if (precompile) {
                DisplayFrameInfo peek;
                {
                    std::lock_guard<std::mutex> guard(display.display_info_mutex);
                    peek = display.next_rendered_frame;
                }
                if (peek.base) {
                    state.overlay_manager->remove<overlay::shader_precompile_progress>();
                }
            }
        }

        state.render_frame(display, gxm, mem);
        if (state.screenshot_requested.exchange(false) && state.screenshot_callback)
            state.screenshot_callback();
        if (state.frontend_frame_callback)
            state.frontend_frame_callback();
        state.swap_window();

        state.async_flip_requested.store(false, std::memory_order_relaxed);

#ifdef TRACY_ENABLE
        const uint64_t current_vblank = display.vblank_count.load(std::memory_order_relaxed);
        const uint64_t delta_vblank = current_vblank - last_vblank_count;
        last_vblank_count = current_vblank;

        const auto now = std::chrono::steady_clock::now();
        const double frame_time_ms = std::chrono::duration<double, std::milli>(now - last_frame_time).count();
        last_frame_time = now;

        if (TracyIsConnected) {
            const uint64_t total_mapped = GiB(4) - mem_available(mem);

            TracyPlotConfig("Frame Time (ms)", tracy::PlotFormatType::Number, false, true, 0);
            TracyPlotConfig("VBlanks / Frame", tracy::PlotFormatType::Number, true, false, 0);
            TracyPlotConfig("Batches / Frame", tracy::PlotFormatType::Number, true, false, 0);
            TracyPlotConfig("Game Memory: Total Allocated", tracy::PlotFormatType::Memory, true, true, 0);

            TracyPlot("Frame Time (ms)", frame_time_ms);
            TracyPlot("VBlanks / Frame", static_cast<int64_t>(delta_vblank));
            TracyPlot("Batches / Frame", static_cast<int64_t>(batches_processed));
            TracyPlot("Game Memory: Total Allocated", static_cast<int64_t>(total_mapped));

            ZoneTextF("VBlanks: %llu | Batches: %ze | Frame Time: %.2f ms", static_cast<unsigned long long>(delta_vblank), batches_processed, frame_time_ms);

            uint32_t width = 0, height = 0;
            std::vector<uint32_t> frame_buf = state.dump_frame(display, width, height, false);
            if (!frame_buf.empty() && width > 0 && height > 0) {
                constexpr uint32_t image_width = 480;
                constexpr uint32_t image_height = 272;
                static std::array<uint32_t, image_width * image_height> frame_image;

                // An upscaled dump can be too big, so always downscale it to 480x272
                for (uint32_t y = 0; y < image_height; ++y) {
                    const uint32_t source_y = y * height / image_height;
                    for (uint32_t x = 0; x < image_width; ++x) {
                        const uint32_t source_x = x * width / image_width;
                        frame_image[y * image_width + x] = frame_buf[source_y * width + source_x] | 0xFF000000;
                    }
                }

                FrameImage(frame_image.data(), image_width, image_height, 0, false);
            }
        }
        FrameMark;
#endif
    }

    state.done_current();
}

void start_render_thread(State &state, DisplayState &display, GxmState &gxm, MemState &mem, Config &config) {
    state.render_abort = false;
    state.render_thread = std::make_unique<std::thread>(render_loop, std::ref(state), std::ref(display), std::ref(gxm), std::ref(mem), std::ref(config));
}

void stop_render_thread(State &state) {
    state.render_abort = true;
    state.command_buffer_queue.abort();
    if (state.render_thread && state.render_thread->joinable())
        state.render_thread->join();
    state.render_thread.reset();
    state.render_thread_id = std::thread::id();
    // Its work writes to guest memory, which goes away before the renderer
    if (state.completions.has_thread())
        state.completions.stop(state);

    if (state.screenshot_requested.exchange(false))
        LOG_WARN("Screenshot request discarded because the render thread stopped.");

    // lists that were never processed still own the payloads of their commands
    auto pending = state.command_buffer_queue.take_all();
    for (; !pending.empty(); pending.pop()) {
        CommandList &list = pending.front();
        for (Command *cmd = list.first; cmd != nullptr;) {
            Command *next = cmd->next;
            destroy_command_payload(*cmd);
            if (list.context)
                list.context->free_func(cmd);
            else
                generic_command_free(cmd);
            cmd = next;
        }
    }
    state.command_buffer_queue.reset();
}

} // namespace renderer
