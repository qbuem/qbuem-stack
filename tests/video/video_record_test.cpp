// MP4 files, and which pictures get into them.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/video/filter.hpp>
#include <qbuem/video/record.hpp>
#include <qbuem/video/testing.hpp>

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using std::chrono::microseconds;
using video::Codec;
using video::Live;
using video::Mp4File;
using Bytes = std::vector<uint8_t>;

namespace {

struct Directory {
  std::string path;
  Directory() {
    std::string name = (std::filesystem::temp_directory_path() / "qbuem-rec-XXXXXX").string();
    path = ::mkdtemp(name.data());
  }
  Directory(const Directory &) = delete;
  Directory &operator=(const Directory &) = delete;
  ~Directory() {
    std::error_code e;
    std::filesystem::remove_all(path, e);
  }
  [[nodiscard]] std::vector<std::string> files() const {
    std::vector<std::string> all;
    for (const auto &e : std::filesystem::directory_iterator(path)) all.push_back(e.path().filename().string());
    std::ranges::sort(all);
    return all;
  }
};

Bytes load(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
uint64_t number(const Bytes &b, std::size_t at, std::size_t n) {
  uint64_t v = 0;
  for (std::size_t i = 0; i < n; ++i) v = v << 8U | b.at(at + i);
  return v;
}

/// Where the content of a box is.
struct Box {
  std::size_t begin = 0;
  std::size_t end = 0;
};
std::vector<std::pair<std::string, Box>> boxes(const Bytes &b, Box in) {
  std::vector<std::pair<std::string, Box>> all;
  for (std::size_t at = in.begin; at < in.end;) {
    uint64_t size = number(b, at, 4);
    const std::string type(b.begin() + static_cast<std::ptrdiff_t>(at) + 4, b.begin() + static_cast<std::ptrdiff_t>(at) + 8);
    std::size_t head = 8;
    if (size == 1) {
      size = number(b, at + 8, 8);
      head = 16;
    }
    EXPECT_GE(size, head) << type;
    EXPECT_LE(at + size, in.end) << type;
    if (size < head || at + size > in.end) break;
    all.emplace_back(type, Box{at + head, at + static_cast<std::size_t>(size)});
    at += static_cast<std::size_t>(size);
  }
  return all;
}
Box find(const Bytes &b, std::initializer_list<const char *> path) {
  Box at{0, b.size()};
  for (const char *name : path) {
    const auto all = boxes(b, at);
    const auto it = std::ranges::find(all, name, [](const auto &p) { return p.first; });
    EXPECT_NE(it, all.end()) << name;
    if (it == all.end()) return {};
    at = it->second;
  }
  return at;
}

struct Sample {
  Bytes data;
  uint32_t ticks;
  bool key;
};
/// All samples, as the index of a finished file says.
std::vector<Sample> samples_of(const Bytes &b) {
  const auto table = [&](const char *name) { return find(b, {"moov", "trak", "mdia", "minf", "stbl", name}).begin; };
  std::vector<Sample> all;
  const std::size_t sizes = table("stsz");
  const std::size_t offsets = table("co64");
  const std::size_t chunks = table("stsc");
  const std::size_t times = table("stts");
  const auto count = static_cast<std::size_t>(number(b, sizes + 8, 4));
  const std::size_t runs = number(b, chunks + 4, 4);
  for (std::size_t c = 0, run = 0; c < number(b, offsets + 4, 4); ++c) {
    while (run + 1 < runs && number(b, chunks + 8 + 12 * (run + 1), 4) <= c + 1) ++run;
    std::size_t at = number(b, offsets + 8 + 8 * c, 8);
    for (std::size_t i = 0; i < number(b, chunks + 12 + 12 * run, 4); ++i) {
      const std::size_t size = number(b, sizes + 12 + 4 * all.size(), 4);
      EXPECT_LE(at + size, b.size());
      all.push_back({Bytes(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + size)), 0, false});
      at += size;
    }
  }
  EXPECT_EQ(all.size(), count);
  std::size_t n = 0;
  for (std::size_t i = 0; i < number(b, times + 4, 4); ++i)
    for (std::size_t k = number(b, times + 8 + 8 * i, 4); k > 0; --k) all.at(n++).ticks = static_cast<uint32_t>(number(b, times + 12 + 8 * i, 4));
  EXPECT_EQ(n, count);
  const std::size_t keys = table("stss");
  for (std::size_t i = 0; i < number(b, keys + 4, 4); ++i) all.at(number(b, keys + 8 + 4 * i, 4) - 1).key = true;
  return all;
}

/// A picture as an H.264 encoder would give it. `size` more bytes, which have the value `value`.
Bytes h264(bool key, uint8_t value, std::size_t size = 50, uint8_t level = 0x1F) {
  Bytes b;
  if (key) b = {0, 0, 0, 1, 0x09, 0xF0, 0, 0, 0, 1, 0x67, 0x64, 0x00, level, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80, 0, 0, 1, 0x65};
  else b = {0, 0, 0, 1, 0x41};
  b.insert(b.end(), size, value);
  return b;
}
/// The same as it is in the file.
Bytes in_file(bool key, uint8_t value, std::size_t size = 50) {
  const auto n = static_cast<uint32_t>(size + 1);
  Bytes b{static_cast<uint8_t>(n >> 24U), static_cast<uint8_t>(n >> 16U), static_cast<uint8_t>(n >> 8U), static_cast<uint8_t>(n), static_cast<uint8_t>(key ? 0x65 : 0x41)};
  b.insert(b.end(), size, value);
  return b;
}
Result<void> put(Mp4File &f, Bytes picture, microseconds taken, bool key) {
  const auto p = std::make_shared<const Bytes>(std::move(picture));
  return f.write(*p, taken, key, p);
}

const std::vector<video::Profile> kOne{{.name = "hd", .codec = Codec::H264, .height = 720, .fps = 30, .kbps = 1000}};

/// Pictures with a key each `every`, the number of a picture is its value.
class Camera {
public:
  Camera(Live &live, int every) : live_(live), every_(every) {}
  void take(std::size_t size = 50, uint8_t level = 0x1F) {
    const auto p = std::make_shared<video::Packet>();
    p->key = n_ % every_ == 0;
    p->bytes = h264(p->key, static_cast<uint8_t>(n_ % 100 + 10), size, level);
    p->width = 1280;
    p->height = 720;
    p->taken = video::Frame::Clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (n_ > 0) longest_ = std::max(longest_, std::chrono::ceil<std::chrono::milliseconds>(now - last_));
    last_ = now;
    live_.publish(0, p);
    ++n_;
  }
  Task<void> take_for(std::chrono::milliseconds t, std::chrono::milliseconds each = 5ms) {
    for (const auto until = std::chrono::steady_clock::now() + t; std::chrono::steady_clock::now() < until;) {
      take();
      co_await sleep(each);
    }
  }
  [[nodiscard]] int taken() const noexcept { return n_; }
  /// The longest time between two pictures: a machine with much to do is late.
  [[nodiscard]] std::chrono::milliseconds longest() const noexcept { return longest_; }

private:
  Live &live_;
  int every_;
  int n_ = 0;
  std::chrono::steady_clock::time_point last_{};
  std::chrono::milliseconds longest_{0};
};

/// `body` while `recorder` runs, and then its end.
template <typename F>
void with(video::Recorder &recorder, F body) {
  Dispatcher d(1);
  std::optional<Result<void>> end;
  d.spawn([](video::Recorder &r, std::optional<Result<void>> &e, Dispatcher &dispatcher) -> Task<void> {
    e = co_await r.run();
    dispatcher.stop();
  }(recorder, end, d));
  d.spawn([](F &f, video::Recorder &r) -> Task<void> {
    co_await f();
    r.stop();
  }(body, recorder));
  d.run();
  ASSERT_TRUE(end.has_value());
  EXPECT_TRUE(end->has_value()) << end->error().message();
}
/// Numbers of the pictures without a gap.
void expect_gapless(const std::vector<Sample> &all) {
  ASSERT_FALSE(all.empty());
  EXPECT_TRUE(all[0].key);
  for (std::size_t i = 1; i < all.size(); ++i) EXPECT_EQ((all[i].data.back() - 10 + 100 - (all[i - 1].data.back() - 10)) % 100, 1) << i;
}

} // namespace

