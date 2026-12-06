#!/bin/bash
# nvpush_test: one client, native VM + pushbuffer round trip.
# nvmulti_test: several clients at once (isolation, hold/continuation scheduling).
set -eu
cd "$(dirname "$0")"
clang -O2 -Wall -o nvpush_test nvpush_test.c -framework IOKit
clang -O2 -Wall -o nvmulti_test nvmulti_test.c -framework IOKit
echo "run: ./nvpush_test && ./nvmulti_test   (after sudo kextdev ready)"
