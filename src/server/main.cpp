#include <exception>
#include <expected>
#include <string>
// pthread_sigmask/sigwait are POSIX and only guaranteed by <signal.h>, not <csignal>
#include <signal.h> // NOLINT(modernize-deprecated-headers,hicpp-deprecated-headers)

#include "spdlog/common.h"
#include "spdlog/spdlog.h"
#include <argparse/argparse.hpp>

#include "common/error.h"
#include "server/server.h"

namespace {

struct ServerConfig {
    bool verbose = false;
};

std::expected<ServerConfig, Error> parse_arguments(int argc, const char **argv) {
    argparse::ArgumentParser parser("server");
    try {
        parser.add_argument("-v", "--verbose").help("increase output verbosity").flag();
        parser.parse_args(argc, argv);
        return ServerConfig{.verbose = parser.get<bool>("--verbose")};
    } catch (const std::exception &err) {
        return std::unexpected(Error{.errc = TunnelErrc::invalid_arguments,
                                     .context = std::string{err.what()} + "\n" +
                                                parser.help().str()});
    }
}

} // namespace

int main(int argc, const char **argv) {
    const auto config = parse_arguments(argc, argv);
    if (!config) {
        spdlog::error("{}", config.error().context);
        return 1;
    }

    if (config->verbose) {
        spdlog::set_level(spdlog::level::debug); // Set *global* log level to debug
    }

    // Block termination signals before spawning any worker threads. Threads
    // inherit this mask, so the signal is delivered synchronously to sigwait()
    // below rather than interrupting an arbitrary worker.
    sigset_t signal_mask;
    sigemptyset(&signal_mask);
    sigaddset(&signal_mask, SIGINT);
    sigaddset(&signal_mask, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signal_mask, nullptr) != 0) {
        spdlog::error("Failed to install signal mask");
        return 1;
    }

    try {
        spdlog::info("Starting server");
        const Server server{4};

        // Sleep here until the user asks us to stop (Ctrl-C / SIGTERM). No busy
        // loop: sigwait blocks the thread and uses no CPU.
        int received_signal{0};
        sigwait(&signal_mask, &received_signal);
        spdlog::info("Received signal {}, shutting down", received_signal);
    } catch (const std::exception &err) {
        spdlog::error("Server terminated: {}", err.what());
        return 1;
    }
    // server's destructor runs here, stopping and joining the worker/monitor
    // threads before we exit.

    return 0;
}
