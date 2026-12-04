#!/usr/bin/env python3
"""
gt6_debug.py -- Real-time Performance, Shader, RSX & Error Debug Tool for Gran Turismo 6 (macOS ARM64)

Modes:
  --watch            Attach live to a running GT6 session (tails debug-telemetry.jsonl + last-launch.log)
  --report           Analyze the latest GT6 session and print a root-cause diagnostic report
  --launch           Launch Gran Turismo 6.app and immediately start live --watch monitoring
  --out PATH         Save --report markdown output to PATH
"""
import argparse
import collections
import datetime
import json
import os
import re
import subprocess
import sys
import time

ROOT = "/Users/exusiaihy/GT6RE"
PLAY_USER = os.path.join(ROOT, "gt6-tree", "play-user")
DEFAULT_TELEMETRY = os.path.join(PLAY_USER, "debug-telemetry.jsonl")
DEFAULT_LOG = os.path.join(PLAY_USER, "last-launch.log")
APP_PATH = os.path.join(ROOT, "Gran Turismo 6.app")

# ANSI colors
R = "\033[0m"
BOLD = "\033[1m"
DIM = "\033[2m"
GREEN = "\033[38;5;78m"
YELLOW = "\033[38;5;221m"
ORANGE = "\033[38;5;209m"
RED = "\033[38;5;203m"
VIOLET = "\033[38;5;177m"
CYAN = "\033[38;5;81m"
SLATE = "\033[38;5;245m"

ERROR_PAT = re.compile(
    r"(command buffer failed|pipeline state failed|compile failed|dropped \d+ record|"
    r"table full|unresolved|unimplemented|SIGSEGV|SIGABRT|SIGBUS|EXC_BAD|fatal|assert|"
    r"surface refused [1-9]|refused [1-9]|SPU images run in the interpreter: [1-9])",
    re.IGNORECASE,
)
WARN_PAT = re.compile(
    r"(warning:|park wait|wait.*hole|error -|failed|stall|refused [1-9])",
    re.IGNORECASE,
)


def sparkline(values, width=48):
    blocks = " ▁▂▃▄▅▆▇█"
    vals = list(values)[-width:]
    if not vals:
        return ""
    out = []
    for v in vals:
        norm = min(1.0, max(0.0, v / 80.0))
        idx = int(round(norm * (len(blocks) - 1)))
        ch = blocks[idx]
        if v >= 50.0:
            out.append(f"{RED}{ch}{R}")
        elif v >= 26.0:
            out.append(f"{VIOLET}{ch}{R}")
        elif v > 19.0:
            out.append(f"{YELLOW}{ch}{R}")
        else:
            out.append(f"{GREEN}{ch}{R}")
    return "".join(out)


def fmt_uptime(sec):
    s = int(max(0, sec))
    return f"{s // 60:02d}:{s % 60:02d}"


def load_latest_log_session(log_path):
    if not os.path.exists(log_path):
        return []
    with open(log_path, "r", errors="replace") as f:
        lines = f.readlines()
    start = 0
    for i, line in enumerate(lines):
        if "=== Gran Turismo 6 Native Launch" in line:
            start = i
    return [l.rstrip("\r\n") for l in lines[start:]]


def parse_jsonl(path):
    samples = []
    events = []
    if not os.path.exists(path):
        return samples, events
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if obj.get("type") == "sample":
                samples.append(obj)
            elif obj.get("type") == "event":
                events.append(obj)
    return samples, events


