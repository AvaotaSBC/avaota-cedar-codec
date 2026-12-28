#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "memoryAdapter.h"
#include "sc_interface.h"
#include "vencoder.h"
#include "avaota_cedar_bridge.h"

struct cedar_h264 {
    VideoEncoder *encoder;
    struct ScMemOpsS *memops;
    unsigned char *header;
    size_t header_len;
    int width;
    int height;
    int aligned_height;
    int bitrate;
    int fps;
    int gop;
    int input_allocated;
    int ve_fd;
    int codec;
};

struct cedar_dma_buf {
    int fd;
    uint32_t phy_addr;
};

#define CEDAR_MAP_DMA_BUF 0x504
#define CEDAR_UNMAP_DMA_BUF 0x505

int avaota_cedar_api_version(void)
{
    return 4;
}

static void cedar_destroy(struct cedar_h264 *ctx)
{
    if (!ctx)
        return;
    if (ctx->encoder && ctx->input_allocated)
        ReleaseAllocInputBuffer(ctx->encoder);
    if (ctx->encoder)
        VideoEncDestroy(ctx->encoder);
    if (ctx->memops)
        CdcMemClose(ctx->memops);
    if (ctx->ve_fd >= 0)
        close(ctx->ve_fd);
    free(ctx->header);
    free(ctx);
}

void avaota_cedar_h264_close(struct cedar_h264 *ctx)
{
    cedar_destroy(ctx);
}

static struct cedar_h264 *cedar_open_scaled(int codec, int width, int height,
                                            int output_width, int output_height,
                                            int fps, int bitrate, int gop,
                                            unsigned char matrix_coefficients)
{
    struct cedar_h264 *ctx;
    VencBaseConfig base = {0};
    VencH264Param param = {0};
    VencH265Param h265 = {0};
    VencH264VideoSignal signal = {0};
    VencHeaderData header = {0};
    unsigned int vbv = 12 * 1024 * 1024;

    if (width < 16 || height < 16 || width > 4096 || height > 4096 ||
        output_width < 16 || output_height < 16 ||
        output_width > width || output_height > height ||
        (width & 1) || (height & 1) ||
        (output_width & 1) || (output_height & 1) ||
        fps < 1 || bitrate < 1 || gop < 1)
        return NULL;
    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return NULL;
    ctx->ve_fd = -1;
    ctx->codec = codec;
    ctx->width = width;
    ctx->height = height;
    ctx->aligned_height = (height + 15) & ~15;
    ctx->fps = fps;
    ctx->bitrate = bitrate;
    ctx->gop = gop;
    ctx->memops = MemAdapterGetOpsS();
    if (!ctx->memops || CdcMemOpen(ctx->memops)) {
        ctx->memops = NULL;
        goto fail;
    }
    ctx->encoder = VideoEncCreate(codec);
    if (!ctx->encoder)
        goto fail;
    if (codec == VENC_CODEC_JPEG) {
        int quality = 85;
        int mode = 0;
        if (VideoEncSetParameter(ctx->encoder, VENC_IndexParamJpegQuality, &quality) ||
            VideoEncSetParameter(ctx->encoder, VENC_IndexParamJpegEncMode, &mode))
            goto fail;
    } else if (codec == VENC_CODEC_H265) {
        h265.nBitrate = bitrate;
        h265.nFramerate = fps;
        h265.idr_period = gop;
        h265.nIntraPeriod = gop;
        h265.nGopSize = gop;
        h265.nQPInit = 30;
        h265.sProfileLevel.nProfile = VENC_H265ProfileMain;
        h265.sProfileLevel.nLevel = VENC_H265Level41;
        h265.sQPRange.nMinqp = 10;
        h265.sQPRange.nMaxqp = 52;
        if (VideoEncSetParameter(ctx->encoder, VENC_IndexParamH265Param, &h265))
            goto fail;
    } else {
        param.bEntropyCodingCABAC = 1;
        param.nBitrate = bitrate;
        param.nFramerate = fps;
        param.nMaxKeyInterval = gop;
        param.nCodingMode = VENC_FRAME_CODING;
        param.sProfileLevel.nProfile = VENC_H264ProfileHigh;
        param.sProfileLevel.nLevel = VENC_H264Level51;
        param.sQPRange.nMinqp = 10;
        param.sQPRange.nMaxqp = 50;
        if (VideoEncSetParameter(ctx->encoder, VENC_IndexParamH264Param, &param))
            goto fail;
        signal.video_format = DEFAULT;
        signal.full_range_flag = 1;
        signal.transfer_characteristics = 1;
        /* Describe the input YCbCr conversion, keeping RGB primaries
         * unchanged. This only changes the VUI, never the NV12 samples. */
        signal.matrix_coefficients = matrix_coefficients;
        signal.src_colour_primaries = VENC_BT709;
        signal.dst_colour_primaries = VENC_BT709;
        if (VideoEncSetParameter(ctx->encoder, VENC_IndexParamH264VideoSignal,
                                 &signal))
            goto fail;
        if (!getenv("AVAOTA_CEDAR_FAST_ENC") ||
            strcmp(getenv("AVAOTA_CEDAR_FAST_ENC"), "0") != 0) {
            int fast = 1;
            VideoEncSetParameter(ctx->encoder, VENC_IndexParamFastEnc, &fast);
        }
    }
    VideoEncSetParameter(ctx->encoder, VENC_IndexParamSetVbvSize, &vbv);
    base.memops = ctx->memops;
    base.nInputWidth = width;
    // VIN's NV12 payload is tightly packed at the visible height. Its MMAP
    // allocation is larger, but the UV plane starts at width * height.
    base.nInputHeight = height;
    base.nStride = width;
    base.nDstWidth = output_width;
    base.nDstHeight = output_height;
    base.eInputFormat = VENC_PIXEL_YUV420SP;
    if (VideoEncInit(ctx->encoder, &base))
        goto fail;
    if (codec != VENC_CODEC_JPEG) {
        if (VideoEncGetParameter(ctx->encoder,
                                 codec == VENC_CODEC_H265 ? VENC_IndexParamH265Header : VENC_IndexParamH264SPSPPS,
                                 &header) || !header.pBuffer || !header.nLength)
            goto fail;
        ctx->header = malloc(header.nLength);
        if (!ctx->header)
            goto fail;
        memcpy(ctx->header, header.pBuffer, header.nLength);
        ctx->header_len = header.nLength;
    }
    return ctx;
fail:
    cedar_destroy(ctx);
    return NULL;
}

