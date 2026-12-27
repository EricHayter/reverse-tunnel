#include "server/listener.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <thread>
#include <utility>

#include "common/unique_fd.h"
#include "spdlog/spdlog.h"

namespace {

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool watch(int epoll_fd, int watched_fd, void *event_data) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.ptr = event_data;
    return epoll_ctl(epoll_fd, EPOLL_CTL_ADD, watched_fd, &event) == 0;
}

bool set_non_blocking(int socket_fd) {
    const int flags = fcntl(socket_fd, F_GETFL); // NOLINT(*-vararg)
    return flags != -1 &&
           fcntl(socket_fd, F_SETFL, flags | O_NONBLOCK) == 0; // NOLINT(*-vararg,*-signed-bitwise)
}

} // namespace

Listener::Listener()
    : epoll_m(epoll_create1(EPOLL_CLOEXEC)), wake_event_m(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (!epoll_m.has_value()) {
        throw std::runtime_error("Failed to create epoll instance for listener object");
    }
    if (!wake_event_m.has_value() || !watch(epoll_m.get(), wake_event_m.get(), nullptr)) {
        throw std::runtime_error("Failed to set up wake event for listener object");
    }
    thread_m = std::jthread([this](const std::stop_token &stop_token) { run(stop_token); });
}

/* The jthread requests a stop and joins by itself, before the other members go */
Listener::~Listener() = default;

void Listener::add_listening_socket(UniqueFD &&listening_socket, ConnectionCallback on_connection) {
    {
        const std::lock_guard lock{pending_mutex_m};
        pending_m.emplace_back(std::move(listening_socket), std::move(on_connection));
    }
    wake();
}

void Listener::wake() const {
    /* Can only fail if the counter is about to overflow, in which case the
     * thread already has a wake-up waiting for it */
    eventfd_write(wake_event_m.get(), 1);
}

void Listener::run(const std::stop_token &stop_token) {
    const std::stop_callback wake_on_stop{stop_token, [this]() { wake(); }};

    constexpr int MAX_EVENTS = 16;
    std::array<epoll_event, MAX_EVENTS> events{};

    while (!stop_token.stop_requested()) {
        const int num_events = epoll_wait(epoll_m.get(), events.data(), MAX_EVENTS, -1);
        if (num_events == -1) {
            if (errno == EINTR) {
                continue;
            }
            spdlog::critical("epoll_wait failed in listener: {} -- aborting",
                             strerror(errno)); // NOLINT(concurrency-mt-unsafe)
            std::abort();
        }

        bool woken = false;
        for (const epoll_event &event :
             std::span(events).first(static_cast<std::size_t>(num_events))) {
            if (stop_token.stop_requested()) {
                return;
            }
            if (event.data.ptr == nullptr) {
                woken = true;
            } else {
                accept_one(*static_cast<ListeningSocket *>(event.data.ptr));
            }
        }

        if (woken) {
            adopt_pending_sockets();
        }

        /* Closing the sockets also removes them from epoll. Only done after all
         * of the events are handled, as those point at the entries */
        listening_sockets_m.remove_if([](const ListeningSocket &socket) { return socket.failed; });
    }
}

void Listener::adopt_pending_sockets() {
    /* Reset the wake event before taking the queue, so that anything queued
     * after this point wakes the thread again */
    eventfd_t ignored{};
    eventfd_read(wake_event_m.get(), &ignored);

    std::list<ListeningSocket> adopted;
    {
        const std::lock_guard lock{pending_mutex_m};
        adopted.swap(pending_m);
    }

    for (ListeningSocket &socket : adopted) {
        const int socket_fd = socket.fd.get();

        /* A connection can vanish between epoll reporting it and the accept,
         * which would block the thread if the socket were a blocking one */
        if (!set_non_blocking(socket_fd) || !watch(epoll_m.get(), socket_fd, &socket)) {
            spdlog::error("Failed to monitor listening socket fd {}: {}", socket_fd,
                          strerror(errno)); // NOLINT(concurrency-mt-unsafe)
            socket.failed = true;
            continue;
        }
        spdlog::debug("Waiting for connections on socket fd {}", socket_fd);
    }

    /* Relinks the list nodes, so the entries keep their addresses */
    listening_sockets_m.splice(listening_sockets_m.end(), adopted);
}

void Listener::accept_one(ListeningSocket &socket) const {
    const int socket_fd = socket.fd.get();

    /* Not using accept_connection() as how to proceed depends on the errno. The
     * socket is level-triggered, so epoll reports it again if there are more
     * connections waiting, after the other sockets had their turn */
    UniqueFD connection{accept4(socket_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)};
    if (connection.has_value()) {
        spdlog::debug("Accepted connection fd {} on socket fd {}", connection.get(), socket_fd);
        socket.on_connection(std::move(connection));
        return;
    }

    const int accept_errno = errno;
    const char *reason = strerror(accept_errno); // NOLINT(concurrency-mt-unsafe)
    switch (accept_errno) {
    case EMFILE:
    case ENFILE:
    case ENOBUFS:
    case ENOMEM:
        /* The connection stays queued, so epoll would report it again right
         * away. Give the process some time to free up resources */
        spdlog::warn("Out of resources to accept on socket fd {}: {}", socket_fd, reason);
        back_off();
        return;
    case EBADF:
    case EINVAL:
    case ENOTSOCK:
    case EOPNOTSUPP:
        spdlog::error("Socket fd {} cannot accept connections, closing it: {}", socket_fd, reason);
        socket.failed = true;
        return;
    default:
        /* Only this connection is affected, e.g. the peer already gave up */
        spdlog::debug("Failed to accept on socket fd {}: {}", socket_fd, reason);
        return;
    }
}

void Listener::back_off() const {
    constexpr int BACK_OFF_MS = 100;
    pollfd wake_event{.fd = wake_event_m.get(), .events = POLLIN, .revents = 0};
    poll(&wake_event, 1, BACK_OFF_MS);
}
