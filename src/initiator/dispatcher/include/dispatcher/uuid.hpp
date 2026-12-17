#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "types/types.hpp"

namespace swarm::initiator::dispatcher {

// Parses the canonical 8-4-4-4-12 hexadecimal form. Upper- and lowercase
// digits are accepted; braces and URN prefixes are not.
[[nodiscard]] std::optional<types::Uuid> parse_uuid(std::string_view text);

// Returns the lowercase canonical form with hyphens (36 characters).
[[nodiscard]] std::string format_uuid(const types::Uuid& id);

}  // namespace swarm::initiator::dispatcher
