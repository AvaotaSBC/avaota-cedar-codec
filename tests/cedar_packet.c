/* Exercise the private VBV reader without loading the vendor runtime.
 * gcc -std=c11 -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections \
 *     -Ivendor/include tests/cedar_packet.c -o /tmp/cedar-packet
 */
#include "../bridge/avaota_cedar_bridge.c"
#include <assert.h>

int main(void)
{
    unsigned char header[] = {0, 0, 1, 0x67, 0x42};
    unsigned char prefix[] = {0, 0, 1, 0x09, 0xf0, 0, 0};
    unsigned char start[] = {1};
    unsigned char frame[] = {0x65, 0x88};
    unsigned char dst[64];
    size_t len = 0;
    int key = 0;
    struct cedar_h264 ctx = {
        .codec = VENC_CODEC_H264, .header = header, .header_len = sizeof(header)
    };
    VencOutputBuffer out = {
        .pData0 = prefix, .nSize0 = sizeof(prefix),
        .pData1 = start, .nSize1 = sizeof(start),
        .pData2 = frame, .nSize2 = sizeof(frame)
    };
    const size_t payload = sizeof(prefix) + sizeof(start) + sizeof(frame);

    /* Header and start code both cross VBV boundaries. */
    memset(dst, 0xaa, sizeof(dst));
    assert(copy_packet(&ctx, &out, dst, payload + sizeof(header) - 1, &len, &key) == -ENOSPC);
    assert(dst[0] == 0xaa && !len && !key);
    assert(!copy_packet(&ctx, &out, dst, payload + sizeof(header), &len, &key));
    assert(key && len == payload + sizeof(header));
    assert(!memcmp(dst, header, sizeof(header)));
    assert(!memcmp(dst + sizeof(header), prefix, sizeof(prefix)));
    assert(dst[len - 3] == 1 && !memcmp(dst + len - 2, frame, sizeof(frame)));

    frame[0] = 0x41;
    assert(!copy_packet(&ctx, &out, dst, payload, &len, &key));
    assert(!key && len == payload && dst[len - 2] == 0x41);
    assert(copy_packet(&ctx, &out, dst, payload - 1, &len, &key) == -ENOSPC);

    ctx.codec = VENC_CODEC_H265;
    frame[0] = 19 << 1;
    prefix[3] = 35 << 1;
    assert(!copy_packet(&ctx, &out, dst, sizeof(dst), &len, &key) && key);
    frame[0] = 1 << 1;
    assert(!copy_packet(&ctx, &out, dst, sizeof(dst), &len, &key) && !key);
    out.nFlag = VENC_BUFFERFLAG_KEYFRAME;
    assert(!copy_packet(&ctx, &out, dst, sizeof(dst), &len, &key) && key);

    ctx.codec = VENC_CODEC_JPEG;
    ctx.header = NULL;
    ctx.header_len = 0;
    out.nFlag = 0;
    assert(!copy_packet(&ctx, &out, dst, payload, &len, &key) && key && len == payload);
    out.pData2 = NULL;
    assert(copy_packet(&ctx, &out, dst, sizeof(dst), &len, &key) == -EIO);
    memset(&out, 0, sizeof(out));
    assert(copy_packet(&ctx, &out, dst, sizeof(dst), &len, &key) == -EIO);
    return 0;
}
