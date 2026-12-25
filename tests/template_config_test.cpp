// Templates, settings, secrets and tagged entities: the rules, the mistakes they report, and ownership.
#include "test.hpp"

#include <qbuem/config/config_manager.hpp>
#include <qbuem/entity/entity_router.hpp>
#include <qbuem/http/template_engine.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace qbuem;
using http::CompiledTemplate;
using http::TemplateContext;
using http::TemplateEngine;
using http::TemplateError;
using config::ConfigManager;
using config::ConfigValue;
using config::Secret;

namespace {

TemplateContext values() {
  TemplateContext c;
  c.set("name", "Ada");
  c.set("html", "<a href=\"x\">'&'</a>");
  c.set("empty", "");
  c.set_list("items", {"a", "", "c"});
  c.set_list("two", {"1", "2"});
  c.set_list("none", {});
  return c;
}

std::string fill(std::string_view source) { return TemplateEngine{}.compile(source).render(values()); }

size_t line_of_error(std::string_view source, const TemplateEngine &e = {}) {
  try {
    (void)e.compile(source);
  } catch (const TemplateError &error) {
    return error.line();
  }
  return 0;
}

} // namespace

TEST(Template, PutsValuesIn) {
  EXPECT_EQ(fill(""), "");
  EXPECT_EQ(fill("plain { text } }}"), "plain { text } }}");
  EXPECT_EQ(fill("Hi {{name}}!"), "Hi Ada!");
  EXPECT_EQ(fill("{{ name }}{{\tname\n}}"), "AdaAda");
  EXPECT_EQ(fill("[{{unknown}}]"), "[]");
  EXPECT_EQ(fill("a{{! no {{ value }}b"), "ab");
}

TEST(Template, Escapes) {
  EXPECT_EQ(fill("{{html}}"), "&lt;a href=&quot;x&quot;&gt;&#39;&amp;&#39;&lt;/a&gt;");
  EXPECT_EQ(fill("[{{{html}}}]"), "[<a href=\"x\">'&'</a>]");
  EXPECT_EQ(fill("{{{name}}}x{{{ name }}}y"), "AdaxAday"); // nothing after the tag is lost
}

TEST(Template, Blocks) {
  EXPECT_EQ(fill("{{#if name}}yes{{/if}}{{#if empty}}no{{/if}}{{#if unknown}}no{{/if}}."), "yes.");
  EXPECT_EQ(fill("{{#each items}}<{{.}}>{{/each}}"), "<a><><c>");
  EXPECT_EQ(fill("{{#each none}}x{{/each}}{{#each unknown}}x{{/each}}."), ".");
  EXPECT_EQ(fill("{{#if two}}list{{/if}}{{#if none}}none{{/if}}"), "list");
  EXPECT_EQ(fill("[{{.}}]"), "[]");
}

TEST(Template, BlocksInsideBlocks) {
  EXPECT_EQ(fill("{{#if name}}a{{#if empty}}b{{/if}}c{{#if two}}d{{/if}}e{{/if}}f"), "acdef");
  EXPECT_EQ(fill("{{#each two}}{{.}}({{#each items}}{{.}},{{/each}}){{.}} {{/each}}"), "1(a,,c,)1 2(a,,c,)2 ");
  EXPECT_EQ(fill("{{#each items}}{{#if .}}{{.}}{{/if}}{{#if name}}-{{.}}{{/if}};{{/each}}"), "a-a;-;c-c;");
}

TEST(Template, Partials) {
  TemplateEngine e;
  e.add_partial("item", "<li>{{.}}</li>");
  e.add_partial("list", "<ul>{{#each two}}{{> item}}{{/each}}</ul>");
  EXPECT_EQ(e.compile("{{> list}}{{>item}}").render(values()), "<ul><li>1</li><li>2</li></ul><li></li>");
}

