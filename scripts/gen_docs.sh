#!/usr/bin/env bash
# gen_docs.sh — Generate Doxygen HTML documentation.
#
# Usage:
#   ./scripts/gen_docs.sh            # generate docs
#   ./scripts/gen_docs.sh --open     # generate and open in browser
#
# Output: docs/doxygen/html/index.html
# Warnings log: docs/doxygen/doxygen_warnings.log

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DOXYFILE="$REPO_ROOT/Doxyfile"
HTML_OUT="$REPO_ROOT/docs/doxygen/html/index.html"

# ── Checks ──────────────────────────────────────────────────────────────────
if ! command -v doxygen &>/dev/null; then
    echo "ERROR: doxygen not found. Install it with: sudo pacman -S doxygen" >&2
    exit 1
fi

if ! command -v dot &>/dev/null; then
    echo "WARNING: Graphviz (dot) not found — call/include graphs will be disabled."
    echo "         Install with: sudo pacman -S graphviz"
fi

# ── Generate ─────────────────────────────────────────────────────────────────
echo "Running Doxygen from: $REPO_ROOT"
cd "$REPO_ROOT"
doxygen "$DOXYFILE"

echo ""
echo "Docs written to: $HTML_OUT"

# Show warnings summary
WARN_LOG="$REPO_ROOT/docs/doxygen/doxygen_warnings.log"
if [[ -s "$WARN_LOG" ]]; then
    WARN_COUNT=$(wc -l < "$WARN_LOG")
    echo "Warnings: $WARN_COUNT  (see $WARN_LOG)"
else
    echo "Warnings: none"
fi

# ── Open in browser (optional) ───────────────────────────────────────────────
if [[ "${1:-}" == "--open" ]]; then
    if command -v xdg-open &>/dev/null; then
        xdg-open "$HTML_OUT"
    elif command -v open &>/dev/null; then
        open "$HTML_OUT"
    else
        echo "Cannot open browser automatically. Open manually: $HTML_OUT"
    fi
fi
