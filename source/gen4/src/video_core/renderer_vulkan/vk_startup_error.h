// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdexcept>

namespace Vulkan {

class StartupError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

} // namespace Vulkan