struct cedar_h264 *avaota_cedar_h264_open_scaled(int width, int height,
                                                 int output_width, int output_height,
                                                 int fps, int bitrate, int gop)
{
    return cedar_open_scaled(VENC_CODEC_H264, width, height, output_width,
                             output_height, fps, bitrate, gop, VENC_BT709);
}

struct cedar_h264 *avaota_cedar_h264_open_scaled_bt601(int width, int height,
                                                       int output_width, int output_height,
                                                       int fps, int bitrate, int gop)
{
    return cedar_open_scaled(VENC_CODEC_H264, width, height, output_width,
                             output_height, fps, bitrate, gop, BT601_525);
}

struct cedar_h264 *avaota_cedar_h265_open_scaled(int width, int height,
                                                 int output_width, int output_height,
                                                 int fps, int bitrate, int gop)
{
    return cedar_open_scaled(VENC_CODEC_H265, width, height, output_width,
                             output_height, fps, bitrate, gop, VENC_BT709);
}

struct cedar_h264 *avaota_cedar_jpeg_open_scaled(int width, int height,
                                                 int output_width, int output_height,
                                                 int fps, int bitrate, int quality)
{
    struct cedar_h264 *ctx = cedar_open_scaled(VENC_CODEC_JPEG, width, height,
                                                output_width, output_height, fps,
                                                bitrate, 1, VENC_BT709);
    if (ctx && VideoEncSetParameter(ctx->encoder, VENC_IndexParamJpegQuality, &quality)) {
        cedar_destroy(ctx);
        return NULL;
    }
    return ctx;
}

struct cedar_h264 *avaota_cedar_h264_open(int width, int height, int fps,
                                          int bitrate, int gop)
{
    return avaota_cedar_h264_open_scaled(width, height, width, height,
                                          fps, bitrate, gop);
}

