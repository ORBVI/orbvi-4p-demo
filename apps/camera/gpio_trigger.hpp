#pragma once
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace orbvi::camera {
class GpioTrigger {
public:
    explicit GpioTrigger(unsigned hz, unsigned gpio = 417) : hz_(hz), gpio_(gpio) {}
    ~GpioTrigger() { (void)close(); }
    GpioTrigger(const GpioTrigger &) = delete;
    GpioTrigger &operator=(const GpioTrigger &) = delete;

    int open_gpio() {
        char gpio_dir[64];
        char gpio_value[80];
        std::snprintf(gpio_dir, sizeof(gpio_dir), "/sys/class/gpio/gpio%u", gpio_);
        std::snprintf(gpio_value, sizeof(gpio_value), "%s/value", gpio_dir);
        if (access(gpio_dir, F_OK) == 0) { errno = EBUSY; return -1; }
        if (write_text("/sys/class/gpio/export", std::to_string(gpio_))) return -1;
        exported_ = true;
        if (write_text(std::string(gpio_dir) + "/direction", "low")) return -1;
        fd_ = ::open(gpio_value, O_WRONLY | O_CLOEXEC);
        return fd_ < 0 ? -1 : 0;
    }

    int start() {
        if (fd_ < 0 || hz_ == 0) { errno = EINVAL; return -1; }
        stop_.store(false);
        sigset_t block{}, prev{};
        sigemptyset(&block);
        sigaddset(&block, SIGINT);
        sigaddset(&block, SIGTERM);
        sigaddset(&block, SIGHUP);
        pthread_sigmask(SIG_BLOCK, &block, &prev);
        worker_ = std::thread(&GpioTrigger::run, this);
        pthread_sigmask(SIG_SETMASK, &prev, nullptr);
        return 0;
    }

    void stop() {
        stop_.store(true);
        if (worker_.joinable()) worker_.join();
    }

    uint64_t pulses() const { return pulses_.load(); }
    int failure() const { return failure_.load(); }

    bool close(std::string *error = nullptr) {
        stop();
        bool ok = true;
        auto append_err = [&](const std::string &msg) {
            ok = false;
            if (error) {
                if (!error->empty()) *error += "; ";
                *error += msg;
            }
        };
        if (fd_ >= 0) {
            if (set('0') != 0) {
                append_err(std::string("GPIO") + std::to_string(gpio_) +
                           " drive-low failed: " + std::strerror(errno));
            }
            if (::close(fd_) != 0) {
                append_err(std::string("GPIO") + std::to_string(gpio_) +
                           " fd close failed: " + std::strerror(errno));
            }
            fd_ = -1;
        }
        if (exported_) {
            char gpio_dir[64];
            std::snprintf(gpio_dir, sizeof(gpio_dir), "/sys/class/gpio/gpio%u", gpio_);
            if (write_text("/sys/class/gpio/unexport", std::to_string(gpio_)) == 0) {
                exported_ = false;
            } else {
                const int saved = errno;
                if (access(gpio_dir, F_OK) != 0 && errno == ENOENT) {
                    exported_ = false;
                } else {
                    append_err(std::string("GPIO") + std::to_string(gpio_) +
                               " unexport failed: " + std::strerror(saved));
                }
            }
        }
        return ok;
    }

private:
    static uint64_t monotonic_ns() {
        timespec now{};
        if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
        return static_cast<uint64_t>(now.tv_sec) * 1000000000ULL + static_cast<uint64_t>(now.tv_nsec);
    }

    static int sleep_until(uint64_t target_ns) {
        timespec target{static_cast<time_t>(target_ns / 1000000000ULL),
                        static_cast<long>(target_ns % 1000000000ULL)};
        int result;
        do {
            result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, nullptr);
        } while (result == EINTR);
        return result;
    }

    static int write_text(const std::string &path, const std::string &text) {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0) return -1;
        const ssize_t written = ::write(fd, text.data(), text.size());
        const int saved = errno;
        ::close(fd);
        errno = saved;
        return written == static_cast<ssize_t>(text.size()) ? 0 : -1;
    }

    int set(char value) {
        if (lseek(fd_, 0, SEEK_SET) < 0) return -1;
        return ::write(fd_, &value, 1) == 1 ? 0 : -1;
    }

    void run() {
        sched_param parameter{};
        parameter.sched_priority = 80;
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &parameter))
            std::fputs("gpio_trigger: SCHED_FIFO unavailable for GPIO trigger\n", stderr);
        const uint64_t start_ns = monotonic_ns() + 10000000ULL;
        uint64_t sequence = 0;
        while (!stop_.load()) {
            const uint64_t next = start_ns + sequence * 1000000000ULL / hz_;
            if (const int error = sleep_until(next)) { failure_.store(error); break; }
            if (stop_.load()) break;
            // Fail on excessive delay rather than emit catch-up or short pulses.
            const uint64_t now = monotonic_ns();
            if (now > next + 2000000ULL) { failure_.store(ETIMEDOUT); break; }
            if (set('1')) { failure_.store(errno); break; }
            const int error = sleep_until(monotonic_ns() + 1000000ULL);
            if (set('0')) { failure_.store(errno); break; }
            if (error) { failure_.store(error); break; }
            ++pulses_;
            ++sequence;
        }
        set('0');
    }

    unsigned hz_;
    unsigned gpio_;
    int fd_ = -1;
    bool exported_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<int> failure_{0};
    std::atomic<uint64_t> pulses_{0};
    std::thread worker_;
};
}