TEST(Template, OwnsWhatItNeeds) {
  // Short and long, since short strings move with their object.
  for (const std::string &literal : {std::string("ab"), std::string(200, 'x')}) {
    std::vector<CompiledTemplate> moved;
    {
      auto e = std::make_unique<TemplateEngine>();
      e->add_partial("p", literal + "{{name}}");
      std::string source = literal + "{{> p}}" + literal;
      CompiledTemplate first = e->compile(source);
      e->add_partial("p", "other");
      source.assign(source.size(), '#');
      const CompiledTemplate copy = first; // NOLINT(performance-unnecessary-copy-initialization)
      moved.push_back(std::move(first));
      moved.push_back(copy);
      for (int i = 0; i < 20; ++i) moved.push_back(moved.front());
    }
    for (const auto &t : moved) EXPECT_EQ(t.render(values()), literal + literal + "Ada" + literal);
  }
}

TEST(Template, SaysWhereItIsWrong) {
  EXPECT_EQ(line_of_error("a\nb{{name"), 2U);
  EXPECT_EQ(line_of_error("{{{name}}"), 1U);
  EXPECT_EQ(line_of_error("\n\n{{#if name}}x"), 3U);
  EXPECT_EQ(line_of_error("{{#if a}}{{#each b}}\n{{/if}}{{/each}}"), 2U);
  EXPECT_EQ(line_of_error("{{/if}}"), 1U);
  EXPECT_EQ(line_of_error("{{#unless a}}{{/unless}}"), 1U);
  EXPECT_EQ(line_of_error("{{#if}}{{/if}}"), 1U);
  EXPECT_EQ(line_of_error("{{}}"), 1U);
  EXPECT_EQ(line_of_error("{{a b}}"), 1U);
  EXPECT_EQ(line_of_error("{{> unknown}}"), 1U);
  EXPECT_EQ(line_of_error("fine {{name}}"), 0U);
}

TEST(Template, IncludingItselfEnds) {
  TemplateEngine e;
  e.add_partial("a", "{{> b}}");
  e.add_partial("b", "{{> a}}");
  EXPECT_EQ(line_of_error("{{> a}}", e), 1U);
  // Every partial includes the next one twice: 2^40 times nothing.
  for (int i = 0; i < 40; ++i) e.add_partial("n" + std::to_string(i), "{{> n" + std::to_string(i + 1) + "}}{{> n" + std::to_string(i + 1) + "}}");
  e.add_partial("n40", "");
  EXPECT_NE(line_of_error("{{> n0}}", e), 0U);
}

TEST(Template, DepthIsLimited) {
  std::string deep;
  for (int i = 0; i < 1000; ++i) deep += "{{#if name}}";
  EXPECT_EQ(line_of_error(deep), 1U);
  const auto loops = [](size_t n) {
    std::string s;
    for (size_t i = 0; i < n; ++i) s += "{{#each one}}";
    s += "{{.}}";
    for (size_t i = 0; i < n; ++i) s += "{{/each}}";
    return s;
  };
  TemplateContext c;
  c.set_list("one", {"x"});
  EXPECT_EQ(TemplateEngine{}.compile(loops(CompiledTemplate::kMaxLoops)).render(c), "x");
  EXPECT_EQ(line_of_error(loops(CompiledTemplate::kMaxLoops + 1)), 1U);
}

TEST(Template, CacheKeepsTheFirst) {
  TemplateEngine e;
  const CompiledTemplate &a = e.compile_cached("page", "one");
  for (int i = 0; i < 100; ++i) e.compile_cached(std::to_string(i), "x");
  EXPECT_EQ(&e.compile_cached("page", "two"), &a);
  EXPECT_EQ(e.get("page"), &a);
  EXPECT_EQ(e.get("nothing"), nullptr);
}

TEST(Template, ManyThreadsRenderOne) {
  const CompiledTemplate t = TemplateEngine{}.compile("{{#each items}}{{.}}{{name}}{{/each}}");
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i)
    threads.emplace_back([&] {
      const TemplateContext c = values();
      for (int k = 0; k < 500; ++k) ASSERT_EQ(t.render(c), "aAdaAdacAda");
    });
  for (auto &t2 : threads) t2.join();
}

