#include "neko/css/parser.h"

#include "neko/base/string_util.h"
#include "neko/css/tokenizer.h"

#include <cctype>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace neko::css {
namespace {

// True for a custom property name (CSS Variables 1 section 2: "--" followed by
// an ident).  Custom property names are case-sensitive, unlike every other
// property name.
bool IsCustomPropertyName(std::string_view name)
{
  return name.size() >= 3 && name[0] == '-' && name[1] == '-';
}

struct TokenStream
{
  explicit TokenStream(const std::vector<CssToken>& input) : tokens(input) {}

  const std::vector<CssToken>& tokens;
  std::size_t i = 0;

  bool AtEnd() const
  {
    return i >= tokens.size() || tokens[i].type == CssTokenType::kEOF;
  }
  const CssToken& Peek() const
  {
    return tokens[i];
  }
  const CssToken& Next()
  {
    return tokens[i++];
  }
  void SkipWhitespace()
  {
    while (!AtEnd() && Peek().type == CssTokenType::kWhitespace) {
      ++i;
    }
  }
};

std::string_view TrimView(std::string_view text)
{
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' ||
                           text.front() == '\r')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' ||
                           text.back() == '\r')) {
    text.remove_suffix(1);
  }
  return text;
}

void AppendTokenText(const CssToken& token, std::string& out)
{
  switch (token.type) {
  case CssTokenType::kHash:
    out.push_back('#');
    out += token.text;
    break;
  case CssTokenType::kDimension:
    out += token.text;
    out += token.unit;
    break;
  case CssTokenType::kPercentage:
    out += token.text;
    out.push_back('%');
    break;
  case CssTokenType::kAtKeyword:
    out.push_back('@');
    out += token.text;
    break;
  case CssTokenType::kString:
    // Preserve the quotes so consumers that depend on row/string boundaries
    // (grid-template-areas) can see them; inner quotes/backslashes escaped.
    out.push_back('"');
    for (const char c : token.text) {
      if (c == '"' || c == '\\') {
        out.push_back('\\');
      }
      out.push_back(c);
    }
    out.push_back('"');
    break;
  case CssTokenType::kComma:
    out.push_back(',');
    break;
  case CssTokenType::kColon:
    out.push_back(':');
    break;
  case CssTokenType::kSemicolon:
    out.push_back(';');
    break;
  case CssTokenType::kOpenBracket:
    out.push_back('[');
    break;
  case CssTokenType::kCloseBracket:
    out.push_back(']');
    break;
  case CssTokenType::kOpenParen:
    out.push_back('(');
    break;
  case CssTokenType::kCloseParen:
    out.push_back(')');
    break;
  case CssTokenType::kOpenBrace:
    out.push_back('{');
    break;
  case CssTokenType::kCloseBrace:
    out.push_back('}');
    break;
  case CssTokenType::kWhitespace:
    if (!out.empty() && out.back() != ' ') {
      out.push_back(' ');
    }
    break;
  default:
    out += token.text;
    break;
  }
}

// CSS Syntax §5.5.6. Only top-level separators terminate a declaration.
// Walk nested component values with an explicit stack bounded by token count.
bool CollectValue(TokenStream& stream, Declaration& declaration)
{
  using Type = CssTokenType;
  std::vector<Type> closing;
  std::string out;
  bool valid = true;
  while (!stream.AtEnd()) {
    const auto type = stream.Peek().type;
    if (closing.empty() && (type == Type::kSemicolon || type == Type::kCloseBrace))
      break;
    const auto& token = stream.Next();
    if (closing.empty() && type == Type::kDelim && token.text == "!") {
      stream.SkipWhitespace();
      if (!stream.AtEnd() && stream.Peek().type == Type::kIdent &&
          base::AsciiEqualsIgnoreCase(stream.Peek().text, "important")) {
        stream.Next();
        stream.SkipWhitespace();
        if (stream.AtEnd() || stream.Peek().type == Type::kSemicolon ||
            stream.Peek().type == Type::kCloseBrace) {
          declaration.important = true;
          break;
        }
      }
      valid = false;
      continue;
    }
    if (type == Type::kOpenParen)
      closing.push_back(Type::kCloseParen);
    else if (type == Type::kOpenBracket)
      closing.push_back(Type::kCloseBracket);
    else if (type == Type::kOpenBrace)
      closing.push_back(Type::kCloseBrace);
    else if (type == Type::kCloseParen || type == Type::kCloseBracket ||
             type == Type::kCloseBrace) {
      if (closing.empty() || closing.back() != type)
        valid = false;
      else
        closing.pop_back();
    }
    AppendTokenText(token, out);
  }
  if (!valid || !closing.empty())
    return false;
  declaration.value = TrimView(out);
  return true;
}

