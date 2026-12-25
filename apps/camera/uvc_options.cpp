#include "uvc_options.hpp"
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace orbvi::uvc {
namespace {
bool parse_number(const char *text, uint64_t low, uint64_t high, uint64_t &value) {
    if (!text || !*text || !std::isdigit(static_cast<unsigned char>(text[0]))) return false;
    char *end = nullptr;
    errno = 0;
    const auto number = std::strtoull(text, &end, 10);
    if (errno || !end || *end || number < low || number > high) return false;
    value = number;
    return true;
}
}

int parse_options(int argc, const char *const *argv, Options &options) {
    options = Options{};
    for (int index = 1; index < argc; ++index) {
        const char *arg = argv[index];
        if (!std::strcmp(arg, "--help") || !std::strcmp(arg, "-h")) return 1;
        if (!std::strcmp(arg, "--diagnostics")) { options.diagnostics = true; continue; }
        if (!std::strcmp(arg, "--read-exposure")) { options.read_exposure = true; continue; }
        if (!std::strcmp(arg, "--serial-compose")) { options.serial_compose = true; continue; }
        if (++index == argc) return 2;
        const char *value = argv[index];
        uint64_t number = 0;
        if (!std::strcmp(arg, "--quality")) {
            if (!parse_number(value, 1, 100, number)) return 2;
            options.quality = static_cast<unsigned>(number);
        } else if (!std::strcmp(arg, "--socket")) {
            if (!value || !*value || value[0] != '/' || std::strlen(value) >= 108) return 2;
            options.socket_path = value;
        } else if (!std::strcmp(arg, "--max-skew-ns")) {
            if (!parse_number(value, 1, kMaxAllowedSkewNs, number)) return 2;
            options.max_skew_ns = number;
        } else if (!std::strcmp(arg, "--frame-timeout-ms")) {
            if (!parse_number(value, 1, 60000, number)) return 2;
            options.frame_timeout_ms = static_cast<unsigned>(number);
        } else if (!std::strcmp(arg, "--send-timeout-ms")) {
            if (!parse_number(value, 10, 30000, number)) return 2;
            options.send_timeout_ms = static_cast<unsigned>(number);
        } else if (!std::strcmp(arg, "--vts")) {
            if (!parse_number(value, 1288, 65535, number)) return 2;
            options.vts = static_cast<unsigned>(number);
        } else if (!std::strcmp(arg, "--max-frames")) {
            if (!parse_number(value, 0, 100000000, number)) return 2;
            options.max_frames = static_cast<unsigned>(number);
        } else {
            return 2;
        }
    }
    return 0;
}

void print_usage() {
    std::puts("ORBVI 4P hardware-synchronized UVC camera demo (2560x2176 MJPEG @ 30fps)\n"
              "Layout: top [camera0, camera1], bottom [camera2, camera3] via GPIO417 30Hz sync\n"
              "Usage: uvc_demo [options]\n"
              "  --quality 1..100         MJPEG quality factor (default: 75, tuned for bMaxBurst=3)\n"
              "  --socket PATH            BSP uvc-gadget X5US Unix socket (default: /run/x5-usb-gadget/fisheye.sock)\n"
              "  --max-skew-ns N          Max 4-camera timestamp span in ns (default: 1000000 = 1ms)\n"
              "  --frame-timeout-ms N     Camera group timeout in ms (default: 3000)\n"
              "  --send-timeout-ms N      Socket send timeout in ms (default: 1000)\n"
              "  --vts N                  SC132GS external-trigger VTS (default: 1400)\n"
              "  --max-frames N           Stop cleanly after sending N frames (default: 0 = continuous)\n"
              "  --read-exposure          Print sensor-register duration and estimated start every 1s\n"
              "  --diagnostics            Print trigger pulses, FPS, stage times, JPEG size and skew\n"
              "  --serial-compose         CPU fallback: compose tiles sequentially");
}
}
