#!/usr/bin/env bash
# The shell twin of `tools/lib/roots.py`: the two generated roots, with today's paths as the default.
#
# A script sources this file and asks for `$TQ_DATA_DIR` or `$TQ_OUT_DIR` instead of writing `data/` or `out/`, so the
# day Cut 4 moves them is a change to the environment rather than to every script. A relative value is resolved
# against the repository root, never against the caller's current directory -- a deploy action and a local run have to
# read the same files. `TQ_ROOT` is the checkout this file lives in; a caller that already knows it may export it.
#
# Set an override with `export`, never as a prefix assignment: `TQ_DATA_DIR=x . tools/lib/roots.sh` restores the caller's
# value when the sourced file returns (bash 5.3.9, measured 2026-12-01), so the caller is left with the variable unset
# rather than resolved, and `"$TQ_DATA_DIR/x"` then reads `/x` without `set -u` refusing it.
#
#   . "$(dirname "$0")/../lib/roots.sh"
#   ledger="${TQ_OUT_DIR}/runtime/window_ledger.csv"

TQ_ROOT=${TQ_ROOT:-"$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"}
TQ_DATA_DIR=${TQ_DATA_DIR:-"$TQ_ROOT/data"}
TQ_OUT_DIR=${TQ_OUT_DIR:-"$TQ_ROOT/out"}
TQ_TMP_DIR=${TQ_TMP_DIR:-"$TQ_ROOT/tmp"}

# A relative override means "inside the checkout", the same rule the Python resolver applies.
case "$TQ_DATA_DIR" in /*) ;; *) TQ_DATA_DIR="$TQ_ROOT/$TQ_DATA_DIR" ;; esac
case "$TQ_OUT_DIR" in /*) ;; *) TQ_OUT_DIR="$TQ_ROOT/$TQ_OUT_DIR" ;; esac
case "$TQ_TMP_DIR" in /*) ;; *) TQ_TMP_DIR="$TQ_ROOT/$TQ_TMP_DIR" ;; esac

export TQ_ROOT TQ_DATA_DIR TQ_OUT_DIR TQ_TMP_DIR
