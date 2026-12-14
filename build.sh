#!/bin/sh
set -eu
cd "$(dirname "$0")"
BOOST_PREFIX="$(brew --prefix boost)"
clang++ -std=c++20 -O2 -Wall -Wextra -pthread synth.cpp -o synth
clang++ -std=c++20 -O2 -Wall -Wextra -pthread -I"$BOOST_PREFIX/include" merge_logs.cpp -o merge_logs
echo 'Готово: synth и merge_logs'
