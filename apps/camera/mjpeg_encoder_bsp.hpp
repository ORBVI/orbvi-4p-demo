#pragma once
#include "encoder.hpp"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace orbvi::uvc {
class MjpegEncoder {
public:
    using Output = std::function<bool(const uint8_t *jpeg, size_t size,
                                      uint64_t timestamp_ns, std::string &error)>;

    MjpegEncoder(unsigned width, unsigned height, unsigned fps, unsigned quality,
                 unsigned timeout_ms, Output output);
    ~MjpegEncoder();
    MjpegEncoder(const MjpegEncoder &) = delete;
    MjpegEncoder &operator=(const MjpegEncoder &) = delete;

    bool open(std::string &error);
    bool encode(const orbvi::camera::Nv12View &frame, uint64_t timestamp_ns,
                std::string &error);
    bool close(std::string *error = nullptr);

private:
    struct State;
    std::unique_ptr<State> state_;
};
}
