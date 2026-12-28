#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Move liberoxs to a newer LiberNT, beside the working one: a second checkout in
# build/sync/tree, with its own libernt/ and build/, that the one in use knows
# nothing of until "promote". The checklist is docs/updating.md.
#
#   tools/sync.sh look [ref]     what upstream changed since the pin (ref: a branch or commit; stable)
#   tools/sync.sh start <ref>    make the second checkout and put our patches on that commit
#   tools/sync.sh continue       after a conflict was resolved and "git am --continue" finished
#   tools/sync.sh build          build all of it there (an hour or so)
#   tools/sync.sh test [quick]   tests/check.py full (or quick) there
#   tools/sync.sh accept FILE    after a full test in which only LiberNT's own tests went back, and the owner's yes to
#                                each: FILE names them ("PROGRAM TEST why" lines). Anything not in it still stops here
#   tools/sync.sh promote        make it the one in use (builds again, then quick tests)
#   tools/sync.sh rollback       back to the one before the last promote
#   tools/sync.sh abandon        remove the second checkout
# Nothing is pushed, and no disk of Windows is touched.
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
state=$here/build/sync
tree=$state/tree
out=output-Clang-arm64-debug-liberoxs-O2
url=$(awk '$1 == "libernt" { print $2 }' "$here/UPSTREAM")
pin=$(awk '$1 == "libernt" { print $3 }' "$here/UPSTREAM")
fail() { echo "sync: $*" >&2; exit 1; }
feeds="mesa fex-arm64ec ffmpeg"	# LiberNT's own source feeds: kept at what we have, whatever the pin says

