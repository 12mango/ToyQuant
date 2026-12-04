#!/bin/bash
# Sync the tree to the rclone remote a reviewer reads, and check what landed there.
#
# The reviewer's folder is a Google Drive remote behind rclone, not a mounted drive letter: no mount to keep
# alive, no powershell.exe, no wslpath. The bundle is written here (`out/export`), uploaded with `rclone copy
# --checksum`, and then checked three ways -- rclone's own hash comparison against Google Drive's MD5, each
# file's size beside the local one, and the remote `manifest.txt`'s commit against HEAD. A copy nobody
# checked is what the 2026-11-03 snapshot was: four files on a drive that had silently stopped being written.
#
# The destination is read from `.drive-target` (git-ignored, one line) or `$TOYQUANT_DRIVE_DIR`. A value with
# a colon and no drive letter is an rclone remote (`gdrive:AI_Code_Sync`); anything else is a local directory
# and takes `bundle.py --sync`'s own copy path, which is what a POSIX host or a test uses. A missing
# destination is an error that names it -- never a silent skip.
set -u
cd "$(dirname "$0")/../.." || exit 1

TARGET_FILE=".drive-target"
DEST="${TOYQUANT_DRIVE_DIR:-}"
if [ -z "$DEST" ] && [ -f "$TARGET_FILE" ]; then
    DEST="$(sed -n 's/^[[:space:]]*//; s/[[:space:]]*$//; /^#/d; /^$/d; p; q' "$TARGET_FILE")"
fi
if [ -z "$DEST" ]; then
    echo "no destination: write it to $TARGET_FILE (one line, e.g. gdrive:AI_Code_Sync) or set TOYQUANT_DRIVE_DIR" >&2
    exit 1
fi

# The bundle: emitted and checked locally first, so a tree that cannot be bundled never reaches the remote.
# `since` is the commit the reviewer already has; `bundle.py` falls back to this host's last bundle when it is
# empty, which is the right base for a local directory and the wrong one for a remote (two checkouts, or two
# `TQ_OUT_DIR`s, have two last bundles -- the rclone branch reads the base off the remote instead).
emit() {
    local out=$1 since=${2:-}
    if [ -n "$since" ]; then
        python3 tools/export/bundle.py --sync --out "$out" --since "$since" || exit 1
    elif [ -n "${TOYQUANT_SINCE:-}" ]; then
        python3 tools/export/bundle.py --sync --out "$out" --since "$TOYQUANT_SINCE" || exit 1
    else
        python3 tools/export/bundle.py --sync --out "$out" || exit 1
    fi
}

case "$DEST" in
    [A-Za-z]:[\\/]*)
        # A Windows path is what this script used to take. It needs the drive mounted or powershell.exe, and
        # naming it here is better than a failure three lines later that reads like a network one.
        echo "$DEST is a Windows path; this host syncs through rclone -- name the remote instead (e.g." \
             "gdrive:AI_Code_Sync)" >&2
        exit 1
        ;;
    *:*)
        command -v rclone >/dev/null 2>&1 || {
            echo "$DEST needs rclone, which is not installed" >&2; exit 1; }
        ;;
    *)
        # A local directory: bundle.py writes the four files there and checks them, which is the whole job.
        emit "$DEST"
        exit $?
        ;;
esac

. tools/lib/roots.sh
OUT="$TQ_OUT_DIR/export"
# What the reviewer already has is the remote manifest, and that is the only base that makes `diff.patch` the
# change under review: a local bundle can be a day old or belong to another checkout.
remote_base=$(timeout 60 rclone cat "$DEST/manifest.txt" 2>/dev/null | sed -n '1s/^commit //p')
# An operator's `TOYQUANT_SINCE` wins: it is how a patch that was lost is republished from an older base.
emit "$OUT" "${TOYQUANT_SINCE:-$remote_base}"

