// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cpu/state.h>
#include <gtest/gtest.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <thread>

using namespace std::chrono_literals;

namespace {
// The tests use real kernel threads/queues, but never execute guest code. A
// register-only CPU provides the context switching required by ThreadState.
class TestCPU final : public CPUState {
    CPUContext context{};

public:
    int calls = 0;
    explicit TestCPU(MemState &mem, SceUID id)
        : CPUState(mem, id, 0) {}
    GuestExit run(RunMode) override {
        ++calls;
        return { GuestExit::Kind::returned, 0 };
    }
    void request_stop() override {}
    void invalidate_jit_cache(Address, size_t) override {}
    void clear_exclusive() override {}
    std::uint32_t get_reg(std::uint8_t n) override { return context.cpu_registers[n]; }
    void set_reg(std::uint8_t n, std::uint32_t value) override { context.cpu_registers[n] = value; }
    std::uint32_t get_cpsr() override { return context.cpsr; }
    void set_cpsr(std::uint32_t value) override { context.cpsr = value; }
    std::uint32_t get_tpidruro() override { return 0; }
    void set_tpidruro(std::uint32_t) override {}
    std::uint32_t get_tpidrurw() override { return 0; }
    void set_tpidrurw(std::uint32_t) override {}
    float get_float_reg(std::uint8_t n) override { return context.fpu_registers[n]; }
    void set_float_reg(std::uint8_t n, float value) override { context.fpu_registers[n] = value; }
    std::uint32_t get_fpscr() override { return context.fpscr; }
    void set_fpscr(std::uint32_t value) override { context.fpscr = value; }
    CPUContext get_context() override { return context; }
    void set_context(const CPUContext &value) override { context = value; }
    void set_log_code(bool) override {}
    void set_log_mem(bool) override {}
    bool get_log_mem() override { return false; }
};

class MultipleEvents : public testing::Test {
protected:
    static constexpr SceUInt32 bit = 0x01000000;
    MemState mem;
    KernelState kernel;
    ThreadStateRef thread;
    std::array<EventRef, 2> events;
    std::array<SceKernelWaitEvent, 2> requests;
    std::array<SceKernelResultEvent, 2> results{};

    ThreadStateRef make_thread(int id, int priority = 0x80) {
        return Ref<ThreadState>::make(id, kernel, mem, std::make_unique<TestCPU>(mem, id),
            "multiple-events-test", 0, priority, 1, 0x4000, 0);
    }
    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        thread = make_thread(1);
        reset_events(SCE_KERNEL_EVENT_ATTR_AUTO_RESET);
    }
    void reset_events(SceUInt32 attr) {
        for (int i = 0; i < 2; ++i) {
            events[i] = Ref<SimpleEvent>::make(attr, "event", 0, 1);
            events[i]->uid = 100 + i;
            requests[i] = { 100 + i, bit };
        }
    }
    void TearDown() override {
        events = {};
        thread = nullptr;
        kernel.objects.clear();
        deinit_mem(mem);
    }
    bool queued(int index, unsigned count = 1) {
        auto deadline = std::chrono::steady_clock::now() + 1s;
        while (std::chrono::steady_clock::now() < deadline) {
            SceKernelEventInfo info{};
            if (events[index]->info(info) == 0 && info.numWaitThreads == count)
                return true;
            std::this_thread::yield();
        }
        return false;
    }
    auto wait(bool all = false, bool callbacks = false) {
        return std::async(std::launch::async, [&, all, callbacks] {
            SceUInt32 timeout = 2000000;
            return Event::wait_multiple(*thread, events, requests, all, results, &timeout, callbacks);
        });
    }
};

TEST_F(MultipleEvents, OrBlocksUntilTheSecondEventAndFillsResults) {
    auto pending = wait();
    ASSERT_TRUE(queued(0));
    EXPECT_EQ(pending.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 73, true), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[1].eventId, 101);
    EXPECT_EQ(results[1].result, 0);
    EXPECT_EQ(results[1].resultPattern, bit);
    EXPECT_EQ(results[1].userData, 73);
    EXPECT_EQ(results[0].resultPattern, 0);
    SceKernelEventInfo info{};
    EXPECT_EQ(events[0]->info(info), 0);
    EXPECT_EQ(info.numWaitThreads, 0);
}

TEST_F(MultipleEvents, DoesNotLoseAPulse) {
    reset_events(0);
    auto pending = wait();
    ASSERT_TRUE(queued(0));
    ASSERT_EQ(events[1]->set_or_pulse(bit, 17, false), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[1].userData, 17);
    SceUInt32 pattern = 0;
    EXPECT_EQ(events[1]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, 0);
}

