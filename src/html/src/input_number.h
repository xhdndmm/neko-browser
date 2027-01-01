#pragma once

#include <optional>
#include <string_view>

namespace neko::html {

// Numeric form constraints accept a leading '+' and a final decimal point.
// The Number state's value sanitization has a stricter grammar.
std::optional<double> ParseNumberConstraint(std::string_view text);

} // namespace neko::html
