#pragma once

/**
 * @file qbuem/core/kqueue_reactor.hpp
 * @brief Reactor for macOS and the BSDs.
 * @ingroup qbuem_io
 */

#include <qbuem/core/reactor_base.hpp>

#include <sys/event.h>
#include <vector>

namespace qbuem {

/**
 * @brief kqueue, edge-triggered (`EV_CLEAR`).
 *
 * Registrations are collected and handed over in the call that waits, so they cost no system
 * call of their own. An fd the kernel does not accept is therefore reported by running the
 * callback, whose read or write then fails.
 */
class KqueueReactor final : public ReactorBase {
public:
  KqueueReactor();
  ~KqueueReactor() override;
  [[nodiscard]] std::string_view name() const noexcept override { return "kqueue"; }

private:
  std::error_code arm(int fd, Side side, uint8_t others, bool known, uint32_t generation,
                      uint8_t &changed) override;
  void disarm(int fd, Side side, uint8_t others, uint32_t generation) override;
  int wait(int64_t timeout_ns) override;
  void wake() noexcept override;
  void add(const struct kevent &e) noexcept;

  int kq_ = -1;
  bool timeout_now_ = false; // a change failed: do not wait
  std::vector<struct kevent> changes_;
  std::array<struct kevent, kMaxEvents> buffer_;
};

} // namespace qbuem