TEST_F(MultipleEvents, AndIncludesBitsSetBeforeTheWait) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    EXPECT_EQ(pending.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 12, true), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[0].resultPattern, bit);
    EXPECT_EQ(results[1].resultPattern, bit);
}

TEST_F(MultipleEvents, AndIncludesInitiallySetMessagePipeEvent) {
    events[0] = Ref<MsgPipe>::make(SCE_KERNEL_EVENT_ATTR_AUTO_RESET, "pipe", 4096, 1);
    events[0]->uid = requests[0].eventId;
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    ASSERT_EQ(events[1]->set_or_pulse(bit, 12, true), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[0].resultPattern, bit);
    EXPECT_EQ(results[1].resultPattern, bit);
}

TEST_F(MultipleEvents, ImmediateWaitKeepsTimeoutAndConsumesAutoResetBits) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 4, true), 0);
    SceUInt32 timeout = 123456;
    EXPECT_EQ(Event::wait_multiple(*thread, events, requests, false, results, &timeout, false), 0);
    EXPECT_EQ(timeout, 123456);
    SceUInt32 pattern = 0;
    EXPECT_EQ(events[0]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, 0);
}

TEST_F(MultipleEvents, TimeoutUnlinksBothEvents) {
    SceUInt32 timeout = 1000;
    EXPECT_EQ(Event::wait_multiple(*thread, events, requests, false, results, &timeout, false),
        static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_TIMEOUT));
    EXPECT_EQ(timeout, 0);
    for (auto &event : events) {
        SceKernelEventInfo info{};
        EXPECT_EQ(event->info(info), 0);
        EXPECT_EQ(info.numWaitThreads, 0);
    }
}

TEST_F(MultipleEvents, CancelCountsAndUnlinksOneMultipleWait) {
    auto pending = wait();
    ASSERT_TRUE(queued(0));
    SceUInt32 cancelled = 0;
    EXPECT_EQ(events[1]->cancel(&cancelled), 0);
    EXPECT_EQ(cancelled, 1);
    EXPECT_EQ(pending.get(), static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_CANCEL));
    EXPECT_EQ(results[0].resultPattern, SCE_KERNEL_EVENT_ERROR);
}

TEST_F(MultipleEvents, DeleteWakesWaiterAndPreservesOtherEvents) {
    auto pending = wait();
    ASSERT_TRUE(queued(0));
    events[1]->on_delete(7);
    EXPECT_EQ(pending.get(), static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_DELETE));
    SceKernelEventInfo info{};
    EXPECT_EQ(events[0]->info(info), 0);
    EXPECT_EQ(info.numWaitThreads, 0);
}

TEST_F(MultipleEvents, CallbackVariantWaitsAndProcessesNotifiedCallback) {
    auto callback = Ref<Callback>::make(thread->id, "callback", Ptr<SceKernelCallbackFunction>(0x1001), Ptr<void>());
    thread->add_callback(callback);
    auto pending = wait(false, true);
    ASSERT_TRUE(queued(0));
    thread->notify_callback(*callback, 3, 0);
    // Completing the event after the notification must not lose the event or
    // return NOTIFY_CALLBACK to the guest syscall.
    ASSERT_EQ(events[0]->set_or_pulse(bit, 31, true), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(static_cast<TestCPU *>(thread->cpu.get())->calls, 1);
    thread->delete_callback(*callback);
}

TEST_F(MultipleEvents, ZeroTimeoutDoesNotConsumeAnIncompleteAnd) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 4, true), 0);
    SceUInt32 timeout = 0;
    EXPECT_EQ(Event::wait_multiple(*thread, events, requests, true, results, &timeout, false),
        static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_TIMEOUT));
    SceUInt32 pattern = 0;
    EXPECT_EQ(events[0]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, bit);
    EXPECT_EQ(results[1].result, static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_TIMEOUT));
}

TEST_F(MultipleEvents, DeleteCanItselfBeTheRequestedEvent) {
    requests[1].eventPattern = SCE_KERNEL_EVENT_DELETE;
    auto pending = wait();
    ASSERT_TRUE(queued(1));
    events[1]->on_delete(7);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[1].resultPattern, SCE_KERNEL_EVENT_DELETE);
    EXPECT_EQ(results[1].userData, system_event_user_data(7));
}

