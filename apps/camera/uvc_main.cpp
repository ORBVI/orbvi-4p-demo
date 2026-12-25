#include "gpio_trigger.hpp"
#include "mjpeg_encoder_bsp.hpp"
#include "mosaic_nv12.hpp"
#include "uvc_options.hpp"
#include "x5us_socket.hpp"
#include "frame_set.hpp"
#include "x5_camera.hpp"
#include "../version.hpp"
#include "hb_mem_mgr.h"
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <sys/file.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
// Written ONLY by async signal handler and main capture thread (never by worker thread).
volatile sig_atomic_t stopped = 0;
void handle_stop(int) { stopped = 1; }
using Clock = std::chrono::steady_clock;

uint64_t elapsed_ns(Clock::time_point from) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - from).count());
}

class CameraOwnerLock {
public:
    ~CameraOwnerLock() { release(); }
    bool acquire(std::string &error) {
        const char *path = "/run/lock/orbvi-reference-camera-owner.lock";
        fd_ = ::open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0666);
        if (fd_ < 0) {
            error = std::string("Cannot open camera lock ") + path + ": " + std::strerror(errno);
            return false;
        }
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            const int saved = errno;
            ::close(fd_);
            fd_ = -1;
            error = std::string("Another demo holds camera lock ") + path + ": " + std::strerror(saved);
            return false;
        }
        return true;
    }
    void release() {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }
private:
    int fd_ = -1;
};

class UvcSink final : public orbvi::nv12::Sink {
public:
    explicit UvcSink(const orbvi::uvc::Options &options,
                     const orbvi::camera::GpioTrigger &trigger)
        : options_(options),
          trigger_(trigger),
          socket_(options.socket_path, options.send_timeout_ms,
                  orbvi::uvc::kX5usMaxFrameBytes, &stop_requested_),
          encoder_(orbvi::mosaic::kOutputWidth, orbvi::mosaic::kOutputHeight,
                   options.fps, options.quality, options.frame_timeout_ms,
                   [this](const uint8_t *jpeg, size_t size, uint64_t timestamp_ns, std::string &err) {
                       return on_encoded(jpeg, size, timestamp_ns, err);
                   }) {
        if (!options.serial_compose) {
            sigset_t block{}, prev{};
            sigemptyset(&block);
            sigaddset(&block, SIGINT);
            sigaddset(&block, SIGTERM);
            sigaddset(&block, SIGHUP);
            pthread_sigmask(SIG_BLOCK, &block, &prev);
            composer_ = std::make_unique<orbvi::mosaic::ParallelComposer>();
            pthread_sigmask(SIG_SETMASK, &prev, nullptr);
        }
        for (unsigned i = 0; i < buffers_.size(); ++i) {
            buffers_[i].pixels.resize(orbvi::mosaic::kOutputBytes);
            free_.push_back(i);
        }
    }

    int open() override {
        std::string err;
        if (!socket_.open(err)) {
            std::fprintf(stderr, "uvc_demo: %s\n", err.c_str());
            return -1;
        }
        if (!encoder_.open(err)) {
            std::fprintf(stderr, "uvc_demo: %s\n", err.c_str());
            socket_.close();
            return -1;
        }
        started_ = Clock::now();
        last_report_ = started_;
        sigset_t block{}, prev{};
        sigemptyset(&block);
        sigaddset(&block, SIGINT);
        sigaddset(&block, SIGTERM);
        sigaddset(&block, SIGHUP);
        pthread_sigmask(SIG_BLOCK, &block, &prev);
        worker_ = std::thread(&UvcSink::encode_loop, this);
        pthread_sigmask(SIG_SETMASK, &prev, nullptr);
        return 0;
    }