fetch() {	# the commit a ref names, fetched into libernt (objects only; its files are not touched)
	git -C "$here/libernt" fetch -q --shallow-since="$(git -C "$here/libernt" log -1 --format=%cI "$pin")" origin "$1" 2>/dev/null ||
		git -C "$here/libernt" fetch -q --depth 1 origin "$1" || fail "could not fetch $1 from $url"
	git -C "$here/libernt" rev-parse FETCH_HEAD
}
in_use() {	# is a Windows running from this checkout?
	ps -axo command | grep -F "$here/" | grep -v -F "$tree" | grep -qE '[k]start |[l]xview|[l]iberoxs\.app'
}
overlay_saved() {	# prints the changed or new files in libernt that are not a copy of one of ours
	git -C "$here/libernt" status --porcelain -uall | while read -r _ f; do
		cmp -s "$here/libernt/$f" "$here/overlay/libernt/$f" || echo "$f"
	done
}
copy_tree() {	# libernt without its build folders: clones, instant and taking no room
	mkdir -p "$2"
	for x in "$1"/* "$1"/.[!.]*; do
		case $(basename "$x") in output-*) continue ;; esac
		cp -cR "$x" "$2/"
	done
}
pristine() {	# back to upstream's files; ours are put back by "apply"
	git -C "$1" reset -q --hard
	git -C "$1" clean -qfd
	for f in $feeds; do [ -d "$1/submodules/$f" ] || fail "the feed $f is missing from $1"; done
}
build_all() {	# build_all CHECKOUT OLD_OUTPUT TESTS
	cd "$1"
	sh tools/gpu.sh
	(
		. tools/libernt-env.sh
		cd libernt
		# archives the build would otherwise download again; it checks each one's hash
		if [ -d "$2" ]; then
			# (they lie in several places: each part of the build has its own)
			(cd "$2" && find . -type f \( -name 'libernt-*.zip' -o -name '*.tar.gz' \)) | while read -r f; do
				mkdir -p "$out/$(dirname "$f")"
				[ -f "$out/$f" ] || cp "$2/$f" "$out/$f"
			done
		fi
		./configure.sh -a arm64 -DLIBEROXS=1 -DOPTIMIZE=5 -DENABLE_KERNEL_UBSAN=OFF "-DENABLE_ROSTESTS=$3" --no-feeds-update
		cd $out
		ninja -k 20 ntoskrnl liberntimg
	)
	LIBEROXS_BUILD_ONLY=1 sh tools/run-kstart.sh
}

case ${1:-} in
look)
	ref=${2:-stable}
	new=$(fetch "$ref")
	g="git -C $here/libernt"
	echo "pin $pin ($($g log -1 --format=%cs "$pin"))"
	echo "new $new ($($g log -1 --format=%cs "$new"), $ref)"
	echo "commits since the pin: $($g rev-list --count "$pin..$new" 2>/dev/null || echo unknown)"
	$g diff --shortstat "$pin" "$new"
	ours=$(cat "$here"/patches/libernt/*.patch | sed -n 's|^diff --git a/\(.*\) b/.*|\1|p' | sort -u)
	echo
	echo "files our patches change that upstream changed too (read upstream's commits for these):"
	$g diff --name-only "$pin" "$new" -- $ours | sed 's/^/  /'
	echo "new upstream files where we have our own (ours would overwrite them):"
	(cd "$here/overlay/libernt" && find . -type f ! -name .keep | sed 's|^\./||') | while read -r f; do
		if $g cat-file -e "$new:$f" 2>/dev/null; then echo "  $f"; fi
	done
	echo "things the host depends on (kernel layouts, memory, system calls):"
	$g diff --stat "$pin" "$new" -- sdk/include/asm ntos/ke/arm64 ntos/mm sdk/include/ndk ntos/include/internal/arm64 | tail -1
	echo "what the build downloads, or takes from feeds (a changed version is a download: ask first):"
	$g diff --stat "$pin" "$new" -- configure.sh feeds.conf.default 'submodules/*.cmake' 'submodules/lxgpu' | sed 's/^/  /'
	;;
start)
	ref=${2:?usage: tools/sync.sh start <ref>}
	[ ! -e "$tree" ] || fail "there is a second checkout already; finish with it, or tools/sync.sh abandon"
	[ -z "$(git -C "$here" status --porcelain)" ] || fail "commit or put away the changes in $here first"
	lost=$(overlay_saved)
	[ -z "$lost" ] || fail "libernt has changes that are not in overlay/ or patches/: $lost"
	new=$(fetch "$ref")
	[ "$new" != "$pin" ] || fail "that is the pin already"
	mkdir -p "$state"
	branch=sync/$(date +%Y%m%d-%H%M)
	git -C "$here" worktree add -q -b "$branch" "$tree"
	echo "$branch" > "$state/branch"
	copy_tree "$here/libernt" "$tree/libernt"
	mkdir -p "$tree/build"
	cp -cR "$here/build/pyenv" "$tree/build/"
	pristine "$tree/libernt"
	sed "s|^libernt .*|libernt $url $new|" "$tree/UPSTREAM" > "$tree/UPSTREAM.new"
	mv "$tree/UPSTREAM.new" "$tree/UPSTREAM"
	echo "$new" > "$state/new"
	sh "$tree/tools/upstream.sh" apply
	"$0" continue
	;;
continue)
	[ -d "$tree" ] || fail "no second checkout"
	[ ! -d "$tree/libernt/.git/rebase-apply" ] || fail "git am is not finished in $tree/libernt"
	git -C "$tree/libernt" log --format=%s "$(cat "$state/new")..liberoxs" | grep -q '^liberoxs overlay' || sh "$tree/tools/upstream.sh" overlay
	sh "$tree/tools/upstream.sh" save
	git -C "$tree" add UPSTREAM patches overlay
	git -C "$tree" diff --cached --quiet ||
		git -C "$tree" commit -q -m "LiberNT $(cut -c1-10 "$state/new"): pin moved, patches re-applied"
	sh "$tree/tools/upstream.sh" status
	echo "next: tools/sync.sh build"
	;;
build)
	[ -d "$tree" ] || fail "no second checkout"
	rm -f "${state:?}/built" "${state:?}/passed"
	start=$(date +%s)
	# in a shell of its own, so that "set -e" holds inside it
	set +e
	(set -e; build_all "$tree" "$here/libernt/$out" TRUE) > "$state/build.log" 2>&1
	code=$?
	set -e
	[ $code = 0 ] || { grep -E -A3 "error:|^FAILED|^sync:|Error" "$state/build.log" | head -40; fail "build failed: $state/build.log"; }
	git -C "$tree" rev-parse HEAD > "$state/built"
	echo "built in $((($(date +%s) - start) / 60)) minutes; next: tools/sync.sh test"
	;;
test)
	[ "$(cat "$state/built" 2>/dev/null)" = "$(git -C "$tree" rev-parse HEAD)" ] || fail "build it first"
	rm -f "${state:?}/passed"
	{ (cd "$tree" && python3 tests/check.py "${2:-full}") || echo "NOT PASSED"; } 2>&1 | tee "$state/test.log"
	! grep -q '^NOT PASSED$' "$state/test.log" || fail "tests failed; see above and $tree/build/tests/"
	[ "${2:-full}" != full ] || git -C "$tree" rev-parse HEAD > "$state/passed"
	;;
accept)
	list=$2; log=$tree/build/tests/libernt-compare.log
	[ -s "$list" ] || fail "accept needs the list of tests, one \"PROGRAM TEST why\" on a line"
	[ "$(cat "$state/built" 2>/dev/null)" = "$(git -C "$tree" rev-parse HEAD)" ] && [ -z "$(git -C "$tree" status --porcelain)" ] || fail "what is there is not what was tested"
	[ "$(grep '^FAILED: ' "$state/test.log")" = "FAILED: libernt-compare" ] && [ "$state/test.log" -nt "$state/built" ] && [ "$log" -nt "$state/built" ] ||
		fail "only a full test in which nothing but libernt-compare failed can be accepted"
	back=$(sed -n '/^REGRESSIONS/,/^[^ ]/{/^  /p;}' "$log" | awk '{ print $1, $2 }')
	[ -n "$back" ] || fail "no tests that went back in $log"
	new=$(echo "$back" | while read -r m t; do awk -v m="$m" -v t="$t" '$1 == m && $2 == t && NF > 2 { f = 1 } END { exit !f }' "$list" || echo "$m $t"; done)
	[ -z "$new" ] || fail "not in $list: $new"
	cp "$list" "$state/accepted"
	git -C "$tree" rev-parse HEAD > "$state/passed"
	echo "accepted: $(echo "$back" | wc -l | tr -d ' ') tests; next: tools/sync.sh promote"
	;;
promote)
	passed=$(cat "$state/passed" 2>/dev/null)
	{ [ -n "$passed" ] && git -C "$tree" diff --quiet "$passed" HEAD -- . ':!docs'; } || fail "the full tests have not passed on what is there"
	# before anything is moved: would the two histories go together?
	git -C "$here" merge-tree --write-tree HEAD "$(cat "$state/branch")" >/dev/null ||
		fail "merging $(cat "$state/branch") would conflict; bring the files in $tree to what this checkout has, and commit there"
	[ -z "$(git -C "$here" status --porcelain)" ] || fail "commit or put away the changes in $here first"
	! in_use || fail "Windows is running from $here; close it first"
	lost=$(overlay_saved)
	[ -z "$lost" ] || fail "libernt has changes that are not in overlay/ or patches/: $lost"
	old=$state/previous
	[ ! -e "$old" ] || mv "$old" "$state/older-$(date +%Y%m%d-%H%M%S)"
	mkdir -p "$old"
	git -C "$here" rev-parse HEAD > "$old/commit"
	# set aside, not removed: "rollback" puts these back and builds nothing
	mv "$here/libernt" "$old/libernt"
	for x in gpu kstart ntoskrnl-liberoxs.syms; do [ ! -e "$here/build/$x" ] || mv "$here/build/$x" "$old/$x"; done
	copy_tree "$old/libernt" "$here/libernt"
	pristine "$here/libernt"
	git -C "$here" merge -q --no-ff -m "LiberNT $(cut -c1-10 "$state/new")" "$(cat "$state/branch")"
	sh "$here/tools/upstream.sh" apply
	set +e
	(set -e; build_all "$here" "$old/libernt/$out" FALSE) > "$state/promote.log" 2>&1
	code=$?
	set -e
	[ $code = 0 ] || fail "build failed ($state/promote.log); tools/sync.sh rollback"
	(cd "$here" && python3 tests/check.py quick) || fail "tests failed; tools/sync.sh rollback"
	echo "promoted. Each Windows disk takes the new files with: tools/liberoxs [--env NAME] --update"
	;;
rollback)
	old=$state/previous
	[ -d "$old/libernt" ] || fail "there is nothing to go back to"
	! in_use || fail "Windows is running from $here; close it first"
	[ -z "$(git -C "$here" status --porcelain)" ] || fail "commit or put away the changes in $here first"
	if [ "$(git -C "$here" rev-parse HEAD)" != "$(cat "$old/commit")" ]; then
		git -C "$here" revert --no-edit -m 1 "$(git -C "$here" log --merges --format=%H -1 --grep='^LiberNT ')"
	fi
	mv "$here/libernt" "$state/failed-libernt-$(date +%Y%m%d-%H%M%S)"
	mv "$old/libernt" "$here/libernt"
	for x in gpu kstart ntoskrnl-liberoxs.syms; do
		[ -e "$old/$x" ] || continue
		[ ! -e "$here/build/$x" ] || mv "$here/build/$x" "$state/failed-$x-$(date +%Y%m%d-%H%M%S)"
		mv "$old/$x" "$here/build/$x"
	done
	mv "$old" "$state/rolled-back-$(date +%Y%m%d-%H%M%S)"
	echo "back. A disk updated since then has its copy from before as DISK.before-update."
	echo "What was set aside in $state can be deleted once all is well."
	;;
abandon)
	[ -d "$tree" ] || exit 0
	git -C "$here" worktree remove --force "${tree:?}"
	rm -f "${state:?}/built" "${state:?}/passed" "${state:?}/new"
	echo "removed; the branch $(cat "$state/branch") is kept"
	;;
*)
	sed -n 3,19p "$0"
	exit 1
	;;
esac