int avaota_cedar_h264_set_bitrate(struct cedar_h264 *ctx, int bitrate)
{
    if (!ctx || bitrate < 1)
        return -EINVAL;
    if (VideoEncSetParameter(ctx->encoder, VENC_IndexParamBitrate, &bitrate))
        return -EIO;
    ctx->bitrate = bitrate;
    return 0;
}

int avaota_cedar_h264_force_keyframe(struct cedar_h264 *ctx)
{
    int force = 1;
    if (!ctx)
        return -EINVAL;
    return VideoEncSetParameter(ctx->encoder, VENC_IndexParamForceKeyFrame,
                                &force) ? -EIO : 0;
}

/* VideoEncInit creates the input queue. Only CPU copies need a private
 * allocation. VIN already supplies complete, imported NV12 frames. */
static int ensure_copy_input(struct cedar_h264 *ctx)
{
    VencAllocateBufferParam alloc = {0};

    if (ctx->input_allocated)
        return 0;
    alloc.nBufferNum = 1;
    alloc.nSizeY = (unsigned int)(ctx->width * ctx->aligned_height);
    alloc.nSizeC = alloc.nSizeY / 2;
    if (AllocInputBuffer(ctx->encoder, &alloc))
        return -ENOMEM;
    ctx->input_allocated = 1;
    return 0;
}

/* When the keyframe flag is clear, stop at the first VCL NAL. Carry
 * the Annex B prefix across VBV wrap without scanning the slice payload. */
static int is_random_access(const VencOutputBuffer *out, int codec)
{
    const unsigned char *parts[] = {out->pData0, out->pData1, out->pData2};
    size_t sizes[] = {out->nSize0, out->nSize1, out->nSize2};
    unsigned int zeros = 0;
    int header = 0;

    if (codec == VENC_CODEC_JPEG || (out->nFlag & VENC_BUFFERFLAG_KEYFRAME))
        return 1;
    for (size_t part = 0; part < 3; ++part) {
        for (size_t i = 0; i < sizes[part]; ++i) {
            unsigned char byte = parts[part][i];
            if (header) {
                if (codec == VENC_CODEC_H264) {
                    int type = byte & 0x1f;
                    if (type >= 1 && type <= 5)
                        return type == 5;
                } else {
                    int type = (byte >> 1) & 0x3f;
                    if (type <= 31)
                        return type >= 16 && type <= 23;
                }
                header = 0;
            }
            header = zeros >= 2 && byte == 1;
            zeros = byte == 0 ? zeros + 1 : 0;
        }
    }
    return 0;
}

static int copy_packet(struct cedar_h264 *ctx, const VencOutputBuffer *out,
                       unsigned char *dst, size_t capacity,
                       size_t *written, int *keyframe)
{
    const unsigned char *parts[] = {out->pData0, out->pData1, out->pData2};
    size_t sizes[] = {out->nSize0, out->nSize1, out->nSize2};
    size_t payload = 0, pos;
    int key;

    for (size_t i = 0; i < 3; ++i) {
        if (sizes[i] && !parts[i])
            return -EIO;
        if (sizes[i] > capacity - payload)
            return -ENOSPC;
        payload += sizes[i];
    }
    if (!payload)
        return -EIO;
    key = is_random_access(out, ctx->codec);
    pos = key ? ctx->header_len : 0;
    if (pos > capacity - payload)
        return -ENOSPC;
    if (pos)
        memcpy(dst, ctx->header, pos);
    for (size_t i = 0; i < 3; ++i) {
        if (sizes[i]) {
            memcpy(dst + pos, parts[i], sizes[i]);
            pos += sizes[i];
        }
    }
    *written = pos;
    *keyframe = key;
    return 0;
}

/* Reclaim the input from Cedar's used queue only after a successful enqueue.
 * Both imported and copy-backed frames use the same synchronous API. */
static int encode_input(struct cedar_h264 *ctx, VencInputBuffer *input,
                        unsigned char *dst, size_t capacity,
                        size_t *written, int *keyframe)
{
    VencOutputBuffer output = {0};
    int result = -EIO;

    if (AddOneInputBuffer(ctx->encoder, input))
        return -EIO;
    if (!VideoEncodeOneFrame(ctx->encoder) &&
        !GetOneBitstreamFrame(ctx->encoder, &output)) {
        result = copy_packet(ctx, &output, dst, capacity, written, keyframe);
        FreeOneBitStreamFrame(ctx->encoder, &output);
    }
    AlreadyUsedInputBuffer(ctx->encoder, input);
    return result;
}

