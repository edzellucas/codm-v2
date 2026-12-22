CODM Box Loot + Far Enemy - v2 (source)

Based on codm-flatngrass-boxloot-v1.3-source. This is SOURCE ONLY.
It is not a flashable zip and no compiled zygisk/*.so is included.

What changed from v1.3:
1. Box Loot device spoof is left untouched (PowerVR GE8320 / 2 GB / no PVRTC).
   This is a device-profile spoof, not ESP and not a wallhack.
2. Big-atlas Flat target raised from 8 px to 128 px (flattgt).
   In v1.3 every 1024-2047 px texture was crushed to an 8 px solid block.
   Operator/enemy LOD models live in that size range; at range Unity swaps
   to those LODs, so enemies blended into the flat terrain and were hard to
   see until you got close. The 2048 px operator atlases were already protected.
   Keeping 128 px preserves detail on those mid-size LODs while world surfaces
   still get flattened. No enemy-view or culling code was added.
3. service.sh writes flattgt.txt=128 at boot (native code does not rewrite it).
   Edit that file to tune: 8 = old v1.3 look, 128 = v2 default, 256 = most detail.
4. module.prop / customize.sh updated for v2 and refuse to install over older
   CODM hook modules.

Build requirements (not present in this source zip):
- Android NDK r28+ with CMake 3.18+
- LSPlt source cloned as ./LSPlt (CMakeLists.txt expects
  LSPlt/lsplt/src/main/jni), per the original CI workflow
- zygisk.hpp (ZygiskNext / Magisk Zygisk API header)
Then build with CMake for arm64-v8a and place the output at
zygisk/arm64-v8a.so inside a Magisk module zip together with module.prop,
customize.sh, service.sh and META-INF/.

Caveat: the source has no enemy-render-distance or view-distance code. If
enemies are still hard to see at range after this change, the cause is the
game lowering its own quality setting because of the spoofed low-end device,
not the Flat rule. Check codm_tex.log / codm_tex.status and try a less extreme
device profile before blaming flattgt.
