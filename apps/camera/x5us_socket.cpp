#include "x5us_socket.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <thread>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace orbvi::uvc {
namespace {
void store_le32(uint8_t *dst, uint32_t value) {
    dst[0] = static_cast<uint8_t>(value & 0xffu);
    dst[1] = static_cast<uint8_t>((value >> 8) & 0xffu);
    dst[2] = static_cast<uint8_t>((value >> 16) & 0xffu);
    dst[3] = static_cast<uint8_t>((value >> 24) & 0xffu);
}

void store_le64(uint8_t *dst, uint64_t value) {
    store_le32(dst, static_cast<uint32_t>(value & 0xffffffffu));
    store_le32(dst + 4, static_cast<uint32_t>((value >> 32) & 0xffffffffu));
}

bool has_soi_eoi(const uint8_t *data, size_t size) {
    return data && size >= 4 && data[0] == 0xffu && data[1] == 0xd8u &&
           data[size - 2] == 0xffu && data[size - 1] == 0xd9u;
}
}

void encode_x5us_header(uint32_t frame_size, uint32_t sequence,
                        uint64_t timestamp_ns,
                        std::array<uint8_t, kX5usHeaderSize> &out) {
    out[0] = 'X';
    out[1] = '5';
    out[2] = 'U';
    out[3] = 'S';
    out[4] = kX5usProtocolVersion;
    out[5] = kX5usMessageMjpeg;
    out[6] = 0;
    out[7] = 0;
    store_le32(out.data() + 8, frame_size);
    store_le32(out.data() + 12, sequence);
    store_le64(out.data() + 16, timestamp_ns);
}

bool probe_jpeg_dimensions(const uint8_t *data, size_t size,
                           uint32_t &width, uint32_t &height) {
    width = 0;
    height = 0;
    if (!has_soi_eoi(data, size)) return false;
    size_t pos = 2;
    while (pos + 1 < size) {
        if (data[pos] != 0xffu) return false;
        while (pos < size && data[pos] == 0xffu) ++pos;
        if (pos >= size) return false;
        const uint8_t marker = data[pos++];
        if (marker == 0xd9u || marker == 0xdau) return false;
        if (marker == 0x01u || (marker >= 0xd0u && marker <= 0xd7u)) continue;
        if (pos + 2 > size) return false;
        const size_t seg_len = (static_cast<size_t>(data[pos]) << 8) | data[pos + 1];
        if (seg_len < 2 || pos + seg_len > size) return false;
        const bool is_sof =
            (marker >= 0xc0u && marker <= 0xc3u) ||
            (marker >= 0xc5u && marker <= 0xc7u) ||
            (marker >= 0xc9u && marker <= 0xcbu) ||
            (marker >= 0xcdu && marker <= 0xcfu);
        if (is_sof) {
            if (seg_len < 7) return false;
            height = (static_cast<uint32_t>(data[pos + 3]) << 8) | data[pos + 4];
            width = (static_cast<uint32_t>(data[pos + 5]) << 8) | data[pos + 6];
            return width > 0 && height > 0;
        }
        pos += seg_len;
    }
    return false;
}

bool normalize_jpeg_payload(const uint8_t *data, size_t size,
                            uint32_t expected_width, uint32_t expected_height,
                            size_t &normalized_size, std::string &error) {
    normalized_size = 0;
    error.clear();
    if (!data || size < 4) {
        error = "JPEG payload empty or truncated";
        return false;
    }
    size_t used = size;
    while (used > 4 && (size - used) < kMaxJpegTrailingZeroPadding && data[used - 1] == 0)
        --used;
    if (used > kX5usMaxFrameBytes) {
        error = "JPEG payload exceeds 16 MiB UVC frame limit";
        return false;
    }
    if (!has_soi_eoi(data, used)) {
        error = "JPEG payload lacks valid SOI/EOI markers";
        return false;
    }
    uint32_t w = 0, h = 0;
    if (!probe_jpeg_dimensions(data, used, w, h)) {
        error = "JPEG payload lacks valid SOF header";
        return false;
    }
    if (w != expected_width || h != expected_height) {
        error = "JPEG dimensions mismatch (" + std::to_string(w) + "x" +
                std::to_string(h) + " != " + std::to_string(expected_width) +
                "x" + std::to_string(expected_height) + ")";
        return false;
    }
    normalized_size = used;
    return true;
}

X5usSocketClient::X5usSocketClient(std::string socket_path,
                                   unsigned send_timeout_ms,
                                   size_t max_frame_bytes,
                                   const std::atomic<bool> *stop_flag)
    : socket_path_(std::move(socket_path)),
      send_timeout_ms_(send_timeout_ms),
      max_frame_bytes_(max_frame_bytes),
      stop_flag_(stop_flag) {}

X5usSocketClient::~X5usSocketClient() { close(); }

