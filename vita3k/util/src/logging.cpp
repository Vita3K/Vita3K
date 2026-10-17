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

#include <util/log.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#endif

#include <spdlog/async.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/dup_filter_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#ifdef __ANDROID__
#include <spdlog/sinks/android_sink.h>
#else
#include <spdlog/sinks/stdout_color_sinks.h>
#endif

#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>

namespace logging {

static const fs::path &LOG_FILE_NAME = "vita3k.log";
static const char *LOG_PATTERN = "%^[%H:%M:%S.%e] |%L| [%!]: %v%$";
static constexpr size_t ASYNC_LOG_QUEUE_SIZE = 65536;
static std::vector<spdlog::sink_ptr> sinks;
static std::once_flag s_async_logging_once;
static std::once_flag s_terminate_handler_once;
static std::terminate_handler s_previous_terminate = nullptr;
static std::shared_ptr<spdlog::logger> s_diagnostic_logger;
static std::mutex s_diagnostic_logger_mutex;

static std::function<void(std::string, int)> s_log_callback;
static std::mutex s_log_callback_mutex;

static void register_log_exception_handler();
static void rebuild_default_logger();

static void flush() {
    spdlog::details::registry::instance().flush_all();
}

static void terminate_handler() {
    try {
        auto eptr = std::current_exception();
        if (eptr) {
            std::rethrow_exception(eptr);
        } else {
            LOG_CRITICAL("Unhandled 'std::terminate()' call");
        }
    } catch (const std::exception &e) {
        LOG_CRITICAL("Unhandled C++ exception. {}", e.what());
    } catch (...) {
        LOG_CRITICAL("Unhandled C++ exception. UNKNOWN");
    }
    flush();
    if (s_previous_terminate)
        s_previous_terminate();
    std::abort();
}

template <typename Mutex>
class callback_sink final : public spdlog::sinks::base_sink<Mutex> {
protected:
    void sink_it_(const spdlog::details::log_msg &msg) override {
        std::function<void(std::string, int)> callback;
        {
            const std::lock_guard<std::mutex> lock(s_log_callback_mutex);
            callback = s_log_callback;
        }

        if (!callback)
            return;

        spdlog::memory_buf_t formatted;
        spdlog::sinks::base_sink<Mutex>::formatter_->format(msg, formatted);
        callback(fmt::to_string(formatted), static_cast<int>(msg.level));
    }

    void flush_() override {};
};

using callback_sink_mt = callback_sink<std::mutex>;

void set_log_callback(std::function<void(std::string, int)> cb) {
    const std::lock_guard<std::mutex> lock(s_log_callback_mutex);
    s_log_callback = std::move(cb);
}

void log_sync(spdlog::source_loc location, spdlog::level::level_enum level, std::string_view message) {
    std::shared_ptr<spdlog::logger> logger;
    {
        const std::lock_guard<std::mutex> lock(s_diagnostic_logger_mutex);
        logger = s_diagnostic_logger;
    }
    if (!logger) {
        std::cerr << "Diagnostic file logger unavailable: " << message << std::endl;
        return;
    }
    logger->log(location, level, spdlog::string_view_t(message.data(), message.size()));
}

ExitCode init(const Root &root_paths, bool use_stdout) {
    sinks.clear();
    if (use_stdout)
#ifdef __ANDROID__
        sinks.push_back(std::make_shared<spdlog::sinks::android_sink_mt>("Vita3K"));
#else
        sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
#endif

#ifndef __ANDROID__
    sinks.push_back(std::make_shared<callback_sink_mt>());
#endif

    if (add_sink(root_paths.get_log_path() / LOG_FILE_NAME) != Success)
        return InitConfigFailed;

    spdlog::set_error_handler([](const std::string &msg) {
        std::cerr << "spdlog error: " << msg << std::endl;
        assert(0);
    });

#ifdef _WIN32
    // set console codepage to UTF-8
    SetConsoleOutputCP(65001);
    SetConsoleTitle("Vita3K PSVita Emulator");
#endif

#ifdef __ANDROID__
    // Keep Android's log file current even if the process terminates unexpectedly.
    spdlog::flush_on(spdlog::level::trace);
#endif

    std::call_once(s_terminate_handler_once, []() {
        register_log_exception_handler();
        // Publish the predecessor before making our handler callable.
        s_previous_terminate = std::get_terminate();
        std::set_terminate(terminate_handler);
    });
    return Success;
}

void set_level(spdlog::level::level_enum log_level) {
    spdlog::set_level(log_level);
}

ExitCode add_sink(const fs::path &log_path) {
    try {
        sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(log_path.native(), true));
    } catch (const spdlog::spdlog_ex &ex) {
        std::cerr << "File log initialization failed: " << ex.what() << std::endl;
        return InitConfigFailed;
    }

#ifdef _MSC_VER
    sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#endif

