# Gran Turismo 6 Native — iOS / iPadOS Port (AOT ARM64 + Metal)

Native **zero-JIT, zero-RPCS3** iOS / iPadOS port targeting **iPhone 17 Pro Max (A19 Pro, 12 GB RAM)** and **iPad Pro 2022+ (Apple M2+, 8–16 GB RAM)**.

---

## Key Capabilities

- **100% Pure AOT ARM64 (`-mcpu=apple-a15`)**: No JIT required (no jailbreak, no AltStore JIT server needed). Runs both lifted PPU and SPU `musttail` code natively on Apple Silicon.
- **Native Metal 3 Backend (`CAMetalLayer`)**: Hardware BC1/BC2/BC3 (DXT) texture support (iOS 16.4+), `MTLStorageModeMemoryless` transient depth targets, async encoding queue, and safe iOS foreground/background command-buffer draining.
- **Zero-Stutter Pre-Translated Shader Pack (`gt6_msl_pack.bin`)**: Packs all 10,000+ Mac-translated GT6 MSL shaders into a single ~45 MB indexed zlib-compressed `MSLP` file loaded in RAM with O(log N) lookup — zero external `glslang` / `spirv-cross` dependency on iOS.
- **Native CoreAudio (`AudioQueue`)**: 48 kHz stereo float32 low-latency output (zero SDL2).
- **Native `GCController` + Multi-Touch Racing HUD + Tilt Steering**: Plug-and-play DualSense / DualShock 4 / Xbox / Backbone / Kishi Bluetooth controllers, full translucent touch racing controls, and optional CoreMotion gyroscope steering.
- **Built-in `VirtualGTVol` (Mode A & Mode B)**:
  - **Mode A**: Drop `dev_bdvd/PS3_GAME/USRDIR/GT.VOL` (+ optional `loose_vol/` mod overlays).
  - **Mode B (Zero `GT.VOL`)**: Drop your unpacked `loose_vol/` directory alone — `GT6Native` auto-detects Mode B and boots cleanly with no `GT.VOL` file!

---

## Building `GT6Native.ipa` on macOS

Requires `Xcode.app` (for `iPhoneOS.sdk` and Apple Clang) and `cmake` + `ninja`.

1. **(Recommended) Pack your Mac's cached GT6 shaders into a single `gt6_msl_pack.bin`:**
   ```bash
   python3 scripts/pack_msl_cache.py "$GT6_TREE/shader-cache" "$GT6_TREE/shader-cache/gt6_msl_pack.bin"
   ```
2. **Cross-compile `arm64-apple-ios17.0` and build `GT6Native.ipa`:**
   ```bash
   bash scripts/ios_build_ipa.sh
   ```
   Output: `$GT6_TREE/ios-build/GT6Native.ipa` (built outside the git repository; contains zero copyrighted game assets).
   - Set `IOS_BUNDLE_SHADER_PACK=1` if you also want `gt6_msl_pack.bin` bundled inside your local `.ipa`.

---

## Installing & Placing Your Personal Game Files

1. Install `GT6Native.ipa` using **TrollStore**, **Sideloadly**, **ESign**, **Feather**, or **AltStore** (make sure your signing certificate or TrollStore preserves `com.apple.developer.kernel.extended-virtual-addressing` and `com.apple.developer.kernel.increased-memory-limit` from `ios/GT6Native.entitlements`).
2. Open the iOS **Files** app → **On My iPhone / iPad** → **GT6 Native** (or Finder File Sharing over USB) and copy your personal files:
   - `EMAIN.SELF.elf`
   - Either `dev_bdvd/PS3_GAME/USRDIR/GT.VOL` (Mode A) **or** `loose_vol/` (Mode B, no `GT.VOL` needed)
   - `gt6_msl_pack.bin` (recommended: 10,000+ pre-translated GT6 shaders)
3. Launch **GT6 Native** — if any file is missing, the on-screen setup checklist shows the exact status and a **Re-scan Files & Launch GT6** button.
