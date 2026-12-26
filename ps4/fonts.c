/* The Figtree font files (assets/fonts), put into the program as they are.
 * The same file is in P2PS and P5F. */
#include "gfx.h"

#define FONT(name, file)                                             \
    __asm__(".section .rodata\n.balign 16\n.globl " #name "\n"       \
            #name ":\n.incbin \"" file "\"\n.byte 0\n.previous\n");  \
    extern const unsigned char name[] __attribute__((visibility("hidden")))

FONT(font_figtree_500, "assets/fonts/Figtree-500.ttf");
FONT(font_figtree_600, "assets/fonts/Figtree-600.ttf");
FONT(font_figtree_700, "assets/fonts/Figtree-700.ttf");

const unsigned char *gfx_font_file(int weight)
{
    return weight == GFX_BOLD ? font_figtree_700 :
           weight == GFX_SEMI ? font_figtree_600 : font_figtree_500;
}