// Parses declarations until '}' or EOF; consumes a trailing '}' if present.
std::vector<Declaration> ParseDeclarationBody(TokenStream& stream)
{
  std::vector<Declaration> declarations;
  for (;;) {
    stream.SkipWhitespace();
    if (stream.AtEnd() || stream.Peek().type == CssTokenType::kCloseBrace) {
      break;
    }
    if (stream.Peek().type != CssTokenType::kIdent) {
      // Skip an unrecognized construct up to the next ';' or '}'.
      while (!stream.AtEnd() && stream.Peek().type != CssTokenType::kSemicolon &&
             stream.Peek().type != CssTokenType::kCloseBrace) {
        stream.Next();
      }
    } else {
      Declaration declaration;
      const std::string property = stream.Next().text;
      // CSS Syntax 3 section 3.3: property names are ASCII case-insensitive,
      // *except* custom properties, which are case-sensitive.  Tag names,
      // attribute names and at-keywords were already lowercased, but property
      // names were not, so `DIV { COLOR: RED }` silently matched nothing --
      // and because the cascade matches declarations byte-exactly, a
      // stylesheet written in any non-canonical case was dropped whole.
      declaration.property = IsCustomPropertyName(property) ? property : base::ToLower(property);
      stream.SkipWhitespace();
      if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kColon) {
        stream.Next();
        if (CollectValue(stream, declaration))
          declarations.push_back(std::move(declaration));
      } else {
        // A missing colon invalidates the entire declaration.
        CollectValue(stream, declaration);
      }
    }
    if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kSemicolon) {
      stream.Next();
    }
  }
  if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kCloseBrace) {
    stream.Next();
  }
  return declarations;
}

// Collects a rule prelude up to its terminating token.  A qualified rule's
// prelude runs to the `{` (CSS Syntax 3 §5.4.4) -- a `;` inside it is just a
// token (e.g. `.a #p&gt;:not(.x)` where `&gt;` came from HTML-escaped CSS text)
// and must not split the rule: truncating there re-parsed the remainder as a
// fresh rule whose selector was only the tail (`:not(.x)`), which then matched
// almost every element (Baidu's page turned `html` into display:none).  An
// at-rule prelude, by contrast, ends at `;` (statement) or `{` (block).
std::string CollectPrelude(TokenStream& stream, bool stop_at_semicolon)
{
  std::string out;
  while (!stream.AtEnd() && stream.Peek().type != CssTokenType::kOpenBrace &&
         (!stop_at_semicolon || stream.Peek().type != CssTokenType::kSemicolon) &&
         stream.Peek().type != CssTokenType::kCloseBrace) {
    AppendTokenText(stream.Next(), out);
  }
  return std::string(TrimView(out));
}

void SkipNestedBlock(TokenStream& stream)
{
  int depth = 0;
  while (!stream.AtEnd()) {
    const CssTokenType type = stream.Next().type;
    if (type == CssTokenType::kOpenBrace) {
      ++depth;
    } else if (type == CssTokenType::kCloseBrace) {
      if (--depth <= 0) {
        break;
      }
    }
  }
}

StyleRule ParseQualifiedRule(TokenStream& stream)
{
  StyleRule rule;
  const std::string prelude = CollectPrelude(stream, /*stop_at_semicolon=*/false);
  rule.selectors = ParseSelectorList(prelude);
  if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kOpenBrace) {
    stream.Next();
    rule.declarations = ParseDeclarationBody(stream);
  } else if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kSemicolon) {
    // A prelude not followed by a declaration block (a parse error such as a
    // stray ";" after a selector, or an at-rule block whose body is raw
    // declarations as in @font-face).  The semicolon must be consumed here so
    // every caller loop is guaranteed to make progress; otherwise the
    // token stream stalls forever on the same ";" and the parser never
    // terminates (real-world pages such as Baidu's homepage trigger this).
    stream.Next();
  }
  return rule;
}

// At-rules whose block holds raw declarations rather than nested qualified
// rules (CSS Syntax 3: @font-face, @page, @counter-style, @viewport, ...).
// Their bodies are not interpreted yet, but they must be consumed as
// declaration blocks so embedded ";" separators never stall the parser and
// following rules are not swallowed.
bool IsDeclarationBlockAtRule(std::string_view name)
{
  return name == "font-face" || name == "page" || name == "counter-style" || name == "viewport" ||
         name == "font-feature-values" || name == "property";
}

