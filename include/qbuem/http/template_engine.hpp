#pragma once

/**
 * @file qbuem/http/template_engine.hpp
 * @brief Text with holes: templates that are read once and filled in per request.
 * @defgroup qbuem_template_engine TemplateEngine
 * @ingroup qbuem_http
 *
 * | Written | Becomes |
 * |---|---|
 * | `{{key}}` | the value, with `& < > " '` escaped for HTML |
 * | `{{{key}}}` | the value as it is |
 * | `{{#if key}}…{{/if}}` | the inside, if the value or list is there and not empty |
 * | `{{#each key}}…{{/each}}` | the inside for every item of the list, `{{.}}` is the item |
 * | `{{> name}}` | the partial of that name |
 * | `{{! text }}` | nothing |
 *
 * Blocks and partials can be nested. A key without a value is empty text.
 *
 * Escaping makes values safe between tags and inside quoted attributes. It does not make them
 * safe inside `<script>`, `<style>`, unquoted attributes or as an address in `href`: a value
 * `javascript:…` contains nothing to escape.
 *
 * @code
 * TemplateEngine engine;
 * engine.add_partial("header", "<header>{{title}}</header>");
 * const CompiledTemplate page = engine.compile("{{> header}}{{#if admin}}<b>Admin</b>{{/if}}");
 *
 * TemplateContext ctx;            // per request
 * ctx.set("title", "My App");
 * std::string out;
 * page.render(ctx, out);
 * @endcode
 *
 * A compiled template does not refer to its source or its engine. It can be copied, moved and
 * rendered by several threads at once. Rendering allocates only to make the output longer.
 * @{
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qbuem::http {

/** @brief A template that is not well-formed. `line()` counts from 1 in the source or partial named in `what()`. */
class TemplateError : public std::invalid_argument {
public:
  /// @param where The source or partial.
  /// @param line From 1.
  /// @param what What is wrong.
  TemplateError(const std::string &where, size_t line, const std::string &what)
      : std::invalid_argument(where + ":" + std::to_string(line) + ": " + what), line_(line) {}
  /// The line, from 1.
  [[nodiscard]] size_t line() const noexcept { return line_; }

private:
  size_t line_;
};

/**
 * @brief The values for one rendering. Keys and values are copied.
 *
 * Meant for tens of keys: they are searched one after the other, which for so few is faster
 * than a hash table and needs one allocation instead of one per key.
 */
class TemplateContext {
public:
  /** @brief Set a value. Replaces the one of the same key. */
  void set(std::string_view key, std::string value) { put(scalars_, key, std::move(value)); }

  /** @brief Set a list for `{{#each key}}`. */
  void set_list(std::string_view key, std::vector<std::string> items) { put(lists_, key, std::move(items)); }

  /** @brief The value of @p key, empty if there is none. */
  [[nodiscard]] std::string_view get(std::string_view key) const noexcept {
    const std::string *v = find(scalars_, key);
    return v != nullptr ? std::string_view(*v) : std::string_view{};
  }

  /** @brief The list of @p key or nullptr. */
  [[nodiscard]] const std::vector<std::string> *get_list(std::string_view key) const noexcept { return find(lists_, key); }

  /** @brief Is there a value or a list of this key that is not empty? */
  [[nodiscard]] bool is_truthy(std::string_view key) const noexcept {
    if (!get(key).empty()) return true;
    const auto *list = get_list(key);
    return list != nullptr && !list->empty();
  }

  /** @brief Forget all values. */
  void clear() noexcept {
    scalars_.clear();
    lists_.clear();
  }

private:
  template <typename T>
  using Table = std::vector<std::pair<std::string, T>>;

  template <typename T>
  static const T *find(const Table<T> &table, std::string_view key) noexcept {
    for (const auto &[k, v] : table)
      if (k == key) return &v;
    return nullptr;
  }
  template <typename T>
  static void put(Table<T> &table, std::string_view key, T value) {
    for (auto &[k, v] : table) {
      if (k == key) {
        v = std::move(value);
        return;
      }
    }
    table.emplace_back(std::string(key), std::move(value));
  }

  Table<std::string> scalars_;
  Table<std::vector<std::string>> lists_;
};

/** @brief A template ready to be filled in. Made by `TemplateEngine::compile()`. */
class CompiledTemplate {
public:
  /** @brief Most `each` blocks inside one another. */
  static constexpr size_t kMaxLoops = 16;