// ─── The file ─────────────────────────────────────────────────────────────────

TEST(VideoMp4, WhatGoesInIsThere) {
  const Directory d;
  const std::string path = d.path + "/a.mp4";
  auto f = Mp4File::create(path, Codec::H264, 1280, 720);
  ASSERT_TRUE(f);
  for (int i = 0; i < 100; ++i) ASSERT_TRUE(put(**f, h264(i % 30 == 0, static_cast<uint8_t>(i + 10), 50 + static_cast<std::size_t>(i)), 5s + microseconds(33'333) * i, i % 30 == 0)) << i;
  ASSERT_TRUE((*f)->finish());
  EXPECT_EQ((*f)->pictures(), 100U);
  EXPECT_NEAR(static_cast<double>((*f)->length().count()), 3'333'300, 100);

  const Bytes b = load(path);
  EXPECT_EQ(b.size(), (*f)->bytes());
  std::vector<std::string> names;
  for (const auto &[name, box] : boxes(b, {0, b.size()})) names.push_back(name);
  EXPECT_EQ(names, (std::vector<std::string>{"ftyp", "mdat", "moov"})) << "a usual one";
  const auto all = samples_of(b);
  ASSERT_EQ(all.size(), 100U);
  uint64_t ticks = 0;
  for (int i = 0; i < 100; ++i) {
    const auto &s = all[static_cast<std::size_t>(i)];
    EXPECT_EQ(s.data, in_file(i % 30 == 0, static_cast<uint8_t>(i + 10), 50 + static_cast<std::size_t>(i))) << i;
    EXPECT_EQ(s.key, i % 30 == 0) << i;
    EXPECT_NEAR(s.ticks, 3000, 1);
    ticks += s.ticks;
  }
  EXPECT_NEAR(static_cast<double>(ticks), 299'997, 2) << "nothing adds up";
}

TEST(VideoMp4, CanBePlayedWhenTheProgramDies) {
  const Directory d;
  const std::string path = d.path + "/a.mp4";
  const pid_t child = ::fork();
  if (child == 0) {
    auto f = Mp4File::create(path, Codec::H264, 640, 480);
    for (int i = 0; f && i < 100; ++i) (void)put(**f, h264(i % 30 == 0, 10), microseconds(33'333) * i, i % 30 == 0);
    ::kill(::getpid(), SIGKILL);
  }
  int status = 0;
  ::waitpid(child, &status, 0);
  ASSERT_TRUE(WIFSIGNALED(status));
  const Bytes b = load(path);
  std::size_t pictures = 0;
  uint64_t next = 0;
  int fragments = 0;
  Box before{};
  for (const auto &[name, box] : boxes(b, {0, b.size()})) {
    if (name == "moof") {
      ++fragments;
      before = box;
      const Bytes part(b.begin(), b.begin() + static_cast<std::ptrdiff_t>(box.end));
      Box traf{};
      for (const auto &[n, x] : boxes(part, box))
        if (n == "traf") traf = x;
      for (const auto &[n, x] : boxes(part, traf)) {
        if (n == "tfdt") EXPECT_EQ(number(b, x.begin + 4, 8), next);
        if (n != "trun") continue;
        const std::size_t count = number(b, x.begin + 4, 4);
        EXPECT_EQ(box.begin - 8 + number(b, x.begin + 8, 4), box.end + 8) << "where the pictures are";
        for (std::size_t i = 0; i < count; ++i) next += number(b, x.begin + 12 + 12 * i, 4);
        pictures += count;
      }
    }
  }
  EXPECT_EQ(fragments, 3);
  EXPECT_GE(pictures, 90U) << "all but the last second";
}

TEST(VideoMp4, Refuses) {
  const Directory d;
  EXPECT_EQ(Mp4File::create(d.path + "/none/a.mp4", Codec::H264, 64, 48).error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(Mp4File::create(d.path + "/a.mp4", Codec::H264, 0, 48).error(), std::errc::invalid_argument);
  auto f = Mp4File::create(d.path + "/a.mp4", Codec::H264, 64, 48);
  ASSERT_TRUE(f);
  EXPECT_EQ(Mp4File::create(d.path + "/a.mp4", Codec::H264, 64, 48).error(), std::errc::file_exists);
  EXPECT_EQ(put(**f, h264(false, 1), 0s, false).error(), std::errc::invalid_argument) << "no key";
  EXPECT_EQ(put(**f, {}, 0s, true).error(), std::errc::invalid_argument);
  EXPECT_EQ(put(**f, {0, 0, 1, 0x65, 1, 2, 3}, 0s, true).error(), std::errc::invalid_argument) << "nothing about how to decode it";
  Bytes ten_bits = h264(true, 1);
  ten_bits[11] = 110;
  EXPECT_EQ(put(**f, ten_bits, 0s, true).error(), std::errc::not_supported);
  ASSERT_TRUE(put(**f, h264(true, 1), 0s, true));
  ASSERT_TRUE(put(**f, h264(false, 1), 0s, false)) << "at the same time: right after";
  ASSERT_TRUE(put(**f, h264(false, 1), -5s, false)) << "back";
  EXPECT_EQ(put(**f, h264(true, 1, 50, 0x28), 1s, true).error(), std::errc::invalid_argument) << "another header";
  ASSERT_TRUE((*f)->finish());
  EXPECT_FALSE(put(**f, h264(true, 1), 2s, true));
  EXPECT_EQ(samples_of(load(d.path + "/a.mp4")).size(), 3U);
}

TEST(VideoMp4, TheNewerCodecs) {
  const Directory d;
  int n = 0;
  // The box with the settings, after one key and one other picture. Empty if the key is refused.
  const auto settings = [&](Codec codec, const char *entry, const char *box, const Bytes &key) {
    const std::string path = d.path + "/" + std::to_string(++n) + ".mp4";
    auto f = Mp4File::create(path, codec, 64, 48);
    EXPECT_TRUE(f);
    if (!put(**f, key, 0s, true)) return Bytes{};
    EXPECT_TRUE(put(**f, {0x42, 1, 2, 3}, 33ms, false));
    EXPECT_TRUE((*f)->finish());
    const Bytes b = load(path);
    const auto all = samples_of(b);
    EXPECT_EQ(all.size(), 2U);
    EXPECT_EQ(all[0].data, codec == Codec::Av1 ? Bytes(key.begin() + 2, key.end()) : key) << "as it came, without the delimiter";
    const Box stsd = find(b, {"moov", "trak", "mdia", "minf", "stbl", "stsd"});
    const auto entries = boxes(b, {stsd.begin + 8, stsd.end});
    EXPECT_EQ(entries.at(0).first, entry);
    for (const auto &[name, at] : boxes(b, {entries.at(0).second.begin + 78, entries.at(0).second.end}))
      if (name == box) return Bytes(b.begin() + static_cast<std::ptrdiff_t>(at.begin), b.begin() + static_cast<std::ptrdiff_t>(at.end));
    ADD_FAILURE() << "no " << box;
    return Bytes{};
  };
  EXPECT_EQ(settings(Codec::Vp8, "vp08", "vpcC", {0x10, 1, 2}), (Bytes{1, 0, 0, 0, 0, 41, 0x82, 2, 2, 2, 0, 0}));
  EXPECT_EQ(settings(Codec::Vp9, "vp09", "vpcC", {0x82, 0x49}), (Bytes{1, 0, 0, 0, 0, 41, 0x82, 2, 2, 2, 0, 0}));
  EXPECT_TRUE(settings(Codec::Vp9, "vp09", "vpcC", {0xA2, 0x49}).empty()) << "other colours";

  // AV1: a delimiter, the header with the level in bits 24 to 28, and a picture whose size is not said.
  const auto av1 = [](Bytes header) {
    Bytes b{0x12, 0x00, 0x0A, static_cast<uint8_t>(header.size())};
    b.insert(b.end(), header.begin(), header.end());
    b.insert(b.end(), {0x30, 9, 9, 9});
    return b;
  };
  const auto expected = [](uint8_t level, Bytes header) {
    Bytes b{0x81, level, 0x0C, 0, 0x0A, static_cast<uint8_t>(header.size())};
    b.insert(b.end(), header.begin(), header.end());
    return b;
  };
  const Bytes usual{0x00, 0x00, 0x00, 13U << 3U, 0x55};
  EXPECT_EQ(settings(Codec::Av1, "av01", "av1C", av1(usual)), expected(13, usual));
  const Bytes one_picture{0x18 | 0x01, 0x40, 0x00, 0x00}; // the short header: the level is in bits 5 to 9
  EXPECT_EQ(settings(Codec::Av1, "av01", "av1C", av1(one_picture)), expected(5, one_picture));
  const Bytes with_times{0x04, 0x00, 0x00, 0x00};
  EXPECT_EQ(settings(Codec::Av1, "av01", "av1C", av1(with_times)), expected(8, with_times)) << "it would take long to find it";
  EXPECT_TRUE(settings(Codec::Av1, "av01", "av1C", av1({0x20, 0, 0, 0})).empty()) << "other colours";
  EXPECT_TRUE(settings(Codec::Av1, "av01", "av1C", {0x12, 0x00, 0x30, 1}).empty()) << "no header";
  EXPECT_TRUE(settings(Codec::Av1, "av01", "av1C", {0x0A, 0x85, 0x01, 1, 2, 3}).empty()) << "it says that it is longer than it is";
  EXPECT_TRUE(settings(Codec::Av1, "av01", "av1C", {0x0E}).empty()) << "it ends where the size should be";
}

TEST(VideoMp4, ADiskThatIsFull) {
  const Directory d;
  const std::string path = d.path + "/a.mp4";
  const pid_t child = ::fork(); // the limit is for the whole process
  if (child == 0) {
    ::signal(SIGXFSZ, SIG_IGN);
    const rlimit most{.rlim_cur = 100'000, .rlim_max = 100'000};
    ::setrlimit(RLIMIT_FSIZE, &most);
    auto f = Mp4File::create(path, Codec::H264, 640, 480);
    bool failed = false;
    for (int i = 0; f && i < 300 && !failed; ++i) failed = !put(**f, h264(i % 30 == 0, 10, 1000), microseconds(33'333) * i, i % 30 == 0);
    if (f) (void)(*f)->finish();
    ::_exit(failed ? 0 : 1);
  }
  int status = 0;
  ::waitpid(child, &status, 0);
  EXPECT_EQ(status, 0) << "it says so";
  const Bytes b = load(path);
  EXPECT_LE(b.size(), 100'000U);
  EXPECT_GT(b.size(), 60'000U);
  EXPECT_FALSE(boxes(b, {0, b.size()}).empty()) << "no half of a box in the end";
}

// ─── The recorder ─────────────────────────────────────────────────────────────

TEST(VideoRecorder, BeginsBeforeTheTrigger) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  std::vector<video::Recording> told;
  video::Recorder r(live, threads, {.directory = d.path + "/new", .before = 300ms, .after = 200ms, .on_file = [&](const video::Recording &x) { told.push_back(x); }});
  Camera camera(live, 10);
  int at = 0;
  with(r, [&]() -> Task<void> {
    co_await sleep(30ms);
    EXPECT_TRUE(live.is_wanted(0)) << "it has to be there when something happens";
    EXPECT_EQ(live.viewers(), 0U) << "and is no viewer";
    co_await camera.take_for(1s);
    EXPECT_FALSE(r.numbers().recording);
    EXPECT_GT(r.numbers().in_memory, 0U);
    EXPECT_LT(r.numbers().in_memory, 200U * 100) << "only the last part";
    at = camera.taken();
    r.trigger("door");
    co_await camera.take_for(100ms);
    EXPECT_TRUE(r.numbers().recording);
    r.trigger("window");
    co_await camera.take_for(600ms);
    EXPECT_FALSE(r.numbers().recording);
  });
  ASSERT_EQ(told.size(), 1U);
  EXPECT_EQ(told[0].why, "door, window");
  EXPECT_GE(told[0].length, 600ms - 2 * camera.longest());
  EXPECT_LE(told[0].length, 850ms + 10 * camera.longest()) << "a key comes with each tenth picture";
  EXPECT_EQ(r.numbers().lost, 0U);
  const auto all = samples_of(load(told[0].path));
  EXPECT_EQ(all.size(), told[0].pictures);
  expect_gapless(all);
  EXPECT_LT((at % 100) + 10, 111);
  EXPECT_FALSE(r.error()) << r.error().message();
}

TEST(VideoRecorder, AlwaysInPieces) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d.path, .always = true, .piece = 1s});
  Camera camera(live, 10);
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    co_await camera.take_for(2500ms);
    co_await sleep(20ms);
  });
  const auto files = d.files();
  ASSERT_EQ(files.size(), 3U);
  std::vector<Sample> all;
  for (const auto &f : files) std::ranges::move(samples_of(load(d.path + "/" + f)), std::back_inserter(all));
  expect_gapless(all);
  EXPECT_EQ(all.size(), static_cast<std::size_t>(camera.taken())) << "each picture is in one of them";
}

TEST(VideoRecorder, SwitchedOnAndOff) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d.path, .before = 0ms, .after = 100ms});
  Camera camera(live, 5);
  with(r, [&]() -> Task<void> {
    co_await camera.take_for(200ms);
    EXPECT_FALSE(live.is_wanted(0)) << "no reason to compress anything";
    EXPECT_TRUE(r.controls().set("always", 1));
    co_await sleep(50ms);
    EXPECT_TRUE(live.is_wanted(0));
    co_await camera.take_for(200ms);
    EXPECT_EQ(r.controls().get("recording"), 1);
    EXPECT_TRUE(r.controls().set("always", 0));
    co_await camera.take_for(200ms);
    EXPECT_EQ(r.controls().get("recording"), 0);
    EXPECT_TRUE(r.controls().set("trigger", 1));
    co_await camera.take_for(400ms);
    EXPECT_EQ(r.controls().get("recording"), 0);
    EXPECT_FALSE(live.is_wanted(0));
  });
  EXPECT_EQ(d.files().size(), 2U);
  EXPECT_EQ(r.controls().get("files"), 2);
}

TEST(VideoRecorder, TheCameraIsGone) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d.path, .before = 1s, .after = 100ms});
  Camera camera(live, 5);
  with(r, [&]() -> Task<void> {
    co_await sleep(30ms);
    co_await camera.take_for(100ms);
    r.trigger();
    co_await sleep(1500ms); // nothing comes
    EXPECT_FALSE(r.numbers().recording);
    EXPECT_EQ(r.numbers().files, 1U) << "it is complete all the same";
  });
}

