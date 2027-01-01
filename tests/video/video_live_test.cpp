// Live pictures in several qualities: who gets which, how much of it, and across processes.

#include "test.hpp"

#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/cancel.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/video/live.hpp>
#include <qbuem/video/shared_live.hpp>
#include <qbuem/video/testing.hpp>

#include <algorithm>
#include <csignal>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace qbuem;
using namespace std::chrono_literals;
using video::Codec;
using video::Frame;
using video::Live;
using video::Pixels;
using video::Profile;

namespace {

template <typename F>
void in_reactor(F f) {
  Dispatcher d(1);
  bool finished = false;
  d.spawn([](F &body, Dispatcher &dispatcher, bool &done) -> Task<void> {
    co_await body();
    done = true;
    dispatcher.stop();
  }(f, d, finished));
  d.run();
  EXPECT_TRUE(finished);
}

const std::vector<Profile> kThree{{.name = "high", .codec = Codec::H264, .height = 1080, .kbps = 4000, .most_viewers = 2},
                                  {.name = "mid", .codec = Codec::H264, .height = 720, .kbps = 2000},
                                  {.name = "low", .codec = Codec::H264, .height = 360, .kbps = 500},
                                  {.name = "still", .codec = Codec::Jpeg, .height = 480, .kbps = 3000}};

/// Something compressed.
void put(Live &live, std::size_t profile, bool key, uint8_t value = 7, std::size_t size = 100) {
  const auto p = std::make_shared<video::Packet>();
  p->bytes.assign(size, value);
  p->key = key;
  p->taken = Frame::Clock::now();
  p->width = 1920;
  p->height = 1080;
  live.publish(profile, p);
}
std::string name_of(const Live &live, const Live::Viewer &v) { return live.profiles().at(v.profile()).name; }

/// An encoder whose pictures tell what it has been asked for.
class FakeEncoder final : public video::Encoder {
public:
  struct Log {
    std::mutex mutex;
    std::vector<video::Format> formats;
    std::vector<double> kbps;
    int keys = 0;
  };
  explicit FakeEncoder(std::shared_ptr<Log> log) : log_(std::move(log)) { controls_.add({.name = "kbps", .max = 1e9}, kbps_).add({.name = "fps", .max = 1e9}, fps_); }
  [[nodiscard]] std::string_view media_type() const noexcept override { return "video/fake"; }
  void want_key() noexcept override { key_ = true; }
  Result<void> encode(const Frame &f, video::Packet &out) override {
    out.key = std::exchange(key_, false);
    out.bytes.assign(static_cast<std::size_t>(kbps_ * 1000 / 8 / 30), 1);
    const std::scoped_lock lock(log_->mutex);
    log_->formats.push_back(f.format());
    log_->kbps.push_back(kbps_);
    log_->keys += out.key ? 1 : 0;
    return {};
  }
  video::Controls &controls() override { return controls_; }

private:
  std::shared_ptr<Log> log_;
  std::atomic<double> kbps_{0};
  std::atomic<double> fps_{0};
  video::ControlSet controls_;
  bool key_ = true;
};

} // namespace

// ─── Ladder ───────────────────────────────────────────────────────────────────

TEST(VideoLadder, DownAtOnceUpWithPatience) {
  using Ladder = video::Ladder;
  Ladder l(3, 0);
  Ladder::TimePoint t{1h};
  EXPECT_EQ(l.update(t, false), 0U);
  EXPECT_EQ(l.update(t += 100ms, true), 1U) << "believed at once";
  EXPECT_EQ(l.update(t += 100ms, true), 1U) << "that must have its effect first";
  EXPECT_EQ(l.update(t += 2s, true), 2U);
  EXPECT_EQ(l.update(t += 5s, true), 2U) << "there is nothing below";
  EXPECT_EQ(l.update(t += 9900ms, false), 2U);
  EXPECT_EQ(l.update(t += 200ms, false), 1U) << "ten seconds without trouble";
  EXPECT_EQ(l.update(t += 3s, true), 2U) << "that was too much";
  EXPECT_EQ(l.update(t += 11s, false), 2U) << "so it waits longer now";
  EXPECT_EQ(l.update(t += 9s, false), 1U);
  EXPECT_EQ(l.update(t += 10s, false), 0U) << "it held, so the patience is as in the beginning";
}

TEST(VideoLadder, DoesNotSwingForEver) {
  video::Ladder l(2, 0);
  video::Ladder::TimePoint t{1h};
  int changes = 0;
  std::size_t at = 0;
  for (int i = 0; i < 36'000; ++i) { // an hour with a connection that can take 1, and never 0
    const std::size_t now = l.update(t += 100ms, at == 0);
    changes += now != at ? 1 : 0;
    at = now;
  }
  EXPECT_LE(changes, 56) << "a try every 160 s at last";
  EXPECT_GE(changes, 30);
}

// ─── Who gets what ────────────────────────────────────────────────────────────

