// Which encoders there are, and what browsers call their codecs.

#include "internal.hpp"

#include <algorithm>
#include <array>
#include <format>

namespace qbuem::video {

using detail::failed;

namespace {

constexpr std::array<std::string_view, 6> kNames{"jpeg", "h264", "h265", "vp8", "vp9", "av1"};

struct Makers {
  std::mutex mutex;
  std::array<std::vector<std::shared_ptr<const EncoderMaker>>, kNames.size()> all;
};
Makers &makers() {
  static Makers m;
  return m;
}

/// What is in a part (NAL unit) after its header, without the bytes that only keep start codes apart. The first of that type.
std::vector<uint8_t> part_of(std::span<const uint8_t> data, bool hevc, int type, std::size_t most) {
  for (std::size_t i = 0; i + 4 < data.size(); ++i) {
    if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) continue;
    const uint8_t head = data[i + 3];
    if ((hevc ? head >> 1U & 0x3FU : head & 0x1FU) != static_cast<unsigned>(type)) continue;
    std::vector<uint8_t> out;
    int zeros = 0;
    for (std::size_t k = i + (hevc ? 5 : 4); k < data.size() && out.size() < most; ++k) {
      if (zeros >= 2 && data[k] == 3) {
        zeros = 0;
        continue;
      }
      if (zeros >= 2 && data[k] < 3) break; // the next one
      zeros = data[k] == 0 ? zeros + 1 : 0;
      out.push_back(data[k]);
    }
    return out;
  }
  return {};
}

std::string h265_text(std::span<const uint8_t> key) {
  // A byte of others, then the profile (1), what it is compatible with (4), what it promises (6), and the level (1).
  const auto sps = part_of(key, true, 33, 13);
  if (sps.size() < 13) return {};
  const unsigned space = sps[1] >> 6U;
  uint32_t compatible = 0; // the other way round
  for (std::size_t i = 0; i < 32; ++i)
    if ((sps[2 + i / 8] >> (7 - i % 8) & 1U) != 0) compatible |= uint32_t{1} << i;
  std::string s = "hev1.";
  if (space != 0) s += static_cast<char>('A' + static_cast<int>(space) - 1);
  s += std::format("{}.{:X}.{}{}", sps[1] & 0x1FU, compatible, (sps[1] >> 5U & 1U) != 0 ? 'H' : 'L', sps[12]);
  std::size_t last = 6;
  while (last > 0 && sps[5 + last] == 0) --last;
  for (std::size_t i = 0; i < last; ++i) s += std::format(".{:X}", sps[6 + i]);
  return s;
}

std::string av1_text(std::span<const uint8_t> key) {
  for (std::size_t at = 0; at + 1 < key.size();) {
    const uint8_t head = key[at++];
    if ((head & 4U) != 0) ++at; // an extension
    std::size_t size = 0;
    if ((head & 2U) == 0) {
      size = key.size() - std::min(at, key.size());
    } else {
      bool more = true;
      for (unsigned shift = 0; more && shift < 35 && at < key.size(); shift += 7) {
        size |= std::size_t{key[at] & 0x7FU} << shift;
        more = (key[at++] & 0x80U) != 0;
      }
    }
    if (at > key.size() || size > key.size() - at) return {};
    if ((head >> 3U & 15U) == 1 && size >= 1) { // the header of the sequence
      // Its level is behind parts of various lengths. 4.0 is for 1080p with 30 pictures, and decoders go by the data anyway.
      return std::format("av01.{}.08M.08", key[at] >> 5U);
    }
    at += size;
  }
  return {};
}

} // namespace

std::string_view name_of(Codec codec) noexcept { return kNames[std::min<std::size_t>(static_cast<std::size_t>(codec), kNames.size() - 1)]; }
std::optional<Codec> codec_of(std::string_view name) noexcept {
  const auto it = std::ranges::find(kNames, name);
  if (it == kNames.end()) return std::nullopt;
  return static_cast<Codec>(it - kNames.begin());
}

std::string codec_text(Codec codec, std::span<const uint8_t> key) {
  switch (codec) {
  case Codec::Jpeg: return "jpeg";
  case Codec::H264: {
    const auto sps = part_of(key, false, 7, 3);
    return sps.size() < 3 ? std::string() : std::format("avc1.{:02x}{:02x}{:02x}", sps[0], sps[1], sps[2]);
  }
  case Codec::H265: return h265_text(key);
  case Codec::Vp8: return "vp8";
  case Codec::Vp9: return key.empty() ? "" : std::format("vp09.{:02}.41.08", (key[0] >> 5U & 1U) | (key[0] >> 3U & 2U)); // up to 4.1: 1080p with 60 pictures
  case Codec::Av1: return av1_text(key);
  }
  return {};
}

void add_encoder(Codec codec, EncoderMaker maker) {
  auto &m = makers();
  const std::scoped_lock lock(m.mutex);
  auto &all = m.all.at(static_cast<std::size_t>(codec));
  all.insert(all.begin(), std::make_shared<const EncoderMaker>(std::move(maker)));
}

Result<std::unique_ptr<Encoder>> make_encoder(Codec codec, const EncoderOptions &options) {
  auto &m = makers();
  std::vector<std::shared_ptr<const EncoderMaker>> all;
  {
    const std::scoped_lock lock(m.mutex);
    all = m.all.at(static_cast<std::size_t>(codec));
  }
  for (const auto &make : all) {
    auto e = (*make)(options);
    if (e || e.error() != std::errc::not_supported) return e;
  }
  if (codec == Codec::Jpeg && options.name.empty()) return jpeg_encoder(options.quality);
#ifdef __APPLE__
  if (options.name.empty() || options.name == "videotoolbox") return detail::toolbox_encoder(codec, options);
#endif
  return failed(std::errc::not_supported);
}
bool can_encode(Codec codec) { return make_encoder(codec).has_value(); }

} // namespace qbuem::video
