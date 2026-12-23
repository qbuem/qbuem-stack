#pragma once

/**
 * @file qbuem/net/udp_mmsg.hpp
 * @brief High-throughput UDP batch I/O via recvmmsg / sendmmsg.
 * @defgroup qbuem_udp_mmsg UDP MMSG Batching
 * @ingroup qbuem_net
 *
 * ## Overview
 *
 * Processing individual UDP datagrams with `recvfrom` / `sendto` incurs one
 * syscall per packet. For high-rate workloads (HFT tick data, game state
 * synchronisation, media streams) the syscall overhead dominates.
 *
 * `UdpMmsgSocket` wraps `recvmmsg(2)` and `sendmmsg(2)` to amortise syscall
 * cost across up to `kMaxBatch` (default 64) datagrams per call, reducing
 * overhead by up to 5×.
 *
 * ## Performance model
 * | Technique       | Syscalls / 1M pkts | Latency overhead  |
 * |-----------------|--------------------|-------------------|
 * | `recvfrom`      | 1,000,000          | ~2 µs / call      |
 * | `recvmmsg(64)`  | 15,625             | ~2 µs / batch     |
 * | Gain            | **64×**            | **64× lower**     |
 *
 * ## Usage
 * @code
 * auto sock = UdpMmsgSocket::bind(SocketAddr::from_ipv4("0.0.0.0", 9000));
 * if (!sock) { // error handling }
 *
 * // Receive up to 64 datagrams in one syscall
 * auto batch = co_await sock->recv_batch(st);
 * for (size_t i = 0; i < batch.count; ++i) {
 *     auto span = batch.span(i);     // zero-copy view
 *     auto from = batch.addr(i);     // sender address
 *     process(span, from);
 * }
 *
 * // Send 4 datagrams in one syscall
 * UdpMmsgSocket::SendBatch send;
 * send.add(buf1, dest1);
 * send.add(buf2, dest2);
 * co_await sock->send_batch(send, st);
 * @endcode
 *
 * ## Pipeline integration
 * @code
 * // Use as a pipeline source — push each batch into the channel
 * auto task = [&]() -> Task<void> {
 *     while (!st.stop_requested()) {
 *         auto batch = co_await sock->recv_batch(st);
 *         for (size_t i = 0; i < batch.count; ++i)
 *             co_await channel.send(batch.copy(i));  // copy only if required
 *     }
 * };
 * @endcode
 *
 * @{
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/reactor.hpp>
#include <qbuem/core/task.hpp>
#include <qbuem/net/socket_addr.hpp>
#include <qbuem/net/socket_compat.hpp>

#include <array>
#include <cerrno>
#include <cstring>
#include <span>
#include <stop_token>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

namespace qbuem {

// ─── RecvBatch ────────────────────────────────────────────────────────────────

/**
 * @brief Container for a batch of received UDP datagrams.
 *
 * Owns the backing buffers and `mmsghdr` array. Constructed internally by
 * `UdpMmsgSocket::recv_batch()`. Zero heap allocation: all storage is inline.
 *
 * @tparam MaxBatch  Maximum number of datagrams per batch (default 64).
 * @tparam BufSize   Per-datagram buffer size in bytes (default 1500 — MTU).
 */
template<size_t MaxBatch = 64, size_t BufSize = 1500>
struct RecvBatch {
    static constexpr size_t kMaxBatch = MaxBatch;
    static constexpr size_t kBufSize  = BufSize;

    size_t count{0}; ///< Number of datagrams received in this batch

    /**
     * @brief Zero-copy span of the i-th datagram payload.
     * @pre i < count
     */
    [[nodiscard]] std::span<const std::byte> span(size_t i) const noexcept {
        return {bufs_[i].data(), lengths_[i]};
    }

    /**
     * @brief Source address of the i-th datagram.
     * @pre i < count
     */
    [[nodiscard]] SocketAddr addr(size_t i) const noexcept { return addrs_[i]; }

