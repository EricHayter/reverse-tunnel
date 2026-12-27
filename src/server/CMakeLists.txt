add_executable(server
    listener.cpp
    server.cpp
    main.cpp
    socket_monitor.cpp
    worker.cpp
)

target_link_libraries(server
    tunnel_common
    argparse
    spdlog
)

