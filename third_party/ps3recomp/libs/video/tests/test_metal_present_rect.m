/* present_rect: a display buffer smaller than the engine surface at its
 * address (GT6's 1280x720 buffers inside a 1440x1080 render target) presents
 * that top-left rectangle and nothing else: the presented texture is w x h
 * and holds exactly the surface's top-left w x h pixels. A rectangle as large
 * as the surface, or larger, presents the surface itself. Needs a Metal
 * device; no window or game data.
 * (tools/test_metal_present_rect.py builds and runs it.) */
#include "../rsx_metal_backend.m"
#include <stdio.h>

float cellAvconfExt_display_gamma(void) { return 1.0f; }
void rsx_draw_engine_frame_counts(u32* draws, u32* clears) { *draws = 0; *clears = 0; }

static int failures, checks;
#define CHECK(v, name) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL %s\n", name); } } while (0)
enum { SW = 48, SH = 40, DW = 30, DH = 17 };

int main(void)
{
    @autoreleasepool {
        s_headless = 1;
        s_dev = MTLCreateSystemDefaultDevice();
        if (!s_dev) { puts("SKIP: no Metal device"); return 0; }
        s_queue = [s_dev newCommandQueue];
        s_inflight = dispatch_semaphore_create(3);
        CHECK(eng_init(NULL, SW, SH) == 0, "backend helpers");

        static unsigned char seed[SW * SH * 4];
        for (int y = 0; y < SH; y++)
            for (int x = 0; x < SW; x++) {
                unsigned char* p = seed + (y * SW + x) * 4;
                p[0] = (unsigned char)x; p[1] = (unsigned char)y;
                p[2] = (unsigned char)(x * 3 + y); p[3] = 0xFF;
            }
        const u32 surface = eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, SW, SH, seed, SW * 4);
        CHECK(surface != 0, "a 48x40 colour target");

        eng_present_rect(NULL, surface, DW, DH);
        id<MTLTexture> shown = s_eng_crop_tex;
        CHECK(shown && [shown width] == DW && [shown height] == DH, "the presented texture is 30x17");
        if (shown) {
            static unsigned char got[DW * DH * 4];
            [shown getBytes:got bytesPerRow:DW * 4 fromRegion:MTLRegionMake2D(0, 0, DW, DH) mipmapLevel:0];
            int same = 1;
            for (int y = 0; y < DH; y++)
                for (int x = 0; x < DW; x++)
                    if (memcmp(got + (y * DW + x) * 4, seed + (y * SW + x) * 4, 4)) same = 0;
            CHECK(same, "it holds the surface's top-left 30x17 pixels");
        }
        CHECK(s_eng_crop_from == nil, "the source is not kept past the commit");

        /* The same rectangle again reuses the texture; a whole-surface one
         * presents the surface (no copy). */
        eng_present_rect(NULL, surface, DW, DH);
        CHECK(s_eng_crop_tex == shown, "the presented texture is reused while its size holds");
        id<MTLTexture> before = s_eng_crop_tex;
        eng_present_rect(NULL, surface, SW + 1, SH);
        CHECK(s_eng_crop_tex == before, "a rectangle past the surface presents it whole");
        CHECK(!s_eng_encoding_failed, "no command buffer failed");
    }
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
