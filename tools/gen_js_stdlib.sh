#!/bin/bash
# Regenerates libs/mquickjs/safir_js_stdlib.h and libs/mquickjs/mquickjs_atom.h from
# libs/mquickjs/safir_stdlib_def.c (MicroQuickJS builds its standard library as ROM tables).
# Needs a host gcc; on Windows run it in the Switch build image:
#   MSYS_NO_PATHCONV=1 docker run --rm --entrypoint bash -v "$(pwd -W):/w" safir:latest /w/tools/gen_js_stdlib.sh /w
# The tables are the same for every 64-bit target (host tests and the Switch).
set -euo pipefail
ROOT="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
M="$ROOT/libs/mquickjs"
T="$(mktemp -d)"
gcc -O2 -D_GNU_SOURCE -I"$M" -o "$T/gen" "$M/safir_stdlib_def.c" "$M/mquickjs_build.c"
"$T/gen" -a > "$M/mquickjs_atom.h"
"$T/gen" > "$M/safir_js_stdlib.h"
rm -rf "$T"
echo "wrote $M/mquickjs_atom.h and $M/safir_js_stdlib.h"
