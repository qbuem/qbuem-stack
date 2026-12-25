#include <qbuem/video/control.hpp>

#include <qbuem/core/json_object.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <locale>
#include <optional>
#include <sstream>

namespace qbuem::video {

namespace {

std::unexpected<std::error_code> failed(std::errc e) { return std::unexpected(std::make_error_code(e)); }

std::optional<double> number(std::string_view text) {
  if (text.empty() || text.size() > 64) return std::nullopt;
  detail::JsonScanner s(text); // no hexadecimal numbers, no "nan"
  if (!s.number() || !s.at_end()) return std::nullopt;
  std::istringstream in{std::string(text)}; // not strtod(): that depends on the language of the user
  in.imbue(std::locale::classic());
  double v = 0;
  in >> v;
  if (in.fail() || !std::isfinite(v)) return std::nullopt;
  return v;
}

void quote(std::string &out, std::string_view text) {
  out += '"';
  for (const char c : text) {
    if (c == '"' || c == '\\') (out += '\\') += c;
    else if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{:04x}", static_cast<unsigned>(c));
    else out += c;
  }
  out += '"';
}

std::string_view word(std::string_view &line) {
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
  const std::size_t n = std::min(line.find_first_of(" \t"), line.size());
  const std::string_view w = line.substr(0, n);
  line.remove_prefix(n);
  return w;
}

std::string describe(const Control &c, const Result<double> &value) {
  std::string s = c.name + " = " + (c.kind == Control::Kind::Button ? "(button)" : value ? to_text(c, *value) : "(" + value.error().message() + ")");
  if (c.kind == Control::Kind::Integer || c.kind == Control::Kind::Real) s += std::format("  [{} to {}, at first {}]", c.min, c.max, c.preset);
  if (c.kind == Control::Kind::Toggle) s += "  [on, off]";
  if (c.kind == Control::Kind::Choice) {
    s += "  [";
    bool first = true;
    for (const auto &name : c.choices) {
      if (name.empty()) continue;
      s += (first ? "" : ", ") + name;
      first = false;
    }
    s += ']';
  }
  return s + (c.read_only ? "  read only\n" : "\n");
}

} // namespace

std::string_view name_of(Control::Kind kind) noexcept {
  constexpr std::array<std::string_view, 5> kNames{"integer", "real", "toggle", "choice", "button"};
  return kNames[static_cast<std::size_t>(kind)];
}

Result<double> check(const Control &c, double value) {
  if (c.read_only) return failed(std::errc::operation_not_permitted);
  if (c.kind == Control::Kind::Button) return 1;
  if (!std::isfinite(value)) return failed(std::errc::invalid_argument);
  if (c.kind != Control::Kind::Real && value != std::floor(value)) return failed(std::errc::invalid_argument);
  const double min = c.kind == Control::Kind::Toggle || c.kind == Control::Kind::Choice ? 0 : c.min;
  const double max = c.kind == Control::Kind::Toggle ? 1 : c.kind == Control::Kind::Choice ? static_cast<double>(c.choices.size()) - 1 : c.max;
  if (value < min || value > max) return failed(std::errc::result_out_of_range);
  return value;
}

Result<double> parse(const Control &c, std::string_view text) {
  if (c.kind == Control::Kind::Button) return 1;
  if (c.kind == Control::Kind::Toggle) {
    if (text == "on" || text == "true") return 1;
    if (text == "off" || text == "false") return 0;
  }
  if (c.kind == Control::Kind::Choice) {
    const auto it = std::ranges::find(c.choices, text);
    if (!text.empty() && it != c.choices.end()) return static_cast<double>(it - c.choices.begin());
  }
  const auto v = number(text);
  if (!v) return failed(std::errc::invalid_argument);
  return *v;
}

std::string to_text(const Control &c, double value) {
  if (c.kind == Control::Kind::Toggle) return value != 0 ? "on" : "off";
  if (c.kind == Control::Kind::Choice && value >= 0 && value < static_cast<double>(c.choices.size())) return c.choices[static_cast<std::size_t>(value)];
  return std::format("{}", value);
}

// ─── ControlSet ───────────────────────────────────────────────────────────────

ControlSet &ControlSet::add(Control control, Getter get, Setter set) {
  if (!set) control.read_only = true;
  entries_.push_back({.control = std::move(control), .get = std::move(get), .set = std::move(set)});
  return *this;
}

ControlSet &ControlSet::add(Control control, std::atomic<double> &value) {
  value.store(control.preset, std::memory_order_relaxed);
  return add(
      std::move(control), [&value]() -> Result<double> { return value.load(std::memory_order_relaxed); },
      [&value](double v) -> Result<void> {
        value.store(v, std::memory_order_relaxed);
        return {};
      });
}

const ControlSet::Entry *ControlSet::find(std::string_view name) const noexcept {
  const auto it = std::ranges::find(entries_, name, [](const Entry &e) -> std::string_view { return e.control.name; });
  return it == entries_.end() ? nullptr : &*it;
}

std::vector<Control> ControlSet::list() const {
  std::vector<Control> all;
  all.reserve(entries_.size());
  for (const Entry &e : entries_) all.push_back(e.control);
  return all;
}

Result<double> ControlSet::get(std::string_view name) const {
  const Entry *e = find(name);
  if (e == nullptr) return failed(std::errc::no_such_file_or_directory);
  return e->get ? e->get() : Result<double>(0);
}

Result<void> ControlSet::set(std::string_view name, double value) {
  const Entry *e = find(name);
  if (e == nullptr) return failed(std::errc::no_such_file_or_directory);
  const auto v = check(e->control, value);
  if (!v) return std::unexpected(v.error());
  return e->set(*v);
}

// ─── Panel ────────────────────────────────────────────────────────────────────

void Panel::add(std::string group, Controls &controls) { add(std::move(group), std::shared_ptr<Controls>(std::shared_ptr<void>(), &controls)); }

void Panel::add(std::string group, std::shared_ptr<Controls> controls) {
  const std::scoped_lock lock(mutex_);
  if (const auto it = std::ranges::find(groups_, group, &Group::name); it != groups_.end()) it->controls = std::move(controls);
  else groups_.push_back({.name = std::move(group), .controls = std::move(controls)});
}

void Panel::remove(std::string_view group) {
  const std::scoped_lock lock(mutex_);
  std::erase_if(groups_, [&](const Group &g) { return g.name == group; });
}

std::vector<Panel::Group> Panel::groups() const {
  const std::scoped_lock lock(mutex_);
  return groups_;
}

std::pair<std::shared_ptr<Controls>, std::string_view> Panel::find(std::string_view name) const {
  const std::scoped_lock lock(mutex_);
  for (const Group &g : groups_)
    if (name.size() > g.name.size() + 1 && name.starts_with(g.name) && name[g.name.size()] == '.')
      return {g.controls, name.substr(g.name.size() + 1)};
  return {};
}

std::vector<Control> Panel::list() const {
  std::vector<Control> all;
  for (const Group &g : groups())
    for (Control &c : g.controls->list()) {
      c.name.insert(0, g.name + '.');
      all.push_back(std::move(c));
    }
  return all;
}

Result<double> Panel::get(std::string_view name) const {
  const auto [controls, inner] = find(name);
  if (!controls) return failed(std::errc::no_such_file_or_directory);
  return controls->get(inner);
}

Result<void> Panel::set(std::string_view name, double value) {
  const auto [controls, inner] = find(name);
  if (!controls) return failed(std::errc::no_such_file_or_directory);
  return controls->set(inner, value);
}

Result<void> Panel::set(std::string_view name, std::string_view text) {
  const auto [controls, inner] = find(name);
  if (!controls) return failed(std::errc::no_such_file_or_directory);
  const auto all = controls->list();
  const auto it = std::ranges::find(all, inner, [](const Control &c) -> std::string_view { return c.name; });
  if (it == all.end()) return failed(std::errc::no_such_file_or_directory);
  const auto value = parse(*it, text);
  if (!value) return std::unexpected(value.error());
  return controls->set(inner, *value);
}

std::string Panel::json() const {
  std::string out = "[";
  for (const Control &c : list()) {
    if (out.size() > 1) out += ',';
    out += "{\"name\":";
    quote(out, c.name);
    out += std::format(R"(,"kind":"{}")", name_of(c.kind));
    if (c.kind != Control::Kind::Button) {
      const auto v = get(c.name);
      out += ",\"value\":" + (v && std::isfinite(*v) ? std::format("{}", *v) : "null");
      out += std::format(R"(,"preset":{})", c.preset);
    }
    if (c.kind == Control::Kind::Integer || c.kind == Control::Kind::Real) out += std::format(R"(,"min":{},"max":{})", c.min, c.max);
    if (c.kind == Control::Kind::Choice) {
      out += ",\"choices\":[";
      for (std::size_t i = 0; i < c.choices.size(); ++i) {
        if (i != 0) out += ',';
        quote(out, c.choices[i]);
      }
      out += ']';
    }
    if (c.read_only) out += ",\"read_only\":true";
    out += '}';
  }
  return out + ']';
}

std::string Panel::command(std::string_view line) {
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
  const std::string_view what = word(line);
  const std::string_view name = word(line);
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
  if (what.empty()) return {};
  if (what == "list" || what == "get") {
    std::string out;
    for (const Control &c : list())
      if (what == "list" ? c.name.starts_with(name) : c.name == name) out += describe(c, get(c.name));
    return !out.empty() || what == "list" ? out : "no control is called " + std::string(name) + "\n";
  }
  if (what == "set" && !name.empty()) {
    const auto r = set(name, line);
    if (!r) return "error: " + r.error().message() + "\n";
    return command("get " + std::string(name));
  }
  return "list [BEGINNING]     all values\nget NAME\nset NAME VALUE       a number, on, off, or the name of a choice\n";
}

} // namespace qbuem::video