    void request_stop() {
        stop_requested_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closing_ = true;
            while (!pending_.empty()) {
                free_.push_back(pending_.front());
                pending_.pop_front();
            }
        }
        ready_.notify_one();
    }

    int write(unsigned, const orbvi::nv12::FrameSet &set) override {
        if (failed_.load(std::memory_order_acquire)) {
            stopped = 1;
            return -1;
        }
        if (max_frames_reached_.load(std::memory_order_acquire) ||
            (options_.max_frames && sent_.load(std::memory_order_acquire) >= options_.max_frames)) {
            max_frames_reached_.store(true, std::memory_order_release);
            stopped = 1;
            return 0;
        }
        if (stopped || stop_requested_.load(std::memory_order_acquire)) {
            request_stop();
            return 0;
        }
        unsigned slot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto estimate = last_pipeline_ns_.load(std::memory_order_acquire);
            if (!pending_.empty() && estimate &&
                std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - last_compose_).count() <
                    static_cast<int64_t>(estimate / 2)) {
                ++dropped_before_compose_;
                return 0;
            }
            if (!pending_.empty()) {
                slot = pending_.front();
                pending_.pop_front();
                ++dropped_queue_;
            } else if (!free_.empty()) {
                slot = free_.front();
                free_.pop_front();
            } else {
                std::fputs("uvc_demo: no free output buffer\n", stderr);
                failed_.store(true, std::memory_order_release);
                stopped = 1;
                return -1;
            }
        }
        std::array<orbvi::mosaic::Nv12Frame, orbvi::mosaic::kCameraCount> views{};
        for (unsigned camera = 0; camera < views.size(); ++camera) {
            const auto &frame = set.frames[camera];
            views[camera] = {static_cast<const uint8_t *>(frame.y),
                             static_cast<const uint8_t *>(frame.uv), frame.y_bytes,
                             frame.uv_bytes, frame.width, frame.height, frame.stride, frame.vstride};
        }
        const auto began = Clock::now();
        const bool valid = composer_
            ? composer_->compose(views, buffers_[slot].pixels.data(), buffers_[slot].pixels.size())
            : orbvi::mosaic::compose(views, buffers_[slot].pixels.data(), buffers_[slot].pixels.size());
        if (!valid) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                free_.push_back(slot);
            }
            std::fputs("uvc_demo: invalid NV12 source or output buffer\n", stderr);
            failed_.store(true, std::memory_order_release);
            stopped = 1;
            return -1;
        }
        compose_ns_ += elapsed_ns(began);
        ++composed_;
        last_compose_ = Clock::now();
        buffers_[slot].timestamp_ns = set.timestamp_ns;
        buffers_[slot].skew_ns = set.max_skew_ns;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closing_ || stop_requested_.load(std::memory_order_acquire)) {
                free_.push_back(slot);
            } else {
                pending_.push_back(slot);
            }
        }
        ready_.notify_one();
        if (failed_.load(std::memory_order_acquire)) {
            stopped = 1;
            return -1;
        }
        if (max_frames_reached_.load(std::memory_order_acquire)) stopped = 1;
        return 0;
    }

    int close() override {
        request_stop();
        if (worker_.joinable()) worker_.join();
        int result = failed_.load(std::memory_order_acquire) ? -1 : 0;
        std::string enc_err;
        if (!encoder_.close(&enc_err)) {
            std::fprintf(stderr, "uvc_demo: MJPEG encoder close failed: %s\n", enc_err.c_str());
            result = -1;
        }
        socket_.close();
        if (options_.diagnostics && (composed_.load() || sent_.load())) report(true);
        return result;
    }

    bool failed() const { return failed_.load(std::memory_order_acquire); }
    bool max_frames_reached() const { return max_frames_reached_.load(std::memory_order_acquire); }
    uint64_t sent_frames() const { return sent_.load(std::memory_order_acquire); }
    uint64_t composed_frames() const { return composed_.load(std::memory_order_acquire); }

