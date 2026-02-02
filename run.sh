#!/usr/bin/env bash
set -e
cmake -S . -B build/ -DCMAKE_BUILD_TYPE=Release
cd build/
make evaluator demo_policy demo_env
echo -ne "AAAA\nQQQQ\n" | ./solution/evaluator ./demo/demo_policy ./demo/demo_env 1 1 1 | diff -s - <(echo -ne "AAAA TZZZ\nQQQQ TZZZ\n")
