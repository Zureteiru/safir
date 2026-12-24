#!/usr/bin/env bash
# Private test build: safir.ovl with diagnostics (SAFIR_DEV) in diag/dev/. It never touches dist/
# or sd_package/, which hold the release. Incremental: the sources are mounted into the toolchain
# image (safir-dev, once: docker build -f Dockerfile.switch -t safir-dev .) and the objects stay in a Docker volume.
#   tools/build_dev.sh        test build -> diag/dev/safir.ovl
#   tools/build_dev.sh OFF    the public configuration, compile check only -> diag/dev/safir-public.ovl
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
mode="${1:-ON}"
out=safir.ovl; [ "$mode" = ON ] || out=safir-public.ovl
mkdir -p diag/dev
log="diag/dev/build-$mode.log"
root="$(pwd -W 2>/dev/null || pwd)"
if ! MSYS_NO_PATHCONV=1 docker run --rm --entrypoint bash -v "$root:/src:ro" -v "$root/diag/dev:/out" \
    -v "safir-build-$mode:/build" "${SAFIR_IMAGE:-safir-dev:latest}" -ec "
    python3 /src/tools/check_memory_ledger.py
    [ -f /build/build.ninja ] || cmake -S /src -B /build -GNinja -DCMAKE_TOOLCHAIN_FILE=/opt/devkitpro/cmake/Switch.cmake \
        -DSAFIR_TARGET=SWITCH -DSAFIR_DEV=$mode -DCMAKE_BUILD_TYPE=Release
    cmake --build /build
    elf=/build/safir.elf; [ -f \$elf ] || elf=/build/safir.elf.elf
    aarch64-none-elf-size \$elf
    bss=\$(aarch64-none-elf-size \$elf | awk 'NR==2 {print \$3}')
    echo \"[CHECK] .bss \$bss of 1350000\"
    [ \$bss -le 1350000 ]
    cp /build/safir.ovl /out/$out; cp \$elf /out/${out%.ovl}.elf" >"$log" 2>&1; then
    echo "== BUILD: FAIL (SAFIR_DEV=$mode, $log)"
    grep -E "error|ERROR|warning:|FAILED" "$log" | cut -c1-300 | head -30
    exit 1
fi
echo "== BUILD: PASS (SAFIR_DEV=$mode)  $(grep -oE '\.bss [0-9]+ of' "$log" | tail -1) limit, $(stat -c %s "diag/dev/$out") B"
grep -E "warning:" "$log" | cut -c1-250 | sort -u | head -20 || true