TEST(VideoRecorder, AnotherSizeAnotherFile) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d.path, .always = true});
  Camera camera(live, 5);
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    for (int i = 0; i < 10; ++i) camera.take();
    co_await sleep(20ms);
    for (int i = 0; i < 10; ++i) camera.take(50, 0x28);
    co_await sleep(20ms);
  });
  const auto files = d.files();
  ASSERT_EQ(files.size(), 2U);
  EXPECT_EQ(samples_of(load(d.path + "/" + files[0])).size(), 10U);
  EXPECT_EQ(samples_of(load(d.path + "/" + files[1])).size(), 10U);
  EXPECT_EQ(r.numbers().lost, 0U);
}

TEST(VideoRecorder, DeletesOnlyItsOwn) {
  const Directory d;
  const std::vector<std::string> others{"hd-holiday.mp4", "hd-20200101-000000.000.mp4.bak", "hd2-20200101-000000.000.mp4", "sd-20200101-000000.000.mp4", "hd-20200101-000000.000-x.mp4"};
  for (const auto &o : others) std::ofstream(d.path + "/" + o) << std::string(100'000, 'x');
  std::ofstream(d.path + "/hd-20200101-000000.000.mp4") << std::string(50'000, 'x');
  std::ofstream(d.path + "/hd-20200102-000000.000-2.mp4") << std::string(50'000, 'x');
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d.path, .always = true, .most_bytes = 60'000});
  Camera camera(live, 5);
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    co_await camera.take_for(100ms);
  });
  const auto files = d.files();
  for (const auto &o : others) EXPECT_TRUE(std::ranges::contains(files, o)) << o;
  EXPECT_FALSE(std::ranges::contains(files, "hd-20200101-000000.000.mp4")) << "the oldest";
  EXPECT_TRUE(std::ranges::contains(files, "hd-20200102-000000.000-2.mp4"));
  EXPECT_EQ(files.size(), others.size() + 2);
}

/// A picture that says it was taken at another time than now.
void take_at(Live &live, int n, std::chrono::system_clock::time_point taken) {
  const auto p = std::make_shared<video::Packet>();
  p->key = n % 10 == 0;
  p->taken = video::Frame::Clock::now();
  const Bytes picture = h264(p->key, static_cast<uint8_t>(n % 100 + 10), 1000);
  p->bytes.assign(video::LiveMessage::kHeader, 0);
  p->bytes[0] = 'Q', p->bytes[1] = 'V';
  p->bytes[2] = static_cast<uint8_t>(Codec::H264);
  p->bytes[3] = p->key ? 1 : 0;
  const auto us = std::chrono::duration_cast<microseconds>(taken.time_since_epoch()).count();
  for (std::size_t i = 0; i < 8; ++i) p->bytes[16 + i] = static_cast<uint8_t>(static_cast<uint64_t>(us) >> (8 * i));
  p->bytes[25] = 1280 >> 8, p->bytes[26] = 720 & 255, p->bytes[27] = 720 >> 8;
  p->bytes.insert(p->bytes.end(), picture.begin(), picture.end());
  live.pass_on(0, p);
}

// Somebody sets the clock back by an hour and later two hours ahead. The film goes on as if nothing had been.
TEST(VideoRecorder, TheClockIsSet) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  std::vector<video::Recording> told;
  video::Recorder r(live, threads, {.directory = d.path, .always = true, .piece = 30min, .on_file = [&](const video::Recording &x) { told.push_back(x); }});
  int n = 0;
  std::chrono::steady_clock::duration took{};
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    const auto begin = std::chrono::steady_clock::now();
    for (const auto moved : {0h, -1h, 1h})
      for (int i = 0; i < 60; ++i, ++n) {
        take_at(live, n, std::chrono::system_clock::now() + moved);
        co_await sleep(5);
      }
    took = std::chrono::steady_clock::now() - begin;
    co_await sleep(20);
  });
  ASSERT_EQ(told.size(), 1U);
  EXPECT_EQ(told[0].pictures, 180U);
  EXPECT_GE(told[0].length, took - 200ms);
  EXPECT_LE(told[0].length, took + 200ms);
  expect_gapless(samples_of(load(told[0].path)));
}

