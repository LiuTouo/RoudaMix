#pragma once

namespace rmx {

struct SystemVolumeRead {
    bool ok{false};
    float master{1.0F};
    bool master_mute{false};
    float session{1.0F};
    bool session_mute{false};
};

[[nodiscard]] inline float system_volume_gain(const SystemVolumeRead& read) noexcept {
    if (!read.ok) return 1.0F;
    if (read.master_mute || read.session_mute) return 0.0F;
    return read.master * read.session;
}

}  // namespace rmx
