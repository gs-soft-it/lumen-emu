// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdlib>
#include <cstring>

namespace Lumen::Audio {
// The mobile launcher sets this before opening any playback devices.
inline bool IsGameAudioMuted() {
    const char* value = std::getenv("LUMEN_GAME_AUDIO_MUTED");
    return value != nullptr && std::strcmp(value, "1") == 0;
}
}