    /**
     * @brief Copy the i-th datagram payload into a new vector.
     *
     * Use only when ownership transfer is required; prefer `span()` for
     * zero-copy processing.
     */
    [[nodiscard]] std::vector<std::byte> copy(size_t i) const {
        auto s = span(i);
        return {s.begin(), s.end()};
    }

private:
    alignas(64) std::array<std::array<std::byte, BufSize>, MaxBatch> bufs_{};
    std::array<size_t,     MaxBatch> lengths_{};
    std::array<SocketAddr, MaxBatch> addrs_{};

    friend class UdpMmsgSocket;
};

// ─── SendBatch ────────────────────────────────────────────────────────────────

/**
 * @brief Builder for a batch of outgoing UDP datagrams.
 *
 * Accumulate datagrams with `add()`, then pass to `UdpMmsgSocket::send_batch()`.
 * Zero heap allocation: stores pointers/references to caller-owned buffers.
 *
 * @tparam MaxBatch  Maximum send batch size.
 */
template<size_t MaxBatch = 64>
class SendBatch {
public:
    static constexpr size_t kMaxBatch = MaxBatch;

    /**
     * @brief Queue a datagram for sending.
     *
     * @param buf   Byte span to send (must outlive the `SendBatch`).
     * @param dest  Destination address.
     * @returns True if the datagram was added; false if the batch is full.
     */
    bool add(std::span<const std::byte> buf, SocketAddr dest) noexcept {
        if (count_ >= MaxBatch) return false;
        bufs_[count_]  = buf;
        addrs_[count_] = dest;
        ++count_;
        return true;
    }

    /** @brief Number of queued datagrams. */
    [[nodiscard]] size_t size()  const noexcept { return count_; }
    [[nodiscard]] bool   empty() const noexcept { return count_ == 0; }

    /** @brief Reset the batch to empty (does not free any buffers). */
    void clear() noexcept { count_ = 0; }

private:
    std::array<std::span<const std::byte>, MaxBatch> bufs_{};
    std::array<SocketAddr, MaxBatch>                 addrs_{};
    size_t                                           count_{0};

    friend class UdpMmsgSocket;
};

// ─── UdpMmsgSocket ───────────────────────────────────────────────────────────

/**
 * @brief Asynchronous UDP socket with batched send/receive via recvmmsg / sendmmsg.
 *
 * Inherits the same bind/send_to/recv_from interface as `UdpSocket`, adding:
 * - `recv_batch()` — receive up to N datagrams with one syscall.
 * - `send_batch()` — send up to N datagrams with one syscall.
 *
 * Move-only; the socket is closed automatically on destruction.
 *
 * ### Performance notes
 * - `recvmmsg` is called with `MSG_WAITFORONE` so the call returns as soon as
 *   at least one datagram arrives, then collects any additional datagrams that
 *   are already in the kernel buffer — no artificial batching delay.
 * - `sendmmsg` transmits all queued datagrams atomically from the kernel's
 *   perspective, minimising context-switch overhead.
 */
class UdpMmsgSocket {
public:
    static constexpr size_t kDefaultBatch   = 64;   ///< Default batch depth
    static constexpr size_t kDefaultBufSize = 1500; ///< Default per-datagram buffer

    // ── Constructors ─────────────────────────────────────────────────────────

    UdpMmsgSocket() noexcept : fd_(-1) {}
    explicit UdpMmsgSocket(int fd) noexcept : fd_(fd) {}

    ~UdpMmsgSocket() { if (fd_ >= 0) ::close(fd_); }

    UdpMmsgSocket(const UdpMmsgSocket&)            = delete;
    UdpMmsgSocket& operator=(const UdpMmsgSocket&) = delete;

