# Run as root:  su -c 'sh /sdcard/Download/dr11/uninstall.sh'
set -e
P=$(ls /data/app/*/com.libertyrecomp-*/lib/arm64/libvulkan.so)
am force-stop com.libertyrecomp
[ -f "$P.orig" ] || { echo "Nothing to undo."; exit 0; }
cp -p "$P.orig" "$P"
rm "$P.orig" "$(dirname "$P")/libdr11.so"
echo "Original app library restored."
