#include <cstdio>

#include "system_volume.hpp"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void check_near(float actual, float expected, const char* what) {
    const float diff = actual > expected ? actual - expected : expected - actual;
    if (diff <= 1e-6F) return;
    std::fprintf(stderr, "FAIL: %s (expected %f, got %f)\n", what,
                 static_cast<double>(expected), static_cast<double>(actual));
    ++failures;
}

void multiplies_master_and_session() {
    rmx::SystemVolumeRead read;
    read.ok = true;
    read.master = 0.5F;
    read.session = 0.4F;
    check_near(rmx::system_volume_gain(read), 0.2F, "master x session");
}

void mute_yields_silence() {
    rmx::SystemVolumeRead read;
    read.ok = true;
    read.master = 0.8F;
    read.session = 0.9F;
    read.session_mute = true;
    check_near(rmx::system_volume_gain(read), 0.0F, "session mute = 0");
    read.session_mute = false;
    read.master_mute = true;
    check_near(rmx::system_volume_gain(read), 0.0F, "endpoint mute = 0");
    read.master_mute = false;
    read.master = 0.0F;
    check_near(rmx::system_volume_gain(read), 0.0F, "zero master volume = 0");
}

void unreadable_falls_back_to_unity() {
    rmx::SystemVolumeRead read;
    read.ok = false;
    read.master = 0.25F;
    read.session = 0.25F;
    read.session_mute = true;
    check_near(rmx::system_volume_gain(read), 1.0F, "unreadable = unity");
}

}  // namespace

int main() {
    multiplies_master_and_session();
    mute_yields_silence();
    unreadable_falls_back_to_unity();
    if (failures == 0) {
        std::puts("system_volume: all pass");
        return 0;
    }
    return 1;
}