// A board without a battery begins in the past, or the clock goes back: by their names the new files are the oldest then.
TEST(VideoRecorder, DeletesByWhatIsOldNotByTheClock) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  std::vector<std::string> told;
  video::Recorder r(live, threads, {.directory = d.path, .always = true, .piece = 1s, .most_bytes = 450'000, .on_file = [&](const video::Recording &x) { told.push_back(x.path.substr(d.path.size() + 1)); }});
  int n = 0;
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    const auto begin = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - begin < 4500ms || n < 700) { // and more than fits, also on a busy machine
      const auto moved = std::chrono::steady_clock::now() - begin > 1500ms ? -24h * 365 : 0h;
      take_at(live, n++, std::chrono::system_clock::now() + moved);
      co_await sleep(5);
    }
  });
  ASSERT_GE(told.size(), 4U);
  const auto files = d.files();
  ASSERT_GE(files.size(), 2U);
  ASSERT_LT(files.size(), told.size());
  EXPECT_FALSE(std::ranges::contains(files, told[0])) << "the first";
  for (std::size_t i = told.size() - files.size(); i < told.size(); ++i) EXPECT_TRUE(std::ranges::contains(files, told[i])) << i;
}

TEST(VideoRecorder, ASlowDiskCostsPicturesNotMemory) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d.path, .always = true, .before = 0ms, .most_waiting = 100'000});
  Camera camera(live, 5);
  std::atomic<bool> go{false};
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    threads.submit([&] { go.wait(false); }); // the disk stands still
    for (int i = 0; i < 200; ++i) {
      camera.take(5000);
      if (i % 10 == 0) co_await sleep(2ms);
    }
    co_await sleep(20ms);
    EXPECT_LT(r.numbers().in_memory, 110'000U);
    EXPECT_GT(r.numbers().lost, 100U);
    go = true;
    go.notify_all();
    co_await sleep(50ms);
    for (int i = 0; i < 10; ++i) camera.take(5000);
    co_await sleep(20ms);
  });
  const auto files = d.files();
  ASSERT_EQ(files.size(), 1U);
  const auto all = samples_of(load(d.path + "/" + files[0]));
  EXPECT_EQ(all.size() + r.numbers().lost, 210U);
  for (std::size_t i = 1; i < all.size(); ++i)
    if (!all[i].key) EXPECT_EQ((all[i].data.back() + 100 - all[i - 1].data.back()) % 100, 1) << "after a gap there is a key";
}

