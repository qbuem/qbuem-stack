#pragma once

/**
 * @file qbuem/net/rudp.hpp
 * @brief The protocol of `RudpSocket`, without sockets, clocks or threads.
 * @ingroup qbuem_rudp
 *
 * Datagram, numbers in network byte order:
 *
 *     version 1 | flags 1 | window 2 | to 4 | from 4 | seq 4 | ack 4 | size of sack 1 | sack 0-32 | payload
 *
 * `to` and `from` are random numbers that the two ends have chosen for the connection. Segments
 * with data are numbered by `seq`. `ack` is the first segment the receiver misses, and bit i of
 * `sack` tells whether it has segment `ack + 1 + i`. `window` is how many segments from `ack` on it
 * has room for.
 *
 * - A segment is sent again when three sent after it have arrived, or when nothing has been heard
 *   for the round trip time plus a margin (doubled each time).
 * - The amount on the way is limited by the receiver's window and by a congestion window: doubled
 *   per round trip until something is lost, then reduced to 70 % and increased by one per round trip.
 * - The end of the connection (FIN) is a segment like any other.
 *
 * Opening: the client sends SYN with its number in `from`. The server answers SYN+ACK with a number
 * that it can compute again from the address and its secret, and remembers nothing. The client puts
 * SYN on everything it sends until it hears from the server again; the first of these that arrives
 * proves that the client receives at its address, and opens the connection at the server.
 */

#include <qbuem/common.hpp>
#include <qbuem/core/ring_queue.hpp>
#include <qbuem/core/ticks.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace qbuem {

/** @brief Settings of a reliable UDP connection. */
struct RudpConfig {
  size_t max_payload = 1200;  ///< Bytes of a message per datagram. 1200 gets through practically everywhere. Best the same on both sides.
  size_t window = 256;        ///< Segments that are buffered in each direction, at most 256, a power of two.
  size_t max_message = 1U << 20U; ///< Longest message that is accepted.
  bool ordered = true;        ///< False: a message is delivered as soon as it is complete, even if earlier ones are missing.
  std::chrono::milliseconds connect_timeout{5000}; ///< How long to try to connect.
  std::chrono::milliseconds keep_alive{5000};     ///< Ask for a sign of life after this much silence.
  std::chrono::milliseconds idle_timeout{20'000}; ///< Give up after this much silence.
  size_t max_connections = 10'000; ///< Of a listener. Each needs about 10 KB without any message. More get no answer until there is room.
};

namespace rudp {

/// For all times here.
using Clock = std::chrono::steady_clock;
/// A message or a datagram.
using Bytes = std::span<const std::byte>;

/// First byte of each datagram. Others are ignored.
inline constexpr uint8_t kVersion = 0xB2;
/// Most bytes of `sack`.
inline constexpr size_t kMaxSack = 32;
/// Segments that `sack` can tell about.
inline constexpr size_t kMaxWindow = kMaxSack * 8;
inline constexpr uint32_t kFirstSeq = 0xFFFFFF80; ///< Not 0, so that the overflow is an everyday event.
inline constexpr size_t kMinHeader = 21; ///< Bytes of a header without `sack`.
inline constexpr size_t kMaxHeader = kMinHeader + kMaxSack; ///< Bytes of the longest header.

/// What a datagram is for. Several can be set.
enum Flag : uint8_t {
  Syn = 1,   ///< Open. The answer has Syn and Ack, and `from` to be used as `to`.
  Ack = 2,   ///< `ack`, `sack` and `window` are valid.
  Data = 4,  ///< Has a payload, numbered by `seq`.
  First = 8, ///< Start of a message.
  Last = 16, ///< End of a message.
  Fin = 32,  ///< Nothing follows. Numbered by `seq`.
  Ping = 64, ///< Please answer.
  Rst = 128  ///< There is no such connection.
};

/// What a datagram begins with.
struct Header {
  /// Of Flag.
  uint8_t flags = 0;
  /// Segments that the sender has room for.
  uint16_t window = 0;
  /// The connection, as its receiver numbers it.
  uint32_t to = 0;
  /// The connection, as its sender numbers it.
  uint32_t from = 0;
  /// Number of the segment.
  uint32_t seq = 0;
  /// All segments before this one have arrived.
  uint32_t ack = 0;
  /// Bytes of `sack`.
  uint8_t sack_size = 0;
  /// A bit for each segment after `ack` that has arrived.
  std::array<uint8_t, kMaxSack> sack{};