    rebuild_default_logger();
    return Success;
}

void rebuild_default_logger() {
    std::call_once(s_async_logging_once, []() {
        spdlog::init_thread_pool(ASYNC_LOG_QUEUE_SIZE, 1);
    });

    auto duplicate_filter = std::make_shared<spdlog::sinks::dup_filter_sink_mt>(std::chrono::seconds(2));
    std::vector<spdlog::sink_ptr> file_sinks;
    for (const auto &sink : sinks)
        duplicate_filter->add_sink(sink);

    for (const auto &sink : sinks) {
        if (std::dynamic_pointer_cast<spdlog::sinks::basic_file_sink_mt>(sink))
            file_sinks.push_back(sink);
    }
    auto diagnostic_logger = std::make_shared<spdlog::logger>("vita3k diagnostic logger", file_sinks.begin(), file_sinks.end());
    diagnostic_logger->set_pattern(LOG_PATTERN);
    diagnostic_logger->set_level(spdlog::level::trace);
    diagnostic_logger->flush_on(spdlog::level::trace);
    {
        const std::lock_guard<std::mutex> lock(s_diagnostic_logger_mutex);
        s_diagnostic_logger.swap(diagnostic_logger);
    }

    auto logger = std::make_shared<spdlog::async_logger>(
        "vita3k logger",
        duplicate_filter,
        spdlog::thread_pool(),
        spdlog::async_overflow_policy::overrun_oldest);
    logger->set_level(spdlog::get_level());
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_pattern(LOG_PATTERN);
    spdlog::flush_on(spdlog::level::trace);
}

// log exceptions and flush log file on exceptions
#ifdef _WIN32
static LONG WINAPI exception_handler(PEXCEPTION_POINTERS pExp) noexcept {
    const unsigned ec = pExp->ExceptionRecord->ExceptionCode;
    switch (ec) {
    case EXCEPTION_ACCESS_VIOLATION:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_ACCESS_VIOLATION ({}). ", log_hex(ec));
        LOG_CRITICAL_SYNC("Faulting instruction: {} (image base {}, host thread {}).",
            log_hex(reinterpret_cast<uintptr_t>(pExp->ExceptionRecord->ExceptionAddress)),
            log_hex(reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))), GetCurrentThreadId());
        {
            void *frames[32]{};
            const USHORT frame_count = CaptureStackBackTrace(0, 32, frames, nullptr);
            for (USHORT i = 0; i < frame_count; ++i) {
                LOG_CRITICAL_SYNC("Host stack frame {}: {}", i, log_hex(reinterpret_cast<uintptr_t>(frames[i])));
            }
        }
        switch (pExp->ExceptionRecord->ExceptionInformation[0]) {
        case 0:
            LOG_CRITICAL_SYNC("Read violation at address {}.", log_hex(pExp->ExceptionRecord->ExceptionInformation[1]));
            break;
        case 1:
            LOG_CRITICAL_SYNC("Write violation at address {}.", log_hex(pExp->ExceptionRecord->ExceptionInformation[1]));
            break;
        case 8:
            LOG_CRITICAL_SYNC("DEP violation at address {}.", log_hex(pExp->ExceptionRecord->ExceptionInformation[1]));
            break;
        default:
            break;
        }
        break;
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_ARRAY_BOUNDS_EXCEEDED ({}). ", log_hex(ec));
        break;
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_DATATYPE_MISALIGNMENT ({}). ", log_hex(ec));
        break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_FLT_DIVIDE_BY_ZERO ({}). ", log_hex(ec));
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_ILLEGAL_INSTRUCTION ({}). ", log_hex(ec));
        break;
    case EXCEPTION_IN_PAGE_ERROR:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_IN_PAGE_ERROR ({}). ", log_hex(ec));
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_INT_DIVIDE_BY_ZERO ({}). ", log_hex(ec));
        break;
    case EXCEPTION_PRIV_INSTRUCTION:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_PRIV_INSTRUCTION ({}). ", log_hex(ec));
        break;
    case EXCEPTION_STACK_OVERFLOW:
        LOG_CRITICAL_SYNC("Exception EXCEPTION_STACK_OVERFLOW ({}). ", log_hex(ec));
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }
    flush();
    return EXCEPTION_CONTINUE_SEARCH;
}

void register_log_exception_handler() {
    if (!AddVectoredExceptionHandler(0, exception_handler)) {
        LOG_CRITICAL("Failed to register an exception handler");
    }
}

#else
void register_log_exception_handler() {}
#endif
} // namespace logging
