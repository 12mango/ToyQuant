#!/usr/bin/env bash
#
# Where the work stands, in one screen: what a fresh session reads before it asks anything.
#
# The order is the one this repository's handoff rule names -- `/.clinerules`, "A context that is nearly full is closed on
# disk": the handoff's state block, then the queue, then the tree. The point is that none of it is a question to a
# conversation: a session that was compacted mid-task, or one that starts cold a day later, sees the same four facts.
#
#   bash tools/ops/resume.sh          # the headline: commit, queue counts, any failure, the open verdicts
#   bash tools/ops/resume.sh --full   # and the handoff's whole state block plus the queue table
#
# Exit is 0 when the tree is clean, the queue has no failed job and no job is waiting on a missing artifact.
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
FULL=0
[ "${1:-}" = "--full" ] && FULL=1
status=0

echo "== tree"
head_commit=$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo "no git")
remote_commit=$(git -C "$ROOT" rev-parse --short origin/main 2>/dev/null || echo "no remote")
dirty=$(git -C "$ROOT" status --porcelain 2>/dev/null | wc -l)
echo "HEAD $head_commit   origin/main $remote_commit   uncommitted=$dirty"
[ "$dirty" -eq 0 ] || status=1
if [ "$head_commit" != "$remote_commit" ]; then
  echo "NOTE: HEAD and origin/main differ -- a commit is not pushed, or the remote is ahead"
fi

echo
echo "== handoff"
if [ -f "$ROOT/.handoff.md" ]; then
  if [ "$FULL" = 1 ]; then cat "$ROOT/.handoff.md"; else sed -n '1,14p' "$ROOT/.handoff.md"; fi
else
  echo "no .handoff.md -- the state of the work is nowhere on disk"
  status=1
fi

echo
echo "== seats (tracked manifests; the host's live state is separate)"
seats=$(ls "$ROOT/config/seats"/*.yaml 2>/dev/null | xargs -r -n1 basename | sed 's/\.yaml$//' | tr '\n' ' ')
echo "config/seats: ${seats:-none}   (a seat's host env is private; docs/SESSION_START.md names the read)"
echo
echo "== records (the private lane; absent on a public clone)"
ledger="$ROOT/private/docs/research/ledger.csv"
if [ -f "$ledger" ]; then
  tail -n +2 "$ledger" | awk -F, 'END { n = NR } { rows[NR] = $1 "\t" $4 "\t" $5 } END { print n " row(s); last 3:"; for (i = NR - 2; i <= NR; i++) if (i > 0) print "  " rows[i] }'
  newest=$(ls -t "$ROOT/private/docs/research"/*.md 2>/dev/null | head -3 | xargs -r -n1 basename | tr '\n' ' ')
  echo "newest private pages: ${newest:-none}"
else
  echo "no private lane in this tree -- the public tree carries no research records"
fi
echo
echo "== queue"
if [ -x "$ROOT/tools/ops/jobq.sh" ] || [ -f "$ROOT/tools/ops/jobq.sh" ]; then
  table=$(bash "$ROOT/tools/ops/jobq.sh" status 2>&1)
  printf '%s\n' "$table" | awk -v full="$FULL" 'NR == 1 || full == 1 || $2 != "done(0)"' |
    head -n $([ "$FULL" = 1 ] && echo 200 || echo 24)
  failed=$(printf '%s\n' "$table" | awk 'NR > 1 && $2 ~ /^done\(/ && $2 != "done(0)"' | wc -l)
  blocked=$(printf '%s\n' "$table" | awk 'NR > 1 && $2 == "blocked"' | wc -l)
  missing=$(printf '%s\n' "$table" | grep -c 'WARNING' || true)
  # **A failure a later job superseded is history, not a red.** Measured 2026-11-29: a fetch lost one day to `Network is
  # unreachable` and the admission cell then refused a 27-tape sample, both correctly; the re-runs (`pros-trades-1d`,
  # `pros-cell-28d`) succeeded, and this script still exited 1 for the rest of the session -- a gate that cannot go green is
  # the same defect as one that cannot go red. So a failed job is counted as *open* only when no later `done(0)` job shares
  # its name up to the second hyphen (`pros-trades` -> `pros-trades-1d`, `pros-cell` -> `pros-cell-28d`).
  open_failures=""
  for failed_name in $(printf '%s\n' "$table" | awk 'NR > 1 && $2 ~ /^done\(/ && $2 != "done(0)" { print $1 }'); do
    prefix=$(printf '%s' "$failed_name" | cut -d- -f1-2)
    if printf '%s\n' "$table" | awk -v p="$prefix" 'NR > 1 && $2 == "done(0)" && index($1, p) == 1 { found = 1 } END { exit !found }'; then
      continue
    fi
    open_failures="$open_failures $failed_name"
  done
  open_count=$(printf '%s' "$open_failures" | wc -w)
  echo "failed=$failed open=$open_count blocked=$blocked artifact_warnings=$missing"
  [ "$open_count" -eq 0 ] && [ "$blocked" -eq 0 ] && [ "$missing" -eq 0 ] || status=1
else
  echo "no tools/ops/jobq.sh in this tree"
fi

echo
echo "== where the numbers are"
echo "the atlas:   docs/SESSION_START.md                                    (task -> owner file and first command)"
echo "sweep rows:  python3 tools/study/sweep_summary.py --read <csv>...   (CE(0.02) on every line)"
echo "knob logs:   python3 tools/study/knob_summary.py out/jobs/<name>.log"
echo "the window:  bash tools/ops/dispatch_deploy.sh window              (row into out/runtime/)"
exit "$status"
