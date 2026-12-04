/*
 * host_debug_hud.h -- Native macOS real-time Performance, Shader & Error Monitor
 * for ps3recomp / Gran Turismo 6 host_window (gt6_window).
 *
 * Features:
 *   - Non-activating floating NSPanel (never steals keyboard/gamepad focus)
 *   - 180-frame CoreGraphics frame-time graph color-coded by exact drop cause
 *     (60fps green, jitter amber, shader-compile barrier violet, readback cyan, stall red)
 *   - Live 4 Hz metrics dashboard: FPS/pacing, Shader & Barrier profiler,
 *     RSX/Metal/VRAM/RSS memory, and Error/Drop counters
 *   - Live scrolling alert feed (auto-correlates every frame drop >= 25 ms
 *     against shader barrier waits, GPU readbacks, FIFO parks, and CB faults)
 *   - Continuous JSONL telemetry stream (GT6_DEBUG_TELEMETRY_PATH) + one-click
 *     Export Diagnostic Snapshot (Cmd+E) into play-user/debug-reports/
 */
#ifndef PS3RECOMP_HOST_DEBUG_HUD_H
#define PS3RECOMP_HOST_DEBUG_HUD_H

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "rsx_host_surface.h"

#define GT6_HUD_GRAPH_CAP   180
#define GT6_HUD_LOG_MAX     250

enum {
    GT6_CAUSE_OK             = 0,
    GT6_CAUSE_VSYNC_JITTER   = 1,
    GT6_CAUSE_SHADER_BARRIER = 2,
    GT6_CAUSE_SHADER_COMPILE = 3,
    GT6_CAUSE_GPU_READBACK   = 4,
    GT6_CAUSE_FIFO_PARK      = 5,
    GT6_CAUSE_CB_ERROR       = 6,
    GT6_CAUSE_GPU_OR_CPU     = 7,
};

static inline const char* gt6_cause_name(uint8_t c)
{
    switch (c) {
    case GT6_CAUSE_OK:             return "OK";
    case GT6_CAUSE_VSYNC_JITTER:   return "VSYNC_JITTER";
    case GT6_CAUSE_SHADER_BARRIER: return "SHADER_BARRIER";
    case GT6_CAUSE_SHADER_COMPILE: return "SHADER_COMPILE";
    case GT6_CAUSE_GPU_READBACK:   return "GPU_READBACK";
    case GT6_CAUSE_FIFO_PARK:      return "FIFO_PARK";
    case GT6_CAUSE_CB_ERROR:       return "CB_ERROR";
    default:                       return "GPU_OR_CPU";
    }
}

static inline const char* gt6_sev_name(uint32_t s)
{
    switch (s) {
    case RSX_HOST_SEV_INFO:  return "INFO";
    case RSX_HOST_SEV_WARN:  return "WARN";
    case RSX_HOST_SEV_ERROR: return "ERROR";
    case RSX_HOST_SEV_SPIKE: return "SPIKE";
    default:                 return "INFO";
    }
}

static inline const char* gt6_cat_name(uint32_t c)
{
    switch (c) {
    case RSX_HOST_CAT_SHADER: return "SHADER";
    case RSX_HOST_CAT_GPU:    return "GPU";
    case RSX_HOST_CAT_RSX:    return "RSX";
    case RSX_HOST_CAT_FIFO:   return "FIFO";
    case RSX_HOST_CAT_SPU:    return "SPU";
    case RSX_HOST_CAT_SYS:    return "SYS";
    case RSX_HOST_CAT_FRAME:  return "FRAME";
    default:                  return "SYS";
    }
}

typedef struct {
    float   ms;
    uint8_t cause;
} GT6FrameSample;

typedef struct {
    /* Ring buffer of recent display frame intervals (guarded by lock) */
    pthread_mutex_t lock;
    GT6FrameSample  ring[GT6_HUD_GRAPH_CAP];
    int             ring_head;
    int             ring_count;
    double          prev_shown_s;
    double          last_frame_ms;
    double          worst_frame_ms;
    uint8_t         worst_cause;
    uint64_t        total_display_frames;
    uint64_t        drops_gt20;
    uint64_t        drops_gt35;
    uint64_t        drops_gt50;
    uint64_t        drops_gt100;
    uint64_t        drops_shader;
    uint64_t        drops_readback;
    uint64_t        drops_fifo;
    uint64_t        drops_vsync;
    uint64_t        drops_other;

    /* Previous control counters at last presented frame (for per-frame drop attribution) */
    uint64_t        frame_prev_barrier_cnt;
    uint64_t        frame_prev_barrier_us;
    uint64_t        frame_prev_compile_done;
    uint64_t        frame_prev_readbacks;
    uint64_t        frame_prev_readback_us;
    uint64_t        frame_prev_fifo_park_us;
    uint64_t        frame_prev_cb_errors;

    /* Previous 4Hz sample counters (for per-second deltas) */
    double          start_s;
    double          prev_tick_s;
    uint64_t        prev_guest_frames;
    uint64_t        prev_disp_frames;
    uint64_t        prev_draws_total;
    uint64_t        prev_passes_total;
    uint64_t        prev_gpu_busy_us;
    uint64_t        prev_encode_us;
    uint64_t        prev_readbacks;
    uint64_t        prev_readback_us;
    uint64_t        last_event_seq;

    /* Latest 1s/rolling FPS stats pushed from host_window */
    double          disp_fps, guest_fps, avg_ms, p95_ms, max_ms;
    double          lat_avg_ms, lat_max_ms;

    /* Pending frame-drop alerts queued from presented callback -> main thread */
    char            pending_alerts[16][160];
    uint8_t         pending_sev[16];
    uint8_t         pending_cause[16];
    double          pending_ms[16];
    int             pending_count;

    /* Telemetry JSONL log file */
    FILE*           jsonl_fp;
    char            jsonl_path[1024];
    char            reports_dir[1024];
    int             hud_enabled;
    int             log_lines;
} GT6DebugState;

static GT6DebugState g_dbg = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* ---- CoreGraphics Frame-Time Sparkline View ------------------------------ */

@interface GT6FrameGraphView : NSView
@property (nonatomic, assign) GT6FrameSample* samples;
@property (nonatomic, assign) int count;
@end

@implementation GT6FrameGraphView {
    GT6FrameSample _buf[GT6_HUD_GRAPH_CAP];
    int _n;
}

- (void)updateSamples:(const GT6FrameSample*)src count:(int)n
{
    if (n > GT6_HUD_GRAPH_CAP) n = GT6_HUD_GRAPH_CAP;
    if (n > 0) memcpy(_buf, src, (size_t)n * sizeof(GT6FrameSample));
    _n = n;
    [self setNeedsDisplay:YES];
}

- (BOOL)isFlipped { return NO; }

