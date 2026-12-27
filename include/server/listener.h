#pragma once

/* Listener
 *
 * An active object: it owns a thread, and callers hand it listening sockets
 * through add_listening_socket() without ever touching the thread's state
 * directly.
 *
 * The thread waits for connections on all of the registered sockets, accepts
 * them, and passes each one to the callback its socket was registered with.
 */

#include <functional>
#include <list>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

#include "common/unique_fd.h"

class Listener {
  public:
    /* Receives ownership of the accepted, non-blocking connection.
     *
     * Runs on the listener's thread, so a slow callback delays every other
     * connection. It must not throw or destroy the listener, but it may call
     * add_listening_socket() */
    using ConnectionCallback = std::move_only_function<void(UniqueFD &&connection)>;

    Listener();

    /* Waits for a callback in progress to return, then closes every listening
     * socket */
    ~Listener();

    Listener(const Listener &) = delete;
    Listener &operator=(const Listener &) = delete;
    Listener(Listener &&) = delete;
    Listener &operator=(Listener &&) = delete;

    /* Hands over a socket that is already in the listening state, along with a
     * (non-empty) callback for its connections. Safe to call from any thread */
    void add_listening_socket(UniqueFD &&listening_socket, ConnectionCallback on_connection);

  private:
    /* Can't be copied or moved: the epoll event registered for the socket holds
     * a pointer to its ListeningSocket (epoll_event.data.ptr), so its address must
     * stay the same while it is in use */
    struct ListeningSocket {
        ListeningSocket(UniqueFD socket, ConnectionCallback callback)
            : fd{std::move(socket)}, on_connection{std::move(callback)} {}
        ~ListeningSocket() = default;

        ListeningSocket(const ListeningSocket &) = delete;
        ListeningSocket &operator=(const ListeningSocket &) = delete;
        ListeningSocket(ListeningSocket &&) = delete;
        ListeningSocket &operator=(ListeningSocket &&) = delete;

        UniqueFD fd;
        ConnectionCallback on_connection;

        /* Set once the socket turned out to be unusable */
        bool failed = false;
    };

    void run(const std::stop_token &stop_token);

    /* Interrupts the thread's epoll_wait */
    void wake() const;

    /* Starts monitoring the sockets queued up by add_listening_socket */
    void adopt_pending_sockets();

    /* Accepts a single connection and passes it to the callback */
    void accept_one(ListeningSocket &socket) const;

    /* Sleeps for a moment, unless there is a wake-up to respond to */
    void back_off() const;

    UniqueFD epoll_m;
    UniqueFD wake_event_m;

    std::mutex pending_mutex_m;
    std::list<ListeningSocket> pending_m; /* guarded by pending_mutex_m */

    /* ---- only touched by the listener thread ---- */

    /* The wake event is the one with a null pointer instead of a socket */
    std::list<ListeningSocket> listening_sockets_m;

    /* IMPORTANT!
     * must be declared last: the thread uses everything above, so it has to be
     * started after and joined before any of it */
    std::jthread thread_m;
};
