#include <qbuem/core/error.hpp>
#include <qbuem/video/detect.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <numeric>
#include <optional>

namespace qbuem::video {
namespace {

using accel::Tensor;
using accel::Type;

using qbuem::detail::failed;

/// The last two sizes, if all before them are 1.
std::optional<std::array<std::size_t, 2>> table(const Tensor &t) {
  const std::size_t n = t.shape.size();
  if (n < 2 || !std::all_of(t.shape.begin(), t.shape.end() - 2, [](std::size_t s) { return s == 1; })) return std::nullopt;
  return std::array{t.shape[n - 2], t.shape[n - 1]};
}
bool is_float(const Tensor &t) { return t.type == Type::Float32 || t.type == Type::Float16; }
std::size_t elements(const Tensor &t) { return t.bytes() / accel::size_of(t.type); }

struct Input {
  uint32_t width = 0;
  uint32_t height = 0;
  bool gray = false;
  bool planar = false;
};
std::optional<Input> input_of(const Tensor &t) {
  const auto &s = t.shape;
  const auto as = [](std::size_t h, std::size_t w, bool gray, bool planar) -> std::optional<Input> {
    if (h == 0 || w == 0 || h > Format::kLargest || w > Format::kLargest) return std::nullopt;
    return Input{.width = static_cast<uint32_t>(w), .height = static_cast<uint32_t>(h), .gray = gray, .planar = planar};
  };
  if (t.picture) return as(s[0], s[1], s.size() == 2, false);
  if (s.size() != 4 || s[0] != 1 || (!is_float(t) && t.type != Type::Uint8)) return std::nullopt;
  if (s[1] == 3 || s[1] == 1) return as(s[2], s[3], s[1] == 1, true);
  if (s[3] == 3 || s[3] == 1) return as(s[1], s[2], s[3] == 1, false);
  return std::nullopt;
}

/// Where the outputs are that are looked at, and how many classes there are.
struct Plan {
  Answers answers = Answers::Guess;
  std::size_t classes = 0;
  std::array<std::size_t, 3> outputs{0, 0, 0};
};
std::optional<Plan> plan_of(const std::vector<Tensor> &outputs, Answers wanted, const Input &in) {
  const auto named = [&](std::string_view name) -> std::optional<std::size_t> {
    for (std::size_t i = 0; i < outputs.size(); ++i)
      if (outputs[i].name == name && is_float(outputs[i])) return i;
    return std::nullopt;
  };
  const auto may = [&](Answers a) { return wanted == Answers::Guess || wanted == a; };
  if (may(Answers::Ssd)) {
    const auto boxes = named("detection_boxes");
    const auto classes = named("detection_classes");
    const auto scores = named("detection_scores");
    if (boxes && classes && scores && elements(outputs[*boxes]) == 4 * elements(outputs[*scores]) && elements(outputs[*classes]) == elements(outputs[*scores]))
      return Plan{.answers = Answers::Ssd, .outputs = {*boxes, *classes, *scores}};
  }
  if (may(Answers::Pairs)) {
    const auto where = named("coordinates");
    const auto scores = named("confidence");
    if (where && scores) {
      const auto a = table(outputs[*where]);
      const auto b = table(outputs[*scores]);
      if (a && b && (*a)[1] == 4 && (*a)[0] == (*b)[0]) return Plan{.answers = Answers::Pairs, .classes = (*b)[1], .outputs = {*where, *scores, 0}};
    }
  }
  // The rest has one output that counts. Others, such as masks, are left alone.
  if (outputs.empty() || !is_float(outputs[0])) return std::nullopt;
  const auto t = table(outputs[0]);
  if (t && (*t)[0] > 1 && (*t)[1] > 1) {
    const auto [rows, columns] = *t;
    std::size_t cells = 0;
    for (const std::size_t g : {8U, 16U, 32U}) cells += (in.width / g) * (in.height / g);
    if (rows < columns && rows > 4 && may(Answers::Columns)) return Plan{.answers = Answers::Columns, .classes = rows - 4};
    if (rows > columns && columns > 5) {
      if (rows == cells && may(Answers::Grid)) return Plan{.answers = Answers::Grid, .classes = columns - 5};
      if (may(Answers::Rows)) return Plan{.answers = Answers::Rows, .classes = columns - 5};
    }
    return std::nullopt;
  }
  if (outputs.size() == 1 && may(Answers::Classes) && std::ranges::max(outputs[0].shape) == elements(outputs[0]))
    return Plan{.answers = Answers::Classes, .classes = elements(outputs[0])};
  return std::nullopt;
}

} // namespace

struct Detector::Shared {
  /// For one context.
  struct Place {
    explicit Place(const TensorOptions &o) : tensor(o) {}
    ToTensor tensor;
    std::vector<float> wide; ///< Where the network computes with 16 bits.
    std::array<std::vector<float>, 3> outputs;
  };