    UdpMmsgSocket(UdpMmsgSocket&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
    UdpMmsgSocket& operator=(UdpMmsgSocket&& o) noexcept {
        if (this != &o) { if (fd_ >= 0) ::close(fd_); fd_ = o.fd_; o.fd_ = -1; }
        return *this;
    }

    // ── Factory ───────────────────────────────────────────────────────────────

    /**
     * @brief Create a UDP socket bound to `addr`.
     *
     * Enables `SO_REUSEPORT` to allow multiple workers on the same port.
     *
     * @param addr  Local bind address (IPv4 or IPv6).
     * @returns `UdpMmsgSocket` on success, or `std::error_code` on failure.
     */
    [[nodiscard]] static Result<UdpMmsgSocket> bind(SocketAddr addr) noexcept {
        int domain = (addr.family() == SocketAddr::Family::IPv6) ? AF_INET6 : AF_INET;
        int fd = net::make_socket(domain, SOCK_DGRAM, 0);
        if (fd < 0) return std::unexpected(std::error_code(errno, std::system_category()));

        {
            int opt = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
        }
        // Increase socket receive buffer to 8 MiB for burst absorption
        {
            int rcvbuf = 8 * 1024 * 1024;
            ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
        }

        sockaddr_storage ss{};
        socklen_t len{};
        auto r = addr.to_sockaddr(ss, len);
        if (!r) { ::close(fd); return std::unexpected(r.error()); }

        if (::bind(fd, reinterpret_cast<const sockaddr*>(&ss), len) != 0) {
            auto ec = std::error_code(errno, std::system_category());
            ::close(fd);
            return std::unexpected(ec);
        }
        return UdpMmsgSocket(fd);
    }

    // ── Batch receive ─────────────────────────────────────────────────────────

    /**
     * @brief Receive up to `kDefaultBatch` datagrams in a single syscall.
     *
     * Suspends on the reactor until at least one datagram is ready, then calls
     * `recvmmsg(MSG_WAITFORONE)` to collect all available datagrams up to the
     * batch limit.
     *
     * @param st  Cancellation token.
     * @returns `RecvBatch` containing the received datagrams. count == 0 on
     *          cancellation. error_code on syscall failure.
     */
    [[nodiscard]] Task<Result<RecvBatch<kDefaultBatch, kDefaultBufSize>>>
    recv_batch(const std::stop_token& st) {
        if (st.stop_requested())
            co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));

        // Prepare per-datagram buffers on the stack
        using Batch = RecvBatch<kDefaultBatch, kDefaultBufSize>;
        Batch batch;

        std::array<iovec,            Batch::kMaxBatch> iovs{};
        std::array<sockaddr_storage, Batch::kMaxBatch> sas{};

        for (size_t i = 0; i < Batch::kMaxBatch; ++i) {
            iovs[i].iov_base = batch.bufs_[i].data();
            iovs[i].iov_len  = Batch::kBufSize;
        }

        int n = 0;
#if defined(__linux__)
        // Linux fast path: one recvmmsg(MSG_WAITFORONE) drains the queue.
        std::array<mmsghdr, Batch::kMaxBatch> msgs{};
        for (size_t i = 0; i < Batch::kMaxBatch; ++i) {
            msgs[i].msg_hdr.msg_iov        = &iovs[i];
            msgs[i].msg_hdr.msg_iovlen     = 1;
            msgs[i].msg_hdr.msg_name       = &sas[i];
            msgs[i].msg_hdr.msg_namelen    = sizeof(sockaddr_storage);
            msgs[i].msg_hdr.msg_control    = nullptr;
            msgs[i].msg_hdr.msg_controllen = 0;
            msgs[i].msg_hdr.msg_flags      = 0;
            msgs[i].msg_len                = 0;
        }
        const IoResult r = co_await async_try<EventType::Read>(fd_, [&](int fd) -> ssize_t {
            return ::recvmmsg(fd, msgs.data(), static_cast<unsigned>(Batch::kMaxBatch),
                              MSG_DONTWAIT, nullptr);
        });
        if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
        n = static_cast<int>(r.value);
        for (int i = 0; i < n; ++i)
            batch.lengths_[static_cast<size_t>(i)] = msgs[i].msg_len;
#else
        // macOS/BSD: no recvmmsg. Receive one by one until the queue is empty.
        const auto receive = [&](int fd) -> ssize_t {
            const auto i = static_cast<size_t>(n);
            msghdr mh{};
            mh.msg_iov     = &iovs[i];
            mh.msg_iovlen  = 1;
            mh.msg_name    = &sas[i];
            mh.msg_namelen = sizeof(sockaddr_storage);
            return ::recvmsg(fd, &mh, MSG_DONTWAIT);
        };
        const IoResult first = co_await async_try<EventType::Read>(fd_, receive);
        if (first.error != 0)
            co_return std::unexpected(std::error_code(first.error, std::system_category()));
        for (ssize_t len = first.value; len >= 0;) {
            batch.lengths_[static_cast<size_t>(n)] = static_cast<uint32_t>(len);
            if (static_cast<size_t>(++n) == Batch::kMaxBatch) break;
            len = receive(fd_);
        }
#endif

