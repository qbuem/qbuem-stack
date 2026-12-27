// The file of a checkpoint with anything in it: a whole checkpoint or an error. And what is saved comes back as it was.
#include <qbuem/core/reactor.hpp>
#include <qbuem/pipeline/file_checkpoint.hpp>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>

using namespace qbuem;

namespace {
void require(bool ok, int line = __builtin_LINE()) {
  if (ok) return;
  std::fprintf(stderr, "line %d, errno %d\n", line, errno);
  std::abort();
}
Task<void> try_it(FileCheckpointStore &store, std::string file, std::string_view in) {
  std::ofstream(file, std::ios::binary) << in;
  if (const auto r = co_await store.load("p")) require(in.starts_with("qbuem-checkpoint 1\n"));

  // Whole, and then with one byte that is another one.
  require((co_await store.save("p", in.size(), in)).has_value());
  const auto same = co_await store.load("p");
  require(same && same->offset == in.size() && same->metadata_json == in);
  std::ifstream read(file, std::ios::binary);
  std::string text{std::istreambuf_iterator<char>(read), {}};
  read.close();
  const size_t at = in.empty() ? 0 : static_cast<unsigned char>(in[0]) * text.size() / 256;
  text[at] = static_cast<char>(text[at] ^ 1);
  std::ofstream(file, std::ios::binary) << text;
  require(!co_await store.load("p"));
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const std::string directory = (std::filesystem::temp_directory_path() / ("qfk" + std::to_string(::getpid()))).string();
  static const bool cleans = std::atexit([] { std::filesystem::remove_all(directory); }) == 0;
  (void)cleans;
  static const std::unique_ptr<Reactor> reactor = make_reactor();
  if (Reactor::current() != reactor.get()) Reactor::set_current(reactor.get());
  std::filesystem::create_directories(directory);
  static FileCheckpointStore store(directory, false);
  auto t = try_it(store, directory + "/p.checkpoint", {reinterpret_cast<const char *>(data), size});
  (void)t.resume();
  while (!t.await_ready()) (void)reactor->poll(1); // libFuzzer has a limit for it
  t.await_resume();
  return 0;
}