TEST(VideoLive, ProfilesThatMakeNoSense) {
  EXPECT_THROW(Live({}), std::invalid_argument);
  EXPECT_THROW(Live({{.name = "a"}, {.name = "a"}}), std::invalid_argument);
  EXPECT_THROW(Live({{.name = "auto"}}), std::invalid_argument);
  EXPECT_THROW(Live({{.name = "a.b"}}), std::invalid_argument);
  EXPECT_THROW(Live(std::vector<Profile>(17)), std::invalid_argument);
  EXPECT_FALSE(video::usual_profiles().empty());
  const Live usual(video::usual_profiles());
}

TEST(VideoLive, ProfilesFromText) {
  const auto p = video::profile_of("name=hd codec=h265  height=1080 fps=25 kbps=3000 most_viewers=50 quality=60 encoder=hevc_nvenc");
  ASSERT_TRUE(p);
  EXPECT_EQ(p->name, "hd");
  EXPECT_EQ(p->codec, Codec::H265);
  EXPECT_EQ(p->height, 1080U);
  EXPECT_EQ(p->fps, 25);
  EXPECT_EQ(p->kbps, 3000);
  EXPECT_EQ(p->most_viewers, 50U);
  EXPECT_EQ(p->quality, 60);
  EXPECT_EQ(p->encoder, "hevc_nvenc");
  for (const char *bad : {"", "codec=h264", "name=a codec=h266", "name=a height=-1", "name=a height=1x", "name=a fps=nan", "name=a sound=1", "name=a x", "name=a fps="})
    EXPECT_FALSE(video::profile_of(bad)) << bad;
  EXPECT_FALSE(video::make_encoder(Codec::H264, {.name = "none"}));
  EXPECT_FALSE(video::make_encoder(Codec::Jpeg, {.name = "none"}));
}

TEST(VideoLive, JoinChoosesWhatFits) {
  Live live(kThree);
  const auto joined = [&](const video::JoinOptions &o) {
    const auto v = live.join(o);
    return v ? name_of(live, *v) : v.error().message();
  };
  EXPECT_EQ(joined({}), "high");
  EXPECT_EQ(joined({.height = 700}), "mid") << "the smallest that has enough";
  EXPECT_EQ(joined({.height = 100}), "low");
  EXPECT_EQ(joined({.height = 4000}), "high");
  EXPECT_EQ(joined({.codecs = {Codec::Jpeg}}), "still");
  EXPECT_EQ(joined({.profile = "low"}), "low");
  EXPECT_EQ(live.join({.profile = "none"}).error(), std::errc::no_such_file_or_directory);
  EXPECT_EQ(live.join({.codecs = {Codec::Av1}}).error(), std::errc::not_supported);
  EXPECT_EQ(live.viewers(), 0U) << "all have left";
  live.close();
  EXPECT_EQ(live.join().error(), std::errc::operation_canceled);
}

TEST(VideoLive, EachProfileHasItsLimit) {
  Live live(kThree);
  std::vector<Live::Viewer> all;
  for (int i = 0; i < 3; ++i) all.push_back(std::move(*live.join()));
  EXPECT_EQ(name_of(live, all[1]), "high");
  EXPECT_EQ(name_of(live, all[2]), "mid") << "there is room for two";
  EXPECT_EQ(live.join({.profile = "high"}).error(), std::errc::device_or_resource_busy);
  EXPECT_EQ(live.refused(), 1U);
  EXPECT_EQ(all[2].choose("high").error(), std::errc::device_or_resource_busy);
  EXPECT_EQ(name_of(live, all[2]), "mid") << "still there";
  all.erase(all.begin());
  EXPECT_TRUE(live.join({.profile = "high"}));
  EXPECT_TRUE(live.controls().set("high.most_viewers", 0));
  EXPECT_FALSE(live.join({.profile = "high"}));
}

TEST(VideoLive, TheWholeBandwidthHasALimit) {
  Live live(kThree, {.most_mbps = 3});
  std::vector<Live::Viewer> all;
  all.push_back(std::move(*live.join()));
  EXPECT_EQ(name_of(live, all[0]), "high");
  EXPECT_DOUBLE_EQ(live.squeezed(), 0.75) << "4 wanted, 3 there";
  all.push_back(std::move(*live.join()));
  EXPECT_EQ(name_of(live, all[1]), "mid") << "8 would be too much even at a half";
  EXPECT_DOUBLE_EQ(live.squeezed(), 0.5);
  EXPECT_FALSE(live.join());
  EXPECT_TRUE(all[0].choose("low")) << "less is always possible";
  EXPECT_TRUE(live.controls().set("all.most_mbps", 0));
  EXPECT_DOUBLE_EQ(live.squeezed(), 1);
  EXPECT_TRUE(live.join());
}

