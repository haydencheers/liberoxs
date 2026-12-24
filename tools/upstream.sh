#!/bin/sh
# Keep the LiberNT fork: a clone at the commit pinned in UPSTREAM, liberoxs's
# patches (patches/libernt/*.patch, small hooks in upstream files) applied on
# a local branch, and liberoxs's own new files (overlay/libernt/) copied in.
#
#   tools/upstream.sh status          pin, branch, how much upstream code is changed
#   tools/upstream.sh fetch           clone or fetch LiberNT; check out the pin
#   tools/upstream.sh apply           fresh branch "liberoxs" at the pin + patches + overlay
#   tools/upstream.sh overlay         copy overlay/libernt/ in again, as a commit
#   tools/upstream.sh save            write the branch's commits back as patches/libernt/
#
# Moving to a newer LiberNT is tools/sync.sh (docs/updating.md). Nothing is ever pushed.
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
	if ! git -C "$L" -c user.name=liberoxs -c user.email=liberoxs@localhost am -q --3way "$P"/*.patch; then
		echo "conflict: resolve it in $L, then 'git am --continue' there (the rest of the series follows)," >&2
		echo "then tools/upstream.sh overlay and tools/upstream.sh save" >&2
		exit 1
	fi
	"$0" overlay
	;;
overlay)
	rsync -a --exclude=.keep "$OV"/ "$L"/
	find "$OV" -type f ! -name .keep | sed "s|^$OV/||" | git -C "$L" add -f --pathspec-from-file=-
	git -C "$L" diff --cached --quiet ||
		git -C "$L" -c user.name=liberoxs -c user.email=liberoxs@localhost commit -q -m "liberoxs overlay (new files, from overlay/libernt)"
	echo "branch liberoxs: pin + $(ls "$P"/*.patch | wc -l | tr -d ' ') patches + overlay"
	;;
save)
	# written aside first: a failure must not lose the patches there are
	new=$(mktemp -d "${TMPDIR:-/tmp}/lxpatches.XXXXXX")
	i=0
	for h in $(git -C "$L" log --reverse --format=%H "$pin"..liberoxs); do
		case $(git -C "$L" log -1 --format=%s "$h") in "liberoxs overlay"*) continue ;; esac
		i=$((i + 1))
		git -C "$L" format-patch -q -1 --zero-commit --no-signature --start-number "$i" -o "$new" "$h"
	done
	[ $i -gt 0 ] || { echo "no patches between the pin and the branch; nothing saved" >&2; exit 1; }
	rm -f "${P:?}"/*.patch
	mv "$new"/*.patch "$P"/
	rmdir "$new"
	echo "saved $i patches to patches/libernt/"
	;;
status)
	echo "pin:      $pin"
	echo "checkout: $(git -C "$L" rev-parse HEAD 2>/dev/null || echo none) ($(git -C "$L" rev-parse --abbrev-ref HEAD 2>/dev/null))"
	echo "overlay:  $(find "$OV" -type f ! -name .keep 2>/dev/null | wc -l | tr -d ' ') files of our own"
	echo "patches:  $(ls "$P"/*.patch 2>/dev/null | wc -l | tr -d ' '), changing $(cat "$P"/*.patch | sed -n 's|^diff --git a/\(.*\) b/.*|\1|p' | sort -u | wc -l | tr -d ' ') upstream files (to be kept small)"
	cat "$P"/*.patch | git apply --numstat - 2>/dev/null | awk '{ a += $1; d += $2 } END { printf "          %d lines added, %d removed\n", a, d }'
	;;
*)
	sed -n 2,13p "$0"
	exit 1
	;;
esac
