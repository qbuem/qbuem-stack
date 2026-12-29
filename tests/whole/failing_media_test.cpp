// The same as failing_system_test.cpp, for pictures and models: what the system refuses there is said, and it goes on.

#include "faults.hpp"

#include "../../src/video/internal.hpp"

#include <qbuem/accel/accel.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/dispatcher.hpp>
#include <qbuem/shm/shm_segment.hpp>
#include <qbuem/video/live.hpp>
#include <qbuem/video/record.hpp>
#include <qbuem/video/shared.hpp>
#include <qbuem/video/testing.hpp>
#ifdef __APPLE__
#include "../../src/video/pixel_buffer.hpp"
#endif

#include <filesystem>

using namespace qbuem;
using namespace std::chrono_literals;
using faults::Fault;
using faults::NoMemory;

TEST(FailingMedia, SharingPictures) {
  const std::string name = "fm" + std::to_string(::getpid());
  const video::Format f{.width = 32, .height = 32, .pixels = video::Pixels::Gray};
  {
    const Fault second("shm_open-create", EMFILE, 1); // the first is for the pictures
    EXPECT_EQ(video::SharedOutput::create(name, f).error(), std::errc::too_many_files_open);
    EXPECT_EQ(second.hits(), 1);
  }
  EXPECT_FALSE(shm::SHMSegment::open("qv." + name)) << "nothing is left";
  EXPECT_TRUE(video::SharedOutput::create(name, f));
}

TEST(FailingMedia, ANetworkOnTheProcessor) {
  // So large that it is computed in another thread.
  accel::Network n{.inputs = 512};
  for (int i = 0; i < 4; ++i) n.layers.push_back({.outputs = 512, .weights = std::vector<float>(std::size_t{512} * 512, 0.001F)});
  const auto model = *accel::find(accel::Kind::Cpu)->load(n);
  ASSERT_EQ(model->placement(), "CPU, other threads");
  std::vector<float> in(512, 1);
  std::vector<float> out(512);
  const std::array<std::span<std::byte>, 1> from{std::as_writable_bytes(std::span(in))};
  const std::array<std::span<std::byte>, 1> to{std::as_writable_bytes(std::span(out))};
  auto job = *model->bind(from, to);
  {
    const Fault none("pthread_create", EAGAIN); // the first thread that it needs
    EXPECT_EQ(job.run_blocking().error(), std::errc::resource_unavailable_try_again);
    EXPECT_EQ(none.hits(), 1);
  }
  EXPECT_TRUE(job.run_blocking());
  EXPECT_GT(out[0], 0);
}

/// Memory runs out in the thread that writes. It costs a picture, not the recording.
TEST(FailingMedia, ARecording) {
  const auto directory = std::filesystem::temp_directory_path() / ("qbuem_fm_" + std::to_string(::getpid()));
  video::Live live({{.name = "hd", .codec = video::Codec::H264, .height = 48}});
  OffloadPool threads(1);
  int files = 0;
  video::Recorder r(live, threads, {.directory = directory.string(), .always = true, .before = 0ms, .on_file = [&](const video::Recording &) {
                                      if (files++ == 0) NoMemory::at_least = 100; // what comes next in this thread
                                    }});
  const auto publish = [&](uint8_t level) { // another one needs another file
    const auto p = std::make_shared<video::Packet>();
    p->key = true;
    p->bytes = {0, 0, 0, 1, 0x67, 0x64, 0x00, level, 0xAC, 0, 0, 0, 1, 0x68, 0xEE, 0x3C, 0x80, 0, 0, 1, 0x65, 1, 2, 3};
    p->width = 64;
    p->height = 48;
    p->taken = video::Frame::Clock::now();
    live.publish(0, p);
  };
  Dispatcher d(1);
  std::optional<Result<void>> end;
  d.spawn([](video::Recorder &recorder, std::optional<Result<void>> &e, Dispatcher &dispatcher) -> Task<void> {
    e = co_await recorder.run();
    dispatcher.stop();
  }(r, end, d));
  d.spawn([](auto &publish_one, video::Recorder &recorder) -> Task<void> {
    co_await sleep(150ms);
    for (const uint8_t level : {30, 31, 31, 31}) publish_one(level);
    co_await sleep(50ms);
    recorder.stop();
  }(publish, r));
  d.run();
  EXPECT_TRUE(end && *end);
  EXPECT_EQ(r.error(), std::errc::not_enough_memory);
  EXPECT_EQ(files, 2);
  EXPECT_EQ(r.numbers().pictures + r.numbers().lost, 4U);
  EXPECT_EQ(r.numbers().lost, 1U);
  std::filesystem::remove_all(directory);
}

#ifdef __APPLE__
TEST(FailingMedia, APictureOfTheSystem) {
  CVPixelBufferRef pixels = nullptr;
  ASSERT_EQ(CVPixelBufferCreate(nullptr, 64, 48, kCVPixelFormatType_32BGRA, nullptr, &pixels), kCVReturnSuccess);
  {
    const NoMemory none(1);
    EXPECT_FALSE(video::detail::frame_of(pixels));
  }
  EXPECT_EQ(CFGetRetainCount(pixels), 1);
  EXPECT_TRUE(video::detail::frame_of(pixels));
  CVPixelBufferRelease(pixels);
}
#endif
