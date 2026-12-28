#!/bin/bash
# Integration test: needs root, loop devices and btrfs. Run it in a VM or CI only,
# because it temporarily changes /etc/fstab.
set -u
BIN=$(realpath "${1:-./inodebox}")
BOX=/var/lib/inodebox
if [ "$(id -u)" != 0 ]; then echo "Please run as root."; exit 1; fi
if [ -e "$BOX" ] || grep -q x-inodebox /etc/fstab; then echo "There is already a box here, test aborted."; exit 1; fi

T=$(mktemp -d /srv/inodebox-test.XXXXXX)
cp /etc/fstab "$T.fstab"
cleanup() {
    cd /
    awk -v t="$T/" 'index($5, t) == 1 { print $5 }' /proc/self/mountinfo | while read -r m; do umount "$(printf '%b' "$m")"; done
    mountpoint -q $BOX/mnt && umount $BOX/mnt
    cat "$T.fstab" > /etc/fstab
    # clean up only if nothing is mounted any more
    if ! grep -qE "$T/|$BOX/mnt" /proc/self/mountinfo; then rm -rf --one-file-system "$T" "$T.fstab" $BOX; fi
}
trap cleanup EXIT

failed=0
check() { if [ "$1" = 0 ]; then echo "ok   $2"; else echo "FAIL $2"; failed=1; [ -z "${GITHUB_ACTIONS:-}" ] || echo "::error::$2"; fi; }
ok()    { local name=$1; shift; "$@" >"$T/log" 2>&1; local rc=$?; check $rc "$name"; [ $rc = 0 ] || cat "$T/log"; }
fails() { local name=$1; shift; "$@" >"$T/log" 2>&1; [ $? = 1 ]; check $? "$name"; }
sums()  { (cd "$1" && find . -printf '%P %m %U %G %l %y %Ts\n' | sort && find . -type f -print0 | sort -z | xargs -0 sha1sum) | sha1sum; }
inodes() { find "$1" -printf "%i\n" | sort -u | wc -l; }
same()  { [ "$(sums "$2")" = "$3" ]; check $? "$1"; }

A="$T/shop/vendor"; B="$T/my äpp/a_b vendor"
mkdir -p "$A" "$B"
for i in $(seq 40); do
    mkdir "$A/p$i"
    for j in $(seq 50); do echo "File $i/$j" > "$A/p$i/$j.php"; done
done
ln "$A/p1/1.php" "$A/hardlink"; ln -s p1/2.php "$A/symlink"; chmod 640 "$A/p2/1.php"; chown 33:33 "$A/p3"
cp -a "$A/." "$B/"; touch "$B/"$'broken\xff name'
SA=$(sums "$A"); SB=$(sums "$B")

