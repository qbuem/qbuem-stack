// Foreign text on its way into logs, JSON and URLs, and JSON on its way in.
#include <qbuem/core/json_object.hpp>
#include <qbuem/core/text.hpp>
#include <qbuem/url.hpp>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

using namespace qbuem;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const std::string_view s(reinterpret_cast<const char *>(data), size);

  // What is written is one string for whoever reads it, and the same text if it was one.
  std::string json = "{\"a\":\"";
  detail::append_json(json, s);
  json += "\",\"b\":1}";
  const auto raw = detail::json_member(json, "a");
  if (!raw || detail::json_member(json, "b") != "1") std::abort();
  const auto back = detail::json_string(*raw);
  if (!back || (detail::valid_utf8(s) && *back != s)) std::abort();

  std::string line;
  detail::append_line(line, s);
  if (!detail::valid_utf8(line)) std::abort();
  for (const char c : line)
    if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) std::abort();

  if (url_decode(url_encode(s)) != s || url_decode(s).size() > size) std::abort();

  // As what it is: members are parts of the text.
  size_t members = 0;
  (void)detail::json_members(s, [&](std::string_view name, std::string_view value) {
    ++members;
    if (value.empty() || value.data() < s.data() || value.data() + value.size() > s.data() + s.size()) std::abort();
    (void)detail::json_string(value);
    (void)detail::json_integer(value);
    (void)detail::json_elements(value, [](std::string_view) { return true; });
    return name.size() <= s.size();
  });
  if (members > size) std::abort();
  return 0;
}
