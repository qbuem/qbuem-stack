// libFuzzer harness: templates and settings files of any content.
#include <qbuem/config/config_manager.hpp>
#include <qbuem/http/template_engine.hpp>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  using namespace qbuem;
  const std::string s(reinterpret_cast<const char *>(data), size);

  http::TemplateContext ctx;
  ctx.set("a", "<value>");
  ctx.set_list("l", {"1", "", "&"});
  http::TemplateEngine engine;
  engine.add_partial("p", s.substr(0, size / 2)); // may include itself
  try {
    const http::CompiledTemplate t = engine.compile(s);
    const http::CompiledTemplate copy = t; // NOLINT(performance-unnecessary-copy-initialization)
    // Three loops of three inside one another at most, or the output is only large.
    size_t loops = 0;
    for (size_t at = s.find("#each"); at != std::string::npos; at = s.find("#each", at + 1)) ++loops;
    if (loops <= 3 && t.render(ctx) != copy.render(ctx)) std::abort();
    if (s.find("{{") == std::string::npos && t.render(ctx) != s) std::abort();
  } catch (const http::TemplateError &e) {
    if (e.line() == 0) std::abort();
  }

  config::ConfigManager cm;
  if (cm.load_text(s) ? cm.error_line() != 0 : cm.error_line() == 0 || cm.size() != 0) std::abort();
  const config::ConfigValue v(s);
  if (const auto i = v.to<int64_t>(); i && config::ConfigValue(std::to_string(*i)).to<int64_t>() != *i) std::abort();
  (void)v.to<double>();
  (void)v.to<bool>();
  return 0;
}
