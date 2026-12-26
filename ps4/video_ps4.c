/* The PS4's screen: two linear 1920x1080 buffers. */
#include <string.h>

#include <orbis/libkernel.h>
#include <orbis/VideoOut.h>

#include "gfx.h"
#include "video_ps4.h"

#define NUM_BUFFERS 2
#define FB_SIZE (GFX_W * GFX_H * 4)
#define MEM_ALIGN 0x200000
#define MEM_SIZE (((FB_SIZE * NUM_BUFFERS) + MEM_ALIGN - 1) / MEM_ALIGN * MEM_ALIGN)

static int video = -1;
static OrbisKernelEqueue flip_queue;
static uint32_t *buffers[NUM_BUFFERS];
static int active;
static int64_t frame_id;

int video_init(void)
{
    OrbisVideoOutBufferAttribute attr;
    off_t mem_off = 0;
    void *mem = NULL;
    int i;

    video = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
    if (video < 0)
        return -1;
    if (sceKernelCreateEqueue(&flip_queue, "p2f flip") < 0)
        return -2;
    sceVideoOutAddFlipEvent(flip_queue, video, 0);

    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(),
                                      MEM_SIZE, MEM_ALIGN, 3, &mem_off) < 0)
        return -3;
    if (sceKernelMapDirectMemory(&mem, MEM_SIZE, 0x33, 0, mem_off, MEM_ALIGN) < 0)
        return -4;

    for (i = 0; i < NUM_BUFFERS; i++)
        buffers[i] = (uint32_t *)((char *)mem + (size_t)i * FB_SIZE);

    /* 0x80000000 = A8R8G8B8 sRGB, tiling 1 = linear. */
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, GFX_W, GFX_H, GFX_W);
    if (sceVideoOutRegisterBuffers(video, 0, (void **)buffers, NUM_BUFFERS, &attr) != 0)
        return -5;
    sceVideoOutSetFlipRate(video, 0);
    active = 0;
    return 0;
}

void os_present(const uint32_t *frame)
{
    OrbisKernelEvent evt;
    int count;

    memcpy(buffers[active], frame, FB_SIZE);
    frame_id++;
    sceVideoOutSubmitFlip(video, active, ORBIS_VIDEO_OUT_FLIP_VSYNC, frame_id);
    for (;;) {
        OrbisVideoOutFlipStatus st;
        sceVideoOutGetFlipStatus(video, &st);
        if (st.flipArg >= frame_id)
            break;
        if (sceKernelWaitEqueue(flip_queue, &evt, 1, &count, 0) != 0)
            break;
    }
    active = (active + 1) % NUM_BUFFERS;
}
