#include "syntax.hpp"

#include <qbuem/http/url.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <iterator>
#include <netinet/in.h>

namespace qbuem {

using namespace syntax;

namespace {

std::unexpected<std::error_code> invalid() { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
bool is_alnum(char c) noexcept { return (lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9'); }

/// RFC 3986 §5.2.4
std::string without_dots(std::string_view path) {
  std::string out;
  out.reserve(path.size());
  while (!path.empty()) {
    const size_t end = std::min(path.find('/', 1), path.size());
    const std::string_view part = path.substr(0, end); // "/x"
    const bool last = end == path.size();
    path.remove_prefix(end);
    if (part == "/." || part == "/..") {
      if (part == "/..") out.resize(out.empty() ? 0 : out.rfind('/'));
      if (last) out += '/';
    } else {
      out += part;
    }
  }
  return out;
}

} // namespace

Result<ParsedUrl> ParsedUrl::parse(std::string_view url) {
  ParsedUrl out;
  url = url.substr(0, url.find('#'));
  const size_t colon = url.find("://");
  if (colon != 4 && colon != 5) return invalid();
  for (const char c : url.substr(0, colon)) out.scheme += lower(c);
  if (out.scheme != "http" && out.scheme != "https") return invalid();
  out.port = out.scheme == "http" ? 80 : 443;
  url.remove_prefix(colon + 3);

  const size_t end = std::min(url.find_first_of("/?"), url.size());
  std::string_view host = url.substr(0, end);
  const std::string_view path = url.substr(end);
  std::string_view port;
  if (host.starts_with('[')) {
    const size_t close = host.find(']');
    if (close == std::string_view::npos) return invalid();
    port = host.substr(close + 1);
    if (!port.empty() && port.front() != ':') return invalid();
    host = host.substr(1, close - 1);
    in6_addr a{};
    // Not only for inet_pton() to look at: on macOS it takes anything after a '%', also the end of a line.
    if (host.size() > INET6_ADDRSTRLEN || host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string_view::npos || ::inet_pton(AF_INET6, std::string(host).c_str(), &a) != 1) return invalid();
  } else {
    const size_t at = std::min(host.find(':'), host.size());
    port = host.substr(at);
    host = host.substr(0, at);
    if (host.empty() || host.size() > 253 ||
        !std::ranges::all_of(host, [](char c) { return is_alnum(c) || c == '-' || c == '.' || c == '_'; }))
      return invalid();
  }
  std::ranges::transform(host, std::back_inserter(out.host), lower);
  if (port.size() > 1) { // "host:" is allowed
    unsigned n = 0;
    for (const char c : port.substr(1)) {
      if (c < '0' || c > '9') return invalid();
      n = n * 10 + static_cast<unsigned>(c - '0');
      if (n > 65535) return invalid();
    }
    if (n == 0) return invalid();
    out.port = static_cast<uint16_t>(n);
  }

  if (path.empty() || path.front() == '?') out.path = '/';
  if (!path.empty() && !all(path, kTarget)) return invalid();
  const size_t query = std::min(path.find('?'), path.size());
  out.path.reserve(out.path.size() + path.size());
  std::string dotless;
  if (path.substr(0, query).contains("/.")) dotless = without_dots(path.substr(0, query));
  else if (std::ranges::all_of(path, [](char c) { return static_cast<uint8_t>(c) < 0x80; })) {
    out.path += path; // nearly always
    return out;
  } else dotless = path.substr(0, query);
  const std::string plain = dotless.append(path.substr(query));
  for (const char c : plain) {
    const auto b = static_cast<uint8_t>(c);
    if (b < 0x80) {
      out.path += c;
    } else {
      constexpr std::string_view kHex = "0123456789ABCDEF";
      out.path += {'%', kHex[b >> 4], kHex[b & 15]};
    }
  }
  return out;
}

Result<ParsedUrl> ParsedUrl::resolve(std::string_view reference) const {
  const std::string_view to = reference.substr(0, reference.find('#'));
  const size_t special = to.find_first_of(":/?");
  if (special != std::string_view::npos && to[special] == ':') return parse(to); // it has a scheme
  const std::string origin = scheme + "://" + authority();
  if (to.starts_with("//")) return parse(scheme + ":" + std::string(to));
  if (to.empty()) return *this;
  const std::string_view own = std::string_view(path).substr(0, path.find('?'));
  std::string full;
  if (to.front() == '/') full = to;
  else if (to.front() == '?') full = std::string(own) + std::string(to);
  else full = std::string(own.substr(0, own.rfind('/') + 1)) + std::string(to);
  return parse(origin + full);
}

void ParsedUrl::append_authority(std::string &out) const {
  if (host.contains(':')) out.append("[").append(host).append("]");
  else out += host;
  if (port != (scheme == "https" ? 443 : 80)) out.append(":").append(std::to_string(port));
}

std::string ParsedUrl::authority() const {
  std::string out;
  append_authority(out);
  return out;
}

} // namespace qbuem
