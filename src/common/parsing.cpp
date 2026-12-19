#include "common/parsing.h"

#include <charconv>
#include <optional>
#include <string_view>
#include <system_error>

#include "common/definitions.h"

std::optional<PortNum> parse_port_num(std::string_view port_string) {
    PortNum result{};
    auto [ptr, ec] = std::from_chars(port_string.begin(), port_string.end(), result);
    if (ec != std::errc{} || ptr != port_string.end()) {
        return {};
    }
    return result;
}

std::optional<PortMapping> parse_port_mapping(std::string_view port_mapping_string) {
    auto separator_idx = port_mapping_string.find(':');
    if (separator_idx == std::string_view::npos) {
        return {};
    }

    const std::string_view from_portnum_str = port_mapping_string.substr(0, separator_idx);
    const std::string_view to_portnum_str = port_mapping_string.substr(separator_idx + 1);

    auto from_portnum = parse_port_num(from_portnum_str);
    auto to_portnum = parse_port_num(to_portnum_str);

    if (!from_portnum || !to_portnum) {
        return {};
    }

    return PortMapping{.from = *from_portnum, .to = *to_portnum};
}
