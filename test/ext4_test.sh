#!/usr/bin/env bash
# ext4 (src/ext4*.bastio): random operations and power cuts on the build
# machine (test/ext4_test.py), then power cuts under the kernel
# (test/ext4crash.py). ROUNDS, STEPS and CUTS make it longer.
set -u
cd "$(dirname "$0")/.."
KERNEL=${KERNEL:-build/bastios.elf}
BASTIOC=${BASTIOC:-build/bastioc1}
BASTIOLIB=${BASTIOLIB:-../bastiolang}
if ! command -v mke2fs >/dev/null || ! command -v debugfs >/dev/null; then
    echo "SKIP ext4: mke2fs or debugfs is missing"
    exit 0
fi
mkdir -p build/test
"$BASTIOC" --lib "$BASTIOLIB" --lib src -o build/test/ext4host test/ext4host.bastio || exit 1
fails=0
test/ext4_test.py --host build/test/ext4host --rounds "${ROUNDS:-1}" --steps "${STEPS:-200}" --cuts "${CUTS:-8}" || fails=1
for how in "ext4 part 1" "ext4-1k part 2" "ext3 part 3" "ext4 image 4"; do
    read -r kind on seed <<<"$how"
    test/ext4crash.py --host build/test/ext4host --kernel "$KERNEL" --kind "$kind" --on "$on" --seed "$seed" --cuts "$((${CUTS:-8} * 4))" --boots 2 || fails=1
done
exit $fails
