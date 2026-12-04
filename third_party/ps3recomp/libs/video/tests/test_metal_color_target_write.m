/* color_target_write on the Metal backend (D85): rows written into a rectangle
 * of a colour target read back exactly, the pixels around the rectangle keep
 * their seeded contents, and a rectangle past the target's edge is not written. No window or original game data.
 * (tools/test_metal_color_target_write.py builds and runs it.) */
#include "../rsx_metal_backend.m"
#include <stdio.h>

float cellAvconfExt_display_gamma(void) { return 1.0f; }
void rsx_draw_engine_frame_counts(u32* draws, u32* clears) { *draws = 0; *clears = 0; }

static int failures, checks;
#define CHECK(v, name) do { checks++; if (!(v)) { failures++; fprintf(stderr, "FAIL %s\n", name); } } while (0)
#define W 64u
#define H 32u

int main(void)
{
    @autoreleasepool {
        s_dev = MTLCreateSystemDefaultDevice(); CHECK(s_dev != nil, "Metal device"); if (!s_dev) return 1;
        s_queue = [s_dev newCommandQueue]; CHECK(eng_init(NULL, W, H) == 0, "backend helpers");
        CHECK(s_engine_backend.color_target_write == eng_color_target_write,
              "backend advertises color_target_write");
        static u8 seed[W * H * 4];
        memset(seed, 0x11, sizeof seed);
        const u32 t = eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, W, H, seed, W * 4u);
        CHECK(t != 0, "colour target");
        u8 rows[16 * 8 * 4];
        for (u32 i = 0; i < sizeof rows; i++) rows[i] = (u8)(i * 7u + 3u);
        eng_color_target_write(NULL, t, 8, 4, 16, 8, rows, 16u * 4u);
        static u8 back[W * H * 4];
        eng_readback(NULL, t, 0, 0, W, H, back, W * 4u);
        int inside = 1, outside = 1;
        for (u32 y = 0; y < H; y++)
            for (u32 x = 0; x < W; x++)
                for (u32 c = 0; c < 4; c++) {
                    const u8 v = back[(y * W + x) * 4u + c];
                    if (x >= 8 && x < 24 && y >= 4 && y < 12)
                        inside &= v == rows[((y - 4) * 16u + (x - 8)) * 4u + c];
                    else
                        outside &= v == 0x11;
                }
        CHECK(inside, "the written rectangle reads back exactly");
        CHECK(outside, "the pixels around it keep their contents");
        eng_color_target_write(NULL, t, W - 4, 0, 16, 8, rows, 16u * 4u);
        eng_readback(NULL, t, 0, 0, W, H, back, W * 4u);
        CHECK(back[(0 * W + (W - 1)) * 4u] == 0x11, "a rectangle past the target's edge is not written");
    }
    printf("metal color_target_write checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
