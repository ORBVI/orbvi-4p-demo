#include "../apps/camera/x5us_socket.hpp"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
std::vector<uint8_t> make_jpeg(uint16_t width, uint16_t height, size_t trailing_zeros = 0, size_t scan_bytes = 4) {
    // Minimal SOI + SOF0 + SOS + scan payload + EOI (+ optional JPU trailing zeros)
    std::vector<uint8_t> buf{
        0xff, 0xd8,
        0xff, 0xc0, 0x00, 0x11, 0x08,
        static_cast<uint8_t>((height >> 8) & 0xff), static_cast<uint8_t>(height & 0xff),
        static_cast<uint8_t>((width >> 8) & 0xff), static_cast<uint8_t>(width & 0xff),
        0x03,
        0x01, 0x22, 0x00,
        0x02, 0x11, 0x01,
        0x03, 0x11, 0x01,
        0xff, 0xda, 0x00, 0x0c, 0x03,
        0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00
    };
    buf.insert(buf.end(), scan_bytes, 0x5a);
    buf.push_back(0xff);
    buf.push_back(0xd9);
    buf.insert(buf.end(), trailing_zeros, 0x00);
    return buf;
}

bool recv_exact(int fd, uint8_t *dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        const ssize_t rc = ::recv(fd, dst + got, n - got, 0);
        if (rc <= 0) return false;
        got += static_cast<size_t>(rc);
    }
    return true;
}

uint32_t load_le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t load_le64(const uint8_t *p) {
    return uint64_t(load_le32(p)) | (uint64_t(load_le32(p + 4)) << 32);
}

int bind_temp_socket(const std::string &path) {
    ::unlink(path.c_str());
    const int srv = ::socket(AF_UNIX, SOCK_STREAM, 0);
    assert(srv >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    assert(::bind(srv, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0);
    assert(::listen(srv, 4) == 0);
    return srv;
}
}

int main() {
    // 1. Header encoding
    std::array<uint8_t, orbvi::uvc::kX5usHeaderSize> hdr{};
    orbvi::uvc::encode_x5us_header(123456u, 7u, 0x1122334455667788ULL, hdr);
    assert(std::memcmp(hdr.data(), "X5US", 4) == 0);
    assert(hdr[4] == 1 && hdr[5] == 1 && hdr[6] == 0 && hdr[7] == 0);
    assert(load_le32(hdr.data() + 8) == 123456u);
    assert(load_le32(hdr.data() + 12) == 7u);
    assert(load_le64(hdr.data() + 16) == 0x1122334455667788ULL);

    // 2. JPEG normalization + trailing zero trim boundary (15 ok, 16 rejected)
    std::string err;
    size_t norm = 0;
    const auto jpg_padded = make_jpeg(2560, 2176, 15);
    assert(orbvi::uvc::normalize_jpeg_payload(jpg_padded.data(), jpg_padded.size(), 2560, 2176, norm, err));
    assert(norm == jpg_padded.size() - 15);

    const auto jpg_16zeros = make_jpeg(2560, 2176, 16);
    assert(!orbvi::uvc::normalize_jpeg_payload(jpg_16zeros.data(), jpg_16zeros.size(), 2560, 2176, norm, err));

    const auto jpg_wrong_dim = make_jpeg(1280, 1088, 0);
    assert(!orbvi::uvc::normalize_jpeg_payload(jpg_wrong_dim.data(), jpg_wrong_dim.size(), 2560, 2176, norm, err));

    // 3. Normal send + reconnect once on peer close
    const std::string sock_path = "/tmp/test_x5us_socket_" + std::to_string(::getpid()) + ".sock";
    int srv = bind_temp_socket(sock_path);
    const auto frame = make_jpeg(2560, 2176, 0);
    std::thread server_thread([&] {
        for (int i = 0; i < 2; ++i) {
            const int cli = ::accept(srv, nullptr, nullptr);
            assert(cli >= 0);
            uint8_t h[orbvi::uvc::kX5usHeaderSize]{};
            assert(recv_exact(cli, h, sizeof(h)));
            assert(std::memcmp(h, "X5US", 4) == 0);
            const uint32_t sz = load_le32(h + 8);
            assert(sz == frame.size());
            std::vector<uint8_t> body(sz);
            assert(recv_exact(cli, body.data(), sz));
            assert(body == frame);
            ::close(cli);
        }
    });
    {
        orbvi::uvc::X5usSocketClient client(sock_path, 1000);
        assert(client.open(err));
        assert(client.send_frame(frame.data(), frame.size(), 1, 1000, err));
        // Wait briefly so peer close propagates and forces reconnect on frame 2
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        assert(client.send_frame(frame.data(), frame.size(), 2, 2000, err));
        assert(client.reconnects() >= 1);
    }
    server_thread.join();
    ::close(srv);
    ::unlink(sock_path.c_str());

    // 4. Whole-frame deadline timeout on stalled peer + fast cancel via stop_flag
    const std::string stall_path = "/tmp/test_x5us_stall_" + std::to_string(::getpid()) + ".sock";
    int stall_srv = bind_temp_socket(stall_path);
    const auto big_frame = make_jpeg(2560, 2176, 0, 2u * 1024u * 1024u); // 2 MiB exceeds Unix socket buffer

    // 4a: Timeout within ~150ms when peer never reads
    {
        int accepted = -1;
        std::thread acc([&] { accepted = ::accept(stall_srv, nullptr, nullptr); });
        orbvi::uvc::X5usSocketClient client(stall_path, 150);
        assert(client.open(err));
        acc.join();
        assert(accepted >= 0);
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = client.send_frame(big_frame.data(), big_frame.size(), 1, 1000, err);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        assert(!ok && !client.last_cancelled());
        assert(elapsed_ms >= 120 && elapsed_ms < 600);
        ::close(accepted);
    }

    // 4b: Immediate cancel via stop_flag even when send_timeout_ms = 5000ms
    {
        int accepted = -1;
        std::thread acc([&] { accepted = ::accept(stall_srv, nullptr, nullptr); });
        std::atomic<bool> stop_flag{false};
        orbvi::uvc::X5usSocketClient client(stall_path, 5000, orbvi::uvc::kX5usMaxFrameBytes, &stop_flag);
        assert(client.open(err));
        acc.join();
        assert(accepted >= 0);
        std::thread stopper([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            stop_flag.store(true, std::memory_order_release);
        });
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = client.send_frame(big_frame.data(), big_frame.size(), 1, 1000, err);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        stopper.join();
        assert(!ok && client.last_cancelled());
        assert(elapsed_ms < 400);
        ::close(accepted);
    }

    ::close(stall_srv);
    ::unlink(stall_path.c_str());
    return 0;
}