TEST(VideoLive, MessagesTellWhatThePlayerNeeds) {
  Live live(kThree);
  auto v = *live.join({.profile = "mid"});
  EXPECT_TRUE(live.is_wanted(1));
  EXPECT_FALSE(live.is_wanted(0));
  EXPECT_TRUE(live.take_key_wish(1));
  EXPECT_FALSE(live.take_key_wish(1));
  put(live, 1, false); // means nothing to who has just come
  put(live, 1, true, 9);
  in_reactor([&]() -> Task<void> {
    auto next = v.next();
    const auto m = co_await next;
    EXPECT_TRUE(m && m->key());
    EXPECT_EQ(m->profile(), 1U);
    EXPECT_EQ(m->codec(), Codec::H264);
    EXPECT_EQ(m->number(), 2U);
    const auto b = m->bytes();
    EXPECT_EQ(b.size(), 128U);
    EXPECT_EQ(m->width(), 1920U);
    EXPECT_EQ(m->height(), 1080U);
    EXPECT_EQ((std::vector<uint8_t>(b.begin() + 24, b.begin() + 28)), (std::vector<uint8_t>{0x80, 0x07, 0x38, 0x04}));
    EXPECT_EQ((std::vector<uint8_t>(b.begin(), b.begin() + 16)), (std::vector<uint8_t>{'Q', 'V', 1, 1, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0}));
    uint64_t taken = 0;
    for (int i = 7; i >= 0; --i) taken = taken << 8 | b[16 + static_cast<std::size_t>(i)];
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    EXPECT_LT(std::abs(now - static_cast<int64_t>(taken)), 5'000'000);
    EXPECT_EQ(m->picture()[0], 9);
    EXPECT_EQ(v.missed(), 0U) << "what was before the first key is not missed";
    live.close();
    auto end = v.next();
    EXPECT_FALSE(co_await end);
  });
}

TEST(VideoLive, SlowOnesGoDownAndUpAgain) {
  const auto time = std::make_shared<video::ManualClock>();
  Live live(kThree, {.time = time});
  auto v = *live.join({.acknowledges = true});
  in_reactor([&]() -> Task<void> {
    const auto both = [&](bool key) {
      for (std::size_t i = 0; i < 3; ++i)
        if (live.is_wanted(i)) put(live, i, key || live.take_key_wish(i));
    };
    // `trip`: how long an answer takes.
    const auto play = [&](int pictures, std::chrono::milliseconds trip) -> Task<void> {
      for (int i = 0; i < pictures; ++i) {
        both(false);
        auto next = v.next();
        const auto m = co_await with_timeout(std::move(next), 500ms);
        time->advance(trip);
        if (m && *m) v.acknowledge((*m)->number());
        if (trip < 33ms) time->advance(33ms - trip);
      }
    };
    both(true);
    auto fast = play(30, 20ms);
    co_await fast;
    EXPECT_EQ(name_of(live, v), "high");
    EXPECT_EQ(v.round_trip(), 20ms);
    // The network is stuck: nothing is answered.
    std::vector<uint64_t> later;
    for (int i = 0; i < 40; ++i) {
      both(false);
      auto next = v.next();
      const auto m = co_await with_timeout(std::move(next), 5ms);
      if (m && *m) later.push_back((*m)->number());
      time->advance(33ms);
    }
    EXPECT_LE(later.size(), 14U) << "no more is sent than 0.4 s hold";
    EXPECT_GT(v.missed(), 10U);
    for (const uint64_t n : later) v.acknowledge(n);
    auto after = play(10, 20ms);
    co_await after;
    EXPECT_EQ(name_of(live, v), "mid");
    auto calm = play(400, 20ms);
    co_await calm;
    EXPECT_EQ(name_of(live, v), "high") << "after ten seconds without trouble";
    EXPECT_EQ(live.viewers(), 1U);
  });
}

// The key of the other profile comes while the connection is still full.
TEST(VideoLive, BeginsWithAKeyAlsoWhenLate) {
  const auto time = std::make_shared<video::ManualClock>();
  Live live(kThree, {.time = time});
  auto v = *live.join({.profile = "mid", .acknowledges = true});
  in_reactor([&]() -> Task<void> {
    put(live, 1, true);
    auto first = v.next();
    const auto m = co_await first;
    EXPECT_TRUE(m);
    EXPECT_TRUE(v.choose("low"));
    time->advance(600ms); // it is late now
    for (int i = 0; i < 12; ++i) { // more than can wait
      put(live, 2, i == 0);
      auto next = v.next();
      EXPECT_FALSE(co_await with_timeout(std::move(next), 20ms));
    }
    EXPECT_TRUE(live.take_key_wish(2)) << "the first key was lost";
    v.acknowledge(m->number());
    put(live, 2, false);
    put(live, 2, true);
    put(live, 2, false);
    auto after = v.next();
    const auto k = co_await after;
    EXPECT_TRUE(k && k->key() && k->profile() == 2);
  });
}