// ── Settings ────────────────────────────────────────────────────────────────

TEST(Config, SourcesHaveARank) {
  ::setenv("QBT_A_B", "env", 1);
  ConfigManager cm;
  cm.set("d", "program");
  cm.load_env("QBT_");
  ASSERT_TRUE(cm.load_text("a.b = file\nc = file\nd = file"));
  for (const char *key : {"a.b", "c", "d", "e"}) cm.set_default(key, "default");
  EXPECT_EQ(cm.get_or("a.b", ""), "env");
  EXPECT_EQ(cm.get_or("c", ""), "file");
  EXPECT_EQ(cm.get_or("d", ""), "program");
  EXPECT_EQ(cm.get_or("e", ""), "default");
  ASSERT_TRUE(cm.load_text("c = later"));
  EXPECT_EQ(cm.get_or("c", ""), "later");
  ::unsetenv("QBT_A_B");
}

TEST(Config, NamesFromTheEnvironment) {
  ::setenv("QBT_SERVER_MAX__CONNS", "5", 1);
  ::setenv("QBT_", "no name", 1);
  ::setenv("QBTX", "other", 1);
  ConfigManager cm;
  cm.load_env("QBT_");
  EXPECT_EQ(cm.get_or("server.max_conns", 0), 5);
  EXPECT_EQ(cm.size(), 1U);
  ::unsetenv("QBT_SERVER_MAX__CONNS");
  ::unsetenv("QBT_");
  ::unsetenv("QBTX");
}