def percentile(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = (len(s) - 1) * (p / 100.0)
    f = int(k)
    c = min(len(s) - 1, f + 1)
    return s[f] + (s[c] - s[f]) * (k - f)


def render_watch(sample, events, log_alerts, ms_hist):
    sys.stdout.write("\033[H\033[J")
    t = sample.get("t", 0.0)
    disp = sample.get("disp_fps", 0.0)
    guest = sample.get("guest_fps", 0.0)
    avg_ms = sample.get("avg_ms", 0.0)
    p95_ms = sample.get("p95_ms", 0.0)
    max_ms = sample.get("max_ms", 0.0)
    last_ms = sample.get("last_ms", 0.0)
    dr = sample.get("drops", {})
    sh = sample.get("shader", {})
    gp = sample.get("gpu", {})
    hl = sample.get("health", {})

    if hl.get("errors", 0) or hl.get("cb_err", 0) or sh.get("failed", 0):
        status = f"{RED}{BOLD}● ERROR ({hl.get('errors', 0) + hl.get('cb_err', 0)}){R}"
    elif sh.get("prewarm_active"):
        tot = max(1, sh.get("prewarm_total", 1))
        pct = int(sh.get("prewarm_done", 0) * 100 / tot)
        status = f"{VIOLET}{BOLD}● PREWARM {pct}%{R}"
    elif sh.get("inflight", 0) > 0:
        status = f"{VIOLET}{BOLD}● COMPILING {sh.get('inflight')} SHADER(S){R}"
    elif disp > 1.0 and disp < 55.0:
        status = f"{YELLOW}{BOLD}● FRAME DROP ({disp:.1f} FPS){R}"
    else:
        status = f"{GREEN}{BOLD}● 60 FPS LOCKED{R}"

    print(f"{BOLD}Gran Turismo 6 Live Debug Monitor{R}  [{status}]  Uptime: {CYAN}{fmt_uptime(t)}{R}  (Ctrl+C to exit)")
    print(f"{SLATE}{'─' * 88}{R}")
    print(
        f"{BOLD}FPS & PACING{R}  Display: {GREEN if disp >= 57 else YELLOW}{disp:5.1f}{R} FPS  "
        f"Guest: {CYAN}{guest:5.1f}{R} FPS  "
        f"avg {avg_ms:4.1f} / p95 {p95_ms:4.1f} / max {RED if max_ms >= 50 else YELLOW if max_ms > 20 else GREEN}{max_ms:5.1f}{R} ms  "
        f"(last {last_ms:4.1f} ms)"
    )
    print(
        f"  Drops       >20ms:{dr.get('gt20', 0):<4} >35ms:{dr.get('gt35', 0):<4} "
        f">50ms:{RED if dr.get('gt50', 0) else DIM}{dr.get('gt50', 0):<4}{R} "
        f">100ms:{RED if dr.get('gt100', 0) else DIM}{dr.get('gt100', 0):<4}{R} | "
        f"Causes: {VIOLET}shader={dr.get('shader', 0)}{R} "
        f"{CYAN}rb={dr.get('readback', 0)}{R} "
        f"fifo={dr.get('fifo', 0)} vsync={dr.get('vsync', 0)} other={dr.get('other', 0)}"
    )
    print(f"  Frame ms    [{sparkline(ms_hist, 64)}]")
    print(f"{SLATE}{'─' * 88}{R}")
    print(
        f"{BOLD}SHADERS{R}       Prewarm: {sh.get('prewarm_done', 0)}/{sh.get('prewarm_total', 0)} "
        f"({sh.get('prewarm_ms', 0)} ms)  "
        f"Inflight: {VIOLET if sh.get('inflight', 0) else GREEN}{sh.get('inflight', 0)}{R}  "
        f"NewRec: {sh.get('recorded', 0)}  MSL Cold: {sh.get('msl_cold', 0)}  "
        f"Failed: {RED if sh.get('failed', 0) else GREEN}{sh.get('failed', 0)}{R}"
    )
    print(
        f"  Barrier     Stalls: {VIOLET if sh.get('barrier_cnt', 0) else GREEN}{sh.get('barrier_cnt', 0)}{R}  "
        f"Max: {RED if sh.get('barrier_max_ms', 0) >= 50 else YELLOW if sh.get('barrier_max_ms', 0) >= 10 else GREEN}"
        f"{sh.get('barrier_max_ms', 0.0):5.1f} ms{R}  "
        f"Total: {sh.get('barrier_tot_ms', 0.0):6.1f} ms  "
        f"(sub={sh.get('submitted', 0)}, done={sh.get('completed', 0)})"
    )
    print(f"{SLATE}{'─' * 88}{R}")
    print(
        f"{BOLD}RSX / METAL{R}   GPU: {CYAN}{gp.get('busy_pct', 0.0):4.1f}%{R} ({gp.get('ms_f', 0.0):4.2f} ms/f)  "
        f"Encode: {gp.get('enc_ms_f', 0.0):4.2f} ms/f  "
        f"Draws: {gp.get('draws', 0):<4} Passes/f: {gp.get('passes_f', 0.0):4.1f}  "
        f"RB/s: {gp.get('rb_s', 0.0):4.1f} ({gp.get('rb_ms', 0.0):4.1f} ms)"
    )
    print(
        f"  Memory/Err  VRAM: {gp.get('vram_mb', 0):4} MB  RSS: {gp.get('rss_mb', 0):4} MB  |  "
        f"ERR:{RED if hl.get('errors', 0) else GREEN}{hl.get('errors', 0)}{R} "
        f"WRN:{YELLOW if hl.get('warns', 0) else GREEN}{hl.get('warns', 0)}{R} "
        f"CB:{RED if hl.get('cb_err', 0) else GREEN}{hl.get('cb_err', 0)}{R} "
        f"RSXDrop:{hl.get('rsx_drop', 0)} MtlDrop:{hl.get('mtl_drop', 0)} BRef:{hl.get('b_ref', 0)}"
    )
    print(f"{SLATE}{'─' * 88}{R}")
    print(f"{BOLD}LIVE EVENTS / SPIKES / ERRORS{R}")
    for ev in list(events)[-12:]:
        sev = ev.get("sev", "INFO")
        cat = ev.get("cat", "SYS")
        col = RED if sev == "ERROR" else YELLOW if sev == "WARN" else (VIOLET if cat == "SHADER" else ORANGE) if sev == "SPIKE" else SLATE
        print(f"  {col}[{ev.get('ts', '')}] [{sev:<5}] [{cat:<6}] {ev.get('msg', '')}{R}")
    if log_alerts:
        print(f"{SLATE}{'─' * 88}{R}")
        print(f"{BOLD}STDERR LOG ALERTS (last-launch.log){R}")
        for la in list(log_alerts)[-5:]:
            print(f"  {YELLOW}{la[:110]}{R}")
    sys.stdout.flush()


def cmd_watch(telemetry_path, log_path):
    print(f"Waiting for telemetry stream at {telemetry_path} ...")
    ms_hist = collections.deque(maxlen=64)
    events = collections.deque(maxlen=40)
    log_alerts = collections.deque(maxlen=20)
    last_sample = {}

    t_pos = 0
    t_inode = None
    l_pos = os.path.getsize(log_path) if os.path.exists(log_path) else 0
    l_inode = os.stat(log_path).st_ino if os.path.exists(log_path) else None

    try:
        while True:
            updated = False
            if os.path.exists(telemetry_path):
                st = os.stat(telemetry_path)
                if t_inode != st.st_ino or st.st_size < t_pos:
                    t_inode = st.st_ino
                    t_pos = 0
                    ms_hist.clear()
                    events.clear()
                if st.st_size > t_pos:
                    with open(telemetry_path, "r", errors="replace") as f:
                        f.seek(t_pos)
                        for line in f:
                            line = line.strip()
                            if not line.startswith("{"):
                                continue
                            try:
                                obj = json.loads(line)
                            except json.JSONDecodeError:
                                continue
                            if obj.get("type") == "sample":
                                last_sample = obj
                                ms_hist.append(max(obj.get("last_ms", 0.0), obj.get("max_ms", 0.0)))
                                updated = True
                            elif obj.get("type") == "event":
                                events.append(obj)
                                updated = True
                        t_pos = f.tell()

            if os.path.exists(log_path):
                st = os.stat(log_path)
                if l_inode != st.st_ino or st.st_size < l_pos:
                    l_inode = st.st_ino
                    l_pos = 0
                if st.st_size > l_pos:
                    with open(log_path, "r", errors="replace") as f:
                        f.seek(l_pos)
                        for line in f:
                            s = line.strip()
                            if ERROR_PAT.search(s) or ("60fps unlock" not in s and WARN_PAT.search(s)):
                                log_alerts.append(s)
                                updated = True
                        l_pos = f.tell()

            if updated and last_sample:
                render_watch(last_sample, events, log_alerts, ms_hist)
            time.sleep(0.25)
    except KeyboardInterrupt:
        print(f"\n{SLATE}Monitor detached.{R}")


def cmd_report(telemetry_path, log_path, out_path=None):
    samples, events = parse_jsonl(telemetry_path)
    log_lines = load_latest_log_session(log_path)

    md = []
    md.append(f"# Gran Turismo 6 Session Diagnostic Report ({datetime.datetime.now().strftime('%Y-%m-%d %H:%M:%S')})\n")

    if samples:
        last = samples[-1]
        active = [s for s in samples if s.get("disp_fps", 0.0) > 1.0]
        disp_vals = [s["disp_fps"] for s in active]
        guest_vals = [s["guest_fps"] for s in active]
        gpu_pcts = [s["gpu"]["busy_pct"] for s in active if "gpu" in s]
        vrams = [s["gpu"]["vram_mb"] for s in samples if "gpu" in s]
        rsss = [s["gpu"]["rss_mb"] for s in samples if "gpu" in s]
        dr = last.get("drops", {})
        sh = last.get("shader", {})
        hl = last.get("health", {})

        md.append("## 1. FPS & Frame Drop Summary (from `debug-telemetry.jsonl`)")
        md.append(f"- **Duration**: `{last.get('t', 0.0):.1f} s` (`{len(samples)}` 4 Hz samples)")
        if disp_vals:
            md.append(
                f"- **Display FPS**: median `{percentile(disp_vals, 50):.2f}` | "
                f"p10 `{percentile(disp_vals, 10):.2f}` | min `{min(disp_vals):.2f}` | max `{max(disp_vals):.2f}`"
            )
            md.append(
                f"- **Guest FPS**: median `{percentile(guest_vals, 50):.2f}` | "
                f"p10 `{percentile(guest_vals, 10):.2f}` | min `{min(guest_vals):.2f}`"
            )
        md.append(
            f"- **Frame Drops**: `>20ms={dr.get('gt20', 0)}`, `>35ms={dr.get('gt35', 0)}`, "
            f"`>50ms={dr.get('gt50', 0)}`, `>100ms={dr.get('gt100', 0)}`"
        )
        md.append(
            f"- **Drop Root-Cause Breakdown (`>=24ms`)**: "
            f"`SHADER={dr.get('shader', 0)}`, `READBACK={dr.get('readback', 0)}`, "
            f"`FIFO_PARK={dr.get('fifo', 0)}`, `VSYNC={dr.get('vsync', 0)}`, `OTHER={dr.get('other', 0)}`"
        )
        md.append("\n## 2. Shader & Pipeline Profiler")
        md.append(
            f"- **Startup Prewarm**: `{sh.get('prewarm_done', 0)}/{sh.get('prewarm_total', 0)}` "
            f"in `{sh.get('prewarm_ms', 0)} ms`"
        )
        md.append(
            f"- **On-Demand Compiles**: submitted `{sh.get('submitted', 0)}`, "
            f"completed `{sh.get('completed', 0)}`, failed `{sh.get('failed', 0)}`, "
            f"new recorded `{sh.get('recorded', 0)}`, cold MSL translations `{sh.get('msl_cold', 0)}`"
        )
        md.append(
            f"- **Encode Barrier Stalls**: `{sh.get('barrier_cnt', 0)}` events, "
            f"max `{sh.get('barrier_max_ms', 0.0):.1f} ms`, total `{sh.get('barrier_tot_ms', 0.0):.1f} ms`"
        )
        md.append("\n## 3. GPU / Memory / Health")
        if gpu_pcts:
            md.append(f"- **GPU Busy**: median `{percentile(gpu_pcts, 50):.1f}%`, p95 `{percentile(gpu_pcts, 95):.1f}%`, max `{max(gpu_pcts):.1f}%`")
        if vrams:
            md.append(f"- **Memory Peak**: GPU VRAM `{max(vrams)} MB` | Process RSS `{max(rsss)} MB`")
        md.append(
            f"- **Errors & Drops**: errors `{hl.get('errors', 0)}`, warnings `{hl.get('warns', 0)}`, "
            f"CB faults `{hl.get('cb_err', 0)}`, RSX draw drops `{hl.get('rsx_drop', 0)}`, "
            f"Metal record drops `{hl.get('mtl_drop', 0)}`, border refused `{hl.get('b_ref', 0)}`"
        )

        spikes = [e for e in events if e.get("sev") in ("SPIKE", "ERROR", "WARN")]
        if spikes:
            md.append(f"\n## 4. Recorded Spikes, Warnings & Errors ({len(spikes)} total; showing up to 25)")
            for ev in spikes[:25]:
                md.append(f"- `[{ev.get('ts', '')}] [{ev.get('sev')}] [{ev.get('cat')}]` {ev.get('msg')}")
    else:
        md.append("## 1. Telemetry Stream")
        md.append(f"- No JSONL telemetry samples yet at `{telemetry_path}` (falling back to `last-launch.log`).")

    # Always inspect stderr log for low-level runtime / HLE / Metal errors
    fps_re = re.compile(r"\[RSX FPS\] display=([0-9.]+) guest=([0-9.]+) avg_ms=([0-9.]+) p95_ms=([0-9.]+) max_ms=([0-9.]+)")
    log_fps = []
    log_drops = []
    log_errors = []
    for l in log_lines:
        m = fps_re.search(l)
        if m:
            d, g_fps, a, p95, mx = map(float, m.groups())
            if d > 1.0:
                log_fps.append((d, g_fps, a, p95, mx))
                if mx >= 40.0 or d < 55.0:
                    log_drops.append(l)
        elif ERROR_PAT.search(l):
            log_errors.append(l)

    md.append("\n## 5. Runtime Log Audit (`play-user/last-launch.log`, latest session)")
    md.append(f"- **Log lines in latest session**: `{len(log_lines)}`")
    if log_fps:
        ds = [x[0] for x in log_fps]
        mxs = [x[4] for x in log_fps]
        md.append(
            f"- **Logged `[RSX FPS]` windows (`{len(log_fps)}`s)**: median `{percentile(ds, 50):.2f}` FPS, "
            f"min `{min(ds):.2f}` FPS, worst frame `{max(mxs):.2f} ms`, windows with drop (`<55fps` or `>=40ms`): `{len(log_drops)}`"
        )
    md.append(f"- **Fatal/Error lines matched**: `{len(log_errors)}`")
    for e in log_errors[:15]:
        md.append(f"  - `{e[:180]}`")
    if log_drops:
        md.append("- **Sample frame-drop windows**:")
        for d in log_drops[:10]:
            md.append(f"  - `{d}`")

    text = "\n".join(md) + "\n"
    print(text)
    if out_path:
        os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
        with open(out_path, "w") as f:
            f.write(text)
        print(f"Saved report -> {out_path}")


def main():
    ap = argparse.ArgumentParser(description="Gran Turismo 6 macOS ARM64 Live Debug Monitor & Analyzer")
    ap.add_argument("--watch", action="store_true", help="Live terminal monitor (tails JSONL telemetry + stderr log)")
    ap.add_argument("--report", action="store_true", help="Analyze the latest session and print root-cause report")
    ap.add_argument("--launch", action="store_true", help="Launch Gran Turismo 6.app and attach --watch")
    ap.add_argument("--telemetry", default=DEFAULT_TELEMETRY, help="Path to debug-telemetry.jsonl")
    ap.add_argument("--log", default=DEFAULT_LOG, help="Path to last-launch.log")
    ap.add_argument("--out", default=None, help="Optional path to save --report markdown")
    args = ap.parse_args()

    if args.launch:
        subprocess.Popen(["open", APP_PATH])
        time.sleep(1.0)
        cmd_watch(args.telemetry, args.log)
    elif args.watch:
        cmd_watch(args.telemetry, args.log)
    else:
        cmd_report(args.telemetry, args.log, args.out)


if __name__ == "__main__":
    main()
