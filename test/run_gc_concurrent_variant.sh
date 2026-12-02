#!/usr/bin/env bash
# Runs every Tcl, shell and C suite that calls dolt_gc() against a build
# configured with CFLAGS=-DDOLTLITE_GC_CONCURRENT_DEFAULT, where dolt_gc()
# with no option collects concurrently.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="${1:?Usage: run_gc_concurrent_variant.sh <build-dir>}"
BUILD_DIR="$(cd "$BUILD_DIR" && pwd)" || exit 2

if ! grep -q DOLTLITE_GC_CONCURRENT_DEFAULT "$BUILD_DIR/Makefile" 2>/dev/null; then
  echo "ERROR: $BUILD_DIR was not configured with -DDOLTLITE_GC_CONCURRENT_DEFAULT"
  exit 2
fi

# These assert the stop-the-world collection's own mechanics, by file name
# or count, not what a collection keeps:
#   doltlite_gc_queue.test       two marking passes spill twice as many
#                                temp files, and a fault in the first pass
#                                falls back to stop-the-world, so succeeds
#   doltlite_gc_reopen_fail.test faults the open of test.db-gc-tmp by name
#                                (it passes against test.db-gc-ctmp)
skip_tcl="test/doltlite_gc_queue.test test/doltlite_gc_reopen_fail.test"

cd "$REPO_ROOT" || exit 2
tcl_tests=()
while IFS= read -r f; do
  case " $skip_tcl " in *" $f "*) echo "skip  $f"; continue ;; esac
  tcl_tests+=("$f")
done < <(grep -l "dolt_gc" test/doltlite_*.test | sort)
c_tests=()
while IFS= read -r f; do
  base="$(basename "$f" .c)"
  grep -qx "  $base" test/run_c_tests.sh && c_tests+=("$base")
done < <(grep -l "dolt_gc" test/*_test.c | sort)

failed=()

echo "=== Tcl: ${#tcl_tests[@]} files ==="
for t in "${tcl_tests[@]}"; do
  out="$(cd "$BUILD_DIR" && ./testfixture "$REPO_ROOT/$t" 2>&1)"
  if grep -q "^0 errors out of" <<<"$out"; then
    echo "ok    $t"
  else
    echo "FAIL  $t"
    grep -E "^!|^Error|errors out of" <<<"$out" | head -8 | sed 's/^/      /'
    failed+=("$t")
  fi
done

echo "=== C: ${#c_tests[@]} programs ==="
make -C "$BUILD_DIR" "${c_tests[@]}" >/dev/null 2>&1
for t in "${c_tests[@]}"; do
  out="$(cd "$BUILD_DIR" && "./$t" 2>&1)"
  if [ $? -eq 0 ]; then
    echo "ok    $t"
  else
    echo "FAIL  $t"
    grep -E "FAIL|failed" <<<"$out" | head -8 | sed 's/^/      /'
    failed+=("$t")
  fi
done

echo "=== Shell suites ==="
if ! DOLTLITE_BUILD_DIR="$BUILD_DIR" DOLTLITE_SUITE_SET=gc \
     bash "$SCRIPT_DIR/run_doltlite_tests.sh"; then
  failed+=("shell suites")
fi

echo ""
if [ "${#failed[@]}" -gt 0 ]; then
  echo "gc concurrent variant: FAILED: ${failed[*]}"
  exit 1
fi
echo "gc concurrent variant: all passed"
