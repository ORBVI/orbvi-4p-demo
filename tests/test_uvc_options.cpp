#include "../apps/camera/uvc_options.hpp"
#include <cassert>

int main() {
    orbvi::uvc::Options opt;

    const char *defaults[]{"uvc_demo"};
    assert(orbvi::uvc::parse_options(1, defaults, opt) == 0);
    assert(opt.quality == 75);
    assert(opt.fps == 30);
    assert(opt.socket_path == "/run/x5-usb-gadget/fisheye.sock");
    assert(opt.max_skew_ns == 1000000);
    assert(opt.frame_timeout_ms == 3000);
    assert(opt.send_timeout_ms == 1000);
    assert(opt.vts == 1400);
    assert(opt.max_frames == 0);
    assert(!opt.read_exposure && !opt.diagnostics && !opt.serial_compose);

    const char *custom[]{
        "uvc_demo", "--quality", "85", "--socket", "/tmp/test.sock",
        "--max-skew-ns", "2000000", "--frame-timeout-ms", "5000",
        "--send-timeout-ms", "1500", "--vts", "1500", "--max-frames", "120",
        "--read-exposure", "--diagnostics", "--serial-compose"
    };
    assert(orbvi::uvc::parse_options(static_cast<int>(sizeof(custom) / sizeof(custom[0])), custom, opt) == 0);
    assert(opt.quality == 85);
    assert(opt.socket_path == "/tmp/test.sock");
    assert(opt.max_skew_ns == 2000000);
    assert(opt.frame_timeout_ms == 5000);
    assert(opt.send_timeout_ms == 1500);
    assert(opt.vts == 1500);
    assert(opt.max_frames == 120);
    assert(opt.read_exposure && opt.diagnostics && opt.serial_compose);

    // Boundary quality values 1 and 100
    const char *q_min[]{"uvc_demo", "--quality", "1"};
    assert(orbvi::uvc::parse_options(3, q_min, opt) == 0 && opt.quality == 1);
    const char *q_max[]{"uvc_demo", "--quality", "100"};
    assert(orbvi::uvc::parse_options(3, q_max, opt) == 0 && opt.quality == 100);

    // Help
    const char *help[]{"uvc_demo", "--help"};
    assert(orbvi::uvc::parse_options(2, help, opt) == 1);

    // Invalid quality values including leading whitespace / signs
    const char *q0[]{"uvc_demo", "--quality", "0"};
    assert(orbvi::uvc::parse_options(3, q0, opt) == 2);
    const char *q101[]{"uvc_demo", "--quality", "101"};
    assert(orbvi::uvc::parse_options(3, q101, opt) == 2);
    const char *qneg[]{"uvc_demo", "--quality", "-5"};
    assert(orbvi::uvc::parse_options(3, qneg, opt) == 2);
    const char *q_ws_neg[]{"uvc_demo", "--quality", " -5"};
    assert(orbvi::uvc::parse_options(3, q_ws_neg, opt) == 2);
    const char *q_ws_plus[]{"uvc_demo", "--quality", " +75"};
    assert(orbvi::uvc::parse_options(3, q_ws_plus, opt) == 2);
    const char *q_ws_num[]{"uvc_demo", "--quality", " 75"};
    assert(orbvi::uvc::parse_options(3, q_ws_num, opt) == 2);

    // Invalid socket path (relative)
    const char *rel_sock[]{"uvc_demo", "--socket", "relative.sock"};
    assert(orbvi::uvc::parse_options(3, rel_sock, opt) == 2);

    // Missing value & unknown option
    const char *missing[]{"uvc_demo", "--quality"};
    assert(orbvi::uvc::parse_options(2, missing, opt) == 2);
    const char *unknown[]{"uvc_demo", "--bogus"};
    assert(orbvi::uvc::parse_options(2, unknown, opt) == 2);
    return 0;
}