/// What goes wrong is said, costs as little as possible, and the next key begins anew.
TEST(VideoRecorder, GoesOnAfterAnError) {
  const Directory d;
  Live live(kOne);
  OffloadPool threads(1);
  std::atomic<int> told{0};
  video::Recorder r(live, threads, {.directory = d.path, .always = true, .before = 0ms, .on_file = [&](const video::Recording &) {
                                      if (told++ == 0) throw std::runtime_error("the program's own mistake");
                                    }});
  const auto publish = [&](bool key, Bytes b) {
    const auto p = std::make_shared<video::Packet>();
    p->key = key;
    p->bytes = std::move(b);
    p->width = 1280;
    p->height = 720;
    p->taken = video::Frame::Clock::now();
    live.publish(0, p);
  };
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    publish(true, {0, 0, 1, 0x65, 1, 2, 3}); // a key that does not say how to decode it
    publish(true, h264(true, 10));
    publish(false, h264(false, 11));
    publish(false, {0, 0, 0, 1}); // no picture at all
    publish(false, h264(false, 12)); // needs the one before
    publish(true, h264(true, 13));
    publish(false, h264(false, 14));
    co_await sleep(50ms);
  });
  EXPECT_EQ(r.numbers().lost, 3U);
  EXPECT_EQ(r.numbers().files, 2U) << "nothing is left of the first one";
  EXPECT_EQ(told, 2);
  EXPECT_EQ(r.error(), std::errc::operation_canceled) << "of on_file";
  const auto files = d.files();
  ASSERT_EQ(files.size(), 2U);
  EXPECT_EQ(samples_of(load(d.path + "/" + files[0])).size() + samples_of(load(d.path + "/" + files[1])).size(), 4U);
}

