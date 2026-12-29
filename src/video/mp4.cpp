// MP4 (ISO/IEC 14496-12). While it grows the file is a fragmented one: a player understands it up to the last fragment. In the end
// the usual index follows, and a small box in the beginning becomes one large `mdat` around all that was written, so that
// players only see that index.

#include <qbuem/video/record.hpp>

#include "internal.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <string_view>
#include <sys/uio.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace qbuem::video {

using detail::failed;
using detail::failed_call;

namespace {

using Bytes = std::vector<uint8_t>;
using View = std::span<const uint8_t>;

constexpr uint32_t kTicks = 90'000; ///< Per second.
constexpr uint32_t kKeySample = 0x02000000;
constexpr uint32_t kOtherSample = 0x01010000;

/// Boxes, one in the other.
class Boxes {
public:
  void u8(unsigned v) { out.push_back(static_cast<uint8_t>(v)); }
  void u16(uint32_t v) {
    u8(v >> 8U);
    u8(v);
  }
  void u32(uint32_t v) {
    u16(v >> 16U);
    u16(v);
  }
  void u64(uint64_t v) {
    u32(static_cast<uint32_t>(v >> 32U));
    u32(static_cast<uint32_t>(v));
  }
  void zeros(std::size_t n) { out.resize(out.size() + n); }
  void text(std::string_view s) { out.insert(out.end(), s.begin(), s.end()); }
  void bytes(View b) { out.insert(out.end(), b.begin(), b.end()); }
  void matrix() {
    for (const uint32_t v : {0x10000U, 0U, 0U, 0U, 0x10000U, 0U, 0U, 0U, 0x40000000U}) u32(v);
  }
  template <typename F>
  void box(std::string_view type, F &&content) {
    const std::size_t at = out.size();
    u32(0);
    text(type);
    std::forward<F>(content)();
    set32(at, static_cast<uint32_t>(out.size() - at));
  }
  template <typename F>
  void full(std::string_view type, unsigned version, uint32_t flags, F &&content) {
    box(type, [&] {
      u32(version << 24U | flags);
      std::forward<F>(content)();
    });
  }
  void set32(std::size_t at, uint32_t v) {
    for (std::size_t i = 0; i < 4; ++i) out[at + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
  }
  Bytes out;
};

/// Call `f(part)` for each part (NAL unit) of a picture with start codes.
template <typename F>
void each_part(View data, F &&f) {
  // The position after the next start code, and where that begins.
  const auto next = [&](std::size_t from) {
    while (from + 2 < data.size()) {
      const auto *one = static_cast<const uint8_t *>(std::memchr(data.data() + from + 2, 1, data.size() - from - 2));
      if (one == nullptr) break;
      const auto at = static_cast<std::size_t>(one - data.data());
      if (data[at - 1] == 0 && data[at - 2] == 0) return std::pair(at + 1, at - 2);
      from = at - 1;
    }
    return std::pair(data.size(), data.size());
  };
  for (auto [begin, before] = next(0); begin < data.size();) {
    const auto [after, end] = next(begin);
    std::size_t last = std::max(end, begin);
    while (last > begin && data[last - 1] == 0) --last; // belongs to the next start code
    if (last > begin) f(data.subspan(begin, last - begin));
    begin = after;
  }
}

struct Obu {
  unsigned type;
  View all;
  View content;
};
template <typename F>
void each_obu(View data, F &&f) {
  for (std::size_t at = 0; at < data.size();) {
    const std::size_t begin = at;
    const uint8_t head = data[at++];
    if ((head & 4U) != 0) ++at;
    std::size_t size = 0;
    if ((head & 2U) != 0) {
      bool more = true;
      for (unsigned shift = 0; more && shift < 35 && at < data.size(); shift += 7) {
        size |= std::size_t{data[at] & 0x7FU} << shift;
        more = (data[at++] & 0x80U) != 0;
      }
    } else {
      size = data.size() - std::min(at, data.size());
    }
    if (at > data.size() || size > data.size() - at) return;
    f(Obu{.type = head >> 3U & 15U, .all = data.subspan(begin, at + size - begin), .content = data.subspan(at, size)});
    at += size;
  }
}

unsigned hevc_type(View part) { return part[0] >> 1U & 0x3FU; }

/// Whether a part belongs into the header of the file, not to the pictures.
bool is_setting(Codec codec, View part) {
  if (codec == Codec::H264) return (part[0] & 0x1FU) == 7 || (part[0] & 0x1FU) == 8;
  return hevc_type(part) >= 32 && hevc_type(part) <= 34;
}
bool is_delimiter(Codec codec, View part) { return codec == Codec::H264 ? (part[0] & 0x1FU) == 9 : hevc_type(part) == 35; }

/// The box that tells a decoder what it needs before the first picture. Empty if `key` does not say it.
Result<Bytes> settings_of(Codec codec, View key) {
  Boxes b;
  if (codec == Codec::H264) {
    Bytes sps;
    Bytes pps;
    unsigned n_sps = 0;
    unsigned n_pps = 0;
    std::array<uint8_t, 3> profile{};
    each_part(key, [&](View p) {
      const unsigned type = p[0] & 0x1FU;
      if ((type != 7 && type != 8) || p.size() < 4 - (type == 8 ? 2U : 0U) || p.size() > 0xFFFF) return;
      if (type == 7 && n_sps++ == 0) std::copy_n(p.begin() + 1, 3, profile.begin());
      if (type == 8) ++n_pps;
      Bytes &to = type == 7 ? sps : pps;
      to.push_back(static_cast<uint8_t>(p.size() >> 8U));
      to.push_back(static_cast<uint8_t>(p.size()));
      to.insert(to.end(), p.begin(), p.end());
    });
    if (n_sps == 0 || n_pps == 0 || n_sps > 31 || n_pps > 255) return failed(std::errc::invalid_argument);
    if (profile[0] > 100) return failed(std::errc::not_supported); // more than 8 bits, or other colours
    b.box("avcC", [&] {
      b.u8(1);
      b.bytes(profile);
      b.u8(0xFF); // sizes with 4 bytes
      b.u8(0xE0 | n_sps);
      b.bytes(sps);
      b.u8(n_pps);
      b.bytes(pps);
      if (profile[0] == 100) {
        b.u8(0xFD);
        b.u16(0xF8F8);
        b.u8(0);
      }
    });
  } else if (codec == Codec::H265) {
    std::array<std::vector<View>, 3> sets;
    each_part(key, [&](View p) {
      if (is_setting(codec, p) && p.size() > 2 && p.size() <= 0xFFFF) sets[hevc_type(p) - 32].push_back(p);
    });
    for (const auto &s : sets)
      if (s.empty() || s.size() > 255) return failed(std::errc::invalid_argument);
    // After the header (2) and a byte: 12 bytes of profile and level, without the bytes that keep start codes apart.
    Bytes sps;
    const View raw = sets[1][0].subspan(2);
    for (std::size_t i = 0, zeros = 0; i < raw.size() && sps.size() < 13; ++i) {
      if (zeros >= 2 && raw[i] == 3) {
        zeros = 0;
        continue;
      }
      zeros = raw[i] == 0 ? zeros + 1 : 0;
      sps.push_back(raw[i]);
    }
    if (sps.size() < 13) return failed(std::errc::invalid_argument);
    if ((sps[1] & 0x1FU) != 1) return failed(std::errc::not_supported);
    b.box("hvcC", [&] {
      b.u8(1);
      b.bytes(View(sps).subspan(1, 12));
      b.u16(0xF000);
      b.u8(0xFC);
      b.u8(0xFD); // 4:2:0
      b.u16(0xF8F8); // 8 bits
      b.u16(0);
      b.u8(((sps[0] >> 1U & 7U) + 1) << 3U | (sps[0] & 1U) << 2U | 3U);
      b.u8(3);
      for (std::size_t i = 0; i < 3; ++i) {
        b.u8(0x80 | (32 + static_cast<unsigned>(i)));
        b.u16(static_cast<uint32_t>(sets[i].size()));
        for (const View p : sets[i]) {
          b.u16(static_cast<uint32_t>(p.size()));
          b.bytes(p);
        }
      }
    });
  } else if (codec == Codec::Av1) {
    std::optional<Obu> head;
    each_obu(key, [&](const Obu &o) {
      if (o.type == 1 && !head && o.content.size() >= 3) head = o;
    });
    if (!head) return failed(std::errc::invalid_argument);
    const View c = head->content;
    const unsigned profile = c[0] >> 5U;
    if (profile != 0) return failed(std::errc::not_supported);
    // Behind the profile and two flags: no times (1 bit), no delays (1), one operating point (5), its number (12), the level (5).
    const uint32_t bits = uint32_t{c[0]} << 16U | uint32_t{c[1]} << 8U | c[2];
    const bool reduced = (c[0] >> 3U & 1U) != 0;
    const bool times = (c[0] >> 2U & 1U) != 0;
    unsigned level = 8;
    if (reduced) level = bits >> 14U & 31U;
    else if (!times && c.size() >= 4) level = (bits << 8U | c[3]) >> 3U & 31U;
    b.box("av1C", [&] {
      b.u8(0x81);
      b.u8(level);
      b.u8(0x0C); // 8 bits, 4:2:0
      b.u8(0);
      b.bytes(head->all);
    });
  } else if (codec == Codec::Vp8 || codec == Codec::Vp9) {
    unsigned profile = 0;
    if (codec == Codec::Vp9) {
      if (key.empty()) return failed(std::errc::invalid_argument);
      profile = (key[0] >> 5U & 1U) | (key[0] >> 3U & 2U);
      if (profile != 0) return failed(std::errc::not_supported);
    }
    b.full("vpcC", 1, 0, [&] {
      b.u8(profile);
      b.u8(41);
      b.u8(8U << 4U | 1U << 1U);
      b.u8(2); // colours: not said
      b.u8(2);
      b.u8(2);
      b.u16(0);
    });
  }
  return std::move(b.out);
}

std::string_view entry_of(Codec codec) {
  constexpr std::array<std::string_view, 6> kNames{"jpeg", "avc1", "hvc1", "vp08", "vp09", "av01"};
  return kNames[static_cast<std::size_t>(codec)];
}

} // namespace

struct Mp4File::State {
  struct Waiting { // its parts are in `io`
    std::chrono::microseconds taken;
    uint32_t size;
    bool key;
    std::shared_ptr<const void> keeper;
  };
  struct Sample { // in the file
    uint32_t size;
    uint32_t ticks : 31;
    uint32_t key : 1;
  };
  struct Chunk {
    uint64_t at;
    uint32_t samples;
  };

