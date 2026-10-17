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

#pragma once

#include <module/module.h>

#include <net/types.h>

// Closes the guest socket sid, whatever the libnet init state, for Vita3K's own net code
int close_net_socket(EmuEnvState &emuenv, int thread_id, int sid);
int ret_net_errno(EmuEnvState &emuenv, int thread_id, int ret);

DECL_EXPORT(int, sceNetAccept, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen);
DECL_EXPORT(int, sceNetBind, int sid, Ptr<const SceNetSockaddr> addr, unsigned int addrlen);
DECL_EXPORT(int, sceNetConnect, int sid, Ptr<const SceNetSockaddr> addr, unsigned int addrlen);
DECL_EXPORT(int, sceNetEpollAbort, int eid, int flags);
DECL_EXPORT(int, sceNetEpollControl, int eid, SceNetEpollControlFlag op, int id, Ptr<SceNetEpollEvent> ev);
DECL_EXPORT(int, sceNetEpollCreate, Ptr<const char> name, int flags);
DECL_EXPORT(int, sceNetEpollDestroy, int eid);
DECL_EXPORT(int, sceNetEpollWait, int eid, Ptr<SceNetEpollEvent> events, int maxevents, int timeout);
DECL_EXPORT(int, sceNetGetMacAddress, Ptr<SceNetEtherAddr> addr, int flags);
DECL_EXPORT(int, sceNetGetSockInfo, int sid, Ptr<SceNetSockInfo> info, int capacity, int flags);
DECL_EXPORT(int, sceNetGetpeername, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen);
DECL_EXPORT(int, sceNetGetsockname, int sid, Ptr<SceNetSockaddr> addr, Ptr<unsigned int> addrlen);
DECL_EXPORT(int, sceNetGetsockopt, int sid, int level, int optname, Ptr<void> optval, Ptr<unsigned int> optlen);
DECL_EXPORT(int, sceNetInetPton, int af, Ptr<const char> src, Ptr<void> dst);
DECL_EXPORT(int, sceNetListen, int sid, int backlog);
DECL_EXPORT(int, sceNetRecvfrom, int sid, Ptr<void> buf, unsigned int len, int flags, Ptr<SceNetSockaddr> from, Ptr<unsigned int> fromlen);
DECL_EXPORT(int, sceNetRecvmsg, int sid, Ptr<SceNetMsghdr> msg, int flags);
DECL_EXPORT(int, sceNetSendmsg, int sid, Ptr<const SceNetMsghdr> msg, int flags);
DECL_EXPORT(int, sceNetSendto, int sid, Ptr<const void> msg, unsigned int len, int flags, Ptr<const SceNetSockaddr> to, unsigned int tolen);
DECL_EXPORT(int, sceNetSetsockopt, int sid, SceNetProtocol level, SceNetSocketOption optname, Ptr<const void> optval, unsigned int optlen);
DECL_EXPORT(int, sceNetShutdown, int sid, int how);
DECL_EXPORT(int, sceNetSocket, Ptr<const char> name, int domain, SceNetSocketType type, SceNetProtocol protocol);
DECL_EXPORT(int, sceNetSocketAbort, int sid, int flags);
DECL_EXPORT(int, sceNetSocketClose, int sid);
DECL_EXPORT(Ptr<int>, sceNetErrnoLoc);
