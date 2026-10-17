add_library(
    net
    STATIC
    include/net/arp.h
    include/net/arpsocket.h
    include/net/dhcp_socket.h
    include/net/driver_activity.h
    include/net/driver_callbacks.h
    include/net/epoll.h
    include/net/ethernet.h
    include/net/functions.h
    include/net/ipv4_udp.h
    include/net/netdrv.h
    include/net/packet_capture.h
    include/net/state.h
    include/net/types.h
    include/net/virtual_wifi.h
    include/net/wlan_configuration.h
    include/net/socket.h
    src/arp.cpp
    src/arpsocket.cpp
    src/dhcp_socket.cpp
    src/net.cpp
    src/epoll.cpp
    src/ethernet.cpp
    src/ipv4_udp.cpp
    src/packet_capture.cpp
    src/posixsocket.cpp
    src/route_socket.cpp
    src/p2psocket.cpp
    src/virtual_wifi.cpp
)

target_include_directories(net PUBLIC include)
target_link_libraries(net PUBLIC emuenv mem np)
if (WIN32)
    target_link_libraries(net PRIVATE winsock)
endif()
