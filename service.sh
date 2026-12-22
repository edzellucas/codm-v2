#!/system/bin/sh
# v1.2 - fresh state on every boot.
#
# This cannot run from post-fs-data: /data/data lives on credential-encrypted
# storage, which is locked until the first unlock. post-fs-data would either see
# no CODM folder or a stale one, so the clean runs from late_start service mode
# and waits (max 5 min) for CODM's data dir to appear.
#
# If CODM is already running, do nothing: unlinking an open log would make the
# session write to an unlinked file and silently lose its log.
FILES=/data/data/com.garena.game.codm/files
CACHE=/data/data/com.garena.game.codm/cache
EXT=/sdcard/Android/data/com.garena.game.codm/cache

i=0
while [ ! -d "$FILES" ] && [ "$i" -lt 150 ]; do
    sleep 2
    i=$((i + 1))
done
[ -d "$FILES" ] || exit 0
pidof com.garena.game.codm >/dev/null 2>&1 && exit 0

# v2: keep big-atlas LODs detailed so enemy models stay visible at normal range.
# flattgt.txt is a hidden knob the native code reads but does not rewrite.
# 0 = use Flat strength, 8 = old v1.3 value (enemies vanish at range), 128 = v2 default, 256 = max detail.
printf '128\n' > "$FILES/flattgt.txt" 2>/dev/null
chmod 666 "$FILES/flattgt.txt" 2>/dev/null
chcon --reference="$FILES" "$FILES/flattgt.txt" 2>/dev/null

# Module log and the status snapshot are cleared on each boot.
rm -f "$FILES/codm_tex.log" "$FILES/codm_tex.status"

# CODM disposable caches: internal cache (WebView/http/sentry), the SDK logs and
# the network resource cache. UnityShaderCache is deliberately kept because
# deleting it forces a shader recompile and a stuttery first match.
if [ -d "$CACHE" ]; then
    rm -rf "$CACHE"/* 2>/dev/null
fi
rm -rf "$EXT/Cache/Cache/Log"/* 2>/dev/null
rm -rf "$EXT/GCloudSDKLog"/* 2>/dev/null
rm -rf "$EXT/Cache/Cache/NetworkResources"/* 2>/dev/null

exit 0
