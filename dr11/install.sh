# Run as root:  su -c 'sh /sdcard/Download/dr11/install.sh'
# Makes the game's own libvulkan.so load libdr11.so instead of the system loader.
set -e
HERE=$(dirname "$0")
P=$(ls /data/app/*/com.libertyrecomp-*/lib/arm64/libvulkan.so)
L=$(dirname "$P")
OLD=/system/lib64/libvulkan.so
am force-stop com.libertyrecomp
[ -f "$P.orig" ] || cp -p "$P" "$P.orig"
cp -p "$P.orig" "$P"
OFFSETS=$(grep -abo "$OLD" "$P" | cut -d: -f1)
[ -n "$OFFSETS" ] || { echo "Did not find the loader path in the app. Nothing changed."; exit 1; }
cp -p "$P.orig" "$L/libdr11.so"
cat "$HERE/libdr11.so" > "$L/libdr11.so"
for o in $OFFSETS; do
  # "libdr11.so" padded with zeros to the 26 bytes of the old path
  printf 'libdr11.so\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000\000' |
    dd of="$P" bs=1 seek="$o" conv=notrunc 2>/dev/null
done
if grep -q "$OLD" "$P"; then
  cp -p "$P.orig" "$P"; echo "Patching failed, original restored."; exit 1
fi
echo "Installed. In the launcher, choose the SYSTEM driver, then Play (Debug Log)."