TEST_F(MultipleEvents, MultipleAndSingleWaitersRetainFifoOrder) {
    auto multiple = wait();
    ASSERT_TRUE(queued(0));
    auto other = make_thread(2);
    auto single = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return events[0]->wait(*other, bit, nullptr, nullptr, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    ASSERT_EQ(events[0]->set_or_pulse(bit, 0, true), 0);
    EXPECT_EQ(multiple.get(), 0);
    EXPECT_EQ(single.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[0]->set_or_pulse(bit, 0, true), 0);
    EXPECT_EQ(single.get(), 0);
}

TEST_F(MultipleEvents, SingleWaiterWithHigherPriorityWinsAutoResetBits) {
    reset_events(SCE_KERNEL_EVENT_ATTR_AUTO_RESET | SCE_KERNEL_ATTR_TH_PRIO);
    auto multiple = wait();
    ASSERT_TRUE(queued(0));
    auto other = make_thread(2, 0x70);
    auto single = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return events[0]->wait(*other, bit, nullptr, nullptr, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    ASSERT_EQ(events[0]->set_or_pulse(bit, 0, true), 0);
    EXPECT_EQ(single.get(), 0);
    EXPECT_EQ(multiple.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 0, true), 0);
    EXPECT_EQ(multiple.get(), 0);
}

TEST_F(MultipleEvents, PriorityChangeReordersMultipleWaitAgainstSingleWait) {
    reset_events(SCE_KERNEL_EVENT_ATTR_AUTO_RESET | SCE_KERNEL_ATTR_TH_PRIO);
    auto multiple = wait();
    ASSERT_TRUE(queued(0));
    EXPECT_EQ(thread->info().waitType, SCE_KERNEL_WAITTYPE_MP_EVENTS);
    auto other = make_thread(2, 0x70);
    auto single = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return events[0]->wait(*other, bit, nullptr, nullptr, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    thread->change_base_priority(0x60);
    ASSERT_EQ(events[0]->set_or_pulse(bit, 0, true), 0);
    EXPECT_EQ(multiple.get(), 0);
    EXPECT_EQ(single.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[0]->set_or_pulse(bit, 0, true), 0);
    EXPECT_EQ(single.get(), 0);
}

TEST_F(MultipleEvents, ConcurrentWaitsMayListEventsInOppositeOrder) {
    reset_events(0);
    auto other = make_thread(2);
    const std::array<EventRef, 2> reversed_events{ events[1], events[0] };
    const std::array<SceKernelWaitEvent, 2> reversed_requests{ requests[1], requests[0] };
    std::array<SceKernelResultEvent, 2> other_results{};
    auto first = wait();
    auto second = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return Event::wait_multiple(*other, reversed_events, reversed_requests, false, other_results, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    ASSERT_EQ(events[0]->set_or_pulse(bit, 51, false), 0);
    EXPECT_EQ(first.get(), 0);
    EXPECT_EQ(second.get(), 0);
    EXPECT_EQ(results[0].userData, 51);
    EXPECT_EQ(other_results[1].userData, 51);
}

TEST_F(MultipleEvents, SetRacingWithRegistrationIsNotLost) {
    for (int i = 0; i < 100; ++i) {
        auto pending = wait();
        ASSERT_EQ(events[1]->set_or_pulse(bit, i, true), 0);
        ASSERT_EQ(pending.get(), 0);
        ASSERT_EQ(results[1].userData, i);
    }
}

TEST_F(MultipleEvents, DuplicateEventsAreRejectedBeforeBlocking) {
    events[1] = events[0];
    SceUInt32 timeout = 0;
    EXPECT_EQ(Event::wait_multiple(*thread, events, requests, false, results, &timeout, false),
        static_cast<SceInt32>(SCE_KERNEL_ERROR_INVALID_ARGUMENT));
}
TEST_F(MultipleEvents, QueuedAndTimeoutDoesNotConsumePartialAutoResetBits) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    SceUInt32 timeout = 10000;
    EXPECT_EQ(Event::wait_multiple(*thread, events, requests, true, results, &timeout, false),
        static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_TIMEOUT));
    SceUInt32 pattern = 0;
    ASSERT_EQ(events[0]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, bit);
    for (const auto &result : results)
        EXPECT_EQ(result.result, static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_TIMEOUT));
}