private:
    struct Buffer {
        std::vector<uint8_t> pixels;
        uint64_t timestamp_ns = 0;
        uint64_t skew_ns = 0;
    };

    bool on_encoded(const uint8_t *jpeg, size_t size, uint64_t timestamp_ns, std::string &err) {
        if (stop_requested_.load(std::memory_order_acquire)) return true;
        const auto send_began = Clock::now();
        const uint32_t seq = static_cast<uint32_t>(sent_.load(std::memory_order_relaxed) + 1);
        if (!socket_.send_frame(jpeg, size, seq, timestamp_ns, err)) {
            if (socket_.last_cancelled() && stop_requested_.load(std::memory_order_acquire)) {
                err.clear();
                return true;
            }
            return false;
        }
        send_ns_ += elapsed_ns(send_began);
        jpeg_bytes_total_ += size;
        if (size > jpeg_bytes_max_) jpeg_bytes_max_ = size;
        const uint64_t count = ++sent_;
        if (options_.max_frames && count >= options_.max_frames) {
            max_frames_reached_.store(true, std::memory_order_release);
        }
        return true;
    }

    void encode_loop() {
        try {
            for (;;) {
                unsigned slot;
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    ready_.wait(lock, [this] { return closing_ || !pending_.empty(); });
                    if (closing_ || stop_requested_.load(std::memory_order_acquire) || pending_.empty()) break;
                    slot = pending_.front();
                    pending_.pop_front();
                }
                auto &buffer = buffers_[slot];
                const orbvi::camera::Nv12View output{
                    buffer.pixels.data(),
                    buffer.pixels.data() + size_t(orbvi::mosaic::kOutputWidth) * orbvi::mosaic::kOutputHeight,
                    orbvi::mosaic::kOutputWidth, orbvi::mosaic::kOutputHeight,
                    orbvi::mosaic::kOutputWidth, orbvi::mosaic::kOutputHeight};
                const auto began = Clock::now();
                const uint64_t send_before = send_ns_.load(std::memory_order_relaxed);
                std::string err;
                const bool ok = encoder_.encode(output, buffer.timestamp_ns, err);
                const uint64_t total_ns = elapsed_ns(began);
                const uint64_t send_delta = send_ns_.load(std::memory_order_relaxed) - send_before;
                encode_ns_ += (total_ns > send_delta) ? (total_ns - send_delta) : 0;
                last_pipeline_ns_.store(total_ns, std::memory_order_release);
                if (buffer.skew_ns > skew_max_ns_) skew_max_ns_ = buffer.skew_ns;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    free_.push_back(slot);
                }
                if (!ok) {
                    if (!(socket_.last_cancelled() && stop_requested_.load(std::memory_order_acquire))) {
                        std::fprintf(stderr, "uvc_demo: encode/send failed: %s\n", err.c_str());
                        failed_.store(true, std::memory_order_release);
                    }
                    stop_requested_.store(true, std::memory_order_release);
                    break;
                }
                if (options_.diagnostics) report(false);
                if (max_frames_reached_.load(std::memory_order_acquire)) break;
            }
        } catch (const std::exception &e) {
            std::fprintf(stderr, "uvc_demo: worker error: %s\n", e.what());
            failed_.store(true, std::memory_order_release);
            stop_requested_.store(true, std::memory_order_release);
        } catch (...) {
            std::fputs("uvc_demo: unknown worker error\n", stderr);
            failed_.store(true, std::memory_order_release);
            stop_requested_.store(true, std::memory_order_release);
        }
    }

    void report(bool final_report) {
        const auto now = Clock::now();
        if (!final_report && now - last_report_ < std::chrono::seconds(2)) return;
        last_report_ = now;
        const double seconds = std::chrono::duration<double>(now - started_).count();
        const uint64_t sent = sent_.load(std::memory_order_acquire);
        const uint64_t composed = composed_.load(std::memory_order_acquire);
        const double fps = seconds > 0.0 ? static_cast<double>(sent) / seconds : 0.0;
        const double compose_ms = composed ? static_cast<double>(compose_ns_.load()) / (1e6 * composed) : 0.0;
        const double encode_ms = sent ? static_cast<double>(encode_ns_.load()) / (1e6 * sent) : 0.0;
        const double send_ms = sent ? static_cast<double>(send_ns_.load()) / (1e6 * sent) : 0.0;
        const double jpeg_avg_kb = sent ? static_cast<double>(jpeg_bytes_total_.load()) / (1024.0 * sent) : 0.0;
        const double jpeg_max_kb = static_cast<double>(jpeg_bytes_max_.load()) / 1024.0;
        const double skew_max_us = static_cast<double>(skew_max_ns_.load()) / 1000.0;
        std::printf(
            "uvc%s: pulses=%llu groups=%llu sent=%llu actual_fps=%.2f "
            "dropped_precompose=%llu dropped_queue=%llu "
            "compose_avg_ms=%.2f encode_avg_ms=%.2f send_avg_ms=%.2f "
            "jpeg_avg_kb=%.1f jpeg_max_kb=%.1f skew_max_us=%.1f reconnects=%llu\n",
            final_report ? "(final)" : "",
            static_cast<unsigned long long>(trigger_.pulses()),
            static_cast<unsigned long long>(composed),
            static_cast<unsigned long long>(sent),
            fps,
            static_cast<unsigned long long>(dropped_before_compose_.load()),
            static_cast<unsigned long long>(dropped_queue_.load()),
            compose_ms, encode_ms, send_ms,
            jpeg_avg_kb, jpeg_max_kb, skew_max_us,
            static_cast<unsigned long long>(socket_.reconnects()));
        std::fflush(stdout);
    }

    orbvi::uvc::Options options_;
    const orbvi::camera::GpioTrigger &trigger_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> max_frames_reached_{false};
    orbvi::uvc::X5usSocketClient socket_;
    orbvi::uvc::MjpegEncoder encoder_;
    std::unique_ptr<orbvi::mosaic::ParallelComposer> composer_;
    std::array<Buffer, 3> buffers_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<unsigned> free_, pending_;
    std::thread worker_;
    bool closing_ = false;
    Clock::time_point started_{}, last_report_{}, last_compose_{};
    std::atomic<bool> failed_{false};
    std::atomic<uint64_t> composed_{0}, sent_{0}, dropped_queue_{0}, dropped_before_compose_{0};
    std::atomic<uint64_t> compose_ns_{0}, encode_ns_{0}, send_ns_{0}, last_pipeline_ns_{0};
    std::atomic<uint64_t> jpeg_bytes_total_{0}, jpeg_bytes_max_{0}, skew_max_ns_{0};
};
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--version") {
        std::printf("uvc_demo %s\n", orbvi::kDemoVersion);
        return 0;
    }
    orbvi::uvc::Options options;
    const int parsed = orbvi::uvc::parse_options(argc, argv, options);
    if (parsed == 1) {
        orbvi::uvc::print_usage();
        return 0;
    }
    if (parsed != 0) {
        orbvi::uvc::print_usage();
        return 2;
    }

    std::ifstream model_input("/proc/device-tree/model", std::ios::binary);
    std::string model((std::istreambuf_iterator<char>(model_input)), {});
    while (!model.empty() && model.back() == '\0') model.pop_back();
    if (model != "HS ORBVI 4P V1.0") {
        std::fputs("uvc_demo: expected HS ORBVI 4P V1.0 device tree\n", stderr);
        return 2;
    }

    CameraOwnerLock owner_lock;
    std::string lock_err;
    if (!owner_lock.acquire(lock_err)) {
        std::fprintf(stderr, "uvc_demo: %s\n", lock_err.c_str());
        return 1;
    }

    struct sigaction action{};
    action.sa_handler = handle_stop;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGHUP, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    if (hb_mem_module_open() != 0) {
        std::fputs("uvc_demo: hb_mem_module_open failed\n", stderr);
        return 1;
    }

    orbvi::camera::GpioTrigger trigger(options.fps);
    if (trigger.open_gpio() != 0) {
        std::fprintf(stderr, "uvc_demo: GPIO417 trigger open failed: %s (stop other camera services first)\n",
                     std::strerror(errno));
        hb_mem_module_close();
        return 1;
    }

    std::printf("ORBVI 4P UVC Demo %s | 2560x2176 MJPEG @ %u fps | quality=%u | GPIO417 30Hz sync | socket=%s\n",
                orbvi::kDemoVersion, options.fps, options.quality, options.socket_path.c_str());
    std::fflush(stdout);

    std::array<std::unique_ptr<orbvi::nv12::X5Camera>, orbvi::mosaic::kCameraCount> cameras;
    std::array<orbvi::nv12::Source *, orbvi::mosaic::kCameraCount> sources{};
    for (unsigned port = 0; port < sources.size(); ++port) {
        cameras[port] = std::make_unique<orbvi::nv12::X5Camera>(
            port, options.fps, orbvi::mosaic::kInputWidth, orbvi::mosaic::kInputHeight,
            true /*external*/, options.vts, false /*trigger_readout*/, options.read_exposure);
        sources[port] = cameras[port].get();
    }

    UvcSink sink(options, trigger);
    // Keep Session group_limit unbounded; --max-frames is enforced strictly on sent frames in UvcSink.
    orbvi::nv12::Session session(sources, sink, stopped, std::numeric_limits<unsigned>::max(),
                                 options.max_skew_ns, options.frame_timeout_ms);

    bool gpio_cleanup_failed = false;
    const int status = session.run(
        [&]() -> int {
            std::puts("UVC ready");
            std::puts("Capture ready");
            std::fflush(stdout);
            return trigger.start();
        },
        [&]() -> int {
            sink.request_stop();
            std::string gpio_err;
            if (!trigger.close(&gpio_err)) {
                gpio_cleanup_failed = true;
                std::fprintf(stderr, "uvc_demo: GPIO417 cleanup failed: %s\n", gpio_err.c_str());
                return -1;
            }
            if (trigger.failure()) {
                std::fprintf(stderr, "uvc_demo: GPIO417 trigger failed errno=%d after %llu pulses\n",
                             trigger.failure(), static_cast<unsigned long long>(trigger.pulses()));
                return -1;
            }
            std::fprintf(stderr, "uvc_demo: GPIO417 trigger stopped after %llu pulses\n",
                         static_cast<unsigned long long>(trigger.pulses()));
            return 0;
        });

    const int memory_status = hb_mem_module_close();
    if (memory_status) std::fputs("uvc_demo: hb_mem_module_close failed\n", stderr);
    if (memory_status || gpio_cleanup_failed || sink.failed()) return 1;
    if (status == 130 && (stopped || sink.max_frames_reached())) return 0;
    return status;
}