  /// @param out Room for kMaxHeader bytes. @returns bytes used.
  size_t encode(std::byte *out) const noexcept {
    auto *p = reinterpret_cast<uint8_t *>(out);
    const auto put = [&p](uint32_t v) {
      for (int s = 24; s >= 0; s -= 8) *p++ = static_cast<uint8_t>(v >> static_cast<unsigned>(s));
    };
    *p++ = kVersion;
    *p++ = flags;
    *p++ = static_cast<uint8_t>(window >> 8U);
    *p++ = static_cast<uint8_t>(window);
    put(to);
    put(from);
    put(seq);
    put(ack);
    *p++ = sack_size;
    std::memcpy(p, sack.data(), sack_size);
    return kMinHeader + sack_size;
  }
  /// @returns bytes used, 0 if this is not a datagram of this protocol.
  size_t decode(Bytes in) noexcept {
    if (in.size() < kMinHeader) return 0;
    const auto *p = reinterpret_cast<const uint8_t *>(in.data());
    const auto get = [&p] {
      uint32_t v = 0;
      for (int i = 0; i < 4; ++i) v = v << 8U | *p++;
      return v;
    };
    if (*p++ != kVersion) return 0;
    flags = *p++;
    window = static_cast<uint16_t>(p[0] << 8U | p[1]);
    p += 2;
    to = get();
    from = get();
    seq = get();
    ack = get();
    sack_size = *p++;
    if (sack_size > kMaxSack || in.size() < kMinHeader + sack_size) return 0;
    sack.fill(0);
    std::memcpy(sack.data(), p, sack_size);
    return kMinHeader + sack_size;
  }
};

/** @brief One end of an open connection. Feed it with datagrams and the time, and send what it gives. */
class Link {
public:
  /// @param opened_here The other side does not know about the connection until it hears from this one.
  Link(const RudpConfig &config, uint32_t local_id, uint32_t peer_id, bool opened_here, Clock::time_point now)
      : config_(config), local_(local_id), peer_(peer_id), heard_(now), said_(now), opened_here_(opened_here), greeting_(opened_here) {
    config_.window = std::bit_floor(std::clamp<size_t>(config_.window, 2, kMaxWindow)); // so that numbers can wrap
    config_.max_payload = std::clamp<size_t>(config_.max_payload, 1, 65'507 - kMaxHeader);
    in_.resize(config_.window);
    out_.reserve(1); // for close()
    spare_.reserve(kSpare);
    spare_in_.reserve(kSpare);
    limit_ = next_in_ + static_cast<uint32_t>(config_.window);
    ack_due_ = true; // tells the other side that this one is there
  }

  // ── Sending ──────────────────────────────────────────────────────────────

  /** @brief Whether there is room for another message in the buffer. */
  [[nodiscard]] bool can_send() const noexcept { return out_.size() < 2 * config_.window; }

  /** @brief Queue a message. Not after `close()`. */
  void send(Bytes message) {
    size_t at = 0;
    size_t added = 0;
    try {
    do {
      const Bytes part = message.subspan(at, std::min(config_.max_payload, message.size() - at));
      Out o;
      if (!spare_.empty()) {
        o.payload = std::move(spare_.back());
        spare_.pop_back();
      }
      o.flags = static_cast<uint8_t>(Data | (at == 0 ? First : 0) | (at + part.size() == message.size() ? Last : 0));
      o.payload.assign(part.begin(), part.end());
      out_.push_back(std::move(o));
      ++added;
      at += part.size();
    } while (at < message.size());
    out_.reserve(out_.size() + 1); // so that close() needs no memory
    } catch (...) { // all of it, or nothing
      for (; added > 0; --added) out_.pop_back();
      throw;
    }
  }
  /** @brief Queue the end of the connection. */
  void close() {
    if (std::exchange(closing_, true)) return;
    Out o;
    o.flags = Fin;
    out_.push_back(std::move(o)); // there is always room for one more
  }
  /// Has close() been called?
  [[nodiscard]] bool is_closing() const noexcept { return closing_; }
  /// Bytes of the longest message.
  [[nodiscard]] size_t max_message() const noexcept { return config_.max_message; }
  /** @brief Whether everything has arrived at the other side, `close()` included. */
  [[nodiscard]] bool is_flushed() const noexcept { return out_.empty(); }

  // ── Receiving ────────────────────────────────────────────────────────────

  /** @brief The next message, or null. Valid until `pop()`. */
  [[nodiscard]] const std::vector<std::byte> *front() const noexcept { return ready_.empty() ? nullptr : &ready_.front().bytes; }
  /// Remove the first message. There must be one.
  void pop() {
    waiting_ -= ready_.front().segments;
    excess_ -= ready_.front().excess;
    ready_.pop_front();
    // Tell the other side when there is a good amount of room again.
    if (told_window_ < config_.window / 2 && window() >= config_.window / 2) ack_due_ = room_due_ = true;
  }
  /// The first message, which is removed. There must be one.
  [[nodiscard]] std::vector<std::byte> take_front() {
    auto m = std::move(ready_.front().bytes);
    pop();
    return m;
  }
  /** @brief The same into @p m, whose memory is used for what arrives later. */
  void take_front(std::vector<std::byte> &m) {
    m.swap(ready_.front().bytes);
    if (auto &old = ready_.front().bytes; old.capacity() != 0 && old.capacity() <= 2 * config_.max_payload && spare_in_.size() < kSpare)
      spare_in_.push_back(std::move(old));
    pop();
  }
  /** @brief Whether `pop()` has made room that the other side waits for: send that at once. */
  [[nodiscard]] bool has_news() const noexcept { return room_due_; }
  /** @brief The other side has closed, and everything it sent has been delivered to `front()`. */
  [[nodiscard]] bool peer_closed() const noexcept { return peer_closed_; }
  /** @brief Why the connection is over, if it is. */
  [[nodiscard]] std::error_code error() const noexcept { return error_; }

  // ── Datagrams and time ───────────────────────────────────────────────────

  /** @brief A datagram for this connection has arrived. */
  void receive(const Header &h, Bytes payload, Clock::time_point now) {
    if (error_ || h.to != local_ || h.from != peer_) return;
    if (opened_here_ && (h.flags & Syn) != 0) return; // the answer to the opening, once more: it says nothing about now
    if ((h.flags & Rst) != 0) {
      // The other side has forgotten this connection. If all that is left is to say goodbye, fine.
      if (closing_ && out_.size() <= 1) drop_rest();
      else fail(std::errc::connection_reset);
      return;
    }
    heard_ = now;
    greeting_ = false;
    if ((h.flags & Ack) != 0 && !process_ack(h, now)) return;
    if ((h.flags & (Data | Fin)) != 0) {
      ack_due_ = true; // also for one that is here already: the last answer may have been lost
      take(h, payload);
    }
    if ((h.flags & (Ping | Syn)) != 0) ack_due_ = true;
  }

  /**
   * @brief The next datagram to send, if there is one now.
   * @param out Room for `max_datagram()` bytes.
   * @returns its size, or 0
   */
  size_t next_datagram(std::byte *out, Clock::time_point now) {
    if (error_) return 0;
    Header h;
    Bytes payload;
    if (Out *o = next_segment(); o != nullptr) {
      o->lost = false;
      o->again = o->sent_at != Clock::time_point{};
      o->sent_at = now;
      o->number = ++sent_;
      ++on_the_way_;
      h.flags = o->flags;
      h.seq = seq_of_last_pick_;
      payload = o->payload;
      if (!timer_) start_timer(now);
    } else if (ping_due_) {
      h.flags = Ping;
    } else if (!ack_due_) {
      return 0;
    }
    if (greeting_) h.flags |= Syn;
    ping_due_ = ack_due_ = room_due_ = false;
    fill_ack(h);
    said_ = now;
    const size_t n = h.encode(out);
    if (!payload.empty()) std::memcpy(out + n, payload.data(), payload.size());
    return n + payload.size();
  }
  /// Bytes that write() may need.
  [[nodiscard]] size_t max_datagram() const noexcept { return kMaxHeader + config_.max_payload; }

  /** @brief When to call `on_time()`, at the latest. */
  [[nodiscard]] Clock::time_point deadline() const noexcept {
    if (error_) return Clock::time_point::max();
    auto t = detail::later(heard_, config_.idle_timeout);
    if (timer_) t = std::min(t, *timer_);
    if (must_ask()) t = std::min(t, said_ + timeout());
    return std::min(t, detail::later(std::max(heard_, said_), config_.keep_alive));
  }

  /// To be called at the time that deadline() says.
  void on_time(Clock::time_point now) {
    if (error_) return;
    if (now >= detail::later(heard_, config_.idle_timeout)) return fail(std::errc::timed_out);
    if (timer_ && now >= *timer_) {
      ++timeouts_;
      if (peer_closed_ && closing_ && timeouts_ >= 8) return drop_rest(); // nobody is there to confirm the end
      for (size_t i = 0; i < out_.size(); ++i) {
        Out &o = out_[i];
        if (!o.acked && !o.lost && o.sent_at != Clock::time_point{}) o.lost = true;
      }
      on_the_way_ = 0;
      threshold_ = std::max(congestion_ / 2, 2.0);
      congestion_ = 2;
      reduced_at_ = sent_;
      pick_ = 0;
      timer_.reset();
    }
    if (must_ask() && now >= said_ + timeout()) {
      ++timeouts_;
      ping_due_ = true;
    }
    if (now >= detail::later(std::max(heard_, said_), config_.keep_alive)) ping_due_ = true;
  }

  // ── Numbers ──────────────────────────────────────────────────────────────

  /// The connection, as this side numbers it.
  [[nodiscard]] uint32_t local_id() const noexcept { return local_; }
  /// The connection, as the other side numbers it.
  [[nodiscard]] uint32_t peer_id() const noexcept { return peer_; }
  /// Time for a datagram to the other side and back, smoothed. 0 if not known yet.
  [[nodiscard]] std::chrono::microseconds round_trip() const noexcept { return std::chrono::duration_cast<std::chrono::microseconds>(srtt_); }
  /** @brief Segments that had to be sent again. */
  [[nodiscard]] uint64_t retransmits() const noexcept { return retransmits_; }

private:
  struct Out {
    std::vector<std::byte> payload;
    Clock::time_point sent_at; ///< The last time, or nothing.
    uint64_t number = 0;       ///< Counts what was sent, so that later ones can be told from earlier ones.
    uint8_t flags = 0;
    bool acked = false;
    bool lost = false; ///< To be sent again.
    bool again = false; ///< Sent more than once: an answer does not tell the round trip time.
  };
  struct In {
    std::vector<std::byte> payload;
    size_t excess = 0; ///< Bytes of it beyond `max_payload`.
    uint8_t flags = 0;
    bool here = false;
    bool delivered = false;
  };
  struct Message {
    std::vector<std::byte> bytes;
    size_t segments = 0;
    size_t excess = 0; ///< Of its segments.
  };

  void fail(std::errc e) {
    error_ = std::make_error_code(e);
    drop_rest();
  }
  void drop_rest() {
    first_ += static_cast<uint32_t>(out_.size());
    out_.clear();
    timer_.reset();
    on_the_way_ = 0;
  }

  /// Room for segments from the first missing one on. Messages that nobody has fetched take from it.
  [[nodiscard]] size_t window() const noexcept { return config_.window - std::min(config_.window, waiting_); }

  void fill_ack(Header &h) {
    h.flags |= Ack;
    h.to = peer_;
    h.from = local_;
    h.ack = next_in_;
    told_window_ = window();
    h.window = static_cast<uint16_t>(told_window_);
    const uint32_t limit = next_in_ + static_cast<uint32_t>(told_window_);
    if (static_cast<int32_t>(limit - limit_) > 0) limit_ = limit;
    for (size_t i = 1; i < config_.window && ahead_ != 0; ++i) {
      if (!slot(next_in_ + static_cast<uint32_t>(i)).here) continue;
      h.sack[(i - 1) / 8] |= static_cast<uint8_t>(1U << ((i - 1) % 8));
      h.sack_size = static_cast<uint8_t>((i - 1) / 8 + 1);
    }
  }

  // Receiving
  In &slot(uint32_t seq) noexcept { return in_[seq % in_.size()]; }

  void take(const Header &h, Bytes payload) {
    const uint32_t ahead = h.seq - next_in_;
    if (peer_closed_ || static_cast<int32_t>(h.seq - next_in_) < 0 || ahead >= limit_ - next_in_) return;
    In &s = slot(h.seq);
    if (s.here) {
      if (ahead == 0) deliver_ready(); // there was no memory for it last time
      return;
    }
    // The window counts segments. If the other side makes them larger than we do, their bytes have a limit as well. The one
    // that is needed next is always taken if nothing else waits, so it goes on in any case.
    const size_t excess = payload.size() - std::min(payload.size(), config_.max_payload);
    if (excess != 0 && excess_ + excess > config_.max_message && !(ahead == 0 && ready_.empty())) return;
    if (s.payload.capacity() == 0 && !spare_in_.empty()) {
      s.payload = std::move(spare_in_.back());
      spare_in_.pop_back();
    }
    s.payload.assign(payload.begin(), payload.end()); // if it throws the segment has not come, and is sent again
    s.excess = excess;
    excess_ += excess;
    s.here = true;
    s.delivered = false;
    s.flags = h.flags;
    ++ahead_;
    if (ahead != 0) {
      if (!config_.ordered) deliver_early(h.seq);
      return;
    }
    deliver_ready();
  }
  /// If it throws, the segment for which there was no memory is not confirmed, so it comes again.
  void deliver_ready() {
    const auto next = [this](In &n) {
      n.here = false;
      excess_ -= std::exchange(n.excess, 0);
      if (n.payload.capacity() > 2 * config_.max_payload) std::vector<std::byte>().swap(n.payload);
      --ahead_;
      ++next_in_;
    };
    while (!peer_closed_ && !error_) {
      In &n = slot(next_in_);
      if (!n.here) break;
      if (n.delivered) {
        next(n);
        continue;
      }
      if ((n.flags & Fin) != 0) {
        next(n);
        peer_closed_ = true;
        break;
      }
      ready_.reserve(ready_.size() + 1);
      if ((n.flags & First) != 0) excess_ -= std::exchange(partial_, {}).excess;
      if (partial_.bytes.size() + n.payload.size() > config_.max_message) return fail(std::errc::message_size);
      if (partial_.bytes.empty()) partial_.bytes.swap(n.payload);
      else partial_.bytes.insert(partial_.bytes.end(), n.payload.begin(), n.payload.end());
      partial_.excess += std::exchange(n.excess, 0);
      next(n);
      ++partial_.segments;
      if ((n.flags & Last) != 0) deliver(std::exchange(partial_, {}));
    }
  }
  void deliver(Message m) {
    waiting_ += m.segments;
    ready_.push_back(std::move(m));
  }
  /// If the message that `seq` belongs to is complete and lies behind a gap.
  void deliver_early(uint32_t seq) {
    uint32_t from = seq;
    while ((slot(from).flags & First) == 0)
      if (--from == next_in_ || !slot(from).here) return;
    uint32_t to = seq;
    while ((slot(to).flags & Last) == 0)
      if (++to - next_in_ >= config_.window || !slot(to).here) return;
    Message m;
    for (uint32_t i = from; i != to + 1; ++i) {
      In &s = slot(i);
      if (s.delivered || (s.flags & Fin) != 0) return;
      m.bytes.insert(m.bytes.end(), s.payload.begin(), s.payload.end());
      ++m.segments;
      m.excess += s.excess;
    }
    if (m.bytes.size() > config_.max_message) return fail(std::errc::message_size);
    ready_.reserve(ready_.size() + 1);
    for (uint32_t i = from; i != to + 1; ++i) slot(i).delivered = true;
    excess_ += m.excess; // until the gap is closed there are two of them
    deliver(std::move(m));
  }

  // Sending
  [[nodiscard]] Clock::duration timeout() const noexcept {
    using namespace std::chrono_literals;
    const Clock::duration base = srtt_ == Clock::duration{} ? 200ms : srtt_ + std::max<Clock::duration>(4 * deviation_, 10ms);
    return std::min<Clock::duration>(base * (1U << std::min(timeouts_, 6U)), 3s);
  }
  void start_timer(Clock::time_point now) { timer_ = now + timeout(); }

  /// Nothing is on the way that will be answered, but an answer is needed: whether the other side
  /// knows the connection, or whether it has room again (what it said about it may have been lost).
  [[nodiscard]] bool must_ask() const noexcept { return !timer_ && (greeting_ || (!out_.empty() && peer_window_ == 0)); }

  Out *next_segment() noexcept {
    if (static_cast<double>(on_the_way_) >= congestion_) return nullptr;
    for (; pick_ < out_.size(); ++pick_) {
      Out &o = out_[pick_];
      const bool fresh = o.sent_at == Clock::time_point{};
      if (fresh && pick_ >= peer_window_) return nullptr;
      if (o.acked || (!fresh && !o.lost)) continue;
      if (!fresh) ++retransmits_;
      seq_of_last_pick_ = first_ + static_cast<uint32_t>(pick_);
      ++pick_;
      return &o;
    }
    return nullptr;
  }

  bool process_ack(const Header &h, Clock::time_point now) {
    const size_t confirmed = h.ack - first_;
    if (confirmed > out_.size() || (confirmed != 0 && out_[confirmed - 1].sent_at == Clock::time_point{}))
      return static_cast<int32_t>(h.ack - first_) < 0; // an old one; or nonsense
    size_t fresh = 0;
    uint64_t latest = 0;
    const auto confirm = [&](Out &o) {
      if (o.acked || o.sent_at == Clock::time_point{}) return;
      o.acked = true;
      ++fresh;
      if (!o.lost) --on_the_way_;
      if (o.number > latest) {
        latest = o.number;
        if (!o.again) measure(now - o.sent_at);
      }
    };
    for (size_t i = 0; i < confirmed; ++i) confirm(out_[i]);
    for (size_t i = 0; i < size_t{h.sack_size} * 8 && confirmed + 1 + i < out_.size(); ++i)
      if ((h.sack[i / 8] >> (i % 8) & 1U) != 0) confirm(out_[confirmed + 1 + i]);
    for (size_t i = 0; i < confirmed && spare_.size() < kSpare; ++i)
      if (out_[i].payload.capacity() != 0) spare_.push_back(std::move(out_[i].payload));
    for (size_t i = 0; i < confirmed; ++i) out_.pop_front();
    first_ += static_cast<uint32_t>(confirmed);
    const bool opened = std::exchange(peer_window_, h.window) == 0 && h.window != 0;
    pick_ = 0;
    if (opened && timeouts_ != 0) { // what was sent into the closed window is lost, there is no need to wait
      timeouts_ = 0;
      if (timer_) timer_ = now;
    }
    if (fresh == 0) return true;

    timeouts_ = 0;
    latest_ = std::max(latest_, latest);
    congestion_ += congestion_ < threshold_ ? static_cast<double>(fresh) : static_cast<double>(fresh) / congestion_;
    congestion_ = std::min(congestion_, static_cast<double>(kMaxWindow));
    for (size_t i = 0; i < out_.size(); ++i) {
      Out &o = out_[i];
      if (o.acked || o.lost || o.sent_at == Clock::time_point{} || o.number + 3 > latest_) continue;
      o.lost = true;
      --on_the_way_;
      if (o.number > reduced_at_) { // once for all that were on the way together
        threshold_ = std::max(congestion_ * 0.7, 2.0);
        congestion_ = threshold_;
        reduced_at_ = sent_;
      }
    }
    if (on_the_way_ != 0) start_timer(now);
    else timer_.reset();
    return true;
  }
  void measure(Clock::duration rtt) {
    rtt = std::max<Clock::duration>(rtt, std::chrono::microseconds(1));
    if (srtt_ == Clock::duration{}) {
      srtt_ = rtt;
      deviation_ = rtt / 2;
      return;
    }
    const auto off = srtt_ > rtt ? srtt_ - rtt : rtt - srtt_;
    deviation_ = (3 * deviation_ + off) / 4;
    srtt_ = (7 * srtt_ + rtt) / 8;
  }

  RudpConfig config_;
  uint32_t local_;
  uint32_t peer_;
  std::error_code error_;
  Clock::time_point heard_;
  Clock::time_point said_;
  bool opened_here_;
  bool greeting_; ///< The other side has not been heard since the connection was opened.
  bool ack_due_ = false;
  bool ping_due_ = false;
  bool room_due_ = false;

  static constexpr size_t kSpare = 16;
  detail::RingQueue<Out> out_; ///< From segment `first_` on.
  std::vector<std::vector<std::byte>> spare_; ///< Buffers of confirmed segments, to be used again.
  uint32_t first_ = kFirstSeq;
  uint32_t seq_of_last_pick_ = 0;
  size_t pick_ = 0; ///< Nothing to send before this one.
  size_t peer_window_ = 16; ///< Until it tells.
  size_t on_the_way_ = 0;
  uint64_t sent_ = 0;
  uint64_t latest_ = 0;
  uint64_t reduced_at_ = 0;
  uint64_t retransmits_ = 0;
  double congestion_ = 10;
  double threshold_ = 1e9;
  std::optional<Clock::time_point> timer_; ///< Set while something is on the way.
  unsigned timeouts_ = 0;
  Clock::duration srtt_{};
  Clock::duration deviation_{};
  bool closing_ = false;

  std::vector<In> in_;
  std::vector<std::vector<std::byte>> spare_in_; ///< Memory for segments, from messages that were read.
  uint32_t next_in_ = kFirstSeq; ///< The first segment that is missing.
  uint32_t limit_ = 0;   ///< The other side may send up to here.
  size_t ahead_ = 0;     ///< Segments in `in_`.
  Message partial_;
  detail::RingQueue<Message> ready_;
  size_t waiting_ = 0; ///< Segments in `ready_`.
  size_t excess_ = 0;  ///< Of all segments and messages that are here.
  size_t told_window_ = 0;
  bool peer_closed_ = false;
};

} // namespace rudp
} // namespace qbuem