- (void)drawRect:(NSRect)dirtyRect
{
    (void)dirtyRect;
    NSRect b = self.bounds;
    [[NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.11 alpha:1.0] setFill];
    NSBezierPath* bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:6 yRadius:6];
    [bg fill];

    CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];
    if (!ctx) return;

    const CGFloat padL = 34.0, padR = 6.0, padT = 8.0, padB = 18.0;
    const CGFloat gw = b.size.width - padL - padR;
    const CGFloat gh = b.size.height - padT - padB;
    if (gw <= 10 || gh <= 10) return;

    /* Dynamic ceiling: minimum 50ms, expands smoothly up to 160ms when spikes occur */
    float max_ms = 50.0f;
    for (int i = 0; i < _n; i++) {
        if (_buf[i].ms > max_ms) max_ms = _buf[i].ms;
    }
    if (max_ms > 160.0f) max_ms = 160.0f;

    /* Reference grid lines: 16.67ms (60fps), 33.33ms (30fps), and top ceiling */
    NSDictionary* lblAttrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:9.0 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.55 green:0.60 blue:0.68 alpha:1.0]
    };
    const float refs[3] = { 16.67f, 33.33f, max_ms };
    for (int r = 0; r < 3; r++) {
        const CGFloat y = padB + (CGFloat)(refs[r] / max_ms) * gh;
        if (y > b.size.height - 4.0) continue;
        CGContextSaveGState(ctx);
        if (r == 0) CGContextSetRGBStrokeColor(ctx, 0.20, 0.80, 0.55, 0.35);
        else if (r == 1) CGContextSetRGBStrokeColor(ctx, 0.95, 0.72, 0.20, 0.30);
        else CGContextSetRGBStrokeColor(ctx, 0.45, 0.50, 0.58, 0.25);
        CGFloat dash[2] = { 3.0, 3.0 };
        CGContextSetLineDash(ctx, 0, dash, 2);
        CGContextSetLineWidth(ctx, 1.0);
        CGContextMoveToPoint(ctx, padL, y);
        CGContextAddLineToPoint(ctx, padL + gw, y);
        CGContextStrokePath(ctx);
        CGContextRestoreGState(ctx);

        NSString* lbl = (r == 0) ? @"16.7" : (r == 1) ? @"33.3" : [NSString stringWithFormat:@"%.0f", max_ms];
        [lbl drawAtPoint:NSMakePoint(4.0, y - 6.0) withAttributes:lblAttrs];
    }

    /* Draw per-frame vertical bars */
    if (_n > 0) {
        const CGFloat step = gw / (CGFloat)GT6_HUD_GRAPH_CAP;
        const CGFloat barW = fmax(1.2, step - 0.5);
        const int startSlot = GT6_HUD_GRAPH_CAP - _n;
        for (int i = 0; i < _n; i++) {
            float v = _buf[i].ms;
            if (v > max_ms) v = max_ms;
            const CGFloat h = fmax(1.5, (CGFloat)(v / max_ms) * gh);
            const CGFloat x = padL + (CGFloat)(startSlot + i) * step;
            const uint8_t c = _buf[i].cause;
            if (c == GT6_CAUSE_SHADER_BARRIER || c == GT6_CAUSE_SHADER_COMPILE) {
                CGContextSetRGBFillColor(ctx, 0.76, 0.52, 0.99, 0.95); /* violet: shader compile */
            } else if (c == GT6_CAUSE_GPU_READBACK) {
                CGContextSetRGBFillColor(ctx, 0.22, 0.74, 0.97, 0.95); /* cyan: readback */
            } else if (c == GT6_CAUSE_CB_ERROR || v >= 34.0f) {
                CGContextSetRGBFillColor(ctx, 0.97, 0.44, 0.44, 0.95); /* red: severe stall */
            } else if (v > 19.0f) {
                CGContextSetRGBFillColor(ctx, 0.98, 0.75, 0.18, 0.92); /* amber: jitter */
            } else {
                CGContextSetRGBFillColor(ctx, 0.20, 0.83, 0.60, 0.88); /* green: 60fps */
            }
            CGContextFillRect(ctx, CGRectMake(x, padB, barW, h));
        }
    }

    /* Compact legend at bottom */
    NSAttributedString* leg = [[NSAttributedString alloc]
        initWithString:@"60fps  Jitter  ShaderCompile  Readback  Stall>34ms   (ms)"
            attributes:lblAttrs];
    [leg drawAtPoint:NSMakePoint(padL, 3.0)];
    /* Color dots before legend words */
    const CGFloat dotY = 6.0;
    const CGFloat dotX[5] = { padL - 7, padL + 34, padL + 74, padL + 152, padL + 204 };
    const CGFloat cols[5][3] = {
        {0.20, 0.83, 0.60}, {0.98, 0.75, 0.18}, {0.76, 0.52, 0.99},
        {0.22, 0.74, 0.97}, {0.97, 0.44, 0.44}
    };
    for (int d = 0; d < 5; d++) {
        CGContextSetRGBFillColor(ctx, cols[d][0], cols[d][1], cols[d][2], 1.0);
        CGContextFillRect(ctx, CGRectMake(dotX[d], dotY, 5.0, 5.0));
    }
}
@end

/* ---- Floating HUD Controller --------------------------------------------- */

@interface GT6DebugHudController : NSObject
@property (nonatomic, strong) NSPanel*            panel;
@property (nonatomic, strong) NSTextField*        statusBadge;
@property (nonatomic, strong) NSTextField*        uptimeLabel;
@property (nonatomic, strong) GT6FrameGraphView*  graphView;
@property (nonatomic, strong) NSTextField*        metricsView;
@property (nonatomic, strong) NSTextView*         logTextView;
@property (nonatomic, strong) NSScrollView*       logScroll;
@end

static GT6DebugHudController* g_hud = nil;

static void gt6_dbg_write_jsonl_line(const char* line)
{
    if (!g_dbg.jsonl_fp || !line) return;
    fputs(line, g_dbg.jsonl_fp);
    fputc('\n', g_dbg.jsonl_fp);
    fflush(g_dbg.jsonl_fp);
}

