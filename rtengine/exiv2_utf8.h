#pragma once

#include <exiv2/exiv2.hpp>
#include <string>

namespace rtengine {

Exiv2::Image::UniquePtr openExifForRead(const std::string& path);

} // namespace rtengine