// Parses an @font-face declaration block (token-text form: declarations
// separated by ';', values with quotes already unquoted by the tokenizer).
// Extracts font-family, src (first url() preferring woff2 > woff > ttf/otf),
// font-weight and font-style descriptors.  Returns false without a usable
// family + URL.
bool ParseFontFaceBlock(std::string_view block, FontFaceRule* out)
{
  const std::vector<Declaration> decls = ParseDeclarationBlock(block);
  for (const Declaration& d : decls) {
    if (d.property == "font-family") {
      // Value may be a quoted name or bare ident; take the whole value.
      std::string family = d.value;
      while (!family.empty() && (family.front() == ' ' || family.front() == '\t')) {
        family.erase(family.begin());
      }
      while (!family.empty() && (family.back() == ' ' || family.back() == '\t')) {
        family.pop_back();
      }
      if (!family.empty() && family.front() != '"' && family.front() != '\'') {
        // Bare ident: keep as-is.
      } else if (family.size() >= 2) {
        family = family.substr(1, family.size() - 2); // strip quotes
      }
      out->family = family;
    } else if (d.property == "src") {
      // Collect url(...) occurrences with their format(...) hint.
      struct Candidate
      {
        std::string url;
        std::string format; // lowercased
      };
      std::vector<Candidate> candidates;
      std::string_view v = d.value;
      std::size_t pos = 0;
      std::string pending_url;
      while (pos < v.size()) {
        const std::size_t url_pos = v.find("url(", pos);
        if (url_pos == std::string_view::npos) {
          break;
        }
        const std::size_t open = url_pos + 4;
        const std::size_t close = v.find(')', open);
        if (close == std::string_view::npos) {
          break;
        }
        std::string url(v.substr(open, close - open));
        while (!url.empty() && (url.front() == '\'' || url.front() == '"')) {
          url.erase(url.begin());
        }
        while (!url.empty() && (url.back() == '\'' || url.back() == '"')) {
          url.pop_back();
        }
        std::string format;
        const std::size_t fmt_pos = v.find("format(", close);
        if (fmt_pos != std::string_view::npos && fmt_pos < close + 40 && fmt_pos - close < 40) {
          const std::size_t fo = fmt_pos + 7;
          const std::size_t fc = v.find(')', fo);
          if (fc != std::string_view::npos) {
            format = std::string(v.substr(fo, fc - fo));
            for (char& ch : format) {
              ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            while (!format.empty() && (format.front() == '\'' || format.front() == '"')) {
              format.erase(format.begin());
            }
            while (!format.empty() && (format.back() == '\'' || format.back() == '"')) {
              format.pop_back();
            }
          }
        }
        candidates.push_back({url, format});
        pos = close + 1;
      }
      // Preference: ttf/otf/truetype/opentype (always parseable), then woff,
      // then woff2 (FreeType >= 2.13), then anything.
      static constexpr const char* kPrefs[] = {"truetype", "opentype", "woff", "woff2"};
      const Candidate* best = nullptr;
      for (const char* pref : kPrefs) {
        for (const Candidate& cand : candidates) {
          if (cand.format == pref ||
              (cand.format.empty() &&
               (cand.url.size() > 4 &&
                cand.url.substr(cand.url.size() - 4) == std::string(".") + pref))) {
            best = &cand;
            break;
          }
        }
        if (best != nullptr)
          break;
      }
      if (best == nullptr && !candidates.empty()) {
        best = &candidates[0];
      }
      if (best != nullptr) {
        out->src_url = best->url;
      }
    } else if (d.property == "font-weight") {
      if (d.value == "bold") {
        out->weight = 700;
      } else if (d.value == "normal") {
        out->weight = 400;
      } else {
        // No exceptions in parsers (docs/development/coding-style.md):
        // strtol + end pointer degrades to the normal weight without
        // try/catch, keeping std::stoi's "leading integer wins" semantics.
        const char* begin = d.value.c_str();
        char* end = nullptr;
        const long weight = std::strtol(begin, &end, 10);
        out->weight = end != begin ? static_cast<int>(weight) : 400;
      }
    } else if (d.property == "font-style") {
      out->italic = d.value.find("italic") != std::string::npos ||
                    d.value.find("oblique") != std::string::npos;
    }
  }
  return !out->family.empty() && !out->src_url.empty();
}

AtRule ParseAtRule(TokenStream& stream)
{
  AtRule at_rule;
  // At-keywords are ASCII case-insensitive (CSS Syntax 3 3.2: "The
  // at-keyword is an ident, with the same case-sensitivity as property
  // names"), and the cascade dispatches on exact matches such as
  // at_rule.name == "media" and at_rule.name == "font-face".  Without this an
  // `@MEDIA` / `@FONT-FACE` block had its rules silently discarded.
  at_rule.name = base::ToLower(stream.Next().text); // the at-keyword
  const std::string prelude = CollectPrelude(stream, /*stop_at_semicolon=*/true);
  at_rule.prelude = prelude;
  if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kSemicolon) {
    stream.Next();
    return at_rule;
  }
  if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kOpenBrace) {
    stream.Next();
    // At-rules such as @font-face / @page / @counter-style hold a raw
    // declaration block, not nested qualified rules.  Their declarations are
    // not interpreted yet, but the block must be consumed wholesale so a
    // stray ";" inside (every @font-face has many) cannot stall or corrupt
    // the following rules.
    if (IsDeclarationBlockAtRule(at_rule.name)) {
      // Reassemble the raw block from its tokens: punctuation tokens carry
      // empty |text|, so map each type back to its literal (the block is
      // re-tokenized when the @font-face descriptors are parsed).
      std::string block_text;
      const auto append = [&block_text](const CssToken& tok) {
        switch (tok.type) {
        case CssTokenType::kWhitespace:
          block_text += ' ';
          return;
        case CssTokenType::kColon:
          block_text += ':';
          return;
        case CssTokenType::kSemicolon:
          block_text += ';';
          return;
        case CssTokenType::kComma:
          block_text += ',';
          return;
        case CssTokenType::kOpenParen:
          block_text += '(';
          return;
        case CssTokenType::kCloseParen:
          block_text += ')';
          return;
        case CssTokenType::kOpenBracket:
          block_text += '[';
          return;
        case CssTokenType::kCloseBracket:
          block_text += ']';
          return;
        case CssTokenType::kString:
          block_text += '"' + tok.text + '"';
          return;
        case CssTokenType::kHash:
          block_text += '#' + tok.text;
          return;
        default:
          block_text += tok.text;
        }
      };
      while (!stream.AtEnd() && stream.Peek().type != CssTokenType::kCloseBrace) {
        append(stream.Next());
      }
      at_rule.block = block_text;
      if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kCloseBrace) {
        stream.Next();
      }
      if (at_rule.name == "font-face") {
        FontFaceRule rule;
        if (ParseFontFaceBlock(at_rule.block, &rule)) {
          at_rule.font_face = rule;
        }
      }
      return at_rule;
    }
    for (;;) {
      stream.SkipWhitespace();
      if (stream.AtEnd() || stream.Peek().type == CssTokenType::kCloseBrace) {
        break;
      }
      if (stream.Peek().type == CssTokenType::kAtKeyword) {
        SkipNestedBlock(stream);
      } else if (stream.Peek().type == CssTokenType::kSemicolon) {
        // A stray ";" between the block's contents (a CSS syntax error):
        // consume it so the loop makes progress.
        stream.Next();
      } else {
        at_rule.rules.push_back(ParseQualifiedRule(stream));
      }
    }
    if (!stream.AtEnd() && stream.Peek().type == CssTokenType::kCloseBrace) {
      stream.Next();
    }
  }
  return at_rule;
}

} // namespace

