#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace orbvi::uvc {
inline constexpr size_t kX5usHeaderSize = 24;
inline constexpr uint8_t kX5usProtocolVersion = 1;
inline constexpr uint8_t kX5usMessageMjpeg = 1;
inline constexpr size_t kX5usMaxFrameBytes = 16u * 1024u * 1024u;
inline constexpr size_t kMaxJpegTrailingZeroPadding = 15;

void encode_x5us_header(uint32_t frame_size, uint32_t sequence,
                        uint64_t timestamp_ns,
                        std::array<uint8_t, kX5usHeaderSize> &out);

bool probe_jpeg_dimensions(const uint8_t *data, size_t size,
                           uint32_t &width, uint32_t &height);

bool normalize_jpeg_payload(const uint8_t *data, size_t size,
                            uint32_t expected_width, uint32_t expected_height,
                            size_t &normalized_size, std::string &error);

class X5usSocketClient {
public:
    X5usSocketClient(std::string socket_path, unsigned send_timeout_ms,
                     size_t max_frame_bytes = kX5usMaxFrameBytes,
                     const std::atomic<bool> *stop_flag = nullptr);
    ~X5usSocketClient();
    X5usSocketClient(const X5usSocketClient &) = delete;
    X5usSocketClient &operator=(const X5usSocketClient &) = delete;

    bool open(std::string &error);
    bool send_frame(const uint8_t *jpeg, size_t size, uint32_t sequence,
                    uint64_t timestamp_ns, std::string &error);
    void close();
    bool is_open() const { return fd_ >= 0; }
    bool last_cancelled() const { return last_cancelled_; }
    uint64_t reconnects() const { return reconnects_; }

private:
    using Clock = std::chrono::steady_clock;

    bool connect_once(Clock::time_point deadline, std::string &error);
    bool send_all(const uint8_t *data, size_t size, Clock::time_point deadline, int &out_errno);

    std::string socket_path_;
    unsigned send_timeout_ms_;
    size_t max_frame_bytes_;
    const std::atomic<bool> *stop_flag_ = nullptr;
    int fd_ = -1;
    bool last_cancelled_ = false;
    uint64_t reconnects_ = 0;
};
}