  /** @brief Append the filled in template to @p out. */
  void render(const TemplateContext &ctx, std::string &out) const {
    struct Loop {
      const std::vector<std::string> *list = nullptr;
      size_t next = 0;
    };
    std::array<Loop, kMaxLoops + 1> loops; // [0] is the outside, without an item
    size_t depth = 0;
    const auto item = [&]() -> const std::string * {
      const Loop &l = loops[depth];
      return l.list != nullptr ? &(*l.list)[l.next] : nullptr;
    };
    const auto value = [&](std::string_view key) -> std::string_view {
      if (key != ".") return ctx.get(key);
      const std::string *i = item();
      return i != nullptr ? std::string_view(*i) : std::string_view{};
    };

    for (size_t at = 0; at < ops_.size(); ++at) {
      const Op &op = ops_[at];
      const std::string_view text = std::string_view(text_).substr(op.text, op.length);
      switch (op.kind) {
      case Kind::Literal: out += text; break;
      case Kind::Raw: out += value(text); break;
      case Kind::Escaped: append_escaped(out, value(text)); break;
      case Kind::If:
        if (text == "." ? value(text).empty() : !ctx.is_truthy(text)) at = op.other;
        break;
      case Kind::Each: {
        const auto *list = ctx.get_list(text);
        if (list == nullptr || list->empty()) {
          at = op.other;
        } else {
          loops[++depth] = {list, 0};
        }
        break;
      }
      case Kind::EndEach:
        if (++loops[depth].next < loops[depth].list->size()) {
          at = op.other;
        } else {
          --depth;
        }
        break;
      case Kind::EndIf: break;
      }
    }
  }

  /** @brief The filled in template as a new string. */
  [[nodiscard]] std::string render(const TemplateContext &ctx) const {
    std::string out;
    out.reserve(text_.size() + ops_.size() * 16);
    render(ctx, out);
    return out;
  }

  /** @brief Number of steps that rendering goes through. */
  [[nodiscard]] size_t segment_count() const noexcept { return ops_.size(); }

private:
  friend class TemplateEngine;

  enum class Kind : uint8_t { Literal, Raw, Escaped, If, Each, EndIf, EndEach };
  struct Op {
    Kind kind;
    uint32_t text = 0; ///< Where the literal or key is in `text_`.
    uint32_t length = 0;
    uint32_t other = 0; ///< The other end of a block.
  };

  static void append_escaped(std::string &out, std::string_view s) {
    size_t from = 0;
    for (size_t i = 0; i < s.size(); ++i) {
      std::string_view with;
      switch (s[i]) {
      case '&': with = "&amp;"; break;
      case '<': with = "&lt;"; break;
      case '>': with = "&gt;"; break;
      case '"': with = "&quot;"; break;
      case '\'': with = "&#39;"; break;
      default: continue;
      }
      out.append(s, from, i - from);
      out += with;
      from = i + 1;
    }
    out.append(s, from);
  }

  std::string text_; ///< All literals and keys.
  std::vector<Op> ops_;
};

/**
 * @brief Compiles templates and keeps partials.
 *
 * Fill it at start: adding partials and `compile_cached()` must not happen at the same time as
 * another call.
 */
class TemplateEngine {
public:
  /** @brief Longest template, with its partials put in. */
  static constexpr size_t kMaxSize = size_t{4} << 20;
  /** @brief Most blocks and partials inside one another. */
  static constexpr size_t kMaxDepth = 64;

  /** @brief Add a partial for templates compiled from now on. */
  void add_partial(std::string name, std::string source) { partials_.insert_or_assign(std::move(name), std::move(source)); }

  /**
   * @brief Compile @p source.
   * @throws TemplateError for a tag without an end, blocks that do not match, unknown tags and
   *         partials, a partial that includes itself, or a result above `kMaxSize`.
   */
  [[nodiscard]] CompiledTemplate compile(std::string_view source) const {
    CompiledTemplate out;
    Progress progress;
    parse(source, {}, progress, 0, out);
    out.text_.shrink_to_fit();
    out.ops_.shrink_to_fit();
    return out;
  }

  /**
   * @brief The template kept under @p name. Compiled from @p source if there is none yet: a later
   *        call with another source gets the first one.
   * @returns A reference that stays valid as long as the engine.
   */
  const CompiledTemplate &compile_cached(std::string_view name, std::string_view source) {
    if (const CompiledTemplate *known = get(name)) return *known;
    return cache_.emplace(std::string(name), compile(source)).first->second;
  }

  /** @brief The template kept under @p name or nullptr. */
  [[nodiscard]] const CompiledTemplate *get(std::string_view name) const {
    const auto it = cache_.find(name);
    return it != cache_.end() ? &it->second : nullptr;
  }

private:
  using Kind = CompiledTemplate::Kind;