TEST(VideoLive, WhoNeverAnswersHasGone) {
  const auto time = std::make_shared<video::ManualClock>();
  Live live(kThree, {.time = time});
  auto v = *live.join({.profile = "low", .acknowledges = true});
  in_reactor([&]() -> Task<void> {
    put(live, 2, true);
    auto first = v.next();
    EXPECT_TRUE(co_await first);
    time->advance(9s);
    auto second = v.next();
    EXPECT_FALSE(co_await with_timeout(std::move(second), 250ms)) << "it still waits";
    time->advance(1100ms);
    auto third = v.next();
    const auto end = co_await with_timeout(std::move(third), 2s);
    EXPECT_TRUE(end && !*end);
  });
}

TEST(VideoLive, AProfileThatIsSwitchedOff) {
  Live live(kThree);
  auto automatic = *live.join();
  auto fixed = *live.join({.profile = "high"});
  in_reactor([&]() -> Task<void> {
    EXPECT_TRUE(live.controls().set("high.on", 0));
    auto end = fixed.next();
    EXPECT_FALSE(co_await end) << "it wanted nothing else";
    std::thread t([&] {
      while (!live.take_key_wish(1)) std::this_thread::sleep_for(1ms); // it is counted a little before it listens
      put(live, 1, true);
    });
    auto next = automatic.next();
    const auto m = co_await next;
    t.join();
    EXPECT_TRUE(m);
    if (m) EXPECT_EQ(m->profile(), 1U);
    EXPECT_FALSE(live.join({.profile = "high"}));
  });
}

TEST(VideoLive, NobodyFillsTheNextOne) {
  const auto time = std::make_shared<video::ManualClock>();
  Live live(kThree, {.time = time});
  auto fixed = *live.join({.profile = "mid"});
  EXPECT_TRUE(fixed.choose("low"));
  EXPECT_TRUE(fixed.choose("mid")) << "back, before it has gone";
  auto automatic = *live.join();
  in_reactor([&]() -> Task<void> {
    put(live, 1, true);
    auto still = fixed.next();
    EXPECT_EQ((co_await still)->profile(), 1U);
    EXPECT_TRUE(live.controls().set("high.on", 0));
    std::jthread later([&] {
      std::this_thread::sleep_for(50ms);
      time->advance(6s);
    });
    auto end = automatic.next();
    EXPECT_FALSE(co_await end) << "it cannot stay where it is, and the other one gives nothing";
    EXPECT_TRUE(automatic.is_over());
  });
}

TEST(VideoLive, ViewersMayLiveLonger) {
  std::optional<Live::Viewer> v;
  {
    Live live(kThree);
    v = std::move(*live.join());
  }
  in_reactor([&]() -> Task<void> {
    auto next = v->next();
    EXPECT_FALSE(co_await next);
  });
}

TEST(VideoLive, ManyThreadsComeAndGo) {
  Live live(kThree, {.most_mbps = 50});
  std::atomic<bool> stop{false};
  std::thread camera([&] {
    for (int i = 0; !stop; ++i) {
      for (std::size_t p = 0; p < 4; ++p)
        if (live.is_wanted(p)) put(live, p, live.take_key_wish(p) || i % 30 == 0, 1, 500);
      std::this_thread::sleep_for(200us);
    }
  });
  std::thread hand([&] {
    for (int i = 0; !stop; ++i) {
      (void)live.controls().set("mid.on", i % 3 == 0 ? 0 : 1);
      (void)live.controls().set("all.most_mbps", i % 2 == 0 ? 5 : 50);
      (void)live.json();
      std::this_thread::sleep_for(1ms);
    }
  });
  std::vector<std::thread> people;
  std::atomic<int> got{0};
  for (int t = 0; t < 4; ++t)
    people.emplace_back([&, t] {
      in_reactor([&, t]() -> Task<void> {
        for (int i = 0; i < 40; ++i) {
          auto v = live.join({.codecs = (i + t) % 4 != 0 ? std::vector<Codec>{} : std::vector{Codec::Jpeg}, .acknowledges = i % 2 == 0});
          if (!v) continue;
          for (int k = 0; k < 10; ++k) {
            auto next = v->next();
            const auto m = co_await with_timeout(std::move(next), 300ms);
            if (!m || !*m) break;
            v->acknowledge((*m)->number());
            ++got;
          }
        }
      });
    });
  for (auto &p : people) p.join();
  stop = true;
  camera.join();
  hand.join();
  EXPECT_GT(got, 300);
  EXPECT_EQ(live.viewers(), 0U);
}

// ─── Codecs ───────────────────────────────────────────────────────────────────