int avaota_cedar_h264_encode(struct cedar_h264 *ctx, const unsigned char *nv12,
                              size_t len, int64_t pts_ms, unsigned char *dst,
                              size_t capacity, size_t *written, int *keyframe)
{
    VencInputBuffer input = {0};
    size_t image_size;
    int row, result;

    if (!ctx || !nv12 || !dst || !written || !keyframe)
        return -EINVAL;
    image_size = (size_t)ctx->width * ctx->height;
    if (len < image_size * 3 / 2)
        return -EINVAL;
    *written = 0;
    *keyframe = 0;
    result = ensure_copy_input(ctx);
    if (result)
        return result;
    if (GetOneAllocInputBuffer(ctx->encoder, &input))
        return -EIO;
    input.nPts = pts_ms;
    memcpy(input.pAddrVirY, nv12, image_size);
    for (row = ctx->height; row < ctx->aligned_height; row++)
        memcpy(input.pAddrVirY + row * ctx->width,
               input.pAddrVirY + (ctx->height - 1) * ctx->width, ctx->width);
    memcpy(input.pAddrVirC, nv12 + image_size, image_size / 2);
    for (row = ctx->height / 2; row < ctx->aligned_height / 2; row++)
        memcpy(input.pAddrVirC + row * ctx->width,
               input.pAddrVirC + (ctx->height / 2 - 1) * ctx->width, ctx->width);
    if (FlushCacheAllocInputBuffer(ctx->encoder, &input))
        result = -EIO;
    else
        result = encode_input(ctx, &input, dst, capacity, written, keyframe);
    ReturnOneAllocInputBuffer(ctx->encoder, &input);
    return result;
}

int avaota_cedar_h264_import(struct cedar_h264 *ctx, int dmabuf_fd,
                             uint32_t *ve_address)
{
    struct cedar_dma_buf mapping = { .fd = dmabuf_fd };
    if (!ctx || dmabuf_fd < 0 || !ve_address)
        return -EINVAL;
    if (ctx->ve_fd < 0) {
        ctx->ve_fd = open("/dev/cedar_dev", O_RDWR | O_CLOEXEC);
        if (ctx->ve_fd < 0)
            return -errno;
    }
    if (ioctl(ctx->ve_fd, CEDAR_MAP_DMA_BUF, &mapping) < 0)
        return -errno;
    if (!mapping.phy_addr) {
        ioctl(ctx->ve_fd, CEDAR_UNMAP_DMA_BUF, &mapping);
        return -EIO;
    }
    *ve_address = mapping.phy_addr;
    return 0;
}

int avaota_cedar_h264_unimport(struct cedar_h264 *ctx, int dmabuf_fd)
{
    struct cedar_dma_buf mapping = { .fd = dmabuf_fd };
    if (!ctx || ctx->ve_fd < 0 || dmabuf_fd < 0)
        return -EINVAL;
    return ioctl(ctx->ve_fd, CEDAR_UNMAP_DMA_BUF, &mapping) < 0 ? -errno : 0;
}

int avaota_cedar_h264_encode_imported(struct cedar_h264 *ctx, uint32_t ve_address,
                                      int64_t pts_ms, unsigned char *dst,
                                      size_t capacity, size_t *written, int *keyframe)
{
    VencInputBuffer input = {0};
    size_t image_size;

    if (!ctx || !ve_address || !dst || !written || !keyframe)
        return -EINVAL;
    image_size = (size_t)ctx->width * ctx->height;
    *written = 0;
    *keyframe = 0;
    input.nPts = pts_ms;
    input.pAddrPhyY = (unsigned char *)(uintptr_t)ve_address;
    input.pAddrPhyC = (unsigned char *)(uintptr_t)(ve_address + image_size);
    input.nWidth = ctx->width;
    input.nHeight = ctx->height;
    return encode_input(ctx, &input, dst, capacity, written, keyframe);
}
