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
 * @brief io_uring, waiting for readiness with multishot polls.
 *
 * Everything asked of the kernel in one round goes along with the call that waits. The ring is
 * created with `IORING_SETUP_SINGLE_ISSUER` and `DEFER_TASKRUN` where the kernel has them: it
 * belongs to the thread that calls `poll()` first.
 *
 * Needs Linux 5.13 and liburing 2.2. The constructor throws `std::system_error` if io_uring is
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

  // -------------------------------------------------------------------------
  // Fixed Buffer API  (io_uring_register_buffers — direct DMA writes)
  // -------------------------------------------------------------------------

  /**
   * @brief Register an `iovec` array as fixed buffers with the kernel.
   *
   * Registered buffers are pinned in the page table, allowing DMA operations
   * to use them directly without copying. Reference them by buffer index in
   * `read_fixed()` / `write_fixed()` calls.
   *
   * @param iovecs iovec array to register. Must remain valid until
   *               `unregister_fixed_buffers()` is called.
   * @returns `ok()` or an error code.
   *
   * @note If buffers are already registered, call `unregister_fixed_buffers()` first.
   */
  Result<void> register_fixed_buffers(std::span<const iovec> iovecs);

  /**
   * @brief Unregister all currently registered fixed buffers.
   */
  void unregister_fixed_buffers() noexcept;

  /**
   * @brief Return the number of currently registered fixed buffers.
   */
  [[nodiscard]] size_t fixed_buffer_count() const noexcept;

  /**
   * @brief `IORING_OP_READ_FIXED` — asynchronous read into a fixed buffer.
   *
   * Unlike a regular read(), the kernel already knows the buffer, so no copy occurs.
   *
   * @param fd          File descriptor to read from.
   * @param buf_idx     Buffer index specified at `register_fixed_buffers()` time.
   * @param buf         Slice within the buffer (address + length must be within
   *                    the registered range).
   * @param file_offset -1 for streaming fds; actual offset for file fds.
   * @param callback    Called on completion. Positive = bytes read, negative = errno.
   */
  Result<void> read_fixed(int fd, int buf_idx, std::span<std::byte> buf,
                          int64_t file_offset,
                          EventCallback callback);

  /**
   * @brief `IORING_OP_WRITE_FIXED` — asynchronous write from a fixed buffer.
   *
   * @param fd          File descriptor to write to.
   * @param buf_idx     Registered buffer index.
   * @param buf         Buffer slice.
   * @param file_offset -1 for streaming fds.
   * @param callback    Called on completion. Positive = bytes written, negative = errno.
   */
  Result<void> write_fixed(int fd, int buf_idx, std::span<const std::byte> buf,
                           int64_t file_offset,
                           EventCallback callback);

  // -------------------------------------------------------------------------
  // Buffer Ring API  (IORING_OP_PROVIDE_BUFFERS — kernel automatic buffer selection)
  // -------------------------------------------------------------------------

  /**
   * @brief Register a Buffer Ring that lets the kernel automatically select
   *        recv buffers.
   *
   * Passes a buffer pool to the kernel via `IORING_OP_PROVIDE_BUFFERS`.
   * On `recv_buffered()` calls the kernel picks an available buffer and
   * includes the chosen buffer ID in the CQE flags.
   *
   * @param bgid         Buffer group ID (0~65535). Must be unique within the ring.
   * @param buf_size     Size of each individual buffer (bytes).
   * @param buf_count    Number of buffers. Powers of two are recommended.
   * @returns `ok()` or an error code.
   *
   * @note Requires Linux 5.19+ / liburing 2.2+.
   */
  Result<void> register_buf_ring(uint16_t bgid, size_t buf_size,
                                 size_t buf_count);

  /**
   * @brief Unregister a Buffer Ring.
   *
   * @param bgid Group ID specified at `register_buf_ring()` time.
   */
  void unregister_buf_ring(uint16_t bgid) noexcept;

  /**
   * @brief Asynchronous recv using a Buffer Ring.
   *
   * The kernel automatically selects a free buffer from the `bgid` group and
   * fills it with received data. On completion, invokes
   * `callback(bytes_received, buf_id, buf_ptr)`. After consuming the buffer
   * inside the callback, `return_buf_to_ring(bgid, buf_id)` must be called.
   *
   * @param fd       Socket to receive from.
   * @param bgid     Buffer group ID.
   * @param callback Completion callback. bytes < 0 indicates error; buf_ptr == nullptr.
   */
  Result<void> recv_buffered(int fd, uint16_t bgid,
                             BufferCallback callback);

  /**
   * @brief Return a consumed buffer back to the Buffer Ring.
   *
   * Must be called after processing the buffer inside a `recv_buffered()` callback.
   * Failure to return a buffer exhausts the pool and prevents reuse.
   *
   * @param bgid   Buffer group ID.
   * @param buf_id Buffer ID to return (passed to the recv callback).
   */
  void return_buf_to_ring(uint16_t bgid, uint16_t buf_id) noexcept;

private:
  std::error_code arm(int fd, Side side, uint8_t others, bool known, uint32_t generation,
                      uint8_t &changed) override;
  void disarm(int fd, Side side, uint8_t others, uint32_t generation) override;
  int wait(int64_t timeout_ns) override;
  void wake() noexcept override;

  struct Impl; // keeps <liburing.h> out of this header
  std::unique_ptr<Impl> impl_;
};

} // namespace qbuem
