#pragma once

#include <net/socket.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

struct EpollSocket {
    unsigned int events;
    SceNetEpollData data;
    std::weak_ptr<Socket> sock;
};

struct Epoll {
    std::string name;
    std::map<int, EpollSocket> eventEntries;
    std::mutex entries_mutex;
    std::mutex wake_mutex;
    std::condition_variable wake_cond;
    uint64_t wake_generation = 0;
    uint64_t abort_generation = 0;
    size_t waiting_count = 0;
    bool pending_abort = false;
    bool stopped = false;

    int add(int id, std::weak_ptr<Socket> sock, SceNetEpollEvent *ev);
    int del(int id);
    int mod(int id, SceNetEpollEvent *ev);
    int abort(int flags);
    void wakeup(const std::shared_ptr<Socket> &sock);
    void stop();
    int wait(SceNetEpollEvent *events, int maxevents, int timeout);
};

using EpollPtr = std::shared_ptr<Epoll>;