  int fd = -1;
  Codec codec{};
  uint32_t width = 0;
  uint32_t height = 0;
  Bytes settings;
  uint64_t size = 0; ///< Of the file, as far as it is good.
  uint64_t large_at = 0; ///< Where the small box is.
  bool broken = false;

  std::vector<Waiting> waiting;
  std::vector<std::array<uint8_t, 4>> lengths; ///< For the parts, which have start codes.
  struct Piece {
    const uint8_t *data; ///< Null: the next of `lengths`.
    std::size_t size;
  };
  std::vector<Piece> pieces;
  uint64_t waiting_bytes = 0;

  std::vector<Sample> samples;
  std::vector<Chunk> chunks;
  uint64_t ticks = 0; ///< Until the end of `samples`.
  uint32_t last_ticks = kTicks / 30;
  std::optional<std::chrono::microseconds> last_taken;
  uint32_t fragments = 0;

  State() = default;
  State(const State &) = delete;
  State &operator=(const State &) = delete;
  ~State() {
    if (fd >= 0) ::close(fd);
  }

  Result<void> put(std::span<iovec> io) {
    while (!io.empty()) {
      const auto n = ::writev(fd, io.data(), static_cast<int>(std::min<std::size_t>(io.size(), IOV_MAX)));
      if (n < 0) {
        if (errno == EINTR) continue;
        return failed_call(errno);
      }
      auto left = static_cast<std::size_t>(n);
      while (!io.empty() && left >= io.front().iov_len) {
        left -= io.front().iov_len;
        io = io.subspan(1);
      }
      if (left > 0) {
        io.front().iov_base = static_cast<uint8_t *>(io.front().iov_base) + left;
        io.front().iov_len -= left;
      }
    }
    return {};
  }
  /// Everything or nothing.
  Result<void> append(std::span<iovec> io, uint64_t bytes) {
    if (const auto r = put(io); !r) {
      broken = true;
      if (::ftruncate(fd, static_cast<off_t>(size)) == 0) (void)::lseek(fd, static_cast<off_t>(size), SEEK_SET);
      return r;
    }
    size += bytes;
    return {};
  }
  Result<void> append(const Bytes &b) {
    std::array<iovec, 1> io{{{.iov_base = const_cast<uint8_t *>(b.data()), .iov_len = b.size()}}}; // NOLINT(cppcoreguidelines-pro-type-const-cast)
    return append(io, b.size());
  }