TEST_F(MultipleEvents, AndWaitersWithMixedEventOrderingDoNotSplitAutoResetBits) {
    events[0] = Ref<SimpleEvent>::make(SCE_KERNEL_EVENT_ATTR_AUTO_RESET | SCE_KERNEL_ATTR_TH_PRIO, "priority-event", 0, 1);
    events[0]->uid = requests[0].eventId;
    auto second_thread = make_thread(2, 0x70);
    std::array<SceKernelResultEvent, 2> second_results{};
    auto first = wait(true);
    ASSERT_TRUE(queued(0));
    auto second = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return Event::wait_multiple(*second_thread, events, requests, true, second_results, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    ASSERT_EQ(events[0]->set_or_pulse(bit, 21, true), 0);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 22, true), 0);
    // B's FIFO order selects the first eligible AND waiter. A's priority order
    // must not have reserved its bit for the other, incomplete AND wait.
    EXPECT_EQ(first.get(), 0);
    EXPECT_EQ(second.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[0]->set_or_pulse(bit, 31, true), 0);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 32, true), 0);
    EXPECT_EQ(second.get(), 0);
    for (std::size_t i = 0; i < events.size(); ++i) {
        EXPECT_EQ(results[i].resultPattern, bit);
        EXPECT_EQ(second_results[i].resultPattern, bit);
    }
}

TEST_F(MultipleEvents, CancellingAnIncompleteAndPreservesItsAvailableBits) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    SceUInt32 cancelled = 0;
    EXPECT_EQ(events[0]->cancel(&cancelled), 0);
    EXPECT_EQ(cancelled, 1);
    EXPECT_EQ(pending.get(), static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_CANCEL));
    SceUInt32 pattern = 0;
    ASSERT_EQ(events[0]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, bit);
    for (const auto &result : results)
        EXPECT_EQ(result.result, static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_CANCEL));
}

TEST_F(MultipleEvents, CancellingAnAndDoesNotRestoreExplicitlyClearedBits) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    ASSERT_EQ(events[0]->clear(0), 0);
    ASSERT_EQ(events[1]->cancel(nullptr), 0);
    EXPECT_EQ(pending.get(), static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_CANCEL));
    SceUInt32 pattern = 0;
    ASSERT_EQ(events[0]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, 0);
}

TEST_F(MultipleEvents, AndCompletesDuringAPulseWhenOtherEventsAreReady) {
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    ASSERT_EQ(events[1]->set_or_pulse(bit, 12, false), 0);
    EXPECT_EQ(pending.get(), 0);
    for (std::size_t i = 0; i < events.size(); ++i) {
        EXPECT_EQ(results[i].resultPattern, bit);
        SceUInt32 pattern = 0;
        ASSERT_EQ(events[i]->get_pattern(pattern), 0);
        EXPECT_EQ(pattern & bit, 0);
    }
}

TEST_F(MultipleEvents, AnIncompleteAndDoesNotLatchAPulseAfterItEnds) {
    auto pending = wait(true);
    ASSERT_TRUE(queued(0));
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, false), 0);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 12, true), 0);
    EXPECT_EQ(pending.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[0]->set_or_pulse(bit, 13, true), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[0].userData, 13);
}