StyleSheet ParseStyleSheet(std::string_view text)
{
  Tokenizer tokenizer(text);
  const std::vector<CssToken> tokens = tokenizer.Tokenize();
  TokenStream stream(tokens);

  StyleSheet sheet;
  for (;;) {
    stream.SkipWhitespace();
    if (stream.AtEnd()) {
      break;
    }
    if (stream.Peek().type == CssTokenType::kAtKeyword) {
      AtRule at_rule = ParseAtRule(stream);
      if (at_rule.font_face.has_value()) {
        sheet.font_faces.push_back(*at_rule.font_face);
      }
      sheet.at_rules.push_back(std::move(at_rule));
    } else if (stream.Peek().type == CssTokenType::kSemicolon ||
               stream.Peek().type == CssTokenType::kCloseBrace) {
      // A stray ";" or unmatched "}" at the top level (CSS syntax error):
      // consume it and keep going so the loop never stalls.
      stream.Next();
    } else {
      sheet.rules.push_back(ParseQualifiedRule(stream));
    }
  }
  return sheet;
}

std::vector<Declaration> ParseDeclarationBlock(std::string_view text)
{
  Tokenizer tokenizer(text);
  const std::vector<CssToken> tokens = tokenizer.Tokenize();
  TokenStream stream(tokens);
  return ParseDeclarationBody(stream);
}

std::optional<Declaration> ParseSingleProperty(std::string_view name, std::string_view value)
{
  const auto property = Tokenizer(name).Tokenize();
  if (property.size() != 2 || property[0].type != CssTokenType::kIdent ||
      property[0].text != name || name == "-" || name == "--")
    return std::nullopt;
  const auto tokens = Tokenizer(value).Tokenize();
  TokenStream stream(tokens);
  Declaration result;
  result.property = IsCustomPropertyName(name) ? std::string(name) : base::ToLower(name);
  if (!CollectValue(stream, result) || !stream.AtEnd() || result.important || result.value.empty())
    return std::nullopt;
  return result;
}

} // namespace neko::css
