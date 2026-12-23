#pragma once

/**
 * @file qbuem/middleware/static_files.hpp
 * @brief Answers requests with files. `App::serve_static()` does it for a whole directory.
 * @ingroup qbuem_middleware
 */

#include <qbuem/http/request.hpp>
#include <qbuem/http/response.hpp>

#include <array>
#include <charconv>
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>

namespace qbuem::middleware {

/**
 * Return the MIME type for a file extension (including the leading dot).
 * Returns "application/octet-stream" for unknown extensions.
 */
inline std::string_view mime_type(std::string_view ext) {
  static constexpr std::pair<std::string_view, std::string_view> kTable[] = {
      // Text
      {".html",  "text/html; charset=utf-8"},
      {".htm",   "text/html; charset=utf-8"},
      {".css",   "text/css; charset=utf-8"},
      {".js",    "text/javascript; charset=utf-8"},
      {".mjs",   "text/javascript; charset=utf-8"},
      {".txt",   "text/plain; charset=utf-8"},
      {".md",    "text/markdown; charset=utf-8"},
      {".csv",   "text/csv; charset=utf-8"},
      // Data
      {".json",  "application/json"},
      {".xml",   "application/xml"},
      {".pdf",   "application/pdf"},
      {".wasm",  "application/wasm"},
      {".zip",   "application/zip"},
      {".gz",    "application/gzip"},
      // Images
      {".png",   "image/png"},
      {".jpg",   "image/jpeg"},
      {".jpeg",  "image/jpeg"},
      {".gif",   "image/gif"},
      {".svg",   "image/svg+xml"},
      {".ico",   "image/x-icon"},
      {".webp",  "image/webp"},
      {".avif",  "image/avif"},
      // Fonts
      {".woff",  "font/woff"},
      {".woff2", "font/woff2"},
      {".ttf",   "font/ttf"},
      {".otf",   "font/otf"},
      // Audio / Video
      {".mp3",   "audio/mpeg"},
      {".ogg",   "audio/ogg"},
      {".mp4",   "video/mp4"},
      {".webm",  "video/webm"},
  };
  for (const auto &[e, type] : kTable)
    if (ascii_iequals(e, ext)) return type;
  return "application/octet-stream";
}

/**
 * Extract the file extension from a path (e.g., "/foo/bar.js" → ".js").
 * Returns empty string_view if no extension is present.
 */
inline std::string_view file_extension(std::string_view path) {
  size_t dot = path.rfind('.');
  if (dot == std::string_view::npos) return {};
  size_t slash = path.rfind('/');
  if (slash != std::string_view::npos && dot < slash) return {};
  return path.substr(dot);
}

/**
 * @brief Answers with a file.
 *
 * Sets `Content-Type`, `ETag` and `Last-Modified`; 404 if there is no such file or it is not a
 * regular one. The server then answers `If-None-Match` and `Range` by itself, and sends the file
 * with sendfile(2) without reading it into memory.
 *
 * @param fs_path Is opened as it is: never pass on a path from a request without a check. Symbolic
 *                links are followed. `App::serve_static()` refuses `..`.
 */
inline void serve_file(std::string_view fs_path, Response &res) {
  std::array<char, 1024> path; // NOLINT(cppcoreguidelines-pro-type-member-init)
  std::string long_path;
  const char *name = path.data();
  if (fs_path.size() < path.size()) {
    fs_path.copy(path.data(), fs_path.size());
    path[fs_path.size()] = '\0';
  } else {
    long_path = fs_path;
    name = long_path.c_str();
  }
  struct ::stat st{};
  if (fs_path.find('\0') != std::string_view::npos || ::stat(name, &st) != 0 || !S_ISREG(st.st_mode)) {
    res.status(404).body("Not Found");
    return;
  }

  // Changes with every write, or replacement, of the file: size, time in nanoseconds and inode.
#ifdef __APPLE__
  const struct ::timespec changed = st.st_mtimespec;
#else
  const struct ::timespec changed = st.st_mtim;
#endif
  std::array<char, 80> tag; // NOLINT(cppcoreguidelines-pro-type-member-init)
  char *end = tag.data();
  const auto put = [&](char before, uint64_t v) {
    *end++ = before;
    end = std::to_chars(end, end + 16, v, 16).ptr; // 4 of them are 68 characters at most
  };
  put('"', static_cast<uint64_t>(st.st_size));
  put('-', static_cast<uint64_t>(changed.tv_sec));
  put('.', static_cast<uint64_t>(changed.tv_nsec));
  put('-', static_cast<uint64_t>(st.st_ino));
  *end++ = '"';

  res.status(200)
      .header("Content-Type", mime_type(file_extension(fs_path)))
      .header("ETag", std::string_view(tag.data(), end))
      .last_modified(changed.tv_sec);
  res.sendfile_path(fs_path, static_cast<size_t>(st.st_size));
}

} // namespace qbuem::middleware
