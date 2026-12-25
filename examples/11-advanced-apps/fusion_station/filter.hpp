#pragma once
// Used by fusion_station and perception.

#include <cmath>

/// A Kalman filter for position and speed. The acceleration moves it on, position and speed correct it.
class Filter {
public:
  /// False if the value is so far off that it cannot be true.
  bool correct(double value, double noise, bool is_speed) {
    // The row of the covariance that belongs to what was measured.
    const double p0 = is_speed ? xv_ : xx_;
    const double p1 = is_speed ? vv_ : xv_;
    const double difference = value - (is_speed ? v : x);
    const double variance = (is_speed ? vv_ : xx_) + noise * noise;
    if (difference * difference > 25 * variance) return false;
    const double gain_x = p0 / variance;
    const double gain_v = p1 / variance;
    x += gain_x * difference;
    v += gain_v * difference;
    xx_ -= gain_x * p0;
    xv_ -= gain_x * p1;
    vv_ -= gain_v * p1;
    return true;
  }
  void move(double dt, double noise) {
    x += v * dt + acceleration * dt * dt / 2;
    v += acceleration * dt;
    xx_ += dt * (2 * xv_ + dt * vv_);
    xv_ += dt * vv_;
    vv_ += noise * noise * dt;
  }
  [[nodiscard]] double x_error() const { return std::sqrt(xx_); }

  double x = 0;
  double v = 0;
  double acceleration = 0;

private:
  // Nothing is known at the beginning.
  double xx_ = 1000;
  double xv_ = 0;
  double vv_ = 1000;
};