TEST(VideoRecorder, TheDirectoryIsGone) {
  auto d = std::make_unique<Directory>();
  Live live(kOne);
  OffloadPool threads(1);
  video::Recorder r(live, threads, {.directory = d->path, .always = true, .before = 0ms});
  Camera camera(live, 5);
  with(r, [&]() -> Task<void> {
    co_await sleep(150ms);
    d.reset();
    for (int i = 0; i < 20; ++i) camera.take(); // enough to be given to the thread
    for (int i = 0; i < 5000 && r.numbers().lost == 0; ++i) co_await sleep(1ms);
  });
  EXPECT_EQ(r.error(), std::errc::no_such_file_or_directory);
  EXPECT_GE(r.numbers().lost, 1U);
  EXPECT_EQ(r.numbers().files, 0U);
}

TEST(VideoRecorder, NoSuchProfileOrDirectory) {
  Live live(kOne);
  OffloadPool threads(1);
  const Directory d;
  std::ofstream(d.path + "/file") << "x";
  for (const auto &o : {video::RecorderOptions{.directory = d.path, .profile = "none"}, video::RecorderOptions{.directory = d.path + "/file"}}) {
    video::Recorder r(live, threads, o);
    Dispatcher loop(1);
    std::optional<Result<void>> end;
    loop.spawn([](video::Recorder &x, std::optional<Result<void>> &e, Dispatcher &dd) -> Task<void> {
      e = co_await x.run();
      dd.stop();
    }(r, end, loop));
    loop.run();
    EXPECT_FALSE(end->has_value());
  }
}

