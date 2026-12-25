#include "mjpeg_encoder_bsp.hpp"
#include "x5us_socket.hpp"
#include "hb_media_codec.h"
#include "hb_mem_mgr.h"
#include <cstdio>
#include <cstring>

namespace orbvi::uvc {
struct MjpegEncoder::State {
    unsigned width = 0;
    unsigned height = 0;
    unsigned fps = 30;
    unsigned quality = 75;
    unsigned timeout_ms = 3000;
    Output output;
    media_codec_context_t context{};
    bool initialized = false;
    bool started = false;
    uint32_t bitstream_capacity = 0;
};

namespace {
bool copy_plane_rows(const uint8_t *src, size_t src_stride,
                     uint8_t *dst, size_t dst_stride, size_t dst_cap,
                     unsigned width, unsigned rows) {
    if (!src || !dst || src_stride < width || dst_stride < width) return false;
    if (rows == 0) return true;
    const size_t required = static_cast<size_t>(rows - 1) * dst_stride + width;
    if (required > dst_cap) return false;
    for (unsigned r = 0; r < rows; ++r) {
        std::memcpy(dst + static_cast<size_t>(r) * dst_stride,
                    src + static_cast<size_t>(r) * src_stride, width);
    }
    return true;
}

class OutputBufferGuard {
public:
    OutputBufferGuard(media_codec_context_t *ctx, media_codec_buffer_t *buf, int timeout_ms)
        : ctx_(ctx), buf_(buf), timeout_ms_(timeout_ms) {}
    ~OutputBufferGuard() {
        if (active_) (void)hb_mm_mc_queue_output_buffer(ctx_, buf_, timeout_ms_);
    }
    int release() {
        if (!active_) return 0;
        active_ = false;
        return hb_mm_mc_queue_output_buffer(ctx_, buf_, timeout_ms_);
    }
private:
    media_codec_context_t *ctx_;
    media_codec_buffer_t *buf_;
    int timeout_ms_;
    bool active_ = true;
};
}

MjpegEncoder::MjpegEncoder(unsigned width, unsigned height, unsigned fps,
                           unsigned quality, unsigned timeout_ms, Output output)
    : state_(new State{width, height, fps, quality, timeout_ms, std::move(output)}) {}

MjpegEncoder::~MjpegEncoder() { (void)close(); }

bool MjpegEncoder::open(std::string &error) {
    error.clear();
    auto &s = *state_;
    if (s.initialized) {
        error = "MJPEG encoder already initialized";
        return false;
    }
    if (!s.width || !s.height || (s.width & 1u) || (s.height & 1u) ||
        s.quality < 1 || s.quality > 100) {
        error = "Invalid MJPEG encoder geometry or quality";
        return false;
    }
    const uint64_t nv12_bytes = static_cast<uint64_t>(s.width) * s.height * 3u / 2u;
    s.bitstream_capacity = static_cast<uint32_t>((nv12_bytes + 4095u) & ~4095ull);
    if (s.bitstream_capacity > kX5usMaxFrameBytes) s.bitstream_capacity = static_cast<uint32_t>(kX5usMaxFrameBytes);

    auto &ctx = s.context;
    ctx = {};
    ctx.encoder = 1;
    ctx.codec_id = MEDIA_CODEC_ID_MJPEG;
    auto &p = ctx.video_enc_params;
    p.width = s.width;
    p.height = s.height;
    p.pix_fmt = MC_PIXEL_FORMAT_NV12;
    p.frame_buf_count = 3;
    p.external_frame_buf = 0;
    p.bitstream_buf_count = 3;
    p.bitstream_buf_size = s.bitstream_capacity;
    p.rot_degree = MC_CCW_0;
    p.mir_direction = MC_DIRECTION_NONE;
    p.frame_cropping_flag = 0;
    p.enable_user_pts = 1;
    p.rc_params.mode = MC_AV_RC_MODE_MJPEGFIXQP;
    p.rc_params.mjpeg_fixqp_params.frame_rate = s.fps;
    p.rc_params.mjpeg_fixqp_params.quality_factor = s.quality;
    p.mjpeg_enc_config.restart_interval = 0;

    int rc = hb_mm_mc_initialize(&ctx);
    if (rc != 0) {
        error = "hb_mm_mc_initialize(MJPEG) failed rc=" + std::to_string(rc);
        return false;
    }
    s.initialized = true;
    rc = hb_mm_mc_configure(&ctx);
    if (rc != 0) {
        error = "hb_mm_mc_configure(MJPEG) failed rc=" + std::to_string(rc);
        (void)close();
        return false;
    }
    mc_av_codec_startup_params_t startup{};
    startup.video_enc_startup_params.receive_frame_number = 0;
    rc = hb_mm_mc_start(&ctx, &startup);
    if (rc != 0) {
        error = "hb_mm_mc_start(MJPEG) failed rc=" + std::to_string(rc);
        (void)close();
        return false;
    }
    s.started = true;
    return true;
}

bool MjpegEncoder::encode(const orbvi::camera::Nv12View &frame, uint64_t timestamp_ns,
                          std::string &error) {
    error.clear();
    auto &s = *state_;
    if (!s.started || frame.width != s.width || frame.height != s.height) {
        error = "MJPEG encode invalid state or dimensions";
        return false;
    }
    media_codec_buffer_t input{};
    int rc = hb_mm_mc_dequeue_input_buffer(&s.context, &input, static_cast<int>(s.timeout_ms));
    if (rc != 0) {
        error = "hb_mm_mc_dequeue_input_buffer failed rc=" + std::to_string(rc);
        return false;
    }
    auto &buf = input.vframe_buf;
    const size_t y_stride = buf.stride >= static_cast<hb_s32>(s.width) ? static_cast<size_t>(buf.stride) : static_cast<size_t>(s.width);
    bool copied = false;
    if (buf.vir_ptr[0] && buf.vir_ptr[1] && buf.compSize[0] > 0 && buf.compSize[1] > 0) {
        size_t uv_stride = 0;
        if (buf.vstride >= static_cast<hb_s32>(s.width) &&
            static_cast<size_t>(buf.vstride) * (s.height / 2u) <= buf.compSize[1]) {
            uv_stride = static_cast<size_t>(buf.vstride);
        } else if (y_stride * (s.height / 2u) <= buf.compSize[1]) {
            uv_stride = y_stride;
        }
        copied = uv_stride != 0 &&
                 copy_plane_rows(frame.y, frame.stride, buf.vir_ptr[0], y_stride,
                                 buf.compSize[0], s.width, s.height) &&
                 copy_plane_rows(frame.uv, frame.stride, buf.vir_ptr[1], uv_stride,
                                 buf.compSize[1], s.width, s.height / 2u);
        if (copied) {
            const int fy = hb_mem_flush_buf_with_vaddr(
                reinterpret_cast<uint64_t>(buf.vir_ptr[0]), buf.compSize[0]);
            const int fuv = hb_mem_flush_buf_with_vaddr(
                reinterpret_cast<uint64_t>(buf.vir_ptr[1]), buf.compSize[1]);
            if (fy != 0 || fuv != 0) {
                error = "hb_mem_flush_buf_with_vaddr failed";
                (void)close();
                return false;
            }
        }
    } else if (buf.vir_ptr[0] && buf.size >= static_cast<size_t>(s.width) * s.height * 3u / 2u) {
        copied = orbvi::camera::copy_nv12(frame, buf.vir_ptr[0], buf.size);
        if (copied) {
            const int fl = hb_mem_flush_buf_with_vaddr(
                reinterpret_cast<uint64_t>(buf.vir_ptr[0]), buf.size);
            if (fl != 0) {
                error = "hb_mem_flush_buf_with_vaddr(single) failed";
                (void)close();
                return false;
            }
        }
    }
    if (!copied) {
        error = "MJPEG input buffer layout mismatch (stride=" + std::to_string(buf.stride) +
                " vstride=" + std::to_string(buf.vstride) +
                " size=" + std::to_string(buf.size) +
                " comp0=" + std::to_string(buf.compSize[0]) +
                " comp1=" + std::to_string(buf.compSize[1]) + ")";
        (void)close();
        return false;
    }
    input.type = MC_VIDEO_FRAME_BUFFER;
    buf.width = s.width;
    buf.height = s.height;
    buf.pix_fmt = MC_PIXEL_FORMAT_NV12;
    buf.size = s.width * s.height * 3u / 2u;
    buf.pts = timestamp_ns;

    rc = hb_mm_mc_queue_input_buffer(&s.context, &input, static_cast<int>(s.timeout_ms));
    if (rc != 0) {
        error = "hb_mm_mc_queue_input_buffer failed rc=" + std::to_string(rc);
        (void)close();
        return false;
    }

    media_codec_buffer_t output{};
    media_codec_output_buffer_info_t info{};
    rc = hb_mm_mc_dequeue_output_buffer(&s.context, &output, &info, static_cast<int>(s.timeout_ms));
    if (rc != 0) {
        error = "hb_mm_mc_dequeue_output_buffer failed rc=" + std::to_string(rc);
        (void)close();
        return false;
    }

    OutputBufferGuard guard(&s.context, &output, static_cast<int>(s.timeout_ms));
    bool ok = false;
    size_t normalized_size = 0;
    const auto &stream = output.vstream_buf;
    if (!stream.vir_ptr || stream.size == 0 || stream.size > s.bitstream_capacity) {
        error = "MJPEG output stream buffer invalid (size=" + std::to_string(stream.size) +
                " cap=" + std::to_string(s.bitstream_capacity) + ")";
    } else if (normalize_jpeg_payload(stream.vir_ptr, stream.size, s.width, s.height,
                                      normalized_size, error)) {
        ok = s.output(stream.vir_ptr, normalized_size,
                      stream.pts ? stream.pts : timestamp_ns, error);
    }

    const int qrc = guard.release();
    if (qrc != 0) {
        if (error.empty()) error = "hb_mm_mc_queue_output_buffer failed rc=" + std::to_string(qrc);
        ok = false;
        (void)close();
    }
    return ok;
}

bool MjpegEncoder::close(std::string *error) {
    auto &s = *state_;
    bool ok = true;
    auto append_err = [&](const std::string &msg) {
        ok = false;
        if (error) {
            if (!error->empty()) *error += "; ";
            *error += msg;
        }
    };
    if (s.started) {
        const int rc = hb_mm_mc_stop(&s.context);
        if (rc != 0) append_err("hb_mm_mc_stop(MJPEG) failed rc=" + std::to_string(rc));
        s.started = false;
    }
    if (s.initialized) {
        const int rc = hb_mm_mc_release(&s.context);
        if (rc != 0) append_err("hb_mm_mc_release(MJPEG) failed rc=" + std::to_string(rc));
        s.initialized = false;
    }
    return ok;
}
}
