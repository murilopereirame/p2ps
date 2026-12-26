/* The PS4's screen. gfx.c draws the picture that os_present shows. */
#ifndef VIDEO_PS4_H
#define VIDEO_PS4_H

#include <stdint.h>

/* Returns 0, or less than 0 if there is no screen. */
int video_init(void);

/* Show a GFX_W x GFX_H picture (0xAARRGGBB) and wait for vsync. */
void os_present(const uint32_t *frame);

#endif
