#pragma once

#include <cmath>

namespace rtengine {
namespace source_preview {

// Source preview only: legacy fast export deliberately keeps its own policy.
// The requested scale has already been resolved by ImProcFunctions::resizeScale.
inline bool supported(double scale, bool complexGeometry, bool fallbackCrop)
{
    return std::isfinite(scale) && scale > 0.0 && scale <= 1.0
        && !complexGeometry && !fallbackCrop;
}

} // namespace source_preview
} // namespace rtengine
