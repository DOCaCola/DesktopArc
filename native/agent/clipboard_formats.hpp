// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "clipboard.hpp"

namespace arc::clipboard {
std::string to_unicode(std::string_view wire);
std::string from_unicode(std::string_view bytes);
std::string to_png(std::string_view dib);
std::string to_dib(std::string_view png);
} // namespace arc::clipboard