bool X5usSocketClient::connect_once(Clock::time_point deadline, std::string &error) {
    error.clear();
    if (stop_flag_ && stop_flag_->load(std::memory_order_acquire)) {
        last_cancelled_ = true;
        error = "UVC socket connect cancelled by stop request";
        return false;
    }
    struct stat st{};
    if (::stat(socket_path_.c_str(), &st) != 0) {
        error = "UVC socket not found: " + socket_path_ + " (" + std::strerror(errno) +
                "); verify BSP uvc-gadget is running";
        return false;
    }
    if (!S_ISSOCK(st.st_mode)) {
        error = "Path is not a Unix socket: " + socket_path_;
        return false;
    }
    sockaddr_un addr{};
    if (socket_path_.size() >= sizeof(addr.sun_path)) {
        error = "UVC socket path too long: " + socket_path_;
        return false;
    }
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        error = std::string("socket(AF_UNIX) failed: ") + std::strerror(errno);
        return false;
    }
    timeval tv{};
    tv.tv_sec = static_cast<time_t>(send_timeout_ms_ / 1000u);
    tv.tv_usec = static_cast<suseconds_t>((send_timeout_ms_ % 1000u) * 1000u);
    if (::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0 ||
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        const int saved = errno;
        ::close(fd);
        error = std::string("setsockopt(SO_SNDTIMEO/SO_RCVTIMEO) failed: ") + std::strerror(saved);
        return false;
    }

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket_path_.c_str(), socket_path_.size() + 1);
    while (true) {
        if (stop_flag_ && stop_flag_->load(std::memory_order_acquire)) {
            ::close(fd);
            last_cancelled_ = true;
            error = "UVC socket connect cancelled by stop request";
            return false;
        }
        if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0) break;
        int saved = errno;
        if (saved == EINTR) continue;
        if (saved == EAGAIN) {
            const auto now = Clock::now();
            if (now >= deadline) {
                ::close(fd);
                error = "connect(" + socket_path_ + ") timed out (socket backlog full)";
                return false;
            }
            const int64_t rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 20)));
            continue;
        }
        if (saved == EINPROGRESS) {
            while (true) {
                if (stop_flag_ && stop_flag_->load(std::memory_order_acquire)) {
                    ::close(fd);
                    last_cancelled_ = true;
                    error = "UVC socket connect cancelled by stop request";
                    return false;
                }
                const auto now = Clock::now();
                if (now >= deadline) {
                    ::close(fd);
                    error = "connect(" + socket_path_ + ") timed out";
                    return false;
                }
                const int64_t rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                pollfd pfd{fd, POLLOUT, 0};
                const int prc = ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 50)));
                if (prc == 0) continue;
                if (prc < 0 && errno == EINTR) continue;
                if (prc < 0) { saved = errno; break; }
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                    saved = 0;
                    break;
                }
                saved = so_err ? so_err : errno;
                break;
            }
            if (saved == 0) break;
        }
        ::close(fd);
        error = "connect(" + socket_path_ + ") failed: " + std::strerror(saved) +
                " (check BSP uvc-gadget service)";
        return false;
    }
    fd_ = fd;
    return true;
}

bool X5usSocketClient::open(std::string &error) {
    close();
    last_cancelled_ = false;
    return connect_once(Clock::now() + std::chrono::milliseconds(send_timeout_ms_), error);
}

void X5usSocketClient::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool X5usSocketClient::send_all(const uint8_t *data, size_t size,
                                Clock::time_point deadline, int &out_errno) {
    out_errno = 0;
    size_t sent = 0;
    while (sent < size) {
        if (stop_flag_ && stop_flag_->load(std::memory_order_acquire)) {
            out_errno = ECANCELED;
            return false;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            out_errno = EAGAIN;
            return false;
        }
        const int64_t rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int wait_ms = static_cast<int>(std::min<int64_t>(std::max<int64_t>(rem_ms, 1), 50));
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLOUT;
        const int prc = ::poll(&pfd, 1, wait_ms);
        if (prc == 0) continue;
        if (prc < 0) {
            if (errno == EINTR) continue;
            out_errno = errno;
            return false;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            out_errno = EPIPE;
            return false;
        }
        const ssize_t rc = ::send(fd_, data + sent, size - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (rc > 0) {
            sent += static_cast<size_t>(rc);
            continue;
        }
        if (rc < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        out_errno = (rc == 0) ? EPIPE : errno;
        return false;
    }
    return true;
}

bool X5usSocketClient::send_frame(const uint8_t *jpeg, size_t size,
                                  uint32_t sequence, uint64_t timestamp_ns,
                                  std::string &error) {
    error.clear();
    last_cancelled_ = false;
    if (!has_soi_eoi(jpeg, size) || size > max_frame_bytes_) {
        error = "Invalid JPEG frame for X5US socket (size=" + std::to_string(size) + ")";
        return false;
    }
    std::array<uint8_t, kX5usHeaderSize> header{};
    encode_x5us_header(static_cast<uint32_t>(size), sequence, timestamp_ns, header);
    const auto deadline = Clock::now() + std::chrono::milliseconds(send_timeout_ms_);

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (stop_flag_ && stop_flag_->load(std::memory_order_acquire)) {
            last_cancelled_ = true;
            error = "UVC socket send cancelled by stop request";
            return false;
        }
        if (fd_ < 0) {
            if (!connect_once(deadline, error)) return false;
        }
        int err = 0;
        if (send_all(header.data(), header.size(), deadline, err) &&
            send_all(jpeg, size, deadline, err)) {
            return true;
        }
        close();
        if (err == ECANCELED) {
            last_cancelled_ = true;
            error = "UVC socket send cancelled by stop request";
            return false;
        }
        if (err == EAGAIN || err == EWOULDBLOCK) {
            error = "UVC socket send timed out on " + socket_path_ +
                    " (is another camera service still holding uvc-gadget?)";
            return false;
        }
        if (attempt == 0 && (err == EPIPE || err == ECONNRESET)) {
            ++reconnects_;
            continue;
        }
        error = "UVC socket send failed on " + socket_path_ + ": " + std::strerror(err);
        return false;
    }
    return false;
}
}
