#pragma once
#include <cstdint>
#include <string>

namespace orbvi::uvc {
inline constexpr unsigned kFixedFps = 30;
inline constexpr unsigned kDefaultQuality = 75;
inline constexpr unsigned kDefaultVts = 1400;
inline constexpr uint64_t kDefaultMaxSkewNs = 1000000;
inline constexpr uint64_t kMaxAllowedSkewNs = 16666666; // < half of 30fps period
inline constexpr const char *kDefaultSocketPath = "/run/x5-usb-gadget/fisheye.sock";

struct Options {
    unsigned fps = kFixedFps;
    unsigned quality = kDefaultQuality;
    unsigned vts = kDefaultVts;
    uint64_t max_skew_ns = kDefaultMaxSkewNs;
    unsigned frame_timeout_ms = 3000;
    unsigned send_timeout_ms = 1000;
    unsigned max_frames = 0; // 0 means run continuously until SIGINT/SIGTERM
    std::string socket_path = kDefaultSocketPath;
    bool diagnostics = false;
    bool read_exposure = false;
    bool serial_compose = false;
};

int parse_options(int argc, const char *const *argv, Options &options);
void print_usage();
}
