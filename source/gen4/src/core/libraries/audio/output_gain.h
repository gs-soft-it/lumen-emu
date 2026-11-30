// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "core/emulator_settings.h"
#include "../../../../../shared/audio/GameAudio.h"

namespace Libraries::AudioOut {
inline float OutputGain() {
    // The launcher snapshots mute before the runtime starts. Keep the saved
    // mixer volume intact so enabling sound restores the player's level.
    static const bool muted = Lumen::Audio::IsGameAudioMuted();
    return muted ? 0.0f : EmulatorSettings.GetVolumeSlider() * 0.01f;
}
} // namespace Libraries::AudioOut