// ─── Letters ──────────────────────────────────────────────────────────────────

TEST(VideoText, WhereItSaysItIs) {
  for (const auto pixels : {video::Pixels::Gray, video::Pixels::Nv12, video::Pixels::I420, video::Pixels::Rgb, video::Pixels::Bgra}) {
    auto f = video::picture({.width = 64, .height = 48, .pixels = pixels}, 90);
    f.full_range = true;
    ASSERT_TRUE(video::draw_text(f, 4, 6, "Hi\nI", {.size = 1}));
    const auto [w, h] = video::text_size("Hi\nI", 1);
    EXPECT_EQ(w, 13U);
    EXPECT_EQ(h, 17U);
    const auto each = pixels == video::Pixels::Rgb ? 3U : pixels == video::Pixels::Bgra ? 4U : 1U;
    const auto at = [&](uint32_t x, uint32_t y) { return int{f.plane(0).row(y)[x * each]}; };
    for (uint32_t y = 0; y < 48; ++y)
      for (uint32_t x = 0; x < 64; ++x)
        if (x < 4 || x >= 4 + w || y < 6 || y >= 6 + h) ASSERT_EQ(at(x, y), 90) << x << ' ' << y;
    EXPECT_EQ(at(4, 6), 0);
    for (uint32_t y = 7; y < 14; ++y) { // the H
      EXPECT_GE(at(5, y), 254);
      EXPECT_GE(at(9, y), 254);
      EXPECT_EQ(at(7, y) > 200, y == 10);
    }
  }
}

TEST(VideoText, AnywhereAndAnything) {
  auto f = video::picture({.width = 32, .height = 32, .pixels = video::Pixels::Nv12}, 90);
  std::string all;
  for (int c = 0; c < 256; ++c) all += static_cast<char>(c);
  for (const uint32_t x : {0U, 31U, 32U, 5000U, UINT32_MAX})
    for (const uint32_t size : {0U, 1U, 7U, UINT32_MAX}) EXPECT_TRUE(video::draw_text(f, x, x, all, {.size = size, .behind = std::nullopt}));
  const auto shared = f;
  EXPECT_EQ(video::draw_text(f, 0, 0, "x").error(), std::errc::operation_not_permitted);
  EXPECT_EQ(video::text_size("").at(0), 0U);
}