  struct Hash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
  };
  template <typename T>
  using Table = std::unordered_map<std::string, T, Hash, std::equal_to<>>;

  static std::string_view trim(std::string_view s) noexcept {
    constexpr std::string_view kSpace = " \t\r\n";
    const size_t from = s.find_first_not_of(kSpace);
    if (from == std::string_view::npos) return {};
    return s.substr(from, s.find_last_not_of(kSpace) - from + 1);
  }

  struct Progress {
    std::vector<std::string_view> including; ///< Partials around the current place.
    size_t read = 0;                         ///< Text gone through, partials every time.
  };

  static uint32_t add(CompiledTemplate &out, Kind kind, std::string_view text) {
    // Neighbouring literals become one, unless a block starts or ends between them.
    if (kind == Kind::Literal && !out.ops_.empty() && out.ops_.back().kind == Kind::Literal) {
      out.text_ += text;
      out.ops_.back().length += static_cast<uint32_t>(text.size());
      return static_cast<uint32_t>(out.ops_.size() - 1);
    }
    out.ops_.push_back({kind, static_cast<uint32_t>(out.text_.size()), static_cast<uint32_t>(text.size()), 0});
    out.text_ += text;
    return static_cast<uint32_t>(out.ops_.size() - 1);
  }

  void parse(std::string_view src, std::string_view partial_name, Progress &progress, size_t loops,
             CompiledTemplate &out) const {
    auto &including = progress.including;
    struct Open {
      uint32_t op;
      size_t pos;
    };
    std::vector<Open> open;
    size_t start = 0;
    const auto fail = [&](size_t pos, const std::string &what) {
      size_t line = 1;
      for (const char c : src.substr(0, pos)) line += c == '\n' ? 1 : 0;
      throw TemplateError(partial_name.empty() ? "template" : "partial '" + std::string(partial_name) + "'", line, what);
    };
    // Every step comes from at least one byte, so this bounds the result and the time.
    progress.read += src.size() + 1;
    if (progress.read > kMaxSize) fail(0, "the template is too large");

    for (size_t pos = 0; pos < src.size();) {
      start = src.find("{{", pos);
      if (start == std::string_view::npos) {
        add(out, Kind::Literal, src.substr(pos));
        break;
      }
      if (start > pos) add(out, Kind::Literal, src.substr(pos, start - pos));

      const bool raw = src.substr(start + 2).starts_with('{');
      const std::string_view closing = raw ? "}}}" : "}}";
      const size_t inside = start + closing.size();
      const size_t end = src.find(closing, inside);
      if (end == std::string_view::npos) fail(start, "a tag without its end");
      std::string_view tag = src.substr(inside, end - inside);
      pos = end + closing.size();

      const char sign = raw || tag.empty() ? '\0' : tag.front();
      if (sign == '!') continue;
      if (sign == '#' || sign == '/' || sign == '>') tag.remove_prefix(1);
      tag = trim(tag);

      if (sign == '#') {
        const size_t space = tag.find_first_of(" \t\r\n");
        const std::string_view word = tag.substr(0, space);
        const std::string_view key = space == std::string_view::npos ? std::string_view{} : trim(tag.substr(space));
        if (word != "if" && word != "each") fail(start, "unknown block '" + std::string(word) + "'");
        if (!good_key(key)) fail(start, "'" + std::string(word) + "' needs one name");
        if (open.size() + including.size() >= kMaxDepth) fail(start, "blocks are nested too deep");
        if (word == "each" && ++loops > CompiledTemplate::kMaxLoops) fail(start, "too many 'each' inside one another");
        open.push_back({add(out, word == "if" ? Kind::If : Kind::Each, key), start});
      } else if (sign == '/') {
        if (tag != "if" && tag != "each") fail(start, "unknown block '" + std::string(tag) + "'");
        const Kind wanted = tag == "if" ? Kind::If : Kind::Each;
        if (open.empty() || out.ops_[open.back().op].kind != wanted)
          fail(start, "'/" + std::string(tag) + "' without its beginning");
        const uint32_t first = open.back().op;
        open.pop_back();
        const uint32_t last = add(out, wanted == Kind::If ? Kind::EndIf : Kind::EndEach, {});
        out.ops_[first].other = last;
        out.ops_[last].other = first;
        if (wanted == Kind::Each) --loops;
      } else if (sign == '>') {
        const auto partial = partials_.find(tag);
        if (partial == partials_.end()) fail(start, "unknown partial '" + std::string(tag) + "'");
        for (const std::string_view name : including)
          if (name == tag) fail(start, "partial '" + std::string(tag) + "' includes itself");
        if (including.size() + open.size() >= kMaxDepth) fail(start, "partials are nested too deep");
        including.push_back(partial->first);
        parse(partial->second, partial->first, progress, loops, out);
        including.pop_back();
      } else {
        if (!good_key(tag)) fail(start, tag.empty() ? "a tag without a name" : "not a name: '" + std::string(tag) + "'");
        add(out, raw ? Kind::Raw : Kind::Escaped, tag);
      }
    }
    if (!open.empty()) fail(open.back().pos, "a block without its end");
  }

  static bool good_key(std::string_view key) noexcept {
    return !key.empty() && key.find_first_of(" \t\r\n{}") == std::string_view::npos;
  }

  Table<std::string> partials_;
  Table<CompiledTemplate> cache_;
};

} // namespace qbuem::http

/** @} */