TEST(VideoCodec, WhatBrowsersCallIt) {
  using video::codec_text;
  EXPECT_EQ(codec_text(Codec::H264, std::vector<uint8_t>{0, 0, 0, 1, 9, 16, 0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 1}), "avc1.640028");
  // The SPS of H.265 Main, level 3.1, with a byte in between that only keeps start codes apart.
  EXPECT_EQ(codec_text(Codec::H265, std::vector<uint8_t>{0, 0, 0, 1, 0x42, 1, 1, 1, 0x60, 0, 0, 3, 0, 0xB0, 0, 0, 3, 0, 0, 3, 0, 0x5D, 0xA0}), "hev1.1.6.L93.B0");
  EXPECT_EQ(codec_text(Codec::Vp8, {}), "vp8");
  EXPECT_EQ(codec_text(Codec::Vp9, std::vector<uint8_t>{0x82}), "vp09.00.41.08");
  EXPECT_EQ(codec_text(Codec::Av1, std::vector<uint8_t>{0x12, 0, 0x0A, 1, 0}), "av01.0.08M.08");
  EXPECT_EQ(codec_text(Codec::Jpeg, {}), "jpeg");
  for (const Codec c : {Codec::H264, Codec::H265, Codec::Vp9, Codec::Av1}) {
    EXPECT_EQ(codec_text(c, {}), "");
    std::vector<uint8_t> junk;
    for (int i = 0; i < 300; ++i) {
      junk.push_back(static_cast<uint8_t>(i % 7 < 3 ? 0 : i % 7 == 3 ? 1 : 0x67 + i));
      (void)codec_text(c, junk);
    }
  }
  for (const Codec c : {Codec::Jpeg, Codec::H264, Codec::H265, Codec::Vp8, Codec::Vp9, Codec::Av1}) EXPECT_EQ(video::codec_of(video::name_of(c)), c);
  EXPECT_FALSE(video::codec_of("h266"));
}

TEST(VideoCodec, OnesOfYourOwn) {
  EXPECT_TRUE(video::can_encode(Codec::Jpeg));
  EXPECT_FALSE(video::can_encode(Codec::Vp8));
  EXPECT_EQ(video::usual_profiles(Codec::Vp8).size(), 1U) << "only JPEG";
  const auto log = std::make_shared<FakeEncoder::Log>();
  video::add_encoder(Codec::Vp8, [log](const video::EncoderOptions &) -> Result<std::unique_ptr<video::Encoder>> { return std::make_unique<FakeEncoder>(log); });
  video::add_encoder(Codec::Vp8, [](const video::EncoderOptions &) { return Result<std::unique_ptr<video::Encoder>>(std::unexpected(std::make_error_code(std::errc::not_supported))); });
  EXPECT_TRUE(video::can_encode(Codec::Vp8)) << "the next one is asked";
  EXPECT_EQ(video::usual_profiles(Codec::Vp8).size(), 4U);
}

// The first profile that the player can do says which codec it is.
TEST(VideoLive, SeveralCodecs) {
  Live live({{.name = "new", .codec = Codec::Av1, .height = 720}, {.name = "new_low", .codec = Codec::Av1, .height = 360}, {.name = "old", .codec = Codec::H264, .height = 1080}});
  const auto joined = [&](std::vector<Codec> codecs) { return name_of(live, *live.join({.codecs = std::move(codecs)})); };
  EXPECT_EQ(joined({}), "new");
  EXPECT_EQ(joined({Codec::H264, Codec::Av1}), "new");
  EXPECT_EQ(joined({Codec::Jpeg, Codec::H264}), "old");
  EXPECT_TRUE(live.controls().set("new.on", 0));
  EXPECT_EQ(joined({}), "new_low");
  EXPECT_TRUE(live.controls().set("new_low.on", 0));
  EXPECT_EQ(joined({}), "old");
}

// ─── The encoder ──────────────────────────────────────────────────────────────