  Shared(std::shared_ptr<accel::Engine> e, OffloadPool &t, DetectorOptions o, Input i, Plan p) : engine(std::move(e)), threads(t), options(std::move(o)), input(i), plan(p) {}

  [[nodiscard]] Result<void> prepare(const Frame &frame, const accel::Context &context) const {
    Place &p = *places[context.index()];
    switch (type) {
    case Type::Uint8: return p.tensor(frame, context.input<uint8_t>().first(bytes));
    case Type::Float16: {
      p.wide.resize(p.tensor.size());
      if (auto r = p.tensor(frame, p.wide); !r) return r;
      accel::narrow(p.wide, context.input<uint16_t>());
      return {};
    }
    default: return p.tensor(frame, context.input<float>().first(p.tensor.size()));
    }
  }

  [[nodiscard]] std::span<const float> output(const accel::Context &context, std::size_t which) const {
    const std::size_t i = plan.outputs[which];
    const std::size_t n = sizes[which];
    if (!half[which]) return context.output<float>(i).first(n);
    auto &to = places[context.index()]->outputs[which];
    to.resize(n);
    accel::widen(context.output<uint16_t>(i), to);
    return to;
  }

  [[nodiscard]] Result<std::vector<Thing>> read(const Format &in, const accel::Context &context) const {
    std::vector<Thing> things;
    const auto name = [&](std::size_t label) { return label < options.labels.size() ? std::string_view(options.labels[label]) : std::string_view(); };
    const auto first = output(context, 0);
    if (plan.answers == Answers::Classes) {
      const float sum = std::accumulate(first.begin(), first.end(), 0.F);
      std::vector<float> shares;
      std::span<const float> scores = first;
      if (std::abs(sum - 1) > 0.02F || std::ranges::min(first) < 0) { // the last layer was left out
        shares.assign(first.begin(), first.end());
        accel::softmax(shares);
        scores = shares;
      }
      for (const auto &c : accel::best(scores, options.most))
        if (c.score >= options.least) things.push_back({.where = {.width = in.width, .height = in.height}, .score = c.score, .label = c.label, .name = name(c.label)});
      return things;
    }
    Result<std::vector<accel::Box>> boxes;
    if (plan.answers == Answers::Ssd) {
      // One score for each box, and which class it is in an output of its own.
      const auto classes = output(context, 1);
      const auto scores = output(context, 2);
      for (std::size_t i = 0; i < scores.size(); ++i) {
        const bool good = scores[i] >= options.least && classes[i] >= 0 && classes[i] < 1e6F; // false for what is no number
        if (!good) continue;
        const auto one = accel::boxes_of(first.subspan(4 * i, 4), scores.subspan(i, 1), accel::Corners::Yx, options.least);
        if (!one || one->empty()) continue;
        boxes->push_back(one->front());
        boxes->back().label = static_cast<std::size_t>(classes[i]);
      }
    } else if (plan.answers == Answers::Pairs) {
      boxes = accel::boxes_of(first, output(context, 1), accel::Corners::Middle, options.least);
    } else {
      const auto kind = plan.answers == Answers::Rows ? accel::Yolo::Rows : plan.answers == Answers::Grid ? accel::Yolo::Grid : accel::Yolo::Columns;
      boxes = accel::yolo_boxes(first, {.kind = kind, .classes = plan.classes, .width = input.width, .height = input.height, .least = options.least});
    }
    if (!boxes) return std::unexpected(boxes.error());
    accel::keep_best(*boxes, options.most_overlap, options.most);
    const ToTensor &tensor = places[context.index()]->tensor;
    for (const auto &b : *boxes) {
      const Rect r = tensor.back(in, b.x, b.y, b.width, b.height);
      if (r.width > 0 && r.height > 0) things.push_back({.where = r, .score = b.score, .label = b.label, .name = name(b.label)});
    }
    return things;
  }

