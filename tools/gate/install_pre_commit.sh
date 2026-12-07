#!/bin/bash
# Install (or repair) the pre-commit hook that runs the config dry-run on every commit.
#
# Run once per clone: `bash tools/gate/install_pre_commit.sh`. `.git/hooks` is not versioned, so this installer is what
# makes the rule reproducible on a fresh checkout. The hook refuses the commit when a touched profile/manifest/schema/
# unit fails the tool that owns it -- the failures the deploy's verify or a unit's ExecStartPre would otherwise name one
# round trip later.
#
# The block is marked and inserted before any final `exit 0`, the same shape (and for the same reason) as the
# post-commit sync installer: a block appended after `exit 0` never runs.
set -eu
cd "$(dirname "$0")/../.." || exit 1
HOOK=".git/hooks/pre-commit"
mkdir -p .git/hooks
[ -f "$HOOK" ] || printf '#!/bin/bash\n' > "$HOOK"

python3 - "$HOOK" <<'PY'
import pathlib
import sys

hook = pathlib.Path(sys.argv[1])
marker = "# toyquant config dry-run"
block = """
# toyquant config dry-run -- every touched profile/manifest/schema/unit is re-read by the tool that owns it (fast, local)
# and a failure blocks the commit. `git commit --no-verify` is the documented escape for a failure that is not yours.
if ! bash tools/gate/check_config.sh; then
    echo "pre-commit: a touched config/profile/manifest does not pass its own reader" >&2
    echo "pre-commit: fix it, or commit with --no-verify when the failure is not yours" >&2
    exit 1
fi
"""
text = hook.read_text()
if marker in text:
    print(f"already installed: {hook}")
    sys.exit(0)
lines = text.splitlines(keepends=True)
for index in range(len(lines) - 1, -1, -1):
    if lines[index].strip() == "exit 0":
        lines.insert(index, block)
        break
else:
    lines.append(block)
hook.write_text("".join(lines))
print(f"installed: {hook}")
PY
chmod +x "$HOOK"
