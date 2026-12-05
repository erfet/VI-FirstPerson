#!/bin/sh
# Builds and runs every test. They are plain host programs: each one lifts the
# logic under test out of src/main.cpp and drives it with the traffic that broke
# it, so a regression shows up here instead of in the game.
set -e
cd "$(dirname "$0")"
fail=0
for t in skip_ring ini_roundtrip age_guard keynames; do
    c++ -std=c++20 -O2 -Wall -Wextra -o "$t" "$t.cpp"
    printf '%-16s ' "$t"
    "./$t" | tail -1 || fail=1
done
exit $fail
