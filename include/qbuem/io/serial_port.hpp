#pragma once

/**
 * @file qbuem/io/serial_port.hpp
 * @brief Devices at a serial line: sensors, GPS receivers, microcontrollers.
 * @ingroup qbuem_io_buffers
 *
 * @code
 * auto port = SerialPort::open("/dev/cu.usbserial-110", {.baud = 115200});      // Linux: /dev/ttyUSB0
 * if (!port) co_return;
 * std::array<std::byte, 256> buf;
 * while (auto n = co_await port->read(buf)) {
 *   if (*n == 0) break;                                                         // it was pulled out
 *   take(std::span(buf).first(*n));                                             // a part of a line, or several
 * }
 * @endcode
 */

#include <qbuem/common.hpp>
#include <qbuem/core/awaiters.hpp>
#include <qbuem/core/task.hpp>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace qbuem {

/** @brief How the line is set. Both ends have to agree. */
struct SerialOptions {
  /// A bit for each byte that shows some errors.
  enum class Parity : uint8_t { None, Even, Odd };
  uint32_t baud = 115200; ///< One of the usual ones, 1200 to 230400; on Linux up to 4000000. Others: `invalid_argument`.
  uint8_t data_bits = 8;  ///< 5 to 8.
  uint8_t stop_bits = 1;  ///< 1 or 2.
  Parity parity = Parity::None; ///< None is usual.
  bool hardware_flow_control = false; ///< RTS and CTS.
};

/** @brief A serial line, for bytes as they are. For one reader and one writer at a time, in a thread with a reactor. */
class SerialPort {
public:
  SerialPort() = default;
  SerialPort(SerialPort &&o) noexcept : fd_(std::exchange(o.fd_, -1)) {}
  SerialPort &operator=(SerialPort &&o) noexcept {
    if (this != &o) {
      close();
      fd_ = std::exchange(o.fd_, -1);
    }
    return *this;
  }
  SerialPort(const SerialPort &) = delete;
  SerialPort &operator=(const SerialPort &) = delete;
  ~SerialPort() { close(); }

  /**
   * @brief Open and set a line. No other program can open it then. What has come in before is thrown away.
   *
   * @param path On macOS take the `/dev/cu.` one: the `/dev/tty.` one waits for a modem.
   * @returns `invalid_argument` for settings that nobody has, or, if the system says so, that this device does not have.
   */
  [[nodiscard]] static Result<SerialPort> open(const std::string &path, const SerialOptions &options = {}) {
    const auto speed = speed_of(options.baud);
    if (!speed || options.data_bits < 5 || options.data_bits > 8 || options.stop_bits < 1 || options.stop_bits > 2)
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    SerialPort p;
    p.fd_ = ::open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    termios t{};
    if (p.fd_ < 0 || ::tcgetattr(p.fd_, &t) != 0) return std::unexpected(std::error_code(errno, std::system_category()));
    ::cfmakeraw(&t);
    constexpr tcflag_t kFlow = CRTSCTS;
    t.c_cflag &= ~static_cast<tcflag_t>(CSIZE | CSTOPB | PARENB | PARODD | kFlow);
    constexpr std::array<tcflag_t, 4> kSizes{CS5, CS6, CS7, CS8};
    t.c_cflag |= static_cast<tcflag_t>(CLOCAL | CREAD) | kSizes[options.data_bits - 5U];
    if (options.stop_bits == 2) t.c_cflag |= CSTOPB;
    if (options.parity != SerialOptions::Parity::None) t.c_cflag |= PARENB;
    if (options.parity == SerialOptions::Parity::Odd) t.c_cflag |= PARODD;
    if (options.hardware_flow_control) t.c_cflag |= kFlow;
    t.c_cc[VMIN] = 1; // so that nothing there is EAGAIN, and 0 the end
    t.c_cc[VTIME] = 0;
    if (::cfsetispeed(&t, *speed) != 0 || ::cfsetospeed(&t, *speed) != 0 || ::tcsetattr(p.fd_, TCSANOW, &t) != 0 ||
        ::ioctl(p.fd_, TIOCEXCL) != 0 || ::tcflush(p.fd_, TCIFLUSH) != 0)
      return std::unexpected(std::error_code(errno, std::system_category()));
    return p;
  }

  /** @brief `co_await`: how many bytes have come, at least one. 0: the device is gone; some systems give `io_error` for that. */
  [[nodiscard]] auto read(std::span<std::byte> to) const {
    return detail::SocketCall<EventType::Read, ReadOp>(fd_, ReadOp{to});
  }
  /** @brief Write all of it. That means that the system has it, not that it has gone through the line. */
  [[nodiscard]] Task<Result<void>> write(std::span<const std::byte> data) const {
    while (!data.empty()) {
      const auto n = co_await detail::SocketCall<EventType::Write, WriteOp>(fd_, WriteOp{data});
      if (!n) co_return std::unexpected(n.error());
      data = data.subspan(*n);
    }
    co_return {};
  }

  /** @brief For what is not here, as `ioctl()`. */
  [[nodiscard]] int fd() const noexcept { return fd_; }
  /// Is a line open?
  [[nodiscard]] bool is_open() const noexcept { return fd_ >= 0; }
  /** @brief Nobody may wait for it any more. */
  void close() noexcept {
    if (fd_ < 0) return;
    (void)::ioctl(fd_, TIOCNXCL); // a pseudo terminal remembers it as long as its other end is open
    ::close(std::exchange(fd_, -1));
  }

private:
  struct ReadOp {
    std::span<std::byte> to;
    ssize_t operator()(int fd) const noexcept { return ::read(fd, to.data(), to.size()); }
    static std::size_t value(ssize_t n) noexcept { return static_cast<std::size_t>(n); }
  };
  struct WriteOp {
    std::span<const std::byte> data;
    ssize_t operator()(int fd) const noexcept { return ::write(fd, data.data(), data.size()); }
    static std::size_t value(ssize_t n) noexcept { return static_cast<std::size_t>(n); }
  };

  static std::optional<speed_t> speed_of(uint32_t baud) noexcept {
    constexpr std::pair<uint32_t, speed_t> kSpeeds[] = {
        {1200, B1200},     {2400, B2400},     {4800, B4800},     {9600, B9600},     {19200, B19200},
        {38400, B38400},   {57600, B57600},   {115200, B115200}, {230400, B230400},
#ifdef __linux__
        {460800, B460800},   {500000, B500000},   {576000, B576000},   {921600, B921600},   {1000000, B1000000}, {1152000, B1152000},
        {1500000, B1500000}, {2000000, B2000000}, {2500000, B2500000}, {3000000, B3000000}, {3500000, B3500000}, {4000000, B4000000},
#endif
    };
    for (const auto &[number, speed] : kSpeeds)
      if (number == baud) return speed;
    return std::nullopt;
  }

  int fd_ = -1;
};

} // namespace qbuem
