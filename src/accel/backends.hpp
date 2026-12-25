#pragma once

#include <qbuem/accel/accel.hpp>

#include <atomic>
#include <optional>

namespace qbuem::accel::detail {

std::shared_ptr<Device> cpu_device();

#ifdef __APPLE__
/// Null if there is none that shares its memory with the CPU.
std::shared_ptr<Device> metal_device();
/// Null if there is none, or the system is older than macOS 14.
std::shared_ptr<Device> neural_engine();
/// With Core ML, where `kind` or the CPU.
Result<std::shared_ptr<Model>> load_core_ml(const std::string &path, Kind kind, const FileOptions &options);
#endif

/// Keeps `done` while a system library has the work, so that its callback needs nothing but a pointer to this.
class Pending {
public:
  void put(Done done) noexcept {
    done_.emplace(std::move(done));
    there_.store(true, std::memory_order_release);
  }
  /// In the callback. The library has put it in order with put() anyway, but no tool can see that.
  Done take() noexcept {
    (void)there_.exchange(false, std::memory_order_acquire);
    Done d = std::move(*done_);
    done_.reset();
    return d;
  }

private:
  std::optional<Done> done_;
  std::atomic<bool> there_{false};
};

/// The network as an .mlmodel file, with an input called "input" and an output called "output".
std::string to_mlmodel(const Network &network);

} // namespace qbuem::accel::detail