TEST(Config, NothingIsCutOff) {
  const std::string value(100'000, 'v');
  const std::string key(3000, 'k');
  ConfigManager cm;
  ASSERT_TRUE(cm.load_text(key + "=" + value + "\nnext=1"));
  EXPECT_EQ(cm.get_or(key, ""), value);
  EXPECT_EQ(cm.get_or("next", 0), 1);
  const std::string with_nul("a\0b", 3);
  cm.set("nul", with_nul);
  EXPECT_EQ(cm.get_or("nul", ""), with_nul);
  for (int i = 0; i < 5000; ++i) cm.set("many." + std::to_string(i), i);
  for (int i = 0; i < 5000; i += 2) cm.erase("many." + std::to_string(i));
  for (int i = 0; i < 5000; ++i) ASSERT_EQ(cm.get_or("many." + std::to_string(i), -1), i % 2 == 0 ? -1 : i);
}

TEST(Config, TextIsReadStrictly) {
  ConfigManager cm;
  ASSERT_TRUE(cm.load_text("\xEF\xBB\xBF# comment\r\n\r\n\t Key\t = \t a = b # c \t\r\nempty =\r\nlast = 1"));
  EXPECT_EQ(cm.size(), 3U);
  EXPECT_EQ(cm.get_or("key", ""), "a = b # c");
  EXPECT_EQ(cm.get_or("empty", "x"), "");
  EXPECT_EQ(cm.get_or("last", 0), 1);

  ConfigManager wrong;
  EXPECT_FALSE(wrong.load_text("a = 1\n\nserver.port 80\nb = 2"));
  EXPECT_EQ(wrong.error_line(), 3U);
  EXPECT_EQ(wrong.size(), 0U); // all or nothing
  EXPECT_FALSE(wrong.load_text(" = 1"));
  EXPECT_EQ(wrong.error_line(), 1U);
}

TEST(Config, NumbersAreWholeAndFit) {
  const auto as = [](std::string_view s) { return ConfigValue(s); };
  EXPECT_EQ(as("80").to<uint16_t>(), 80);
  EXPECT_EQ(as(" +80\t").to<int>(), 80);
  EXPECT_EQ(as("-9223372036854775808").to<int64_t>(), INT64_MIN);
  EXPECT_EQ(as("18446744073709551615").to<uint64_t>(), UINT64_MAX);
  EXPECT_EQ(as("65536").to<uint16_t>().error(), std::errc::result_out_of_range);
  EXPECT_EQ(ConfigValue(-1).to<unsigned>().error(), std::errc::result_out_of_range);
  for (const char *s : {"80abc", "", " ", "0x10", "1.5", "+-1", "--1", "8 0"}) EXPECT_FALSE(as(s).to<int>()) << s;

  EXPECT_DOUBLE_EQ(as("-1.5e3").to<double>().value(), -1500);
  EXPECT_DOUBLE_EQ(ConfigValue(3).to<double>().value(), 3);
  const std::string digits = "0." + std::string(100, '0') + "1";
  EXPECT_DOUBLE_EQ(as(digits).to<double>().value(), 1e-101);
  for (const char *s : {"", "nan", "inf", "0x1p3", "1,5", "1.5x", "1e", "e5"}) EXPECT_FALSE(as(s).to<double>()) << s;
  EXPECT_EQ(as("1e999").to<double>().error(), std::errc::result_out_of_range);

  EXPECT_EQ(as("Yes").to<bool>(), true);
  EXPECT_EQ(as("OFF").to<bool>(), false);
  EXPECT_FALSE(as("maybe").to<bool>());
  EXPECT_FALSE(as("").to<bool>());
  EXPECT_FALSE(ConfigValue(1).to<bool>());
}

TEST(Config, LiteralsKeepTheirType) {
  EXPECT_EQ(ConfigValue("text").type(), ConfigValue::Type::String); // not the bool a pointer converts to
  EXPECT_EQ(ConfigValue(true).type(), ConfigValue::Type::Bool);
  EXPECT_EQ(ConfigValue(8080).type(), ConfigValue::Type::Int);
  EXPECT_EQ(ConfigValue(uint16_t{8080}).as_int(), 8080);
  EXPECT_EQ(ConfigValue(0.5F).as_double(), 0.5);
}

TEST(Config, SaysWhyThereIsNoValue) {
  ConfigManager cm;
  cm.set("port", "80a");
  EXPECT_EQ(cm.get<int>("host").error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(cm.get<int>("port").error(), std::errc::invalid_argument);
  EXPECT_EQ(cm.get_or("port", 1), 1);
}

TEST(Config, Files) {
  const std::string path = "/tmp/qbuem_config_" + std::to_string(::getpid());
  std::ofstream(path) << "key = " << std::string(5000, 's') << "\nshort = 1";
  ConfigManager cm;
  ASSERT_TRUE(cm.load_file(path));
  EXPECT_EQ(cm.get_secret("key")->reveal(), std::string(5000, 's'));
  EXPECT_EQ(cm.get_or("short", 0), 1);
  ::unlink(path.c_str());
  EXPECT_EQ(cm.load_file(path).error(), std::errc::no_such_file_or_directory);
  EXPECT_FALSE(cm.load_file("/tmp"));
  EXPECT_FALSE(cm.load_file(std::string("/tmp\0x", 6)));
}

namespace {
/// A string whose memory can still be looked at when it is gone.
struct Watched {
  char *memory;
  size_t used;
  [[nodiscard]] char *data() const { return memory; }
  [[nodiscard]] size_t size() const { return used; }
};
} // namespace

TEST(Config, SecretsAreOverwritten) {
  char memory[] = "secret";
  {
    const Secret<Watched> s{Watched{memory, 6}};
    // The original was overwritten when it was moved: it is the same memory here.
    EXPECT_STREQ(memory, "");
    memory[0] = 'x';
  }
  for (const char c : memory) EXPECT_EQ(c, 0);

  // A short string lives inside the object and stays there when it is moved.
  std::string shorty = "short";
  const Secret<std::string> s{std::move(shorty)};
  EXPECT_EQ(s.reveal(), "short");
  EXPECT_NE(std::string_view(shorty.data(), 5), "short"); // NOLINT(bugprone-use-after-move)
}

// ── Entities ────────────────────────────────────────────────────────────────

namespace entities {
struct Weapon {
  std::string name;
  int damage = 0;
};
struct Monster {
  std::string id;
  std::vector<int> drops;
};

/// Lengths and numbers in 4 bytes as they are in memory.
struct Plain {
  static void write(std::string &out, int v) { out.append(reinterpret_cast<const char *>(&v), sizeof v); }
  static void write(std::string &out, const std::string &v) {
    write(out, static_cast<int>(v.size()));
    out += v;
  }
  static void write(std::string &out, const Weapon &w) {
    write(out, w.name);
    write(out, w.damage);
  }
  static void write(std::string &out, const Monster &m) {
    write(out, m.id);
    write(out, static_cast<int>(m.drops.size()));
    for (const int d : m.drops) write(out, d);
  }
  static bool read(std::string_view in, Weapon &w) { return take(in, w.name) && take(in, w.damage) && in.empty(); }
  static bool read(std::string_view in, Monster &m) {
    int n = 0;
    if (!take(in, m.id) || !take(in, n)) return false;
    for (; n > 0; --n)
      if (!take(in, m.drops.emplace_back())) return false;
    return in.empty();
  }
  static bool take(std::string_view &in, int &v) {
    if (in.size() < sizeof v) return false;
    std::memcpy(&v, in.data(), sizeof v);
    in.remove_prefix(sizeof v);
    return true;
  }
  static bool take(std::string_view &in, std::string &v) {
    int n = 0;
    if (!take(in, n) || n < 0 || in.size() < static_cast<size_t>(n)) return false;
    v = in.substr(0, static_cast<size_t>(n));
    in.remove_prefix(static_cast<size_t>(n));
    return true;
  }
};
} // namespace entities

TEST(Entity, RoutesByName) {
  entity::EntityRouter<entities::Plain> r;
  std::string seen;
  r.on<entities::Weapon>("weapon", [&](const entities::Weapon &w) { seen += w.name + std::to_string(w.damage); });
  r.on<entities::Monster>("monster", [&](const entities::Monster &m) { seen += m.id + std::to_string(m.drops.size()); });
  EXPECT_TRUE(r.dispatch(r.encode(entities::Weapon{"axe", 7})));
  EXPECT_TRUE(r.dispatch(r.encode(entities::Monster{"orc", {1, 2}})));
  EXPECT_EQ(seen, "axe7orc2");
}

TEST(Entity, DamagedBytesAreRefused) {
  entity::EntityRouter<entities::Plain> r;
  r.on<entities::Monster>("m", [](const entities::Monster &) {});
  const std::string good = r.encode(entities::Monster{"orc", {1, 2, 300}});
  for (size_t n = 0; n < good.size(); ++n) EXPECT_FALSE(r.dispatch(good.substr(0, n))) << n;
  EXPECT_FALSE(r.dispatch("\xFF\xFFm"));
  EXPECT_FALSE(r.dispatch(std::string("\0\1x", 3)));
}

TEST(Entity, WhatHandlersThrowIsNotADamagedMessage) {
  entity::EntityRouter<entities::Plain> r;
  r.on<entities::Weapon>("w", [](const entities::Weapon &) { throw std::runtime_error("handler"); });
  EXPECT_THROW(r.dispatch(r.encode(entities::Weapon{})), std::runtime_error);
}

TEST(Entity, ANameHasOneType) {
  entity::EntityRouter<entities::Plain> r;
  int weapons = 0;
  r.on<entities::Weapon>("old", [&](const entities::Weapon &) { ++weapons; });
  const std::string stored = r.encode(entities::Weapon{"axe", 1});
  r.on<entities::Weapon>("new", [&](const entities::Weapon &) { ++weapons; });
  EXPECT_EQ(r.type_name<entities::Weapon>(), "new");
  EXPECT_TRUE(r.dispatch(stored)); // written before the change
  EXPECT_EQ(weapons, 1);
  r.on<entities::Monster>("new", [](const entities::Monster &) {});
  EXPECT_EQ(r.encode(entities::Weapon{}), ""); // would arrive as a Monster
  EXPECT_THROW(r.on<entities::Weapon>(std::string(70'000, 'n'), [](const entities::Weapon &) {}), std::length_error);
}
