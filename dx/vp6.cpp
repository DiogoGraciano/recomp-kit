#include "vp6.h"
#include "../platform/os.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#ifdef RECOMP_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}
#endif

namespace {

// Precomputed BT.601 studio-range [16..235] -> [0..255] integer LUTs matching
// standard game YUV420p -> BGRA tables (B, G, R, 255).
struct YuvLuts {
    int32_t y[256];
    int32_t ub[256];
    int32_t ug[256];
    int32_t vg[256];
    int32_t vr[256];
    uint8_t clamp[1024];

    YuvLuts() {
        for (int i = 0; i < 256; ++i) {
            int yy = (298 * (i - 16) + 128) >> 8;
            int u = i - 128;
            int v = i - 128;
            y[i] = yy;
            ub[i] = (516 * u + 128) >> 8;
            ug[i] = (-100 * u) >> 8;
            vg[i] = (-208 * v + 128) >> 8;
            vr[i] = (409 * v + 128) >> 8;
        }
        for (int i = 0; i < 1024; ++i) {
            int val = i - 384;
            if (val < 0)
                val = 0;
            else if (val > 255)
                val = 255;
            clamp[i] = static_cast<uint8_t>(val);
        }
    }
};

const YuvLuts &yuv_luts() {
    static const YuvLuts tables;
    return tables;
}

#ifdef RECOMP_HAVE_FFMPEG
struct Vp6Decoder {
    AVCodecContext *ctx = nullptr;
    AVFrame *frame = nullptr;
    AVPacket *pkt = nullptr;
    std::vector<uint8_t> scratch;
    int width = 0;
    int height = 0;
    bool has_frame = false;
    bool logged_error = false;

    ~Vp6Decoder() {
        if (pkt)
            av_packet_free(&pkt);
        if (frame)
            av_frame_free(&frame);
        if (ctx)
            avcodec_free_context(&ctx);
    }
};

std::mutex g_vp6_mu;
std::map<uint32_t, std::unique_ptr<Vp6Decoder>> g_vp6_decoders;
uint32_t g_next_vp6_handle = 1;
#endif

} // namespace

extern "C" uint32_t recomp_vp6_open(int width, int height) {
#ifdef RECOMP_HAVE_FFMPEG
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192)
        return 0;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_VP6);
    if (!codec) {
        fprintf(stderr, "[vp6] FFmpeg AV_CODEC_ID_VP6 decoder not available\n");
        return 0;
    }
    auto dec = std::make_unique<Vp6Decoder>();
    dec->ctx = avcodec_alloc_context3(codec);
    dec->frame = av_frame_alloc();
    dec->pkt = av_packet_alloc();
    if (!dec->ctx || !dec->frame || !dec->pkt)
        return 0;

    dec->ctx->width = width;
    dec->ctx->height = height;
    dec->ctx->thread_count = 1;
    dec->width = width;
    dec->height = height;

    int err = avcodec_open2(dec->ctx, codec, nullptr);
    if (err < 0) {
        char buf[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(err, buf, sizeof buf);
        fprintf(stderr, "[vp6] avcodec_open2 failed (%dx%d): %s\n", width, height, buf);
        return 0;
    }

    std::lock_guard<std::mutex> lock(g_vp6_mu);
    uint32_t handle = 0;
    for (uint32_t tries = 0; tries < 254; ++tries) {
        uint32_t cand = g_next_vp6_handle++;
        if (g_next_vp6_handle >= 255)
            g_next_vp6_handle = 1;
        if (g_vp6_decoders.find(cand) == g_vp6_decoders.end()) {
            handle = cand;
            break;
        }
    }
    if (!handle)
        return 0;
    g_vp6_decoders.emplace(handle, std::move(dec));
    fprintf(stderr, "[vp6] opened FFmpeg VP6 decoder %dx%d (handle=%u)\n", width, height, handle);
    return handle;
#else
    (void)width;
    (void)height;
    return 0;
#endif
}

