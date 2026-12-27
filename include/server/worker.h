#pragma once

/* Worker
 *
 * An active object: it owns a thread, and that thread alone owns every tunnel
 * handed to the worker. add_new_user only posts a pair of sockets to an inbox
 * and wakes the thread up, so tunnel state never needs locking.
 *
 * Forwarding never stores payload in the worker. Bytes are peeked from the
 * source (MSG_PEEK), sent to the sink, and only the amount the sink accepted is
 * then removed from the source's kernel buffer. Whatever the sink refused stays
 * in that kernel buffer, so TCP flow control pushes back on the sender for us.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "common/unique_fd.h"

class Worker {
  public:
    Worker();
    ~Worker() = default;

    /* The worker's thread holds on to `this` */
    Worker(const Worker &) = delete;
    Worker &operator=(const Worker &) = delete;
    Worker(Worker &&) = delete;
    Worker &operator=(Worker &&) = delete;

    /* Hands a connected user socket, and the TCP connection dedicated to it, to
     * the worker, which relays bytes both ways and closes the pair when done.
     * Safe to call from any thread. */
    void add_new_user(UniqueFD &&user_conn, UniqueFD &&data_conn);

  private:
    /* One socket of a tunnel, plus the state of the stream read from it.
     *
     * Can't be copied or moved: the epoll events registered for the socket hold
     * a pointer to its Endpoint (epoll_event.data.ptr), and its peer holds a
     * reference to it, so its address must stay the same while it is in use */
    struct Endpoint {
        Endpoint(UniqueFD socket, Endpoint &other) : fd{std::move(socket)}, peer{other} {}
        ~Endpoint() = default;

        Endpoint(const Endpoint &) = delete;
        Endpoint &operator=(const Endpoint &) = delete;
        Endpoint(Endpoint &&) = delete;
        Endpoint &operator=(Endpoint &&) = delete;

        UniqueFD fd;
        Endpoint &peer;

        /* The peer can't take any more of our bytes: stop reading from this
         * socket until the peer is writable again */
        bool peer_full = false;

        /* Nothing more will be forwarded from this socket */
        bool finished = false;

        /* Events the socket is registered for, or nullopt if it is currently not
         * registered with epoll at all */
        std::optional<std::uint32_t> registered_events;
    };

    /* Not copyable or movable either, since its endpoints aren't */
    struct Tunnel {
        Tunnel(UniqueFD user_conn, UniqueFD data_conn)
            : user{std::move(user_conn), data}, data{std::move(data_conn), user} {}

        [[nodiscard]] bool finished() const { return user.finished && data.finished; }

        Endpoint user;
        Endpoint data;
    };

    static constexpr std::size_t MAX_CHUNK_SIZE = std::size_t{64} * 1024;

    void run(const std::stop_token &stop_token);
    void wake() const;
    void adopt_new_tunnels();
    void handle_event(Endpoint &endpoint, std::uint32_t events);

    /* Moves at most one chunk from the source to its peer */
    void forward(Endpoint &source);

    /* Drops `bytes` already forwarded bytes from the socket's kernel buffer,
     * returns true on success, false on error */
    bool discard(int socket_fd, std::size_t bytes);

    /* Syncs an endpoint's epoll registration with its state */
    void update_interest(Endpoint &endpoint) const;

    /* Marks both directions as finished. The tunnel is destroyed only after the
     * current batch of epoll events, as later events may still point to it */
    static void abort_tunnel(Endpoint &endpoint);

    UniqueFD epoll_m;
    UniqueFD wake_m; // eventfd, signalled for new tunnels and for stopping

    std::mutex inbox_mut_m;
    std::vector<std::pair<UniqueFD, UniqueFD>> inbox_m;

    /* Only touched by the worker's thread. MSG_PEEK has to copy somewhere, but
     * the scratch contents never outlive a single call to forward */
    std::list<Tunnel> tunnels_m;
    std::array<std::byte, MAX_CHUNK_SIZE> scratch_m{};

    /* IMPORTANT!
     * must be declared last: it starts once everything above is constructed,
     * and is stopped and joined before any of it is destroyed */
    std::jthread thread_m;
};