TEST(VideoLiveEncoder, OnlyWhatIsLookedAt) {
  const auto log = std::make_shared<FakeEncoder::Log>();
  OffloadPool threads(2);
  Live live({{.name = "big", .codec = Codec::H264, .height = 48, .kbps = 1000},
             {.name = "small", .codec = Codec::H264, .height = 24, .fps = 10, .kbps = 100},
             {.name = "huge", .codec = Codec::H264, .height = 4000, .kbps = 100}});
  video::LiveEncoder encoder(live, threads, [&](const Profile &) -> Result<std::unique_ptr<video::Encoder>> { return std::make_unique<FakeEncoder>(log); });
  const auto feed = [&](int n) {
    static uint64_t number = 0;
    for (int i = 0; i < n; ++i) {
      Frame f = video::picture({.width = 64, .height = 48, .pixels = Pixels::Nv12}, 100, number);
      f.taken = Frame::Clock::time_point(1h + number++ * 33'333us);
      const auto before = [&] {
        uint64_t all = 0;
        for (std::size_t p = 0; p < 3; ++p) all += live.numbers(p).skipped;
        return all;
      }();
      EXPECT_TRUE(encoder(f));
      (void)before;
      std::this_thread::sleep_for(2ms);
    }
    std::this_thread::sleep_for(20ms);
  };
  feed(5);
  EXPECT_TRUE(log->formats.empty()) << "nobody looks";
  {
    const auto a = live.join({.profile = "small"});
    feed(30); // a second
    const std::scoped_lock lock(log->mutex);
    EXPECT_GE(log->formats.size(), 8U);
    EXPECT_LE(log->formats.size(), 11U) << "10 a second";
    EXPECT_EQ(log->formats[0], (video::Format{.width = 32, .height = 24, .pixels = Pixels::Nv12}));
    EXPECT_EQ(log->kbps[0], 100);
    log->formats.clear();
    log->keys = 0;
  }
  {
    std::vector<Live::Viewer> many;
    for (int i = 0; i < 30; ++i) {
      many.push_back(std::move(*live.join({.profile = "huge"}))); // one with each picture
      feed(1);
    }
    const std::scoped_lock lock(log->mutex);
    EXPECT_EQ(log->formats[0].height, 48U) << "not larger than it is";
    EXPECT_LE(log->keys, 4) << "they share the keys";
    EXPECT_GE(log->keys, 2);
  }
  EXPECT_FALSE(encoder.error());
}

TEST(VideoLiveEncoder, SqueezedAndBroken) {
  const auto log = std::make_shared<FakeEncoder::Log>();
  OffloadPool threads(1);
  Live live({{.name = "a", .codec = Codec::H264, .kbps = 1000}, {.name = "b", .codec = Codec::H264, .kbps = 1000}}, {.most_mbps = 1.6});
  video::LiveEncoder encoder(live, threads, [&](const Profile &p) -> Result<std::unique_ptr<video::Encoder>> {
    if (p.name == "b") return std::unexpected(std::make_error_code(std::errc::not_supported));
    return std::make_unique<FakeEncoder>(log);
  });
  const auto a = live.join({.profile = "a"});
  const auto b = live.join({.profile = "b"});
  for (int i = 0; i < 2000 && (log->mutex.lock(), log->kbps.empty() ? (log->mutex.unlock(), true) : (log->mutex.unlock(), false)); ++i) {
    encoder(video::picture({.width = 64, .height = 48, .pixels = Pixels::Nv12}));
    std::this_thread::sleep_for(1ms);
  }
  for (int i = 0; i < 1000 && !encoder.error(); ++i) std::this_thread::sleep_for(1ms);
  const std::scoped_lock lock(log->mutex);
  ASSERT_FALSE(log->kbps.empty());
  EXPECT_DOUBLE_EQ(log->kbps[0], 800) << "0.8 of it";
  EXPECT_EQ(encoder.error(), std::errc::not_supported);
}

TEST(VideoLiveEncoder, SlowAndThenBroken) {
  struct Slow final : video::Encoder {
    std::atomic<bool> hold{true};
    std::atomic<bool> fail{true};
    std::atomic<int> begun{0};
    std::atomic<int> keys{0};
    video::ControlSet none;
    [[nodiscard]] std::string_view media_type() const noexcept override { return "video/slow"; }
    void want_key() noexcept override { ++keys; }
    Result<void> encode(const Frame &, video::Packet &out) override {
      ++begun;
      while (hold) std::this_thread::sleep_for(100us);
      if (fail) return std::unexpected(std::make_error_code(std::errc::io_error));
      out.bytes = {1};
      out.key = true;
      return {};
    }
    video::Controls &controls() override { return none; }
  };
  std::atomic<Slow *> made{nullptr}; // by a thread of the pool
  OffloadPool threads(1);
  Live live({{.name = "a", .codec = Codec::H264, .kbps = 1000}});
  video::LiveEncoder encoder(live, threads, [&](const Profile &) -> Result<std::unique_ptr<video::Encoder>> {
    auto e = std::make_unique<Slow>();
    made = e.get();
    return e;
  });
  const auto v = live.join();
  auto taken = Frame::Clock::now();
  const auto feed = [&] {
    Frame f = video::picture({.width = 64, .height = 48, .pixels = Pixels::Nv12});
    f.taken = taken += 1s;
    encoder(f);
  };
  feed();
  feed();
  EXPECT_EQ(live.numbers(0).skipped, 1U) << "the first is still at work";
  while (threads.queued() > 0) std::this_thread::sleep_for(1ms);
  for (int i = 0; i < 5000 && made == nullptr; ++i) std::this_thread::sleep_for(1ms);
  Slow *const slow = made;
  ASSERT_NE(slow, nullptr);
  slow->hold = false;
  for (int i = 0; i < 5000 && !encoder.error(); ++i) std::this_thread::sleep_for(1ms);
  EXPECT_EQ(encoder.error(), std::errc::io_error);
  EXPECT_EQ(slow->keys, 1);
  slow->fail = false;
  while (slow->begun < 2) {
    feed();
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_EQ(slow->keys, 2) << "the key was lost with the first";
}

TEST(VideoLiveEncoder, JpegFromEnd) {
  OffloadPool threads(1);
  Live live({{.name = "m", .codec = Codec::Jpeg, .height = 120}});
  video::LiveEncoder encoder(live, threads);
  auto v = *live.join();
  in_reactor([&]() -> Task<void> {
    Frame in = video::picture({.width = 320, .height = 240, .pixels = Pixels::Nv12});
    video::draw_pattern(in, 3);
    encoder(in);
    auto next = v.next();
    const auto m = co_await next;
    EXPECT_TRUE(m);
    if (!m) co_return;
    EXPECT_EQ(video::jpeg_format(m->picture())->width, 160U);
    EXPECT_EQ(video::jpeg_format(m->picture())->height, 120U);
  });
}

// ─── Across processes ─────────────────────────────────────────────────────────

namespace {
struct SharedName {
  std::string name;
  explicit SharedName(const std::string &more = "") : name("vl" + std::to_string(::getpid()) + more) { clean(); }
  ~SharedName() { clean(); }
  SharedName(const SharedName &) = delete;
  SharedName &operator=(const SharedName &) = delete;
  void clean() const {
    for (const char *p : {"ql.", "qp.", "qw."}) (void)shm::SHMSegment::unlink(p + name);
  }
};
const std::vector<Profile> kTwo{{.name = "big", .codec = Codec::H264, .height = 720}, {.name = "small", .codec = Codec::H264, .height = 360}};

/// Publishes what is wanted, until it is told to stop.
Task<void> camera(Live &live, std::atomic<bool> &stop) {
  for (int i = 0; !stop; ++i) {
    for (std::size_t p = 0; p < live.profiles().size(); ++p)
      if (live.is_wanted(p)) put(live, p, live.take_key_wish(p) || i % 100 == 0, static_cast<uint8_t>(p + 1), 1 + static_cast<std::size_t>(i % 5) * 3000);
    co_await sleep(1ms);
  }
}
} // namespace

TEST(VideoSharedLive, SeveralReceivers) {
  const SharedName n;
  EXPECT_EQ(video::SharedLive::open(n.name).error(), std::errc::no_such_file_or_directory);
  Live live(kTwo);
  auto out = video::SharedLiveOutput::create(n.name, live);
  ASSERT_TRUE(out) << out.error().message();
  EXPECT_FALSE(video::SharedLiveOutput::create(n.name, live));
  std::atomic<bool> stop{false};
  Dispatcher sender(1);
  sender.spawn(out->run());
  sender.spawn(camera(live, stop));
  std::thread t([&] { sender.run(); });

  std::vector<std::thread> others;
  for (int k = 0; k < 3; ++k)
    others.emplace_back([&, k] {
      auto in = video::SharedLive::open(n.name);
      EXPECT_TRUE(in);
      EXPECT_EQ(in->live().profiles().at(1).name, "small");
      Dispatcher d(1);
      Result<void> result;
      d.spawn([](video::SharedLive &all, int which, Dispatcher &disp, Result<void> &r) -> Task<void> {
        auto running = all.run();
        (void)running.start();
        {
          auto v = *all.live().join({.profile = which == 0 ? "big" : "small"});
          const auto lane = v.profile();
          for (int i = 0; i < 200; ++i) {
            auto next = v.next();
            const auto m = co_await with_timeout(std::move(next), 5s);
            EXPECT_TRUE(m && *m) << i;
            if (!m || !*m) break;
            const auto p = (*m)->picture();
            EXPECT_TRUE(std::ranges::all_of(p, [&](uint8_t b) { return b == lane + 1; }));
            EXPECT_EQ(p.size() % 3000, 1U) << "whole";
          }
        }
        all.stop();
        r = co_await running;
        disp.stop();
      }(*in, k, d, result));
      d.run();
      EXPECT_TRUE(result);
    });
  for (auto &o : others) o.join();
  EXPECT_EQ(live.viewers(), 0U) << "they are not viewers of this one";
  for (int i = 0; i < 4000 && (live.is_wanted(0) || live.is_wanted(1)); ++i) std::this_thread::sleep_for(1ms);
  EXPECT_FALSE(live.is_wanted(0) || live.is_wanted(1)) << "nobody looks any more";
  stop = true;
  out->stop();
  std::this_thread::sleep_for(20ms);
  sender.stop();
  t.join();
}

TEST(VideoSharedLive, TheSenderComesBack) {
  const SharedName n;
  // A process that is killed while it sends.
  std::array<int, 2> ready{};
  ASSERT_EQ(::pipe(ready.data()), 0);
  const pid_t child = ::fork();
  if (child == 0) {
    Live live(kTwo);
    auto out = video::SharedLiveOutput::create(n.name, live);
    (void)!::write(ready[1], out ? "y" : "n", 1);
    std::atomic<bool> stop{false};
    Dispatcher d(1);
    d.spawn(out->run());
    d.spawn(camera(live, stop));
    d.run();
    ::_exit(0);
  }
  char c = 'n';
  EXPECT_EQ(::read(ready[0], &c, 1), 1);
  ASSERT_EQ(c, 'y');
  auto in = video::SharedLive::open(n.name);
  ASSERT_TRUE(in) << in.error().message();
  in_reactor([&]() -> Task<void> {
    auto running = in->run();
    (void)running.start();
    auto v = *in->live().join();
    const auto see = [&](int pictures) -> Task<bool> {
      for (int i = 0; i < pictures; ++i) {
        auto next = v.next();
        const auto m = co_await with_timeout(std::move(next), 10s);
        if (!m || !*m) co_return false;
      }
      co_return true;
    };
    auto first = see(20);
    EXPECT_TRUE(co_await first);
    ::kill(child, SIGKILL);
    int status = 0;
    EXPECT_EQ(::waitpid(child, &status, 0), child);
    {
      Live live(kTwo);
      auto out = video::SharedLiveOutput::create(n.name, live);
      EXPECT_TRUE(out) << out.error().message();
      if (!out) co_return;
      std::atomic<bool> stop{false};
      auto listening = out->run();
      (void)listening.start();
      auto sending = camera(live, stop);
      (void)sending.start();
      auto second = see(300);
      EXPECT_TRUE(co_await second) << "goes on with the next one";
      stop = true;
      out->stop();
      co_await listening;
      co_await sending;
    }
    // One with other profiles ends it.
    Live other(kThree);
    const auto out = video::SharedLiveOutput::create(n.name, other);
    EXPECT_TRUE(out);
    EXPECT_EQ((co_await running).error(), std::errc::protocol_error);
    bool over = false; // what came before the end is still given
    for (int i = 0; i < 1000 && !over; ++i) {
      auto next = v.next();
      const auto m = co_await next;
      over = !m;
    }
    EXPECT_TRUE(over);
  });
  ::close(ready[0]);
  ::close(ready[1]);
}

TEST(VideoSharedLive, WhoIsTooSlowBeginsWithAKey) {
  const SharedName n;
  const SharedName other("b");
  Live live(kTwo);
  auto out = video::SharedLiveOutput::create(n.name, live, 200'000);
  ASSERT_TRUE(out);
  { // One takes the place of the other.
    auto second = video::SharedLiveOutput::create(other.name, live, 200'000);
    ASSERT_TRUE(second);
    *out = std::move(*second);
  }
  out = video::SharedLiveOutput::create(n.name, live, 200'000);
  ASSERT_TRUE(out);
  auto in = video::SharedLive::open(n.name);
  ASSERT_TRUE(in);
  *in = std::move(*video::SharedLive::open(n.name));
  in_reactor([&]() -> Task<void> {
    auto running = in->run();
    (void)running.start();
    auto v = *in->live().join({.profile = "big"});
    // Much more than there is room for, while this reactor is busy; what is left begins in the middle of a picture.
    for (uint8_t i = 0; i < 40; ++i) put(live, 0, i == 0, 1, 17'000);
    for (int i = 0; i < 2000 && in->lost() == 0; ++i) co_await sleep(1ms);
    EXPECT_GT(in->lost(), 0U);
    EXPECT_GT(in->live().numbers(0).viewers, 0U);
    // Those without a key are of no use, and it says so.
    put(live, 0, false);
    auto none = v.next();
    EXPECT_FALSE(co_await with_timeout(std::move(none), 50ms));
    // Nobody reads the wishes: they are kept until they can be sent.
    for (int i = 0; i < 300; ++i) {
      in->live().want_key(0);
      co_await sleep(11ms);
    }
    put(live, 0, true, 9);
    auto next = v.next();
    const auto m = co_await with_timeout(std::move(next), 5s);
    EXPECT_TRUE(m && *m);
    if (m && *m) EXPECT_EQ((*m)->picture().front(), 9);
    in->stop();
    EXPECT_TRUE(co_await running);
  });
}

/// The other process is not trusted either.
TEST(VideoSharedLive, ANameThatNoProfileCanHave) {
  const SharedName n;
  Live live(kTwo);
  const auto out = video::SharedLiveOutput::create(n.name, live);
  ASSERT_TRUE(out);
  ASSERT_TRUE(video::SharedLive::open(n.name));
  auto s = shm::SHMSegment::open("ql." + n.name);
  ASSERT_TRUE(s);
  const std::span<char> all(static_cast<char *>(s->base()), s->size());
  const auto name = std::ranges::search(all, std::string_view("small"));
  ASSERT_FALSE(name.empty());
  name.front() = '.';
  EXPECT_EQ(video::SharedLive::open(n.name).error(), std::errc::bad_message);
}

TEST(VideoSharedLive, MemoryOfSomebodyElse) {
  const SharedName n;
  auto s = shm::SHMSegment::create("ql." + n.name, 100'000);
  ASSERT_TRUE(s);
  std::memset(s->base(), 0xFF, 100'000);
  EXPECT_EQ(video::SharedLive::open(n.name).error(), std::errc::bad_message);
  n.clean();
  ASSERT_TRUE(shm::SHMSegment::create("ql." + n.name, 64)); // some systems make it larger
  EXPECT_EQ(video::SharedLive::open(n.name).error(), std::errc::bad_message);
}
