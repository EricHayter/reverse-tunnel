#include "server/worker.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <vector>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "spdlog/spdlog.h"

#include "common/unique_fd.h"

namespace {
bool would_block(int err) { return err == EAGAIN || err == EWOULDBLOCK || err == EINTR; }
} // namespace

Worker::Worker()
    : epoll_m(epoll_create1(EPOLL_CLOEXEC)), wake_m(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
    if (!epoll_m.has_value()) {
        throw std::runtime_error("Failed to create epoll instance for worker object");
    }
    if (!wake_m.has_value()) {
        throw std::runtime_error("Failed to create eventfd for worker object");
    }

    /* a null pointer tells the eventfd apart from the tunnel endpoints */
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.ptr =
        nullptr; // TOOD not sure if this is really that good? Should be able to tell the fd
    if (epoll_ctl(epoll_m.get(), EPOLL_CTL_ADD, wake_m.get(), &event) == -1) {
        throw std::runtime_error("Failed to register eventfd for worker object");
    }

    thread_m = std::jthread([this](const std::stop_token &stop_token) { run(stop_token); });
}

void Worker::add_new_user(UniqueFD &&user_conn, UniqueFD &&data_conn) {
    {
        const std::scoped_lock lock{inbox_mut_m};
        inbox_m.emplace_back(std::move(user_conn), std::move(data_conn));
    }
    wake();
}

void Worker::wake() const {
    /* Can only fail with EAGAIN when the counter is saturated, in which case a
     * wake up is pending anyway */
    eventfd_write(wake_m.get(), 1);
}

void Worker::run(const std::stop_token &stop_token) {
    const std::stop_callback wake_on_stop(stop_token, [this]() { wake(); });

    constexpr int MAX_EVENTS = 64;
    std::array<epoll_event, MAX_EVENTS> events{};
    while (!stop_token.stop_requested()) {
        const int num_events = epoll_wait(epoll_m.get(), events.data(), MAX_EVENTS, -1);
        if (num_events == -1) {
            if (errno == EINTR) {
                continue;
            }
            spdlog::critical("Worker stopping, epoll_wait failed: {}",
                             strerror(errno)); // NOLINT(concurrency-mt-unsafe)
            return;
        }

        bool woken = false;
        for (const epoll_event &event :
             std::span(events).first(static_cast<std::size_t>(num_events))) {
            if (event.data.ptr == nullptr) {
                woken = true;
            } else {
                handle_event(*static_cast<Endpoint *>(event.data.ptr), event.events);
            }
        }

        if (woken) {
            adopt_new_tunnels();
        }

        /* closing the sockets also removes them from epoll */
        std::erase_if(tunnels_m, [](const Tunnel &tunnel) { return tunnel.finished(); });
    }
}

void Worker::adopt_new_tunnels() {
    /* Reset the eventfd before emptying the inbox: a tunnel posted in between
     * then causes a spurious wake up rather than a missed one */
    eventfd_t ignored{};
    eventfd_read(wake_m.get(), &ignored);

    std::vector<std::pair<UniqueFD, UniqueFD>> new_tunnels;
    {
        const std::scoped_lock lock{inbox_mut_m};
        new_tunnels.swap(inbox_m);
    }

    for (auto &[user_conn, data_conn] : new_tunnels) {
        spdlog::debug("New tunnel between user fd {} and data fd {}", user_conn.get(),
                      data_conn.get());
        Tunnel &tunnel = tunnels_m.emplace_back(std::move(user_conn), std::move(data_conn));
        update_interest(tunnel.user);
        update_interest(tunnel.data);
    }
}

void Worker::handle_event(Endpoint &endpoint, std::uint32_t events) {
    /* Errors and hang-ups are reported by the recv/send they cause to fail. That
     * way anything still readable is forwarded before the tunnel goes down */
    const bool failed = (events & (EPOLLERR | EPOLLHUP)) != 0U;
    Endpoint &peer = endpoint.peer;

    if ((failed || (events & EPOLLIN) != 0U) && !endpoint.finished && !endpoint.peer_full) {
        forward(endpoint);
    }
    if ((failed || (events & EPOLLOUT) != 0U) && !peer.finished && peer.peer_full) {
        peer.peer_full = false;
        forward(peer);
    }

    update_interest(endpoint);
    update_interest(peer);
}