  /// @param whole With the index of all samples; otherwise for fragments that follow.
  [[nodiscard]] Bytes moov(bool whole) const {
    Boxes b;
    const auto ms = whole ? static_cast<uint32_t>(std::min<uint64_t>(ticks / (kTicks / 1000), UINT32_MAX)) : 0;
    b.box("moov", [&] {
      b.full("mvhd", 0, 0, [&] {
        b.zeros(8);
        b.u32(1000);
        b.u32(ms);
        b.u32(0x10000);
        b.u16(0x100);
        b.zeros(10);
        b.matrix();
        b.zeros(24);
        b.u32(2);
      });
      b.box("trak", [&] {
        b.full("tkhd", 0, 3, [&] {
          b.zeros(8);
          b.u32(1);
          b.u32(0);
          b.u32(ms);
          b.zeros(16);
          b.matrix();
          b.u32(width << 16U);
          b.u32(height << 16U);
        });
        b.box("mdia", [&] {
          b.full("mdhd", 1, 0, [&] {
            b.zeros(16);
            b.u32(kTicks);
            b.u64(whole ? ticks : 0);
            b.u16(0x55C4); // no language
            b.u16(0);
          });
          b.full("hdlr", 0, 0, [&] {
            b.u32(0);
            b.text("vide");
            b.zeros(12);
            b.text(std::string_view("video\0", 6));
          });
          b.box("minf", [&] {
            b.full("vmhd", 0, 1, [&] { b.zeros(8); });
            b.box("dinf", [&] {
              b.full("dref", 0, 0, [&] {
                b.u32(1);
                b.full("url ", 0, 1, [] {});
              });
            });
            b.box("stbl", [&] { table(b, whole); });
          });
        });
      });
      if (!whole)
        b.box("mvex", [&] {
          b.full("trex", 0, 0, [&] {
            b.u32(1);
            b.u32(1);
            b.zeros(12);
          });
        });
    });
    return std::move(b.out);
  }

