#pragma once

/**
 * @file qbuem/core/io_uring_reactor.hpp
 * @brief Reactor on io_uring. Optional: `EpollReactor` is the default on Linux.
 * @ingroup qbuem_io
 */

#include <qbuem/core/reactor_base.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <sys/uio.h>

namespace qbuem {

/**
 * @brief io_uring, waiting for readiness.
 *
 * Everything asked of the kernel in one round goes along with the call that waits. The ring is
 * created with `IORING_SETUP_SINGLE_ISSUER` and `DEFER_TASKRUN` where the kernel has them: it
 * belongs to the thread that calls `poll()` first.
 *
 * Needs Linux 5.13; the kernel is called directly, without liburing. The constructor throws `std::system_error` if io_uring is
 * switched off, as it is in Docker's default sandbox.
 *
 * @warning An fd must be unregistered before it is closed. A pending poll keeps the file open,
 *          so the peer would not see the close.
 */
class IOUringReactor final : public ReactorBase {
public:
  /** @brief Entries of the submission queue. More requests in one round only take more calls. */
  static constexpr unsigned QUEUE_DEPTH = 256;

  /** @brief `callback(bytes or -errno, buffer id, buffer)`, see `recv_buffered()`. */
  using BufferCallback = UniqueFunction<void(int, uint16_t, void *)>;

  IOUringReactor();
  ~IOUringReactor() override;
  [[nodiscard]] std::string_view name() const noexcept override { return "io_uring"; }

  /**
   * @name Reading and writing without waiting for readiness
   *
   * All of these belong on the reactor's thread, like the callbacks. What was started goes along
   * with the next wait. A callback is called exactly once, unless the reactor is destroyed before.
   * If another thread goes on with the loop, what was under way ends with `-ECANCELED`.
   * @{
   */

  /**
   * @brief Tell the kernel about buffers that are used again and again, so that it need not look
   *        up and pin their pages each time. For `O_DIRECT`: other files and sockets copy as usual,
   *        and what a file has in memory `AsyncFile::read_at()` gets several times faster.
   * @param iovecs The buffers must stay until `unregister_fixed_buffers()`. Their index is the
   *               `buf_idx` of the transfers.
   * @returns EBUSY if there are some already; ENOMEM where `ulimit -l` is too low.
   */
  Result<void> register_fixed_buffers(std::span<const iovec> iovecs);
  /// Forget them. Not while a transfer uses one.
  void unregister_fixed_buffers() noexcept;
  /// How many there are, 0 if none are registered.
  [[nodiscard]] size_t fixed_buffer_count() const noexcept;

  /**
   * @brief Read into a part of a registered buffer.
   * @param buf         Must stay until the callback, as must the fd.
   * @param file_offset -1: at the current position, and for what has none.
   * @param callback    `callback(bytes or -errno)`.
   */
  Result<void> read_fixed(int fd, int buf_idx, std::span<std::byte> buf, int64_t file_offset, EventCallback callback);
  /** @brief The same for writing. Fewer bytes than asked for are possible, as with `write()`. */
  Result<void> write_fixed(int fd, int buf_idx, std::span<const std::byte> buf, int64_t file_offset,
                           EventCallback callback);

  /**
   * @brief Make a group of buffers of which the kernel takes one when something arrives. Many idle
   *        connections so need no memory for receiving.
   * @param buf_count A power of two, up to 32768.
   * @returns EEXIST if there is this group already. Needs Linux 5.19.
   */
  Result<void> register_buf_ring(uint16_t bgid, size_t buf_size, size_t buf_count);
  /** @brief Its memory is gone after this, also that of buffers which were not given back. */
  void unregister_buf_ring(uint16_t bgid) noexcept;

  /**
   * @brief Receive once into a buffer of the group.
   * @param callback `callback(bytes, buffer id, buffer)`. The buffer is yours until
   *                 `return_buf_to_ring()`, also after the callback. Without one, `nullptr`:
   *                 0 at the end, `-ENOBUFS` if all are taken, or another `-errno`.
   */
  Result<void> recv_buffered(int fd, uint16_t bgid, BufferCallback callback);
  /** @brief Done with a buffer. Does nothing if it was given back before. */
  void return_buf_to_ring(uint16_t bgid, uint16_t buf_id) noexcept;
  /** @} */

private:
  std::error_code arm(const Request &r, uint8_t &changed) override;
  void disarm(int fd, Side side, uint8_t others, uint32_t generation) override;
  void close_all() noexcept override;
  int wait(int64_t timeout_ns) override;
  [[nodiscard]] bool expects_events() const noexcept override { return true; } // also what was started without an fd
  int run_finished() override;
  void wake() noexcept override;

  struct Impl; // keeps the headers of the kernel out of this header
  std::unique_ptr<Impl> impl_;
};

} // namespace qbuem