static void gt6_dbg_escape_json(const char* src, char* dst, size_t cap)
{
    size_t o = 0;
    for (const char* p = src; p && *p && o + 2 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            if (o + 3 >= cap) break;
            dst[o++] = '\\';
            dst[o++] = *p;
        } else if ((unsigned char)*p < 0x20u) {
            dst[o++] = ' ';
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
}

static void gt6_dbg_append_log(uint32_t sev, const char* cat, const char* msg)
{
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    const double up = CACurrentMediaTime() - g_dbg.start_s;
    char ts[32];
    snprintf(ts, sizeof ts, "%02d:%02d:%02d.%d",
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, ((int)(up * 10.0)) % 10);

    /* Always persist to JSONL */
    char esc[256];
    gt6_dbg_escape_json(msg, esc, sizeof esc);
    char jline[512];
    snprintf(jline, sizeof jline,
             "{\"type\":\"event\",\"t\":%.2f,\"ts\":\"%s\",\"sev\":\"%s\",\"cat\":\"%s\",\"msg\":\"%s\"}",
             up, ts, gt6_sev_name(sev), cat ? cat : "SYS", esc);
    gt6_dbg_write_jsonl_line(jline);

    if (!g_hud || !g_hud.logTextView) return;
    NSColor* col = [NSColor colorWithSRGBRed:0.78 green:0.83 blue:0.90 alpha:1.0];
    if (sev == RSX_HOST_SEV_ERROR)
        col = [NSColor colorWithSRGBRed:1.00 green:0.42 blue:0.42 alpha:1.0];
    else if (sev == RSX_HOST_SEV_WARN)
        col = [NSColor colorWithSRGBRed:0.99 green:0.78 blue:0.25 alpha:1.0];
    else if (sev == RSX_HOST_SEV_SPIKE)
        col = (cat && !strcmp(cat, "SHADER"))
            ? [NSColor colorWithSRGBRed:0.82 green:0.60 blue:1.00 alpha:1.0]
            : [NSColor colorWithSRGBRed:1.00 green:0.62 blue:0.30 alpha:1.0];
    else if (cat && !strcmp(cat, "SHADER"))
        col = [NSColor colorWithSRGBRed:0.42 green:0.88 blue:0.70 alpha:1.0];

    NSString* line = [NSString stringWithFormat:@"[%s] [%-5s] [%-6s] %s\n",
                      ts, gt6_sev_name(sev), cat ? cat : "SYS", msg];
    NSDictionary* attrs = @{
        NSFontAttributeName: [NSFont monospacedSystemFontOfSize:10.5 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: col
    };
    NSTextStorage* storage = g_hud.logTextView.textStorage;
    [storage appendAttributedString:[[NSAttributedString alloc] initWithString:line attributes:attrs]];
    g_dbg.log_lines++;
    if (g_dbg.log_lines > GT6_HUD_LOG_MAX) {
        NSString* full = storage.string;
        NSRange nl = [full rangeOfString:@"\n"];
        if (nl.location != NSNotFound && nl.location + 1 < full.length) {
            [storage deleteCharactersInRange:NSMakeRange(0, nl.location + 1)];
            g_dbg.log_lines--;
        }
    }
    [g_hud.logTextView scrollRangeToVisible:NSMakeRange(storage.length, 0)];
}

static void gt6_dbg_export_snapshot(rsx_host_control* ctl)
{
    if (!ctl) return;
    const char* dir = g_dbg.reports_dir[0] ? g_dbg.reports_dir : "/tmp";
    mkdir(dir, 0755);
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char path[1152];
    snprintf(path, sizeof path, "%s/gt6-debug-%04d%02d%02d-%02d%02d%02d.md",
             dir, tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);

    pthread_mutex_lock(&g_dbg.lock);
    const uint64_t df = g_dbg.total_display_frames;
    const uint64_t d20 = g_dbg.drops_gt20, d35 = g_dbg.drops_gt35, d50 = g_dbg.drops_gt50, d100 = g_dbg.drops_gt100;
    const uint64_t ds = g_dbg.drops_shader, dr = g_dbg.drops_readback, dfi = g_dbg.drops_fifo;
    const uint64_t dv = g_dbg.drops_vsync, dot = g_dbg.drops_other;
    const double worst = g_dbg.worst_frame_ms;
    const uint8_t wcause = g_dbg.worst_cause;
    pthread_mutex_unlock(&g_dbg.lock);

    FILE* f = fopen(path, "w");
    if (!f) {
        gt6_dbg_append_log(RSX_HOST_SEV_ERROR, "SYS", "Failed to write diagnostic report");
        return;
    }
    const double up = CACurrentMediaTime() - g_dbg.start_s;
    fprintf(f, "# Gran Turismo 6 Live Debug Snapshot\n\n");
    fprintf(f, "- **Uptime**: %.1f s\n", up);
    fprintf(f, "- **Display / Guest FPS**: %.2f / %.2f (avg %.2f ms, p95 %.2f ms, max %.2f ms)\n",
            g_dbg.disp_fps, g_dbg.guest_fps, g_dbg.avg_ms, g_dbg.p95_ms, g_dbg.max_ms);
    fprintf(f, "- **Total Displayed Frames**: %llu | **Worst Frame**: %.1f ms (%s)\n",
            (unsigned long long)df, worst, gt6_cause_name(wcause));
    fprintf(f, "- **Frame Drops**: >20ms=%llu, >35ms=%llu, >50ms=%llu, >100ms=%llu\n",
            (unsigned long long)d20, (unsigned long long)d35, (unsigned long long)d50, (unsigned long long)d100);
    fprintf(f, "- **Drop Cause Attribution (>=25ms)**: shader=%llu, readback=%llu, fifo_park=%llu, vsync=%llu, other=%llu\n",
            (unsigned long long)ds, (unsigned long long)dr, (unsigned long long)dfi,
            (unsigned long long)dv, (unsigned long long)dot);
    fprintf(f, "\n## Shader & Pipeline Profiler\n");
    fprintf(f, "- **Startup Prewarm**: %u / %u (%u ms)\n",
            atomic_load(&ctl->prewarm_done), atomic_load(&ctl->prewarm_total), atomic_load(&ctl->prewarm_ms));
    fprintf(f, "- **On-Demand Compiles**: inflight=%u, submitted=%llu, completed=%llu, failed=%llu\n",
            atomic_load(&ctl->compile_inflight), (unsigned long long)atomic_load(&ctl->compile_submitted),
            (unsigned long long)atomic_load(&ctl->compile_completed), (unsigned long long)atomic_load(&ctl->compile_failed));
    fprintf(f, "- **Encode Barrier Stalls**: count=%llu, max=%.1f ms, total=%.1f ms, last=%.1f ms (%u PSOs)\n",
            (unsigned long long)atomic_load(&ctl->compile_barrier_count),
            (double)atomic_load(&ctl->compile_barrier_max_us) / 1000.0,
            (double)atomic_load(&ctl->compile_barrier_total_us) / 1000.0,
            (double)atomic_load(&ctl->compile_barrier_last_us) / 1000.0,
            atomic_load(&ctl->compile_barrier_last_n));
    fprintf(f, "- **Pipeline Cache**: hits=%u, misses=%u, recorded_this_run=%u\n",
            atomic_load(&ctl->pcache_hits), atomic_load(&ctl->pcache_misses), atomic_load(&ctl->pcache_recorded));
    fprintf(f, "- **MSL Cache**: mem_hits=%u, disk_hits=%u, cold_translations=%u\n",
            atomic_load(&ctl->msl_mem_hits), atomic_load(&ctl->msl_disk_hits), atomic_load(&ctl->msl_translations));
    fprintf(f, "\n## RSX / Metal / Memory / Errors\n");
    fprintf(f, "- **GPU VRAM / Process RSS**: %u MB / %u MB\n",
            atomic_load(&ctl->gpu_alloc_mb), atomic_load(&ctl->guest_rss_mb));
    fprintf(f, "- **Active Objects**: pipelines=%u, funcs=%u, surfaces=%u, textures=%u, samplers=%u\n",
            atomic_load(&ctl->active_pipelines), atomic_load(&ctl->active_funcs),
            atomic_load(&ctl->active_surfaces), atomic_load(&ctl->active_textures),
            atomic_load(&ctl->active_samplers));
    fprintf(f, "- **Errors & Drops**: errors=%llu, warnings=%llu, cb_errors=%llu, rsx_drops=%llu, metal_drops=%llu, border_refused=%llu\n",
            (unsigned long long)atomic_load(&ctl->error_count),
            (unsigned long long)atomic_load(&ctl->warn_count),
            (unsigned long long)atomic_load(&ctl->cb_errors_total),
            (unsigned long long)atomic_load(&ctl->draws_dropped_rsx),
            (unsigned long long)atomic_load(&ctl->metal_dropped_records),
            (unsigned long long)atomic_load(&ctl->border_refused_total));
    fprintf(f, "- **JSONL Stream**: `%s`\n", g_dbg.jsonl_path[0] ? g_dbg.jsonl_path : "(disabled)");
    fclose(f);

    char msg[256];
    snprintf(msg, sizeof msg, "Exported report -> %s", path);
    gt6_dbg_append_log(RSX_HOST_SEV_INFO, "SYS", msg);
    fprintf(stderr, "[gt6 debug] %s\n", msg);
}

@implementation GT6DebugHudController
- (void)onExportSnapshot:(id)sender
{
    (void)sender;
    extern void host_window_export_debug_snapshot(void);
    host_window_export_debug_snapshot();
}
- (void)onClearLog:(id)sender
{
    (void)sender;
    if (self.logTextView) {
        [self.logTextView setString:@""];
        g_dbg.log_lines = 0;
    }
}
@end

static void gt6_dbg_init(NSWindow* gameWindow)
{
    g_dbg.start_s = CACurrentMediaTime();
    g_dbg.prev_tick_s = g_dbg.start_s;

    /* Open continuous JSONL telemetry file (rotated per launch) */
    const char* tpath = getenv("GT6_DEBUG_TELEMETRY_PATH");
    if (tpath && *tpath) {
        snprintf(g_dbg.jsonl_path, sizeof g_dbg.jsonl_path, "%s", tpath);
        char prev[1100];
        snprintf(prev, sizeof prev, "%s.prev", tpath);
        rename(tpath, prev);
        g_dbg.jsonl_fp = fopen(tpath, "w");
        /* Derive sibling debug-reports directory */
        const char* slash = strrchr(tpath, '/');
        if (slash && (size_t)(slash - tpath) < sizeof(g_dbg.reports_dir) - 20) {
            memcpy(g_dbg.reports_dir, tpath, (size_t)(slash - tpath));
            g_dbg.reports_dir[slash - tpath] = '\0';
            strncat(g_dbg.reports_dir, "/debug-reports",
                    sizeof(g_dbg.reports_dir) - strlen(g_dbg.reports_dir) - 1);
        }
    }

    const char* he = getenv("GT6_DEBUG_HUD");
    g_dbg.hud_enabled = (he && *he && strcmp(he, "0") != 0) ? 1 : 0;

    /* Always build the floating panel so Cmd+D can toggle it anytime,
     * and show it immediately at boot when GT6_DEBUG_HUD=1. */
    g_hud = [GT6DebugHudController new];
    const CGFloat W = 470.0, H = 640.0;
    NSRect frame = NSMakeRect(40.0, 80.0, W, H);
    NSScreen* scr = [NSScreen mainScreen];
    if (scr) {
        NSRect vf = scr.visibleFrame;
        frame.origin.x = NSMaxX(vf) - W - 14.0;
        frame.origin.y = NSMaxY(vf) - H - 14.0;
    }
    NSPanel* panel = [[NSPanel alloc]
        initWithContentRect:frame
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                             NSWindowStyleMaskResizable | NSWindowStyleMaskUtilityWindow |
                             NSWindowStyleMaskNonactivatingPanel)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    panel.title = @"GT6 Live Debug Monitor  (⌘D 隐藏/显示 · ⌘E 导出报告)";
    panel.floatingPanel = YES;
    panel.hidesOnDeactivate = NO;
    panel.becomesKeyOnlyIfNeeded = YES;
    panel.releasedWhenClosed = NO;
    panel.minSize = NSMakeSize(420.0, 500.0);
    if (@available(macOS 10.14, *))
        panel.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    panel.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.13 alpha:0.95];

    NSView* root = panel.contentView;
    root.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    /* Top Status Banner */
    NSTextField* badge = [NSTextField labelWithString:@"● STARTING..."];
    badge.frame = NSMakeRect(12, H - 34, 210, 22);
    badge.font = [NSFont monospacedSystemFontOfSize:12.0 weight:NSFontWeightBold];
    badge.textColor = [NSColor colorWithSRGBRed:0.30 green:0.86 blue:0.62 alpha:1.0];
    badge.autoresizingMask = NSViewMinYMargin;
    [root addSubview:badge];
    g_hud.statusBadge = badge;

    NSTextField* upLbl = [NSTextField labelWithString:@"00:00"];
    upLbl.frame = NSMakeRect(225, H - 33, 68, 20);
    upLbl.font = [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightRegular];
    upLbl.textColor = [NSColor colorWithSRGBRed:0.60 green:0.66 blue:0.74 alpha:1.0];
    upLbl.autoresizingMask = NSViewMinYMargin;
    [root addSubview:upLbl];
    g_hud.uptimeLabel = upLbl;

    NSButton* expBtn = [NSButton buttonWithTitle:@"导出报告" target:g_hud action:@selector(onExportSnapshot:)];
    expBtn.frame = NSMakeRect(W - 156, H - 36, 78, 24);
    expBtn.bezelStyle = NSBezelStyleRounded;
    expBtn.controlSize = NSControlSizeSmall;
    expBtn.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
    [root addSubview:expBtn];

    NSButton* clrBtn = [NSButton buttonWithTitle:@"清空" target:g_hud action:@selector(onClearLog:)];
    clrBtn.frame = NSMakeRect(W - 72, H - 36, 60, 24);
    clrBtn.bezelStyle = NSBezelStyleRounded;
    clrBtn.controlSize = NSControlSizeSmall;
    clrBtn.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
    [root addSubview:clrBtn];

    /* Real-time Frame-Time Chart */
    GT6FrameGraphView* gv = [[GT6FrameGraphView alloc] initWithFrame:NSMakeRect(12, H - 156, W - 24, 114)];
    gv.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [root addSubview:gv];
    g_hud.graphView = gv;

    /* Live Metrics Text Area */
    NSTextField* mv = [NSTextField wrappingLabelWithString:@"等待游戏画面输出..."];
    mv.frame = NSMakeRect(12, H - 418, W - 24, 254);
    mv.font = [NSFont monospacedSystemFontOfSize:11.0 weight:NSFontWeightRegular];
    mv.textColor = [NSColor colorWithSRGBRed:0.86 green:0.90 blue:0.95 alpha:1.0];
    mv.backgroundColor = [NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.11 alpha:1.0];
    mv.drawsBackground = YES;
    mv.selectable = YES;
    mv.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [root addSubview:mv];
    g_hud.metricsView = mv;

    /* Live Alerts / Spikes / Errors Console */
    NSTextField* logHdr = [NSTextField labelWithString:@"LIVE ALERTS · FRAME DROPS · SHADER STALLS · ERRORS"];
    logHdr.frame = NSMakeRect(12, H - 438, W - 24, 16);
    logHdr.font = [NSFont monospacedSystemFontOfSize:9.5 weight:NSFontWeightBold];
    logHdr.textColor = [NSColor colorWithSRGBRed:0.55 green:0.62 blue:0.72 alpha:1.0];
    logHdr.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [root addSubview:logHdr];

    NSScrollView* sv = [[NSScrollView alloc] initWithFrame:NSMakeRect(12, 10, W - 24, H - 452)];
    sv.hasVerticalScroller = YES;
    sv.borderType = NSNoBorder;
    sv.drawsBackground = YES;
    sv.backgroundColor = [NSColor colorWithSRGBRed:0.05 green:0.06 blue:0.09 alpha:1.0];
    sv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSTextView* tv = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, W - 24, H - 452)];
    tv.editable = NO;
    tv.selectable = YES;
    tv.drawsBackground = YES;
    tv.backgroundColor = [NSColor colorWithSRGBRed:0.05 green:0.06 blue:0.09 alpha:1.0];
    tv.textContainerInset = NSMakeSize(6, 4);
    tv.autoresizingMask = NSViewWidthSizable;
    tv.verticallyResizable = YES;
    tv.horizontallyResizable = NO;
    tv.textContainer.widthTracksTextView = YES;
    sv.documentView = tv;
    [root addSubview:sv];
    g_hud.logScroll = sv;
    g_hud.logTextView = tv;
    g_hud.panel = panel;

    if (g_dbg.hud_enabled) {
        [panel orderFront:nil];
        if (gameWindow) [gameWindow makeKeyAndOrderFront:nil];
    }
    gt6_dbg_append_log(RSX_HOST_SEV_INFO, "SYS", "Debug Monitor attached (4 Hz telemetry + per-frame drop attribution)");
}

