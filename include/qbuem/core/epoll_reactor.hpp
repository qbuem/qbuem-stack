#pragma once

/**
 * @file qbuem/core/epoll_reactor.hpp
 * @brief The default reactor on Linux.
 * @ingroup qbuem_io
 */

#include <qbuem/core/reactor_base.hpp>

namespace qbuem {

/**
 * @brief epoll, edge-triggered.
 *
 * An fd stays registered with the kernel between two registrations of a callback, so waiting
 * for the same fd again costs one `epoll_ctl()` and not two.
 */
class EpollReactor final : public ReactorBase {
public:
  EpollReactor();
  ~EpollReactor() override;
  [[nodiscard]] std::string_view name() const noexcept override { return "epoll"; }

private:
  std::error_code arm(const Request &r, uint8_t &changed) override;
  void disarm(int fd, Side side, uint8_t others, uint32_t generation) override;
  void close_all() noexcept override;
  int wait(int64_t timeout_ns) override;
  void wake() noexcept override;

  int epoll_ = -1;
  int wake_ = -1;
  int timer_ = -1;
  uint64_t alarm_ = 0; // when the timer rings, 0: not set
};

} // namespace qbuem
