#pragma once

/**
 * @file qbuem/video/control.hpp
 * @brief Values that can be changed while everything runs: of a camera, a filter, an encoder, or your own.
 * @ingroup qbuem_video
 *
 * A Panel puts them together under names such as `camera.exposure`, and takes orders as text. That is all that a command
 * line or a web page needs; web.hpp has the HTTP side.
 *
 * @code
 * video::Panel panel;
 * panel.add("camera", source->controls());
 * panel.add("picture", chain.controls());
 *
 * panel.set("camera.brightness", "120");       // checked: range, choices, whether it can be written
 * panel.command("get picture.blur.radius");    // for a console
 * panel.json();                                // for a page
 * @endcode
 */

#include <qbuem/common.hpp>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qbuem::video {

/// A value that can be changed, and what is known about it.
struct Control {
  /// What kind of value it is.
  enum class Kind : uint8_t {
    Integer,
    Real,
    Toggle, ///< 0 or 1.
    Choice, ///< Which of `choices`, from 0.
    Button, ///< Does something when it is set. Has no value.
  };
  std::string name{}; ///< Lower case, digits, `_`, and `.` between groups.
  Kind kind = Kind::Real; ///< What it is.
  double min = 0; ///< The least that is allowed.
  /// The most that is allowed.
  double max = 1;
  double preset = 0; ///< The value in the beginning.
  std::vector<std::string> choices{}; ///< Names, for a Choice.
  bool read_only = false; ///< It can be looked at, but not changed.
};
/// In lower case, such as "integer".
[[nodiscard]] std::string_view name_of(Control::Kind kind) noexcept;

/// Something with values that can be changed. All functions may be called from any thread, and return soon.
class Controls {
public:
  Controls() = default;
  Controls(const Controls &) = delete;
  Controls &operator=(const Controls &) = delete;
  virtual ~Controls() = default;

  /// All of them, as they are now.
  [[nodiscard]] virtual std::vector<Control> list() const = 0;
  /// `no_such_file_or_directory` if there is none of that name.
  [[nodiscard]] virtual Result<double> get(std::string_view name) const = 0;
  /// Also `result_out_of_range`, and `operation_not_permitted` if it is read only.
  virtual Result<void> set(std::string_view name, double value) = 0;
};

/// The usual way to have some: a list of functions. add() them before others use it.
class ControlSet final : public Controls {
public:
  /// Gives the value.
  using Getter = std::function<Result<double>()>;
  /// Takes the value.
  using Setter = std::function<Result<void>(double)>;

  /// The functions may be called from any thread, also at the same time. `set` gets only values that are allowed.
  ControlSet &add(Control control, Getter get, Setter set = {});
  /// A variable, which is set to `preset`. It must live as long as this.
  ControlSet &add(Control control, std::atomic<double> &value);

  /// In the order in which they were added.
  [[nodiscard]] std::vector<Control> list() const override;
  [[nodiscard]] Result<double> get(std::string_view name) const override;
  Result<void> set(std::string_view name, double value) override;

private:
  struct Entry {
    Control control;
    Getter get;
    Setter set;
  };
  [[nodiscard]] const Entry *find(std::string_view name) const noexcept;
  std::vector<Entry> entries_;
};

/// `value` as it is in `control`: whole numbers for all but Real, and inside the range.
Result<double> check(const Control &control, double value);
/// From text: a number, `on` or `off` for a Toggle, the name of a choice.
Result<double> parse(const Control &control, std::string_view text);
/// The other way.
std::string to_text(const Control &control, double value);

/// Controls of several things under one roof. From any thread.
class Panel final : public Controls {
public:
  Panel() = default;

  /// Its names begin with `group.` from now on. Takes the place of an earlier one of that name.
  /// @param controls Must live as long as they are here.
  void add(std::string group, Controls &controls);
  /// The same, and keeps them alive.
  void add(std::string group, std::shared_ptr<Controls> controls);
  /// Nothing happens if there is no such group.
  void remove(std::string_view group);

  /// Those of all groups, with the names that they have here.
  [[nodiscard]] std::vector<Control> list() const override;
  [[nodiscard]] Result<double> get(std::string_view name) const override;
  Result<void> set(std::string_view name, double value) override;
  /// The same from a text, see parse().
  Result<void> set(std::string_view name, std::string_view text);

  /// An array of objects: name, kind, value, min, max, preset, choices, read_only.
  [[nodiscard]] std::string json() const;
  /// One line of a console: `list`, `get NAME`, `set NAME VALUE`, `help`. What to print.
  std::string command(std::string_view line);

private:
  struct Group {
    std::string name;
    std::shared_ptr<Controls> controls;
  };
  [[nodiscard]] std::vector<Group> groups() const;
  /// The controls and the name there.
  [[nodiscard]] std::pair<std::shared_ptr<Controls>, std::string_view> find(std::string_view name) const;
  mutable std::mutex mutex_;
  std::vector<Group> groups_;
};

} // namespace qbuem::video
