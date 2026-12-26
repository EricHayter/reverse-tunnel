#pragma once

#include <unistd.h>
#include <utility>

class UniqueFD {
public:
    UniqueFD() = default;
    explicit UniqueFD(int fd) : fd_m{fd} {} // NOLINT
    ~UniqueFD() { reset(); }

    UniqueFD(const UniqueFD&) = delete;
    UniqueFD& operator=(const UniqueFD&) = delete;

    UniqueFD(UniqueFD&& other) noexcept : fd_m{other.release()} {}
    UniqueFD& operator=(UniqueFD&& other) noexcept {
        if (this != &other) { reset(other.release()); }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_m; }
    [[nodiscard]] bool has_value() const noexcept { return fd_m >= 0; }
    explicit operator bool() const noexcept { return has_value(); }

    [[nodiscard]] int release() noexcept { return std::exchange(fd_m, -1); }

    void reset(int fd = -1) noexcept { // NOLINT
        if (fd_m >= 0) { ::close(fd_m); }
        fd_m = fd;
    }

private:
    int fd_m = -1;
};