  std::shared_ptr<accel::Engine> engine;
  OffloadPool &threads;
  DetectorOptions options;
  Input input;
  Plan plan;
  Type type = Type::Float32;
  std::size_t bytes = 0;
  std::array<std::size_t, 3> sizes{0, 0, 0};
  std::array<bool, 3> half{false, false, false};
  std::vector<std::unique_ptr<Place>> places; ///< Whoever has a context has its place.
};

Result<Detector> Detector::make(std::shared_ptr<accel::Engine> engine, OffloadPool &threads, DetectorOptions options) {
  if (!engine) return failed(std::errc::invalid_argument);
  const auto model = engine->model();
  if (model->inputs().size() != 1) return failed(std::errc::not_supported);
  const Tensor &in = model->inputs()[0];
  const auto input = input_of(in);
  if (!input) return failed(std::errc::not_supported);
  const auto plan = plan_of(model->outputs(), options.answers, *input);
  if (!plan) return failed(std::errc::not_supported);
  if (options.labels.empty()) options.labels = model->labels();
  const TensorOptions how{.width = input->width, .height = input->height, .gray = input->gray, .planar = input->planar, .mean = options.mean,
                          .deviation = options.deviation, .keep_shape = options.keep_shape, .bgr = in.picture || options.bgr};
  auto shared = std::make_shared<Shared>(std::move(engine), threads, std::move(options), *input, *plan);
  shared->type = in.type;
  shared->bytes = in.bytes();
  for (std::size_t i = 0; i < 3; ++i) {
    const Tensor &t = model->outputs()[plan->outputs[i]];
    shared->sizes[i] = elements(t);
    shared->half[i] = t.type == Type::Float16;
  }
  for (std::size_t i = 0; i < shared->engine->contexts(); ++i) shared->places.push_back(std::make_unique<Shared::Place>(how));
  return Detector(std::move(shared));
}

Task<Result<std::vector<Thing>>> Detector::operator()(Frame frame) const {
  /// Whoever computes has a share of all that is used, so that nobody has to wait if this coroutine is destroyed.
  struct Look {
    std::shared_ptr<const Shared> shared;
    Frame frame;
    accel::Context context;
  };
  if (frame.standby) co_return std::vector<Thing>();
  auto context = shared_->engine->try_acquire();
  if (!context) co_return failed(std::errc::device_or_resource_busy);
  const auto all = std::make_shared<Look>(shared_, std::move(frame), std::move(*context));
  const auto ready = co_await all->shared->threads.run([all] { return all->shared->prepare(all->frame, all->context); });
  if (!ready) co_return std::unexpected(ready.error());
  const auto done = co_await all->context.run();
  if (!done) co_return std::unexpected(done.error());
  co_return co_await all->shared->threads.run([all] { return all->shared->read(all->frame.format(), all->context); });
}

Result<std::vector<Thing>> Detector::look(const Frame &frame) const {
  if (frame.standby) return std::vector<Thing>();
  auto context = shared_->engine->try_acquire();
  if (!context) return failed(std::errc::device_or_resource_busy);
  if (const auto r = shared_->prepare(frame, *context); !r) return std::unexpected(r.error());
  if (const auto r = context->run_blocking(); !r) return std::unexpected(r.error());
  return shared_->read(frame.format(), *context);
}

Answers Detector::answers() const noexcept { return shared_->plan.answers; }
const std::shared_ptr<accel::Engine> &Detector::engine() const noexcept { return shared_->engine; }

bool draw_things(Frame &frame, std::span<const Thing> things) {
  constexpr std::array<std::array<uint8_t, 3>, 6> kColours{{{40, 220, 90}, {255, 150, 30}, {60, 160, 255}, {255, 70, 150}, {250, 230, 60}, {170, 110, 255}}};
  const uint32_t size = std::max(1U, frame.height() / 360);
  bool ok = true;
  for (const Thing &t : things) {
    const auto &colour = kColours[t.label % kColours.size()];
    const std::string text = t.name.empty() ? std::format("{} {:.0f}%", t.label, t.score * 100) : std::format("{} {:.0f}%", t.name, t.score * 100);
    const uint32_t high = text_size(text, size)[1];
    ok = ok && draw_rect(frame, t.where, colour, 2 * size) && draw_text(frame, t.where.x, t.where.y > high ? t.where.y - high : t.where.y, text, {.size = size, .rgb = colour});
  }
  return ok;
}

} // namespace qbuem::video