changelog=$(dirname "$0")/../debian/changelog
[ "$("$BIN" --version)" = "inodebox $(sed -n '1s/.*(\(.*\)).*/\1/p' "$changelog")" ]; check $? "version matches debian/changelog"
[ "$("$BIN" -v)" = "$("$BIN" --version)" ]; check $? "-v equals --version"
ok    "suggest without a box"             "$BIN" suggest "$A"
"$BIN" suggest "$A" | grep -q "init 2G"; check $? "smallest suggestion is 2G"
ok    "help for a command"           "$BIN" add --help
fails "unknown command is refused"   "$BIN" unknown
fails "box too small is refused"      "$BIN" init 100M
fails "status without a box"              "$BIN" status
ok    "init"                         "$BIN" init 256M
fails "second init is refused"       "$BIN" init 256M
fails "system directory is refused"       "$BIN" add /etc
ok    "add"                          "$BIN" add "$A" "$B"
same  "same content after add"       "$A" "$SA"
same  "same content (special characters)" "$B" "$SB"
[ "$(stat -c %h "$A/hardlink")" = 2 ]; check $? "hard links are kept"
[ "$(find "$T" -xdev | wc -l)" -lt 12 ]; check $? "inodes are freed on the host"
LC_ALL=C "$BIN" status | grep -qE "^Saved: +$(( $(inodes "$A") + $(inodes "$B") - 2 - 3 )) inodes$"; check $? "status shows the saved inodes"
# Without root: same numbers, unless directories are unreadable
chmod 755 "$T"; cp "$BIN" "$T/inodebox"; chmod 755 "$T/inodebox"
user() { LC_ALL=C setpriv --reuid=65534 --regid=65534 --clear-groups "$T/inodebox" "$@"; }
ok    "status without root"          user status
# The inodes of the host change all the time on a busy system
[ "$(user status 2>&1 | head -5 | grep -v "^Host inodes")" = "$(LC_ALL=C "$BIN" status | grep -v "^Host inodes")" ]; check $? "same numbers without root"
fails "add without root is refused"  user add "$A"
chmod 700 "$A/p5"
user status 2>&1 | grep -q "^Saved: *at least"; check $? "unreadable directories are reported"
chmod 755 "$A/p5"
ok    "add can be repeated"         "$BIN" add "$A"
fails "add on the parent directory is refused" "$BIN" add "$T/shop"
ok    "grow"                         "$BIN" grow +256M
umount "$A" "$B" $BOX/mnt; mount -a
same  "same content after mount -a"  "$A" "$SA"
sleep 5 < "$A/p1/1.php" & sleeper=$!
fails "remove while in use is refused" "$BIN" remove "$A"
kill $sleeper; wait $sleeper 2>/dev/null
cd "$T/shop"; ok "remove with a relative path" "$BIN" remove vendor; cd /
same  "same content after remove"    "$A" "$SA"

# Helpers such as rsync may outlive a killed inodebox and hold the lock until they are done
killed() { timeout -s KILL "$@" >/dev/null 2>&1; flock -w 30 /run/inodebox.lock true; }
for t in 0.02 0.05 0.08 0.12 0.16 0.2 0.3; do
    killed $t "$BIN" add "$A"
    ok   "add after a kill ($t s)" "$BIN" add "$A"
    same "same content" "$A" "$SA"
    killed $t "$BIN" remove "$A"
    if grep -qF "$A " /etc/fstab && ! mountpoint -q "$A"; then mount "$A"; fi
    if grep -qF "$A " /etc/fstab || [ -n "$(ls $BOX/mnt/state)" ]; then ok "remove after a kill ($t s)" "$BIN" remove "$A"; fi
    same "same content" "$A" "$SA"
done 2>/dev/null
"$BIN" add "$A" >/dev/null; name=$(ls $BOX/mnt/data | grep shop_vendor)
umount "$A"; sed -i "\\#$A #d" /etc/fstab; touch "$BOX/mnt/state/remove-$name"
ok    "interrupted remove is finished"     "$BIN" remove "$A"
same  "same content"                       "$A" "$SA"
touch "$BOX/mnt/state/remove-$name"
ok    "left over marker is cleaned up"     "$BIN" remove "$A"
fails "remove outside the box is refused"  "$BIN" remove "$A"
# add was interrupted between the copy and the mount, then the original was changed. A reboot may mount the box.
for remount in true "mount $A"; do
    "$BIN" add "$A" >/dev/null; umount "$A"; echo new > "$A/late.php"; touch "$BOX/mnt/state/add-$name"; $remount
    ok    "interrupted add is finished"        "$BIN" add "$A"
    mountpoint -q "$A" && [ "$(cat "$A/late.php")" = new ]; check $? "late changes are kept"
    rm "$A/late.php"
    ok    "remove after an interrupted add"    "$BIN" remove "$A"
    [ "$(find "$A" | wc -l)" = 2043 ]; check $? "all files are back"
done
ok    "second directory moved back"        "$BIN" remove "$B"
same  "same content (special characters)" "$B" "$SB"
[ -z "$(ls -A $BOX/mnt/data $BOX/mnt/state | grep -v ':$')" ]; check $? "box is empty"
[ $failed = 0 ] && echo "All tests passed."
exit $failed