TEST_F(MultipleEvents, ConcurrentAndWaitsMayListEventsInOppositeOrder) {
    reset_events(0);
    auto other = make_thread(2);
    const std::array<EventRef, 2> reversed_events{ events[1], events[0] };
    const std::array<SceKernelWaitEvent, 2> reversed_requests{ requests[1], requests[0] };
    std::array<SceKernelResultEvent, 2> other_results{};
    auto first = wait(true);
    auto second = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return Event::wait_multiple(*other, reversed_events, reversed_requests, true, other_results, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    auto set_first = std::async(std::launch::async, [&] { return events[0]->set_or_pulse(bit, 51, true); });
    auto set_second = std::async(std::launch::async, [&] { return events[1]->set_or_pulse(bit, 52, true); });
    EXPECT_EQ(set_first.get(), 0);
    EXPECT_EQ(set_second.get(), 0);
    EXPECT_EQ(first.get(), 0);
    EXPECT_EQ(second.get(), 0);
}

TEST_F(MultipleEvents, AndDispatchesAnEventCallbackBeforeCompleting) {
    kernel.objects.add(thread, thread->id);
    auto callback = Ref<Callback>::make(thread->id, "callback", Ptr<SceKernelCallbackFunction>(0x1001), Ptr<void>());
    thread->add_callback(callback);
    ASSERT_EQ(events[0]->register_callback(kernel, callback, events[0]->uid), 0);
    auto pending = wait(true, true);
    ASSERT_TRUE(queued(0));
    ASSERT_EQ(events[0]->set_or_pulse_and_notify(bit, 11, true, 3), 0);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 12, true), 0);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(static_cast<TestCPU *>(thread->cpu.get())->calls, 1);
    ASSERT_EQ(events[0]->unregister_callback(callback->uid), 0);
    thread->delete_callback(*callback);
}
TEST_F(MultipleEvents, AnIncompleteAndDoesNotReserveBitsFromASingleWaiter) {
    reset_events(SCE_KERNEL_EVENT_ATTR_AUTO_RESET | SCE_KERNEL_ATTR_TH_PRIO);
    auto pending = wait(true);
    ASSERT_TRUE(queued(0));
    auto other = make_thread(2, 0x90);
    auto single = std::async(std::launch::async, [&] {
        SceUInt32 timeout = 2000000;
        return events[0]->wait(*other, bit, nullptr, nullptr, &timeout, false);
    });
    ASSERT_TRUE(queued(0, 2));
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    EXPECT_EQ(single.get(), 0);
    EXPECT_EQ(pending.wait_for(0s), std::future_status::timeout);
    ASSERT_EQ(events[0]->set_or_pulse(bit, 12, true), 0);
    ASSERT_EQ(events[1]->set_or_pulse(bit, 13, true), 0);
    EXPECT_EQ(pending.get(), 0);
}
class CallbackHandoffGate final : public WithClass<CallbackHandoffGate, Waitable> {
public:
    CallbackHandoffGate()
        : WithClass(0, "handoff-gate") {}
    auto hold() { return std::unique_lock(mutex); }
    bool queued() {
        const std::lock_guard lock(mutex);
        return !waiters.empty();
    }
    SceInt32 park(ThreadState &owner) {
        std::unique_lock lock(mutex);
        SceUInt32 timeout = 2000000;
        return Waitable::wait(lock, owner, wait_type(SCE_KERNEL_WAITTYPE_SIGNAL, true), {}, deadline_from(&timeout), &timeout);
    }
};
TEST_F(MultipleEvents, DeletedParticipantCannotCompleteDuringCallbackHandoff) {
    auto owner = make_thread(2);
    kernel.objects.add(owner, owner->id);
    auto callback = Ref<Callback>::make(owner->id, "callback", Ptr<SceKernelCallbackFunction>(0x1001), Ptr<void>());
    owner->add_callback(callback);
    ASSERT_EQ(events[0]->register_callback(kernel, callback, events[0]->uid), 0);
    auto gate = Ref<CallbackHandoffGate>::make();
    auto owner_wait = std::async(std::launch::async, [&] { return gate->park(*owner); });
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!gate->queued() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    ASSERT_TRUE(gate->queued());
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    auto held_gate = gate->hold();
    auto deleting = std::async(std::launch::async, [&] { events[0]->on_delete(7); });
    SceUInt32 pattern = 0;
    const auto deleting_deadline = std::chrono::steady_clock::now() + 1s;
    bool deleted = false;
    while (!(deleted = events[0]->get_pattern(pattern) == static_cast<SceInt32>(SCE_KERNEL_ERROR_UNKNOWN_EVENT_ID)) && std::chrono::steady_clock::now() < deleting_deadline)
        std::this_thread::yield();
    EXPECT_TRUE(deleted);
    EXPECT_EQ(events[1]->set_or_pulse(bit, 12, true), 0);
    const auto result = pending.get();
    held_gate.unlock();
    deleting.get();
    EXPECT_EQ(owner_wait.get(), static_cast<SceInt32>(SCE_KERNEL_ERROR_NOTIFY_CALLBACK));
    owner->delete_callback(*callback);
    EXPECT_EQ(result, static_cast<SceInt32>(SCE_KERNEL_ERROR_WAIT_DELETE));
    EXPECT_EQ(results[0].resultPattern, SCE_KERNEL_EVENT_ERROR);
    EXPECT_EQ(events[1]->get_pattern(pattern), 0);
    EXPECT_EQ(pattern & bit, bit);
}
TEST_F(MultipleEvents, DeleteNotificationMaySatisfyAnExplicitAndRequest) {
    requests[1].eventPattern = SCE_KERNEL_EVENT_DELETE;
    ASSERT_EQ(events[0]->set_or_pulse(bit, 11, true), 0);
    auto pending = wait(true);
    ASSERT_TRUE(queued(1));
    events[1]->on_delete(7);
    EXPECT_EQ(pending.get(), 0);
    EXPECT_EQ(results[1].resultPattern, SCE_KERNEL_EVENT_DELETE);
}
} // namespace