static void gt6_dbg_toggle_panel(void)
{
    if (!g_hud || !g_hud.panel) return;
    if (g_hud.panel.isVisible) [g_hud.panel orderOut:nil];
    else [g_hud.panel orderFront:nil];
}

/* Called on Metal presented handler thread for every displayed frame. */
static void gt6_dbg_on_frame_presented(double shown, rsx_host_control* ctl, int off_screen)
{
    if (!(shown > 0) || !ctl) return;
    pthread_mutex_lock(&g_dbg.lock);
    const double prev = g_dbg.prev_shown_s;
    g_dbg.prev_shown_s = shown;
    g_dbg.total_display_frames++;
    const uint64_t b_cnt  = atomic_load(&ctl->compile_barrier_count);
    const uint64_t b_us   = atomic_load(&ctl->compile_barrier_total_us);
    const uint32_t c_inf  = atomic_load(&ctl->compile_inflight);
    const uint64_t c_done = atomic_load(&ctl->compile_completed);
    const uint64_t rb_cnt = atomic_load(&ctl->readbacks_total);
    const uint64_t rb_us  = atomic_load(&ctl->readback_us_total);
    const uint64_t fp_us  = atomic_load(&ctl->fifo_park_us_total);
    const uint64_t cb_err = atomic_load(&ctl->cb_errors_total);

    if (prev > 0 && !off_screen) {
        const double dt_ms = (shown - prev) * 1000.0;
        if (dt_ms > 0.5 && dt_ms < 10000.0) {
            g_dbg.last_frame_ms = dt_ms;
            const uint64_t d_bar_cnt = b_cnt - g_dbg.frame_prev_barrier_cnt;
            const uint64_t d_bar_us  = b_us  - g_dbg.frame_prev_barrier_us;
            const uint64_t d_comp    = c_done - g_dbg.frame_prev_compile_done;
            const uint64_t d_rb_us   = rb_us - g_dbg.frame_prev_readback_us;
            const uint64_t d_fp_us   = fp_us - g_dbg.frame_prev_fifo_park_us;
            const uint64_t d_cb_err  = cb_err - g_dbg.frame_prev_cb_errors;

            uint8_t cause = GT6_CAUSE_OK;
            if (dt_ms > 20.0) g_dbg.drops_gt20++;
            if (dt_ms > 35.0) g_dbg.drops_gt35++;
            if (dt_ms > 50.0) g_dbg.drops_gt50++;
            if (dt_ms > 100.0) g_dbg.drops_gt100++;

            if (dt_ms >= 24.0) {
                if (d_cb_err > 0) {
                    cause = GT6_CAUSE_CB_ERROR;
                } else if (d_bar_cnt > 0 || d_bar_us >= 3000ull) {
                    cause = GT6_CAUSE_SHADER_BARRIER;
                    g_dbg.drops_shader++;
                } else if (c_inf > 0 || d_comp > 0) {
                    cause = GT6_CAUSE_SHADER_COMPILE;
                    g_dbg.drops_shader++;
                } else if (d_rb_us >= 8000ull) {
                    cause = GT6_CAUSE_GPU_READBACK;
                    g_dbg.drops_readback++;
                } else if (d_fp_us >= 15000ull) {
                    cause = GT6_CAUSE_FIFO_PARK;
                    g_dbg.drops_fifo++;
                } else if (dt_ms <= 26.5) {
                    cause = GT6_CAUSE_VSYNC_JITTER;
                    g_dbg.drops_vsync++;
                } else {
                    cause = GT6_CAUSE_GPU_OR_CPU;
                    g_dbg.drops_other++;
                }
                if (dt_ms > g_dbg.worst_frame_ms) {
                    g_dbg.worst_frame_ms = dt_ms;
                    g_dbg.worst_cause = cause;
                }
                /* Queue alert for severe drops (>= 34 ms) or shader drops (>= 26 ms) */
                if ((dt_ms >= 34.0 || (cause == GT6_CAUSE_SHADER_BARRIER && dt_ms >= 26.0)) &&
                    g_dbg.pending_count < 16) {
                    const int idx = g_dbg.pending_count++;
                    g_dbg.pending_sev[idx]   = RSX_HOST_SEV_SPIKE;
                    g_dbg.pending_cause[idx] = cause;
                    g_dbg.pending_ms[idx]    = dt_ms;
                    if (cause == GT6_CAUSE_SHADER_BARRIER) {
                        snprintf(g_dbg.pending_alerts[idx], sizeof g_dbg.pending_alerts[idx],
                                 "Frame drop %.1f ms (%.0f fps) | cause=SHADER_BARRIER (waited %.1f ms, +%llu PSOs)",
                                 dt_ms, 1000.0 / dt_ms, (double)d_bar_us / 1000.0,
                                 (unsigned long long)(d_comp ? d_comp : d_bar_cnt));
                    } else if (cause == GT6_CAUSE_SHADER_COMPILE) {
                        snprintf(g_dbg.pending_alerts[idx], sizeof g_dbg.pending_alerts[idx],
                                 "Frame drop %.1f ms (%.0f fps) | cause=SHADER_COMPILE (inflight=%u, +%llu built)",
                                 dt_ms, 1000.0 / dt_ms, c_inf, (unsigned long long)d_comp);
                    } else if (cause == GT6_CAUSE_GPU_READBACK) {
                        snprintf(g_dbg.pending_alerts[idx], sizeof g_dbg.pending_alerts[idx],
                                 "Frame drop %.1f ms (%.0f fps) | cause=GPU_READBACK (%.1f ms)",
                                 dt_ms, 1000.0 / dt_ms, (double)d_rb_us / 1000.0);
                    } else {
                        snprintf(g_dbg.pending_alerts[idx], sizeof g_dbg.pending_alerts[idx],
                                 "Frame drop %.1f ms (%.0f fps) | cause=%s",
                                 dt_ms, 1000.0 / dt_ms, gt6_cause_name(cause));
                    }
                }
            }
            g_dbg.ring[g_dbg.ring_head].ms    = (float)dt_ms;
            g_dbg.ring[g_dbg.ring_head].cause = cause;
            g_dbg.ring_head = (g_dbg.ring_head + 1) % GT6_HUD_GRAPH_CAP;
            if (g_dbg.ring_count < GT6_HUD_GRAPH_CAP) g_dbg.ring_count++;
        }
    }
    g_dbg.frame_prev_barrier_cnt  = b_cnt;
    g_dbg.frame_prev_barrier_us   = b_us;
    g_dbg.frame_prev_compile_done = c_done;
    g_dbg.frame_prev_readbacks    = rb_cnt;
    g_dbg.frame_prev_readback_us  = rb_us;
    g_dbg.frame_prev_fifo_park_us = fp_us;
    g_dbg.frame_prev_cb_errors    = cb_err;
    pthread_mutex_unlock(&g_dbg.lock);
}

