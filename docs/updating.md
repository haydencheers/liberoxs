# Keeping up with LiberNT

For an AI session to follow, from nothing. liberoxs keeps LiberNT as close to
upstream as it can: a pinned commit (`UPSTREAM`), small changes to upstream
files (`patches/libernt/`) and files of its own (`overlay/libernt/`). An update
moves the pin and puts the patches on again, in a second checkout
(`build/sync/tree`), so the Windows in use is not touched until the end.

## Rules

- Nothing is reported or sent upstream, and no reports are drafted. A bug found
  there goes into [upstream-bugs.md](upstream-bugs.md) and the owner is told.
- A download other than LiberNT's source with `git` needs the owner's yes first.
  The build reuses the archives of the last build; a new version of one is a
  download (`look` shows changes under `submodules/`). After a build,
  `grep -c Downloading build/sync/build.log` should be 0.
- No disk of Windows is touched. The owner runs `tools/liberoxs --update`. After
  a promote, a disk from before is turned away until it has been updated.
- liberoxs has stopped the whole Mac before (upstream-bugs.md, entries 1 and 2):
  ask the owner to save their work before testing, and do not leave a change to
  executable mappings or to restarting untested by hand.

## Steps

You need about 40 GB free, mains power and a Mac that stays awake
(`caffeinate -i`).

1. Read [tests.md](tests.md), [upstream-bugs.md](upstream-bugs.md) and this.
2. `tools/sync.sh look` (upstream's `stable` branch; `look master` for the
   newest). Take `stable` if it moved in the last two weeks, else a commit of
   `master` at least a day old. Read upstream's commits for each patched file
   listed (`git -C libernt log -p <pin>..<new> -- <file>`). If upstream fixed
   something in upstream-bugs.md, plan to drop our patch for it.
3. `tools/sync.sh start <branch or commit>`. On a conflict: in
   `build/sync/tree/libernt`, understand both sides, fix, `git add`,
   `git am --continue`, then `tools/sync.sh continue`. Never skip a patch without
   saying why in the commit.
4. `tools/sync.sh build`. Fix compile errors on our side: in a patch or the
   overlay, not by editing upstream files outside one. After fixing in
   `build/sync/tree`, commit there (and `sh tools/upstream.sh save` if the fix is
   in `libernt`).
5. `tools/sync.sh test` (about an hour). Every part must pass. A test that newly
   fails gets fixed, or is shown to fail on plain LiberNT too and is noted in
   [tests.md](tests.md). If it cannot be fixed now: stop, leave things as they
   are, tell the owner. If they say yes to each of the tests that went back:
   `tools/sync.sh accept FILE`, with a line `PROGRAM TEST why` for each. It stops at any test not in FILE.
6. `tools/sync.sh promote`. It builds once more in the main checkout and runs the
   quick tests. If they fail: `tools/sync.sh rollback`.
7. In the new checkout: `tests/libernt/run.py accept` from the passing full run's
   `build/sync/tree/build/tests/libernt.tsv`, update tests.md and the log below,
   commit. Then `tools/sync.sh abandon`.
8. Tell the owner in plain words: what was taken, patches changed or dropped, how
   many upstream files we change now (`tools/upstream.sh status`), what fails,
   and the command for their disks: `tools/liberoxs --update` (and
   `--env NAME --update` for each environment), with Windows shut down. It keeps
   one copy, `disk.img.before-update`, replacing the one there: ask first.

## When

Every two weeks or so. Upstream gains more than a hundred commits a day, so a
long gap makes conflicts much harder.

## Not covered

- The long-run test's Firefox part: `tests/soak/soak.py --web DISK` wants a disk that has
  Firefox and logs on by itself; none is made by a script.
- LiberNT's source feeds (Mesa, FEX, FFmpeg) are kept at what we have. Moving
  them is a separate piece of work; `gpu/venus` changes Mesa and would need
  checking.
- A changed kernel layout that the host copies (`host/ktrap.c`) would compile
  and then misbehave; the tests are what catches it.

## Log

| Date | From | To | Notes |
|---|---|---|---|
| 25 Dec 2026 | `e2499530df` | `630b088994` (`stable`) | Switched over, with the owner's yes. 3902 of 4113 pass, no regressions after patches 0060 and 0061 (two upstream commits taken out, [upstream-bugs.md](upstream-bugs.md)); `ucrtbase` `float_legacy` is a new upstream test that fails. The quick tests passed again after `promote`, and an old disk updated and started |
| 28 Dec 2026 | `630b088994` | `5420fca27a` | Switched over, with the owner's yes. 1,119 commits. 4333 of 4500 pass; 12 accepted by name with `tools/sync.sh accept` ([tests.md](tests.md)). The revert of the CRT floating-point change dropped; 0063 (our graphics drivers stay in front) and 0064 (Direct3D 11 and 12 windows) new; 64 patches, 144 upstream files. Three new archives downloaded, with a yes: `libernt-basicrender-26.2.2-1` for `arm64`, `i386` and `amd64`. The quick tests passed again after `promote` |
