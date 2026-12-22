How to finish the v2 module

The source tree here has everything that belongs to the module. It is missing
two build dependencies (LSPlt and zygisk.hpp), so it cannot be turned into a
flashable zip on this phone. The cheapest way to build it is GitHub Actions,
which is free and already has the NDK.

Steps

1. Create a GitHub account if you don't have one.
2. Make a new public repository.
3. Upload every file from this folder into the repo root, including the hidden
   .github folder. On the GitHub web page: Add file > Upload files, then drag
   the whole folder contents in. Keep this layout:
     main.cpp
     CMakeLists.txt
     module.prop
     customize.sh
     service.sh
     META-INF/com/google/android/update-binary
     META-INF/com/google/android/updater-script
     .github/workflows/build.yml
4. Commit the files.
5. Open the Actions tab of the repo, allow workflows if asked, select
   "Build CODM Box Loot v2" on the left, then click "Run workflow".
6. Wait for the green check. Download "CODMxROBLOX-v2" from the run page.
   It is a zip containing CODMxROBLOX-v2.zip; extract that inner zip.
7. Install CODMxROBLOX-v2.zip in Magisk / KernelSU / APatch, reboot, enable
   Zygisk, make sure CODM is not on the DenyList, then open CODM.

What the workflow does

- clones LSPosed/LSPlt into ./LSPlt (that is the path CMakeLists.txt expects)
- downloads the public zygisk.hpp from topjohnwu/zygisk-module-sample
- builds arm64-v8a with NDK r28
- puts libcodm_tex.so at zygisk/arm64-v8a.so in the module zip

If the build fails

Read the red step in the Actions log. The usual causes are a wrong file layout
(workflow not in .github/workflows/) or the hidden .github folder not being
uploaded. Do not change main.cpp unless you know C++.

Tuning after install

The v2 change is flattgt=128. To try a different value, edit
/data/data/com.garena.game.codm/files/flattgt.txt on the phone:
  8   = old v1.3 look, enemies blend into flat terrain at range
  128 = v2 default, enemies stay readable at range
  256 = most detail, weakest flat look
No rebuild needed for this file.