  void table(Boxes &b, bool whole) const {
    b.full("stsd", 0, 0, [&] {
      b.u32(1);
      b.box(entry_of(codec), [&] {
        b.zeros(6);
        b.u16(1);
        b.zeros(16);
        b.u16(width);
        b.u16(height);
        b.u32(0x480000);
        b.u32(0x480000);
        b.u32(0);
        b.u16(1);
        b.zeros(32);
        b.u16(24);
        b.u16(0xFFFF);
        b.bytes(settings);
      });
    });
    const std::span<const Sample> all = whole ? std::span<const Sample>(samples) : std::span<const Sample>();
    // Entries that say the same are one with a number.
    const auto runs = [&](std::string_view type, auto &&each) {
      b.full(type, 0, 0, [&] {
        const std::size_t at = b.out.size();
        b.u32(0);
        b.set32(at, each());
      });
    };
    runs("stts", [&] {
      uint32_t n = 0;
      for (std::size_t i = 0; i < all.size(); ++n) {
        std::size_t k = i;
        while (k < all.size() && all[k].ticks == all[i].ticks) ++k;
        b.u32(static_cast<uint32_t>(k - i));
        b.u32(all[i].ticks);
        i = k;
      }
      return n;
    });
    if (whole && std::ranges::any_of(all, [](const Sample &s) { return s.key == 0; }))
      runs("stss", [&] {
        uint32_t n = 0;
        for (std::size_t i = 0; i < all.size(); ++i) {
          if (all[i].key == 0) continue;
          b.u32(static_cast<uint32_t>(i + 1));
          ++n;
        }
        return n;
      });
    runs("stsc", [&] {
      uint32_t n = 0;
      for (std::size_t i = 0; whole && i < chunks.size(); ++i) {
        if (i > 0 && chunks[i].samples == chunks[i - 1].samples) continue;
        b.u32(static_cast<uint32_t>(i + 1));
        b.u32(chunks[i].samples);
        b.u32(1);
        ++n;
      }
      return n;
    });
    b.full("stsz", 0, 0, [&] {
      b.u32(0);
      b.u32(static_cast<uint32_t>(all.size()));
      for (const Sample &s : all) b.u32(s.size);
    });
    if (whole)
      b.full("co64", 0, 0, [&] {
        b.u32(static_cast<uint32_t>(chunks.size()));
        for (const Chunk &c : chunks) b.u64(c.at);
      });
    else // macOS reads nothing but the first picture of a file with an empty co64
      b.full("stco", 0, 0, [&] { b.u32(0); });
  }

