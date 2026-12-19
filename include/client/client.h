#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/definitions.h"
#include "common/error.h"

class Client {
  public:
    Client(const std::string &addr_string, std::span<const PortMapping> mappings);
    std::optional<Error> send_mapping_message();

  private:
    int sock_fd_m{};
    std::vector<PortMapping> mappings_m;
};
