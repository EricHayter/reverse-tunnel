# Third-party code is not ours to lint: don't run clang-tidy on its sources
# (this only affects this directory and below).
set(CMAKE_CXX_CLANG_TIDY "")

# SYSTEM marks the libraries' include directories as system headers, so the
# compiler and clang-tidy don't report diagnostics from inside them when our
# code includes them.
add_subdirectory(argparse SYSTEM)
add_subdirectory(spdlog SYSTEM)