  Result<void> begin(View key) {
    auto s = settings_of(codec, key);
    if (!s) return std::unexpected(s.error());
    settings = std::move(*s);
    Boxes b;
    b.box("ftyp", [&] {
      b.text("isom");
      b.u32(0x200);
      b.text("isomiso6mp41");
    });
    large_at = b.out.size();
    b.box("free", [&] { b.zeros(8); });
    b.bytes(moov(false));
    return append(b.out);
  }

  /// `next`: when the picture after those that wait was taken.
  Result<void> flush(std::optional<std::chrono::microseconds> next) {
    if (waiting.empty()) return {};
    const std::size_t first = samples.size();
    const uint64_t begin = ticks;
    const int64_t rest_before = rest;
    const uint32_t last_before = last_ticks;
    try {
      return flush_all(next, first, begin);
    } catch (...) { // no memory, and nothing has been written: what waits still does
      samples.resize(first);
      ticks = begin;
      rest = rest_before;
      last_ticks = last_before;
      throw;
    }
  }
  /// Room for so many more, so that push_back() cannot fail.
  template <typename T>
  static void make_room(std::vector<T> &v, std::size_t more) {
    if (v.capacity() - v.size() < more) v.reserve(std::max(v.size() + more, 2 * v.capacity()));
  }
  Result<void> flush_all(std::optional<std::chrono::microseconds> next, std::size_t first, uint64_t begin) {
    make_room(samples, waiting.size());
    make_room(chunks, 1);
    Boxes b;
    std::size_t offset_at = 0;
    b.box("moof", [&] {
      b.full("mfhd", 0, 0, [&] { b.u32(++fragments); });
      b.box("traf", [&] {
        b.full("tfhd", 0, 0x020000, [&] { b.u32(1); });
        b.full("tfdt", 1, 0, [&] { b.u64(begin); });
        b.full("trun", 0, 0x701, [&] {
          b.u32(static_cast<uint32_t>(waiting.size()));
          offset_at = b.out.size();
          b.u32(0);
          for (std::size_t i = 0; i < waiting.size(); ++i) {
            const auto until = i + 1 < waiting.size() ? std::optional(waiting[i + 1].taken) : next;
            if (until) {
              const auto us = std::clamp<int64_t>((*until - waiting[i].taken).count(), 12, 3'600'000'000);
              // From the beginning, so that nothing adds up.
              last_ticks = static_cast<uint32_t>(std::max<int64_t>((us * (kTicks / 1000) + rest) / 1000, 1));
              rest = us * (kTicks / 1000) + rest - int64_t{last_ticks} * 1000;
            }
            samples.push_back({.size = waiting[i].size, .ticks = last_ticks, .key = waiting[i].key ? 1U : 0U});
            ticks += last_ticks;
            b.u32(last_ticks);
            b.u32(waiting[i].size);
            b.u32(waiting[i].key ? kKeySample : kOtherSample);
          }
        });
      });
    });
    b.set32(offset_at, static_cast<uint32_t>(b.out.size() + 8));
    b.u32(static_cast<uint32_t>(waiting_bytes + 8));
    b.text("mdat");

    std::vector<iovec> io;
    io.reserve(pieces.size() + 1);
    io.push_back({.iov_base = b.out.data(), .iov_len = b.out.size()});
    std::size_t length = 0;
    for (const Piece &p : pieces)
      io.push_back({.iov_base = p.data != nullptr ? const_cast<uint8_t *>(p.data) : lengths[length++].data(), .iov_len = p.size}); // NOLINT(cppcoreguidelines-pro-type-const-cast)
    const uint64_t data_at = size + b.out.size();
    const auto r = append(io, b.out.size() + waiting_bytes);
    if (r) {
      chunks.push_back({.at = data_at, .samples = static_cast<uint32_t>(waiting.size())});
    } else {
      samples.resize(first);
      ticks = begin;
    }
    waiting.clear();
    pieces.clear();
    lengths.clear();
    waiting_bytes = 0;
    return r;
  }
  int64_t rest = 0; ///< Thousandths of a tick.

  uint32_t add(View picture) {
    uint64_t bytes = 0;
    const auto part = [&](View p) {
      pieces.push_back({p.data(), p.size()});
      bytes += p.size();
    };
    if (codec == Codec::H264 || codec == Codec::H265) {
      each_part(picture, [&](View p) {
        if (is_setting(codec, p) || is_delimiter(codec, p)) return;
        const auto n = static_cast<uint32_t>(p.size());
        lengths.push_back({static_cast<uint8_t>(n >> 24U), static_cast<uint8_t>(n >> 16U), static_cast<uint8_t>(n >> 8U), static_cast<uint8_t>(n)});
        pieces.push_back({nullptr, 4});
        bytes += 4;
        part(p);
      });
    } else if (codec == Codec::Av1) {
      each_obu(picture, [&](const Obu &o) {
        if (o.type != 2) part(o.all);
      });
    } else if (!picture.empty()) {
      part(picture);
    }
    waiting_bytes += bytes;
    return static_cast<uint32_t>(bytes);
  }
};

Mp4File::Mp4File(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
Mp4File::~Mp4File() { (void)finish(); }

Result<std::unique_ptr<Mp4File>> Mp4File::create(const std::string &path, Codec codec, uint32_t width, uint32_t height) {
  if (width == 0 || height == 0 || width > 0xFFFF || height > 0xFFFF || static_cast<std::size_t>(codec) > 5) return failed(std::errc::invalid_argument);
  auto s = std::make_unique<State>();
  s->codec = codec;
  s->width = width;
  s->height = height;
  s->fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644); // NOLINT(cppcoreguidelines-pro-type-vararg)
  if (s->fd < 0) return failed_call(errno);
  return std::unique_ptr<Mp4File>(new Mp4File(std::move(s)));
}

Result<void> Mp4File::write(View picture, std::chrono::microseconds taken, bool key, std::shared_ptr<const void> keeper) {
  State &s = *state_;
  if (s.fd < 0 || s.broken) return failed(std::errc::bad_file_descriptor);
  if (picture.empty() || picture.size() > INT32_MAX) return failed(std::errc::invalid_argument);
  if (s.size == 0) {
    if (!key) return failed(std::errc::invalid_argument);
    if (const auto r = s.begin(picture); !r) return r;
  } else if (key) {
    const auto now = settings_of(s.codec, picture);
    if (!now) return std::unexpected(now.error());
    if (*now != s.settings) return failed(std::errc::invalid_argument);
  }
  if (s.last_taken) taken = std::max(taken, *s.last_taken + std::chrono::microseconds(12));
  if (!s.waiting.empty() && (taken - s.waiting.front().taken >= std::chrono::seconds(1) || s.waiting_bytes > (64U << 20U)))
    if (const auto r = s.flush(taken); !r) return r;
  s.make_room(s.waiting, 1);
  const std::size_t pieces = s.pieces.size();
  const std::size_t lengths = s.lengths.size();
  uint32_t size = 0;
  try {
    size = s.add(picture);
  } catch (...) { // not half of it
    s.pieces.erase(s.pieces.begin() + static_cast<std::ptrdiff_t>(pieces), s.pieces.end());
    s.lengths.erase(s.lengths.begin() + static_cast<std::ptrdiff_t>(lengths), s.lengths.end());
    throw;
  }
  if (size == 0) return failed(std::errc::invalid_argument); // nothing but a start code, for example
  s.last_taken = taken;
  s.waiting.push_back({.taken = taken, .size = size, .key = key, .keeper = std::move(keeper)});
  return {};
}

Result<void> Mp4File::finish() noexcept {
  if (state_->fd < 0) return {};
  Result<void> r = std::unexpected(std::make_error_code(std::errc::not_enough_memory));
  try {
    r = write_rest();
  } catch (const std::bad_alloc &) {} // NOLINT(bugprone-empty-catch): what has been written so far can be played
  if (::close(std::exchange(state_->fd, -1)) != 0 && r) r = failed_call(errno);
  return r;
}
Result<void> Mp4File::write_rest() {
  State &s = *state_;
  Result<void> r = s.broken ? Result<void>{} : s.flush(std::nullopt); // has been said before
  if (!s.chunks.empty()) {
    const uint64_t end = s.size;
    auto index = s.append(s.moov(true));
    if (index) {
      Boxes b;
      b.u32(1);
      b.text("mdat");
      b.u64(end - s.large_at);
      if (::pwrite(s.fd, b.out.data(), b.out.size(), static_cast<off_t>(s.large_at)) != static_cast<ssize_t>(b.out.size())) index = failed_call(errno);
    }
    if (r && !index) r = index; // it can be played all the same
  }
  return r;
}

uint64_t Mp4File::pictures() const noexcept { return state_->samples.size(); }
uint64_t Mp4File::bytes() const noexcept { return state_->size; }
std::chrono::microseconds Mp4File::length() const noexcept { return std::chrono::microseconds(state_->ticks * 100 / 9); }

} // namespace qbuem::video