static void gt6_dbg_note_fps_sample(double disp_fps, double guest_fps, double avg_ms,
                                    double p95_ms, double max_ms, double lat_avg_ms, double lat_max_ms)
{
    g_dbg.disp_fps   = disp_fps;
    g_dbg.guest_fps  = guest_fps;
    g_dbg.avg_ms     = avg_ms;
    g_dbg.p95_ms     = p95_ms;
    g_dbg.max_ms     = max_ms;
    g_dbg.lat_avg_ms = lat_avg_ms;
    g_dbg.lat_max_ms = lat_max_ms;
}

/* Called on main thread at 4 Hz (every 250 ms). */
static void gt6_dbg_tick(rsx_host_control* ctl)
{
    if (!ctl) return;
    const double now = CACurrentMediaTime();
    const double dt  = fmax(0.05, now - g_dbg.prev_tick_s);
    g_dbg.prev_tick_s = now;

    /* 1. Drain shared-memory events pushed by the game process */
    const uint64_t wseq = atomic_load(&ctl->event_write_seq);
    if (wseq > g_dbg.last_event_seq) {
        uint64_t start = g_dbg.last_event_seq + 1;
        if (wseq - start >= RSX_HOST_EVENT_SLOTS)
            start = wseq - RSX_HOST_EVENT_SLOTS + 1;
        for (uint64_t s = start; s <= wseq; s++) {
            const rsx_host_event* ev = &ctl->events[(s - 1u) % RSX_HOST_EVENT_SLOTS];
            if (atomic_load_explicit(&ev->seq, memory_order_acquire) != s) break;
            gt6_dbg_append_log(ev->severity, gt6_cat_name(ev->category), ev->text);
            g_dbg.last_event_seq = s;
        }
    }

    /* 2. Drain pending frame-drop alerts + snapshot frame graph ring */
    GT6FrameSample ordered[GT6_HUD_GRAPH_CAP];
    int n_samples = 0;
    char alerts[16][160];
    uint8_t alert_sev[16], alert_cause[16];
    int n_alerts = 0;
    double last_ms = 0, worst_ms = 0;
    uint8_t worst_cause = 0;
    uint64_t d20 = 0, d35 = 0, d50 = 0, d100 = 0, ds = 0, dr = 0, dfi = 0, dv = 0, dot = 0;
    uint64_t disp_frames = 0;

    pthread_mutex_lock(&g_dbg.lock);
    n_samples = g_dbg.ring_count;
    const int start_i = (g_dbg.ring_head - n_samples + GT6_HUD_GRAPH_CAP) % GT6_HUD_GRAPH_CAP;
    for (int i = 0; i < n_samples; i++)
        ordered[i] = g_dbg.ring[(start_i + i) % GT6_HUD_GRAPH_CAP];
    n_alerts = g_dbg.pending_count;
    for (int i = 0; i < n_alerts; i++) {
        memcpy(alerts[i], g_dbg.pending_alerts[i], sizeof alerts[i]);
        alert_sev[i]   = g_dbg.pending_sev[i];
        alert_cause[i] = g_dbg.pending_cause[i];
    }
    g_dbg.pending_count = 0;
    last_ms     = g_dbg.last_frame_ms;
    worst_ms    = g_dbg.worst_frame_ms;
    worst_cause = g_dbg.worst_cause;
    d20  = g_dbg.drops_gt20;  d35 = g_dbg.drops_gt35;
    d50  = g_dbg.drops_gt50;  d100 = g_dbg.drops_gt100;
    ds   = g_dbg.drops_shader; dr = g_dbg.drops_readback;
    dfi  = g_dbg.drops_fifo;   dv = g_dbg.drops_vsync; dot = g_dbg.drops_other;
    disp_frames = g_dbg.total_display_frames;
    pthread_mutex_unlock(&g_dbg.lock);

    for (int i = 0; i < n_alerts; i++) {
        const char* cat = (alert_cause[i] == GT6_CAUSE_SHADER_BARRIER ||
                           alert_cause[i] == GT6_CAUSE_SHADER_COMPILE) ? "SHADER" : "FRAME";
        gt6_dbg_append_log(alert_sev[i], cat, alerts[i]);
    }

    /* 3. Read atomic telemetry & compute per-second rates */
    const uint64_t guest_frames = atomic_load(&ctl->guest_frames);
    const uint64_t draws_tot    = atomic_load(&ctl->draws_total);
    const uint64_t passes_tot   = atomic_load(&ctl->passes_total);
    const uint64_t gpu_us_tot   = atomic_load(&ctl->gpu_busy_us_total);
    const uint64_t enc_us_tot   = atomic_load(&ctl->encode_us_total);
    const uint64_t rb_tot       = atomic_load(&ctl->readbacks_total);
    const uint64_t rb_us_tot    = atomic_load(&ctl->readback_us_total);

    const double d_guest  = (double)(guest_frames - g_dbg.prev_guest_frames);
    const double d_disp   = (double)(disp_frames  - g_dbg.prev_disp_frames);
    const double d_gpu_us = (double)(gpu_us_tot   - g_dbg.prev_gpu_busy_us);
    const double d_enc_us = (double)(enc_us_tot   - g_dbg.prev_encode_us);
    const double d_rb     = (double)(rb_tot       - g_dbg.prev_readbacks);
    const double d_rb_us  = (double)(rb_us_tot    - g_dbg.prev_readback_us);
    const double d_passes = (double)(passes_tot   - g_dbg.prev_passes_total);
    g_dbg.prev_guest_frames = guest_frames;
    g_dbg.prev_disp_frames  = disp_frames;
    g_dbg.prev_draws_total  = draws_tot;
    g_dbg.prev_passes_total = passes_tot;
    g_dbg.prev_gpu_busy_us  = gpu_us_tot;
    g_dbg.prev_encode_us    = enc_us_tot;
    g_dbg.prev_readbacks    = rb_tot;
    g_dbg.prev_readback_us  = rb_us_tot;

    const double inst_disp_fps  = d_disp / dt;
    const double inst_guest_fps = d_guest / dt;
    const double gpu_pct        = fmin(100.0, (d_gpu_us / (dt * 1e6)) * 100.0);
    const double gpu_ms_f       = (d_guest > 0.5) ? (d_gpu_us / 1000.0) / d_guest : 0.0;
    const double enc_ms_f       = (d_guest > 0.5) ? (d_enc_us / 1000.0) / d_guest : 0.0;
    const double passes_f       = (d_guest > 0.5) ? (d_passes / d_guest) : 0.0;

    const uint32_t pw_tot = atomic_load(&ctl->prewarm_total);
    const uint32_t pw_don = atomic_load(&ctl->prewarm_done);
    const uint32_t pw_act = atomic_load(&ctl->prewarm_active);
    const uint32_t pw_ms  = atomic_load(&ctl->prewarm_ms);
    const uint32_t c_inf  = atomic_load(&ctl->compile_inflight);
    const uint64_t c_sub  = atomic_load(&ctl->compile_submitted);
    const uint64_t c_cmp  = atomic_load(&ctl->compile_completed);
    const uint64_t c_fail = atomic_load(&ctl->compile_failed);
    const uint64_t b_cnt  = atomic_load(&ctl->compile_barrier_count);
    const uint64_t b_tot  = atomic_load(&ctl->compile_barrier_total_us);
    const uint32_t b_max  = atomic_load(&ctl->compile_barrier_max_us);
    const uint32_t b_last = atomic_load(&ctl->compile_barrier_last_us);
    const uint32_t b_ln   = atomic_load(&ctl->compile_barrier_last_n);
    const uint32_t pc_hit = atomic_load(&ctl->pcache_hits);
    const uint32_t pc_rec = atomic_load(&ctl->pcache_recorded);
    const uint32_t m_mem  = atomic_load(&ctl->msl_mem_hits);
    const uint32_t m_dsk  = atomic_load(&ctl->msl_disk_hits);
    const uint32_t m_trn  = atomic_load(&ctl->msl_translations);

    const uint32_t f_draws  = atomic_load(&ctl->last_frame_draws);
    const uint32_t f_clears = atomic_load(&ctl->last_frame_clears);
    const uint32_t n_pipes  = atomic_load(&ctl->active_pipelines);
    const uint32_t n_funcs  = atomic_load(&ctl->active_funcs);
    const uint32_t n_surfs  = atomic_load(&ctl->active_surfaces);
    const uint32_t n_samps  = atomic_load(&ctl->active_samplers);
    const uint32_t gpu_mb   = atomic_load(&ctl->gpu_alloc_mb);
    const uint32_t rss_mb   = atomic_load(&ctl->guest_rss_mb);

    const uint64_t err_cnt  = atomic_load(&ctl->error_count);
    const uint64_t wrn_cnt  = atomic_load(&ctl->warn_count);
    const uint64_t cb_err   = atomic_load(&ctl->cb_errors_total);
    const uint64_t rsx_drp  = atomic_load(&ctl->draws_dropped_rsx);
    const uint64_t mtl_drp  = atomic_load(&ctl->metal_dropped_records);
    const uint64_t b_ref    = atomic_load(&ctl->border_refused_total);
    const uint64_t reclaimed = atomic_load(&ctl->reclaimed);
    const uint64_t skipped   = atomic_load(&ctl->skipped);
    const uint64_t fifo_pk   = atomic_load(&ctl->fifo_park_us_total);

    /* 4. Emit continuous JSONL sample */
    if (g_dbg.jsonl_fp) {
        char jline[1024];
        snprintf(jline, sizeof jline,
                 "{\"type\":\"sample\",\"t\":%.2f,\"disp_fps\":%.1f,\"guest_fps\":%.1f,"
                 "\"avg_ms\":%.2f,\"p95_ms\":%.2f,\"max_ms\":%.2f,\"last_ms\":%.2f,"
                 "\"drops\":{\"gt20\":%llu,\"gt35\":%llu,\"gt50\":%llu,\"gt100\":%llu,"
                 "\"shader\":%llu,\"readback\":%llu,\"fifo\":%llu,\"vsync\":%llu,\"other\":%llu},"
                 "\"shader\":{\"prewarm_done\":%u,\"prewarm_total\":%u,\"prewarm_active\":%u,\"prewarm_ms\":%u,"
                 "\"inflight\":%u,\"submitted\":%llu,\"completed\":%llu,\"failed\":%llu,"
                 "\"barrier_cnt\":%llu,\"barrier_max_ms\":%.1f,\"barrier_tot_ms\":%.1f,\"recorded\":%u,\"msl_cold\":%u},"
                 "\"gpu\":{\"busy_pct\":%.1f,\"ms_f\":%.2f,\"enc_ms_f\":%.2f,\"vram_mb\":%u,\"rss_mb\":%u,"
                 "\"draws\":%u,\"passes_f\":%.1f,\"rb_s\":%.1f,\"rb_ms\":%.1f},"
                 "\"health\":{\"errors\":%llu,\"warns\":%llu,\"cb_err\":%llu,\"rsx_drop\":%llu,\"mtl_drop\":%llu,\"b_ref\":%llu}}",
                 now - g_dbg.start_s,
                 g_dbg.disp_fps > 0.1 ? g_dbg.disp_fps : inst_disp_fps,
                 g_dbg.guest_fps > 0.1 ? g_dbg.guest_fps : inst_guest_fps,
                 g_dbg.avg_ms, g_dbg.p95_ms, g_dbg.max_ms, last_ms,
                 (unsigned long long)d20, (unsigned long long)d35, (unsigned long long)d50, (unsigned long long)d100,
                 (unsigned long long)ds, (unsigned long long)dr, (unsigned long long)dfi,
                 (unsigned long long)dv, (unsigned long long)dot,
                 pw_don, pw_tot, pw_act, pw_ms,
                 c_inf, (unsigned long long)c_sub, (unsigned long long)c_cmp, (unsigned long long)c_fail,
                 (unsigned long long)b_cnt, (double)b_max / 1000.0, (double)b_tot / 1000.0, pc_rec, m_trn,
                 gpu_pct, gpu_ms_f, enc_ms_f, gpu_mb, rss_mb, f_draws, passes_f, d_rb / dt, d_rb_us / 1000.0,
                 (unsigned long long)err_cnt, (unsigned long long)wrn_cnt, (unsigned long long)cb_err,
                 (unsigned long long)rsx_drp, (unsigned long long)mtl_drp, (unsigned long long)b_ref);
        gt6_dbg_write_jsonl_line(jline);
    }

    if (!g_hud || !g_hud.panel || !g_hud.panel.isVisible) return;

    /* 5. Update native floating HUD controls */
    const int up_s = (int)(now - g_dbg.start_s);
    g_hud.uptimeLabel.stringValue = [NSString stringWithFormat:@"%02d:%02d", up_s / 60, up_s % 60];

    if (err_cnt > 0 || cb_err > 0 || c_fail > 0) {
        g_hud.statusBadge.stringValue = [NSString stringWithFormat:@"● ERROR (%llu)", (unsigned long long)(err_cnt + cb_err)];
        g_hud.statusBadge.textColor = [NSColor colorWithSRGBRed:1.0 green:0.38 blue:0.38 alpha:1.0];
    } else if (pw_act && pw_tot > 0) {
        const uint32_t pct = (pw_don >= pw_tot) ? 100u : (pw_don * 100u) / pw_tot;
        g_hud.statusBadge.stringValue = [NSString stringWithFormat:@"● PREWARM %u%%", pct];
        g_hud.statusBadge.textColor = [NSColor colorWithSRGBRed:0.78 green:0.55 blue:1.0 alpha:1.0];
    } else if (c_inf > 0) {
        g_hud.statusBadge.stringValue = [NSString stringWithFormat:@"● COMPILING %u SHADER(S)", c_inf];
        g_hud.statusBadge.textColor = [NSColor colorWithSRGBRed:0.78 green:0.55 blue:1.0 alpha:1.0];
    } else if (last_ms >= 34.0 || (g_dbg.disp_fps > 1.0 && g_dbg.disp_fps < 55.0)) {
        g_hud.statusBadge.stringValue = [NSString stringWithFormat:@"● FRAME DROP %.0fms", last_ms];
        g_hud.statusBadge.textColor = [NSColor colorWithSRGBRed:0.99 green:0.74 blue:0.20 alpha:1.0];
    } else if (g_dbg.disp_fps >= 57.5 || inst_disp_fps >= 57.5) {
        g_hud.statusBadge.stringValue = @"● 60 FPS LOCKED";
        g_hud.statusBadge.textColor = [NSColor colorWithSRGBRed:0.25 green:0.86 blue:0.60 alpha:1.0];
    } else {
        g_hud.statusBadge.stringValue = [NSString stringWithFormat:@"● RUNNING (%.0f FPS)", inst_disp_fps];
        g_hud.statusBadge.textColor = [NSColor colorWithSRGBRed:0.45 green:0.78 blue:0.98 alpha:1.0];
    }

    [g_hud.graphView updateSamples:ordered count:n_samples];

    NSString* text = [NSString stringWithFormat:
        @"─ FPS & PACING ──────────────────────────────────────────\n"
         " Display: %5.1f FPS   Guest: %5.1f FPS   Last: %5.1f ms\n"
         " Frame  : avg %4.1f / p95 %4.1f / max %5.1f ms  Lat: %4.1f ms\n"
         " Drops  : >20ms:%-4llu >35ms:%-3llu >50ms:%-3llu >100ms:%-3llu\n"
         " Causes : shader:%-3llu rb:%-3llu fifo:%-3llu vsync:%-3llu other:%-3llu\n"
         " Worst  : %5.1f ms (%s)   Recl:%llu Skip:%llu\n"
         "─ SHADER & PIPELINE PROFILER ────────────────────────────\n"
         " Prewarm: %u/%u (%ums)   Inflight: %u   Failed: %llu\n"
         " Compile: sub %-5llu done %-5llu  NewRec: %-4u Hits: %u\n"
         " Barrier: stalls %-4llu max %5.1fms tot %6.1fms last %4.1fms(%u)\n"
         " MSL    : mem %-5u disk %-5u cold_translate %-4u\n"
         "─ RSX / METAL / MEMORY ──────────────────────────────────\n"
         " Frame  : draws %-4u clears %-3u passes/f %4.1f  RB/s %4.1f\n"
         " Timing : GPU %4.1f%% (%4.2fms/f)  Encode %4.2fms/f\n"
         " Memory : VRAM %4u MB   RSS %4u MB  Pipes:%u Surf:%u\n"
         " Health : ERR:%llu WRN:%llu CB:%llu RSXDrop:%llu MtlDrop:%llu BRef:%llu\n"
         "          FIFO_Park:%5.1fms  Samplers:%u/2048  Funcs:%u",
        g_dbg.disp_fps > 0.1 ? g_dbg.disp_fps : inst_disp_fps,
        g_dbg.guest_fps > 0.1 ? g_dbg.guest_fps : inst_guest_fps,
        last_ms,
        g_dbg.avg_ms, g_dbg.p95_ms, g_dbg.max_ms, g_dbg.lat_avg_ms,
        (unsigned long long)d20, (unsigned long long)d35, (unsigned long long)d50, (unsigned long long)d100,
        (unsigned long long)ds, (unsigned long long)dr, (unsigned long long)dfi,
        (unsigned long long)dv, (unsigned long long)dot,
        worst_ms, gt6_cause_name(worst_cause),
        (unsigned long long)reclaimed, (unsigned long long)skipped,
        pw_don, pw_tot, pw_ms, c_inf, (unsigned long long)c_fail,
        (unsigned long long)c_sub, (unsigned long long)c_cmp, pc_rec, pc_hit,
        (unsigned long long)b_cnt, (double)b_max / 1000.0, (double)b_tot / 1000.0,
        (double)b_last / 1000.0, b_ln,
        m_mem, m_dsk, m_trn,
        f_draws, f_clears, passes_f, d_rb / dt,
        gpu_pct, gpu_ms_f, enc_ms_f,
        gpu_mb, rss_mb, n_pipes, n_surfs,
        (unsigned long long)err_cnt, (unsigned long long)wrn_cnt, (unsigned long long)cb_err,
        (unsigned long long)rsx_drp, (unsigned long long)mtl_drp, (unsigned long long)b_ref,
        (double)fifo_pk / 1000.0, n_samps, n_funcs];
    g_hud.metricsView.stringValue = text;
}

static void gt6_dbg_shutdown(void)
{
    if (g_dbg.jsonl_fp) {
        fclose(g_dbg.jsonl_fp);
        g_dbg.jsonl_fp = NULL;
    }
}

#endif /* PS3RECOMP_HOST_DEBUG_HUD_H */
