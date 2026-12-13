#include "compat.h"
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <string.h>
#include <errno.h>

_Static_assert(AV_INPUT_BUFFER_PADDING_SIZE <= 64, "increase video input padding");

static AVCodecContext *ctx;
static AVFrame *frame;
static AVPacket *packet;

void compat_close(void) {
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
}

void compat_reset(void) {
    if (ctx) avcodec_flush_buffers(ctx);
}

bool compat_open(void) {
    if (ctx) return true;
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) return false;
    ctx = avcodec_alloc_context3(codec);
    frame = av_frame_alloc();
    packet = av_packet_alloc();
    if (!ctx || !packet || !frame) goto fail;
    ctx->thread_count = 1;
    ctx->thread_type = 0;
    /* Allow padding in FFmpeg's internal picture buffers. The SPS and
     * visible frame are checked separately before submission and display. */
    ctx->max_pixels = 384 * 256;
    ctx->skip_loop_filter = AVDISCARD_NONREF;
    if (avcodec_open2(ctx, codec, NULL) < 0) goto fail;
    return true;
fail:
    compat_close();
    return false;
}

static inline unsigned clip8(int x) {
    return (unsigned)x < 256 ? (unsigned)x : (x < 0 ? 0u : 255u);
}

/* Match the RGB565 staging format used by MVD. Share chroma coefficients
 * across each 2x2 block, and respect all three decoder line strides. */
static bool convert(const AVFrame *f, uint16_t *rgb, unsigned pitch, unsigned rows) {
    if ((f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) ||
        f->width < 2 || f->height < 2 || (f->width & 1) || (f->height & 1) ||
        f->width > 320 || f->height > 160 ||
        (unsigned)f->width > pitch || (unsigned)f->height > rows ||
        f->flags & AV_FRAME_FLAG_CORRUPT || f->decode_error_flags) return false;
    for (int i = 0; i < 3; i++)
        if (!f->data[i] || f->linesize[i] < (f->width >> (i != 0))) return false;
    bool full = f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P;
    bool hd = f->colorspace == AVCOL_SPC_BT709;
    int yc = full ? 256 : 298, bias = 128 - (full ? 0 : 16 * yc);
    int rv = hd ? (full ? 403 : 459) : (full ? 359 : 409);
    int gu = hd ? (full ? 48 : 55) : (full ? 88 : 100);
    int gv = hd ? (full ? 120 : 136) : (full ? 183 : 208);
    int bu = hd ? (full ? 475 : 541) : (full ? 454 : 516);
    for (int y = 0; y < f->height; y += 2) {
        const uint8_t *u = f->data[1] + y/2 * f->linesize[1];
        const uint8_t *v = f->data[2] + y/2 * f->linesize[2];
        for (int x = 0; x < f->width; x += 2) {
            int cb = u[x/2] - 128, cr = v[x/2] - 128;
            int r = rv * cr, g = -gu * cb - gv * cr, b = bu * cb;
            for (int j = 0; j < 2; ++j) {
                const uint8_t *luma = f->data[0] + (y+j) * f->linesize[0] + x;
                uint16_t *dst = rgb + (y+j) * pitch + x;
                for (int i = 0; i < 2; ++i) {
                    int l = luma[i] * yc + bias;
                    dst[i] = (clip8((l+r)>>8) >> 3) << 11 |
                             (clip8((l+g)>>8) >> 2) << 5 |
                             (clip8((l+b)>>8) >> 3);
                }
            }
        }
    }
    return true;
}

bool compat_decode(uint8_t *data, size_t size, uint16_t *rgb, unsigned pitch,
                   unsigned rows, CompatOutput output) {
    if (!ctx || !size || size > 256*1024 || !data || !rgb || !output) return false;
    /* The packet borrows the access unit only during send_packet. */
    packet->data = data;
    packet->size = (int)size;
    int rc = avcodec_send_packet(ctx, packet);
    packet->data = NULL;
    packet->size = 0;
    if (rc < 0) return false;
    for (;;) {
        rc = avcodec_receive_frame(ctx, frame);
        if (rc == AVERROR(EAGAIN)) return true;
        if (rc < 0) return false;
        bool ok = convert(frame, rgb, pitch, rows);
        if (ok) output(frame->width, frame->height);
        av_frame_unref(frame);
        if (!ok) return false;
    }
}