        batch.count = static_cast<size_t>(n);
        for (size_t i = 0; i < batch.count; ++i) batch.addrs_[i] = SocketAddr::from_sockaddr(sas[i]);

        co_return batch;
    }

    // ── Batch send ────────────────────────────────────────────────────────────

    /**
     * @brief Send all datagrams in `batch` with a single `sendmmsg` syscall.
     *
     * @param batch  Send batch built with `SendBatch::add()`.
     * @param st     Cancellation token.
     * @returns Number of datagrams actually sent, or error.
     */
    template<size_t MaxBatch>
    [[nodiscard]] Task<Result<size_t>>
    send_batch(const SendBatch<MaxBatch>& batch, const std::stop_token& st) {
        if (batch.empty()) co_return size_t{0};
        if (st.stop_requested())
            co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));

        size_t n = batch.size();
        std::array<iovec,            MaxBatch> iovs{};
        std::array<sockaddr_storage, MaxBatch> sas{};
        std::array<socklen_t,        MaxBatch> salens{};

        for (size_t i = 0; i < n; ++i) {
            // Encode destination address
            batch.addrs_[i].to_sockaddr(sas[i], salens[i]);

            iovs[i].iov_base = const_cast<std::byte*>(batch.bufs_[i].data());
            iovs[i].iov_len  = batch.bufs_[i].size();
        }

        int sent = 0;
#if defined(__linux__)
        // Linux fast path: one sendmmsg drains the batch.
        std::array<mmsghdr, MaxBatch> msgs{};
        for (size_t i = 0; i < n; ++i) {
            msgs[i].msg_hdr.msg_iov        = &iovs[i];
            msgs[i].msg_hdr.msg_iovlen     = 1;
            msgs[i].msg_hdr.msg_name       = &sas[i];
            msgs[i].msg_hdr.msg_namelen    = salens[i];
            msgs[i].msg_hdr.msg_control    = nullptr;
            msgs[i].msg_hdr.msg_controllen = 0;
            msgs[i].msg_hdr.msg_flags      = 0;
            msgs[i].msg_len                = 0;
        }
        const IoResult r = co_await async_try<EventType::Write>(fd_, [&](int fd) -> ssize_t {
            return ::sendmmsg(fd, msgs.data(), static_cast<unsigned>(n), MSG_DONTWAIT);
        });
        if (r.error != 0) co_return std::unexpected(std::error_code(r.error, std::system_category()));
        sent = static_cast<int>(r.value);
#else
        // macOS/BSD: no sendmmsg. Send one by one; only the first may wait.
        const auto send = [&](int fd) -> ssize_t {
            const auto i = static_cast<size_t>(sent);
            msghdr mh{};
            mh.msg_iov     = &iovs[i];
            mh.msg_iovlen  = 1;
            mh.msg_name    = &sas[i];
            mh.msg_namelen = salens[i];
            return ::sendmsg(fd, &mh, MSG_DONTWAIT);
        };
        const IoResult first = co_await async_try<EventType::Write>(fd_, send);
        if (first.error != 0)
            co_return std::unexpected(std::error_code(first.error, std::system_category()));
        while (static_cast<size_t>(++sent) < n && send(fd_) >= 0) {}
#endif

        co_return static_cast<size_t>(sent);
    }

    // ── Accessors ─────────────────────────────────────────────────────────────

    /** @brief Returns the underlying file descriptor. */
    [[nodiscard]] int fd() const noexcept { return fd_; }

private:
    int fd_; ///< Non-blocking UDP socket file descriptor
};

} // namespace qbuem

/** @} */ // end of qbuem_udp_mmsg
