/*
 * iovbounds: virglrenderer refuses guest transfers whose size wraps in
 * 32 bits (check_iov_bounds; fixed upstream in 123e0bc3, backported by
 * tools/virglrenderer). Needs no GPU: EGL surfaceless, Mesa's software
 * renderer when there is no GPU. Skips (77) when no GL context can be made.
 *
 * 1. A 1x3 texture, stride 0x80000000 over 3 rows, against a 12-byte buffer:
 *    2 * 2^31 + 4 wraps to 4 in 32 bits and passed.
 * 2. A 1x4 2D array of 2 layers, stride 2^30, no layer stride given: the
 *    default layer stride (stride * 4 rows = 2^32) was 0 in 32 bits, so a
 *    box of 1x1x2 looked like 4 bytes.
 * A refused transfer returns an error; an unfixed library passes the check,
 * and GL then reads gigabytes past the buffer (an error here, or a crash).
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/uio.h>
#include <virglrenderer.h>

#define FMT_B8G8R8A8 1          /* VIRGL_FORMAT_B8G8R8A8_UNORM */
#define BIND_SAMPLER (1u << 3)  /* VIRGL_BIND_SAMPLER_VIEW */
#define T_2D 2                  /* PIPE_TEXTURE_2D */
#define T_2D_ARRAY 7            /* PIPE_TEXTURE_2D_ARRAY */

static void fence(void *cookie, uint32_t fence)
{
}

static struct virgl_renderer_callbacks cbs = { .version = 1, .write_fence = fence };

static int transfer(uint32_t handle, uint32_t stride, uint32_t layer_stride, int w, int h, int d)
{
    static uint8_t buf[12];
    struct iovec iov = { buf, sizeof buf };
    /* virgl_box is opaque in the header: x, y, z, w, h, d (as QEMU's virtio_gpu_box) */
    uint32_t box[6] = { 0, 0, 0, (uint32_t)w, (uint32_t)h, (uint32_t)d };
    return virgl_renderer_transfer_write_iov(handle, 0, 0, stride, layer_stride, (struct virgl_box *)box, 0,
                                             &iov, 1);
}

static int make(uint32_t handle, uint32_t target, uint32_t w, uint32_t h, uint32_t layers)
{
    struct virgl_renderer_resource_create_args a = {
        .handle = handle, .target = target, .format = FMT_B8G8R8A8, .bind = BIND_SAMPLER,
        .width = w, .height = h, .depth = 1, .array_size = layers,
    };
    return virgl_renderer_resource_create(&a, NULL, 0);
}

int main(void)
{
    int cookie;
    if (virgl_renderer_init(&cookie, VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_USE_SURFACELESS, &cbs)) {
        printf("SKIP: no EGL surfaceless context\n");
        return 77;
    }
    int bad = 0;
    if (make(1, T_2D, 1, 3, 1) || make(2, T_2D_ARRAY, 1, 4, 2)) {
        printf("SKIP: resources not made\n");
        return 77;
    }
    /* sanity: a transfer that fits is accepted */
    if (transfer(1, 4, 0, 1, 3, 1)) {
        printf("FAIL: a 12-byte transfer into 12 bytes was refused\n");
        bad++;
    }
    if (!transfer(1, 0x80000000u, 0, 1, 3, 1)) {
        printf("FAIL: stride 0x80000000 x 3 rows passed against 12 bytes\n");
        bad++;
    }
    if (!transfer(2, 0x40000000u, 0, 1, 1, 2)) {
        printf("FAIL: default layer stride of 2^32 passed against 12 bytes\n");
        bad++;
    }
    virgl_renderer_resource_unref(1);
    virgl_renderer_resource_unref(2);
    virgl_renderer_cleanup(&cookie);
    printf(bad ? "this virglrenderer lacks the check_iov_bounds fix (tools/virglrenderer/build.sh)\n"
               : "ALL PASSED\n");
    return bad ? 1 : 0;
}
