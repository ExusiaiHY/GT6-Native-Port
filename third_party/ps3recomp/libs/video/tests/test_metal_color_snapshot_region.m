/* color_snapshot_region and color_snapshot_cube on the Metal backend (D87,
 * 0064). Region: the copy of a
 * rectangle inside a colour target holds the target's pixels from the
 * rectangle's origin, not from its top-left; a rectangle past the target's
 * edge is refused when it is recorded (so the engine can still upload guest
 * memory), never dropped later with its copy left blank. No window or
 * original game data. (tools/test_metal_color_snapshot_region.py builds and
 * runs it.) */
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
        s_queue = [s_dev newCommandQueue]; s_headless = 1;
        CHECK(eng_init(NULL, W, H) == 0, "backend helpers");
        CHECK(s_engine_backend.color_snapshot_region == eng_color_snapshot_region,
              "backend advertises color_snapshot_region");
        static u8 seed[W * H * 4];
        for (u32 y = 0; y < H; y++)
            for (u32 x = 0; x < W; x++) {
                u8* p = seed + (y * W + x) * 4u;
                p[0] = (u8)x; p[1] = (u8)y; p[2] = (u8)(x ^ y); p[3] = 0xFF;
            }
        const u32 t = eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, W, H, seed, W * 4u);
        CHECK(t != 0, "colour target");
        const u32 copy = eng_color_snapshot_region(NULL, t, 8, 4, 16, 8, W, H);
        CHECK(copy != 0, "a rectangle inside the target is copied");
        s_engine_backend.submit_and_wait(NULL, 0);
        CHECK(s_eng_dropped == 0, "the copy is encoded, not dropped");
        static u8 back[16 * 8 * 4];
        eng_readback(NULL, copy, 0, 0, 16, 8, back, 16u * 4u);
        int same = 1;
        for (u32 y = 0; y < 8; y++)
            for (u32 x = 0; x < 16; x++)
                for (u32 c = 0; c < 4; c++)
                    same &= back[(y * 16u + x) * 4u + c] == seed[((y + 4) * W + (x + 8)) * 4u + c];
        CHECK(same, "the copy holds the target's pixels from the rectangle's origin");
        const u32 recs = s_eng_rec_count;
        CHECK(eng_color_snapshot_region(NULL, t, W - 8, 0, 16, 8, W, H) == 0 &&
              s_eng_rec_count == recs, "a rectangle past the target's edge is refused when recorded");
        CHECK(eng_color_snapshot_region(NULL, t, 0, 0, 0, 8, W, H) == 0, "an empty rectangle is refused");
        s_eng_dropped = 0;

        /* color_snapshot_cube (0064): six 8x8 faces, each its own colour,
         * become the six slices of one cube, in order. */
        u32 faces[6];
        static u8 face_seed[8 * 8 * 4];
        for (u32 f = 0; f < 6; f++) {
            for (u32 i = 0; i < 8 * 8; i++) {
                face_seed[i * 4 + 0] = (u8)(10 + f); face_seed[i * 4 + 1] = (u8)(20 * f);
                face_seed[i * 4 + 2] = (u8)i;        face_seed[i * 4 + 3] = 0xFF;
            }
            faces[f] = eng_color_target_create(NULL, RSX_BE_FMT_R8G8B8A8, 8, 8, face_seed, 8u * 4u);
        }
        const u32 cube = eng_color_snapshot_cube(NULL, faces, 8, 8, 8, 8);
        CHECK(cube != 0 && [eng_obj(cube) textureType] == MTLTextureTypeCube, "six faces make a cube");
        s_engine_backend.submit_and_wait(NULL, 0);
        CHECK(s_eng_dropped == 0, "the face copies are encoded, not dropped");
        id<MTLBuffer> buf = [s_dev newBufferWithLength:8 * 8 * 4 * 6 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [s_queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        for (u32 f = 0; f < 6; f++)
            [bl copyFromTexture:eng_obj(cube) sourceSlice:f sourceLevel:0
                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                       toBuffer:buf destinationOffset:f * 256u destinationBytesPerRow:32
                destinationBytesPerImage:256];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        const u8* px = (const u8*)[buf contents];
        int ordered = 1;
        for (u32 f = 0; f < 6; f++)
            for (u32 i = 0; i < 64; i++)
                ordered &= px[f * 256u + i * 4 + 0] == 10 + f && px[f * 256u + i * 4 + 1] == (u8)(20 * f) &&
                           px[f * 256u + i * 4 + 2] == (u8)i;
        CHECK(ordered, "each slice holds its face, in order");
        const u32 v = eng_surface_view(NULL, cube, 0xAAE4u, 0xA5u);
        CHECK(v && [eng_obj(v) textureType] == MTLTextureTypeCube, "a view of the cube is a cube");
        u32 mixed[6]; memcpy(mixed, faces, sizeof mixed);
        mixed[3] = t;
        CHECK(eng_color_snapshot_cube(NULL, mixed, 8, 8, 8, 8) == 0, "faces of another size are refused");
        s_eng_dropped = 0;
    }
    printf("metal color_snapshot_region checks=%d failures=%d\n", checks, failures);
    return failures ? 1 : 0;
}