# The four files, by name: the bundle owns these names and a stray file in `out/export` is not the reviewer's.
FILES=(code.txt docs.txt manifest.txt diff.patch)
INCLUDES=()
for name in "${FILES[@]}"; do INCLUDES+=(--include "$name"); done

# A bundle with no diff is a bundle whose reviewer reads the previous change as this one: when the base is
# empty, the remote must not keep an older patch. `deletefile` on an absent file is not an error.
if [ ! -f "$OUT/diff.patch" ]; then
    timeout 60 rclone deletefile "$DEST/diff.patch" >/dev/null 2>&1 || true
fi

echo "copying $OUT -> $DEST"
# Every call into the network is bounded: a Drive upload that hangs must fail the sync rather than hang the
# post-commit hook that waits on it (the hook is a child of the committing shell).
if ! timeout 300 rclone copy --checksum "${INCLUDES[@]}" "$OUT" "$DEST" >/dev/null; then
    echo "copy to $DEST failed or timed out" >&2
    exit 1
fi

# The bytes, not only the names: Drive has an MD5 for every file it holds and rclone compares it, so a copy
# truncated in flight is a failure here rather than the next reader's problem.
if ! timeout 180 rclone check --one-way "${INCLUDES[@]}" "$OUT" "$DEST" >/dev/null 2>&1; then
    echo "the remote copy does not match $OUT" >&2
    exit 1
fi

status=0
for name in "${FILES[@]}"; do
    [ -f "$OUT/$name" ] || continue
    local_size=$(stat -c %s "$OUT/$name")
    local_hash=$(sha256sum "$OUT/$name" | cut -d' ' -f1)
    remote_size=$(timeout 60 rclone lsl "$DEST/$name" 2>/dev/null | sed -n '1s/^[[:space:]]*\([0-9][0-9]*\).*/\1/p')
    if [ "$local_size" != "${remote_size:-}" ]; then
        echo "FAIL $name: local ${local_size}B, remote ${remote_size:-missing}" >&2
        status=1
    else
        echo "ok $name ${local_size}B ${local_hash:0:12}"
    fi
done

# The one line the whole sync exists for: the manifest a reviewer opens has to name the commit this tree is on.
commit=$(git rev-parse HEAD)
# A read immediately after the upload can come back empty or stale on a Drive remote (measured 2026-12-01: the copy
# was there, `rclone cat` returned nothing once and an older manifest the next time, so a landed sync logged FAIL).
# Retry until the read agrees with HEAD, not merely until it says something.
remote_commit=""
for attempt in 1 2 3 4 5; do
    remote_commit=$(timeout 60 rclone cat "$DEST/manifest.txt" 2>/dev/null | sed -n '1s/^commit //p')
    [ "$remote_commit" = "$commit" ] && break
    sleep 5
done
if [ "$remote_commit" != "$commit" ]; then
    echo "FAIL manifest: remote names ${remote_commit:-nothing}, HEAD is $commit" >&2
    status=1
fi

# The other half of the hand-over: the Drive bundle is not the repository the deploy and the ops workflow read.
# Measured 2026-12-04: the bundle synced while the git push timed out, three commits stayed local, and the next
# dispatch ran the old tree. The line is printed whether or not the push landed, and it does not fail the sync --
# the sync's job is the bundle, and the hook's detached push has its own log.
remote_branch=""
remote_branch=$(GIT_SSH_COMMAND="ssh -o ConnectTimeout=8 -o BatchMode=yes" timeout 25 \
    git ls-remote origin refs/heads/main 2>/dev/null | cut -f1)
if [ "$remote_branch" = "$commit" ]; then
    echo "git-remote: pushed $commit"
else
    echo "git-remote: WARNING unpushed -- local $commit, origin/main ${remote_branch:-unreadable}" >&2
fi

if [ "$status" -eq 0 ]; then
    echo "synced $(git rev-parse --short HEAD) -> $DEST"
fi
exit "$status"