extern "C" int recomp_vp6_decode(uint32_t handle, const uint8_t *data, int size) {
#ifdef RECOMP_HAVE_FFMPEG
    if (!handle || !data || size <= 0)
        return 0;
    std::lock_guard<std::mutex> lock(g_vp6_mu);
    auto it = g_vp6_decoders.find(handle);
    if (it == g_vp6_decoders.end())
        return 0;
    Vp6Decoder *dec = it->second.get();

    const size_t padded = static_cast<size_t>(size) + AV_INPUT_BUFFER_PADDING_SIZE;
    if (dec->scratch.size() < padded)
        dec->scratch.resize(padded);
    memcpy(dec->scratch.data(), data, static_cast<size_t>(size));
    memset(dec->scratch.data() + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    av_packet_unref(dec->pkt);
    dec->pkt->data = dec->scratch.data();
    dec->pkt->size = size;

    int err = avcodec_send_packet(dec->ctx, dec->pkt);
    if (err < 0) {
        if (!dec->logged_error) {
            dec->logged_error = true;
            char buf[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(err, buf, sizeof buf);
            fprintf(stderr, "[vp6] avcodec_send_packet failed (handle=%u size=%d): %s\n", handle,
                    size, buf);
        }
        return 0;
    }

    av_frame_unref(dec->frame);
    err = avcodec_receive_frame(dec->ctx, dec->frame);
    if (err < 0) {
        if (err != AVERROR(EAGAIN) && !dec->logged_error) {
            dec->logged_error = true;
            char buf[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(err, buf, sizeof buf);
            fprintf(stderr, "[vp6] avcodec_receive_frame failed (handle=%u): %s\n", handle, buf);
        }
        return 0;
    }

    dec->has_frame = true;
    return 1;
#else
    (void)handle;
    (void)data;
    (void)size;
    return 0;
#endif
}

extern "C" int recomp_vp6_copy_padded_yuv(uint32_t handle, uint8_t *dst, int dst_size,
                                          int expected_w, int expected_h, int pad) {
#ifdef RECOMP_HAVE_FFMPEG
    if (!handle || !dst || dst_size <= 0 || expected_w <= 0 || expected_h <= 0 || pad < 0)
        return 0;
    std::lock_guard<std::mutex> lock(g_vp6_mu);
    const int y_stride = expected_w + 2 * pad;
    const int y_total_h = expected_h + 2 * pad;
    const int uv_stride = y_stride / 2;
    const int uv_total_h = y_total_h / 2;
    const int64_t y_bytes = static_cast<int64_t>(y_stride) * y_total_h;
    const int64_t uv_bytes = static_cast<int64_t>(uv_stride) * uv_total_h;
    const int64_t need = y_bytes + 2LL * uv_bytes;
    if (need > dst_size)
        return 0;

    /* Clear padded buffer to studio black (Y=16, U=128, V=128) so failed or
     * border pixels never display as uninitialized magenta. */
    memset(dst, 16, static_cast<size_t>(y_bytes));
    memset(dst + y_bytes, 128, static_cast<size_t>(2LL * uv_bytes));

    auto it = g_vp6_decoders.find(handle);
    if (it == g_vp6_decoders.end() || !it->second->has_frame)
        return 0;
    Vp6Decoder *dec = it->second.get();
    AVFrame *f = dec->frame;
    if (!f->data[0] || !f->data[1] || !f->data[2])
        return 0;

    const int copy_w = std::min(expected_w, f->width);
    const int copy_h = std::min(expected_h, f->height);
    const int uv_pad = pad / 2;
    const int uv_copy_w = copy_w / 2;
    const int uv_copy_h = copy_h / 2;

    /* EA's MoviePlayer expects bottom-up VP6 scanlines while FFmpeg returns
     * top-down rows; reverse the vertical row order during copy. */
    uint8_t *y_dst = dst + y_stride * pad + pad;
    for (int row = 0; row < copy_h; ++row)
        memcpy(y_dst + row * y_stride, f->data[0] + (copy_h - 1 - row) * f->linesize[0],
               static_cast<size_t>(copy_w));

    uint8_t *u_base = dst + y_bytes;
    uint8_t *u_dst = u_base + uv_stride * uv_pad + uv_pad;
    for (int row = 0; row < uv_copy_h; ++row)
        memcpy(u_dst + row * uv_stride, f->data[1] + (uv_copy_h - 1 - row) * f->linesize[1],
               static_cast<size_t>(uv_copy_w));

    uint8_t *v_base = u_base + uv_bytes;
    uint8_t *v_dst = v_base + uv_stride * uv_pad + uv_pad;
    for (int row = 0; row < uv_copy_h; ++row)
        memcpy(v_dst + row * uv_stride, f->data[2] + (uv_copy_h - 1 - row) * f->linesize[2],
               static_cast<size_t>(uv_copy_w));

    return 1;
#else
    (void)handle;
    (void)dst;
    (void)dst_size;
    (void)expected_w;
    (void)expected_h;
    (void)pad;
    return 0;
#endif
}

extern "C" void recomp_vp6_close(uint32_t handle) {
#ifdef RECOMP_HAVE_FFMPEG
    if (!handle)
        return;
    std::lock_guard<std::mutex> lock(g_vp6_mu);
    auto it = g_vp6_decoders.find(handle);
    if (it != g_vp6_decoders.end()) {
        fprintf(stderr, "[vp6] closed FFmpeg VP6 decoder (handle=%u)\n", handle);
        g_vp6_decoders.erase(it);
    }
#else
    (void)handle;
#endif
}

extern "C" void recomp_yuv420_to_bgra(const uint8_t *y, int y_stride, const uint8_t *u,
                                      const uint8_t *v, int uv_stride, int w, int h,
                                      uint8_t *dst_bgra, int dst_pitch) {
    if (!y || !u || !v || !dst_bgra || w < 2 || h < 1)
        return;
    const YuvLuts &lut = yuv_luts();
    const uint8_t *clamp = lut.clamp + 384;
    const int pairs = w >> 1;

    for (int row = 0; row < h; ++row) {
        const uint8_t *yr = y + row * y_stride;
        const int uv_row = row >> 1;
        const uint8_t *ur = u + uv_row * uv_stride;
        const uint8_t *vr = v + uv_row * uv_stride;
        uint32_t *out = reinterpret_cast<uint32_t *>(dst_bgra + row * dst_pitch);

        for (int i = 0; i < pairs; ++i) {
            const int ui = ur[i];
            const int vi = vr[i];
            const int cb = lut.ub[ui];
            const int cg = lut.ug[ui] + lut.vg[vi];
            const int cr = lut.vr[vi];

            const int y0 = lut.y[yr[i * 2]];
            const int y1 = lut.y[yr[i * 2 + 1]];

            const uint32_t b0 = clamp[y0 + cb];
            const uint32_t g0 = clamp[y0 + cg];
            const uint32_t r0 = clamp[y0 + cr];
            out[i * 2] = b0 | (g0 << 8) | (r0 << 16) | 0xff000000u;

            const uint32_t b1 = clamp[y1 + cb];
            const uint32_t g1 = clamp[y1 + cg];
            const uint32_t r1 = clamp[y1 + cr];
            out[i * 2 + 1] = b1 | (g1 << 8) | (r1 << 16) | 0xff000000u;
        }
    }
}
