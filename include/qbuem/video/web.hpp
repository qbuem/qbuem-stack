#pragma once

/**
 * @file qbuem/video/web.hpp
 * @brief See and control video with a browser or curl.
 * @ingroup qbuem_video
 *
 * Link to `qbuem-stack::video-web`.
 *
 * @code
 * App app;
 * video::serve(app, "/video", panel, &live);
 * app.listen(8080);
 * @endcode
 *
 * | request | answer |
 * |---------|--------|
 * | `GET /video/controls` | Panel::json() |
 * | `PUT /video/controls/camera.exposure` with the value as the body | 204, 400 if it is not a value for it, 403 if it cannot be changed, 404 |
 * | `GET /video/stream` | the pictures as they come: `<img src="/video/stream">` |
 * | `GET /video/snapshot` | the next one |
 *
 * There is no login: whoever can reach the port can see and control. Put a middleware before it, such as
 * `app.use("/video", middleware::bearer_auth(...))`, or one that looks at Request::remote_addr(). A page of another site
 * cannot change anything, since browsers ask before they send a PUT there.
 */

#include <qbuem/core/cancel.hpp>
#include <qbuem/qbuem_stack.hpp>
#include <qbuem/video/control.hpp>
#include <qbuem/video/stream.hpp>

#include <chrono>
#include <string>
#include <string_view>

namespace qbuem::video {

/// The status for what Panel::set() says.
[[nodiscard]] inline int status_of(std::error_code e) noexcept {
  if (e == std::errc::no_such_file_or_directory) return 404;
  if (e == std::errc::operation_not_permitted) return 403;
  if (e == std::errc::invalid_argument || e == std::errc::result_out_of_range) return 400;
  return 502; // the camera did not want it
}

/// Before `listen()`. `panel` and `live` must live longer than the App.
/// @param live Of an encoder for single pictures, such as jpeg_encoder(). Null: only the controls.
/// @param media_type That of the encoder.
inline void serve(App &app, const std::string &prefix, Panel &panel, Broadcast *live = nullptr, const std::string &media_type = "image/jpeg") {
  app.get(prefix + "/controls", [&panel](const Request &, Response &res) {
    res.status(200).header("Content-Type", "application/json").header("Cache-Control", "no-store").body(panel.json());
  });
  app.put(prefix + "/controls/:name", [&panel](const Request &req, Response &res) {
    std::string_view value = req.body();
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.remove_suffix(1);
    const auto r = panel.set(req.param("name"), value);
    if (r) res.status(204);
    else res.status(status_of(r.error())).header("Content-Type", "text/plain").body(r.error().message() + "\n");
  });
  if (live == nullptr) return;

  app.get(prefix + "/snapshot", AsyncHandler([live, media_type](const Request &, Response &res) -> Task<void> {
            auto viewer = live->subscribe();
            const auto packet = co_await with_timeout(viewer.next(), std::chrono::seconds(5));
            if (!packet || !*packet) {
              res.status(503).body("no picture\n");
              co_return;
            }
            const auto &bytes = (**packet)->bytes;
            res.status(200).header("Content-Type", media_type).header("Cache-Control", "no-store");
            res.body(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
          }));
  app.get(prefix + "/stream", AsyncHandler([live, media_type, &app](const Request &, Response &res) -> Task<void> {
            res.status(200).header("Content-Type", "multipart/x-mixed-replace; boundary=picture").header("Cache-Control", "no-store").header("X-Accel-Buffering", "no");
            auto viewer = live->subscribe();
            std::string part = "--picture\r\n";
            while (res.is_stream_open() && !app.stopping().stop_requested()) {
              const auto packet = co_await with_timeout(viewer.next(), std::chrono::seconds(1));
              if (!packet) continue; // look whether the client is still there
              if (!*packet) break;
              const auto &bytes = (**packet)->bytes;
              part += "Content-Type: " + media_type + "\r\nContent-Length: " + std::to_string(bytes.size()) + "\r\n\r\n";
              part.append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
              part += "\r\n--picture\r\n"; // now, because a browser shows a picture when it sees this
              res.chunk(part);
              part.clear();
              co_await res.flush();
            }
          }));
}

} // namespace qbuem::video