void Worker::forward(Endpoint &source) {
    const int source_fd = source.fd.get();
    const int sink_fd = source.peer.fd.get();

    const ssize_t peeked =
        recv(source_fd, scratch_m.data(), scratch_m.size(), MSG_PEEK | MSG_DONTWAIT);
    if (peeked == -1) {
        if (!would_block(errno)) {
            spdlog::debug("Failed to read from fd {}: {}", source_fd,
                          strerror(errno)); // NOLINT(concurrency-mt-unsafe)
            abort_tunnel(source);
        }
        return;
    }
    if (peeked == 0) {
        /* EOF: pass it on, but keep the other direction going since the source
         * may only have closed its sending side */
        spdlog::debug("Fd {} finished sending", source_fd);
        shutdown(sink_fd, SHUT_WR);
        source.finished = true;
        return;
    }

    const ssize_t sent = send(sink_fd, scratch_m.data(), static_cast<std::size_t>(peeked),
                              MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent == -1) {
        if (would_block(errno)) {
            source.peer_full = true;
        } else {
            /* The sink is gone, but bytes it sent before that may still be
             * waiting, so let the other direction run until its own EOF */
            spdlog::debug("Failed to send on fd {}: {}", sink_fd,
                          strerror(errno)); // NOLINT(concurrency-mt-unsafe)
            source.finished = true;
        }
        return;
    }

    source.peer_full = sent < peeked;
    if (!discard(source_fd, static_cast<std::size_t>(sent))) {
        /* the same bytes would be sent twice if we carried on */
        abort_tunnel(source);
    }
}

bool Worker::discard(int socket_fd, std::size_t bytes) {
    while (bytes > 0) {
        /* For TCP, MSG_TRUNC drops the bytes without copying them out again */
        const ssize_t dropped = recv(
            socket_fd, scratch_m.data(),
            std::min(bytes, scratch_m.size()), // TODO why min here? Why do we bother with scratch?
            MSG_TRUNC | MSG_DONTWAIT);
        if (dropped == -1 && errno == EINTR) {
            continue;
        }
        if (dropped <= 0) {
            spdlog::error("Failed to discard {} forwarded bytes from fd {}", bytes, socket_fd);
            return false;
        }
        bytes -= static_cast<std::size_t>(dropped);
    }
    return true;
}

void Worker::update_interest(Endpoint &endpoint) const {
    /* epoll is level-triggered here and peeked bytes stay readable, so a source
     * whose peer is full must not be watched for reads or we would spin */
    std::uint32_t events = 0;
    if (!endpoint.finished && !endpoint.peer_full) {
        events |= EPOLLIN;
    }
    if (!endpoint.peer.finished && endpoint.peer.peer_full) {
        events |= EPOLLOUT;
    }

    /* Unregister rather than register for no events: EPOLLHUP and EPOLLERR are
     * always reported for registered sockets, which would also make us spin */
    const std::optional<std::uint32_t> wanted = events != 0U ? std::optional{events} : std::nullopt;
    if (wanted == endpoint.registered_events) {
        return;
    }

    int operation = EPOLL_CTL_MOD;
    if (!wanted) {
        operation = EPOLL_CTL_DEL;
    } else if (!endpoint.registered_events) {
        operation = EPOLL_CTL_ADD;
    }

    epoll_event event{};
    event.events = events;
    event.data.ptr = &endpoint;
    if (epoll_ctl(epoll_m.get(), operation, endpoint.fd.get(), &event) == -1) {
        spdlog::error("Dropping tunnel, epoll_ctl failed on fd {}: {}", endpoint.fd.get(),
                      strerror(errno)); // NOLINT(concurrency-mt-unsafe)
        abort_tunnel(endpoint);
        return;
    }
    endpoint.registered_events = wanted;
}

void Worker::abort_tunnel(Endpoint &endpoint) {
    endpoint.finished = true;
    endpoint.peer.finished = true;
}
