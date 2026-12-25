#pragma once

#include "internal.hpp"

#import <CoreVideo/CoreVideo.h>

namespace qbuem::video::detail {

/// Pictures of a CVPixelBuffer, which stays with the system: nothing is copied. Empty if it is of a kind that is not known here.
Frame frame_of(CVPixelBufferRef pixels) noexcept;
/// What to ask the system for. 0 if it does not have it.
OSType code_of(Pixels p, bool full_range) noexcept;

} // namespace qbuem::video::detail
