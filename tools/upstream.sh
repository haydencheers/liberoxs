#!/bin/sh
# Keep the LiberNT fork: a clone at the commit pinned in UPSTREAM, liberoxs's
# patches (patches/libernt/*.patch, small hooks in upstream files) applied on
# a local branch, and liberoxs's own new files (overlay/libernt/) copied in.
#
#   tools/upstream.sh status          pin, branch, how much upstream code is changed
#   tools/upstream.sh fetch           clone or fetch LiberNT; check out the pin
#   tools/upstream.sh apply           fresh branch "liberoxs" at the pin + patches + overlay
#   tools/upstream.sh save            write the branch's commits back as patches/libernt/
#   tools/upstream.sh bump <commit>   move the pin, re-apply; stops at the first conflict
#
# Nothing is ever pushed. Plan F.1 describes the update procedure.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
L=$here/libernt
P=$here/patches/libernt
OV=$here/overlay/libernt
url=$(awk '$1 == "libernt" { print $2 }' "$here/UPSTREAM")
pin=$(awk '$1 == "libernt" { print $3 }' "$here/UPSTREAM")

cmd=${1:-status}
case $cmd in
fetch)
	if [ ! -d "$L/.git" ]; then
		git clone --no-checkout "$url" "$L"
	fi
	git -C "$L" cat-file -e "$pin^{commit}" 2>/dev/null || git -C "$L" fetch --depth 1 origin "$pin"
	git -C "$L" checkout -q --detach "$pin"
	echo "libernt at $pin"
	;;
apply)
	if [ -n "$(git -C "$L" status --porcelain --untracked-files=no)" ]; then
		echo "libernt has uncommitted changes; save or discard them first" >&2
		exit 1
	fi
	git -C "$L" checkout -q -B liberoxs "$pin"
	n=0
	for p in "$P"/*.patch; do
		[ -e "$p" ] || break
		git -C "$L" am -q --3way "$p" || { echo "conflict in $(basename "$p"); resolve in libernt/ (git am --continue), then tools/upstream.sh save" >&2; exit 1; }
		n=$((n + 1))
	done
	if [ -n "$(find "$OV" -type f ! -name .keep 2>/dev/null)" ]; then
		rsync -a --exclude=.keep "$OV"/ "$L"/
		git -C "$L" add -A
		git -C "$L" -c user.name=liberoxs -c user.email=liberoxs@localhost commit -q -m "liberoxs overlay (new files, from overlay/libernt)" || true
	fi
	echo "branch liberoxs: pin + $n patches + overlay"
	;;
save)
	rm -f "$P"/*.patch
	# patches are the commits after the pin, except the overlay commit
	git -C "$L" log --reverse --format='%H %s' "$pin"..liberoxs | while read -r h s; do
		case $s in "liberoxs overlay"*) continue ;; esac
		git -C "$L" format-patch -q -1 --zero-commit --no-signature -o "$P" "$h"
	done
	n=$(ls "$P"/*.patch 2>/dev/null | wc -l | tr -d ' ')
	# number them in order
	i=1
	for p in $(ls "$P"/*.patch 2>/dev/null); do
		mv "$p" "$P/$(printf %04d $i)-$(basename "$p" | sed 's/^[0-9]*-//')"
		i=$((i + 1))
	done
	echo "saved $n patches to patches/libernt/"
	;;
bump)
	new=${2:?usage: tools/upstream.sh bump <commit>}
	git -C "$L" fetch --depth 1 origin "$new"
	full=$(git -C "$L" rev-parse "$new^{commit}")
	sed -i '' "s/^libernt .*/libernt $(echo "$url" | sed 's/[\/&]/\\&/g') $full/" "$here/UPSTREAM"
	pin=$full
	echo "pin moved to $full; re-applying"
	"$0" apply
	;;
status)
	echo "pin:      $pin"
	echo "checkout: $(git -C "$L" rev-parse HEAD 2>/dev/null || echo none) ($(git -C "$L" rev-parse --abbrev-ref HEAD 2>/dev/null))"
	echo "patches:  $(ls "$P"/*.patch 2>/dev/null | wc -l | tr -d ' ')"
	echo "overlay:  $(find "$OV" -type f ! -name .keep 2>/dev/null | wc -l | tr -d ' ') files"
	if [ -d "$L/.git" ] && git -C "$L" rev-parse -q --verify liberoxs >/dev/null; then
		echo "upstream files changed by the patches (the number to keep small):"
		ov=$(git -C "$L" log --format=%H --grep='^liberoxs overlay' -1 "$pin"..liberoxs)
		if [ -n "$ov" ]; then end="$ov~1"; else end=liberoxs; fi
		git -C "$L" diff --shortstat "$pin" "$end"
	fi
	;;
*)
	sed -n 2,12p "$0"
	exit 1
	;;
esac
