#pragma once

#include "neko/css/stylesheet.h"

#include <optional>
#include <string_view>

namespace neko::css {

// Parses a full stylesheet (rules + at-rules).  Malformed input is handled
// permissively: unrecognized constructs are skipped rather than failing the
// whole sheet.
StyleSheet ParseStyleSheet(std::string_view text);

// Parses a declaration block body ("color: red; margin: 0") — used for inline
// style attributes.
std::vector<Declaration> ParseDeclarationBlock(std::string_view text);

// Parse one CSSOM property and its value. Reject declaration separators and
// embedded priority (setProperty receives priority separately). The cascade
// remains responsible for interpreting property-specific value grammars.
std::optional<Declaration> ParseSingleProperty(std::string_view name, std::string_view value);

} // namespace neko::css
