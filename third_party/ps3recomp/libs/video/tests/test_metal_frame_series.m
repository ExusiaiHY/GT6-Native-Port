/* The Metal backend's frame series glue (eng_series_present): a present reads
 * the draw engine's counts into PS3RECOMP_DRAW_STATS and dumps the surface into
 * PS3RECOMP_METAL_FRAME_DIR as RGB. Needs a Metal device; no window. Run by
 * tools/test_frame_series.py, or by hand:
 *
 *   clang -fobjc-arc -I include -I libs/video libs/video/tests/test_metal_frame_series.m \
 *     -Wl,-dead_strip -framework Metal -framework Cocoa -framework QuartzCore \
 *     -framework IOSurface -o /tmp/test_metal_frame_series && \
 *     TMPDIR=/tmp /tmp/test_metal_frame_series
 */
#include "../rsx_metal_backend.m"

float cellAvconfExt_display_gamma(void) { return 1.0f; }

/* The draw engine is not linked: these are the counts of the frame "presented". */
static u32 s_fake_draws, s_fake_clears;
void rsx_draw_engine_frame_counts(u32* draws, u32* clears)
{
    *draws = s_fake_draws;
    *clears = s_fake_clears;
}

static int fails;
#define CHECK(c, ...) do { const int ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); \
    printf(__VA_ARGS__); printf("\n"); if (!ok_) fails++; } while (0)

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    @autoreleasepool {
        s_dev = MTLCreateSystemDefaultDevice();
        if (!s_dev) { printf("SKIP: no Metal device\n"); return 0; }
        s_queue = [s_dev newCommandQueue];
        s_headless = 1;

        char dir[512];
        snprintf(dir, sizeof dir, "%s/test_metal_frame_series.XXXXXX",
                 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
        if (!mkdtemp(dir)) { printf("[FAIL] mkdtemp\n"); return 1; }
        char stats[600];
        snprintf(stats, sizeof stats, "%s/draw_stats.txt", dir);
        setenv("PS3RECOMP_METAL_FRAME_DIR", dir, 1);
        setenv("PS3RECOMP_METAL_FRAME_EVERY", "2", 1);
        setenv("PS3RECOMP_DRAW_STATS", stats, 1);

        MTLTextureDescriptor* d = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:2 height:1
                                     mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [s_dev newTextureWithDescriptor:d];
        const unsigned char bgra[8] = {0x30, 0x20, 0x10, 0xFF, 0x00, 0x00, 0x00, 0xFF};
        [t replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:bgra
             bytesPerRow:8];

        s_fake_draws = 0; s_fake_clears = 1;
        eng_series_present(t);          /* 1: dumped */
        s_fake_draws = 12; s_fake_clears = 2;
        eng_series_present(t);          /* 2: dumped (every 2) */
        s_fake_draws = 3; s_fake_clears = 0;
        eng_series_present(nil);        /* 3: a present with no surface still counts */

        char p[700];
        snprintf(p, sizeof p, "%s/frame_000001.ppm", dir);
        FILE* f = fopen(p, "rb");
        unsigned char b[64] = {0};
        size_t n = f ? fread(b, 1, sizeof b, f) : 0;
        if (f) fclose(f);
        const unsigned char want[] = "P6\n2 1\n255\n\x10\x20\x30\x00\x00\x00";
        CHECK(n == sizeof want - 1 && memcmp(b, want, n) == 0,
              "present 1 is dumped as RGB (%zu bytes)", n);
        snprintf(p, sizeof p, "%s/frame_000002.ppm", dir);
        CHECK(access(p, F_OK) == 0, "present 2 is dumped (every 2)");
        snprintf(p, sizeof p, "%s/frame_000003.ppm", dir);
        CHECK(access(p, F_OK) != 0, "present 3 is not");

        char text[256] = {0};
        f = fopen(stats, "rb");
        n = f ? fread(text, 1, sizeof text - 1, f) : 0;
        if (f) fclose(f);
        CHECK(strcmp(text, "1 0 1\n2 12 2\n3 3 0\n") == 0,
              "one stats line per present with the engine's counts ('%s')", text);

        char cmd[700];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        system(cmd);
    }
    printf(fails ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", fails);
    return fails ? 1 : 0;
}
