#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/../.."
if command -v clang >/dev/null 2>&1; then CC=clang; else CC=gcc; fi
"$CC" -Wall -Wextra -Werror -std=c11 \
    -I main main/wake_gate_logic.c tools/tests/wake_gate_logic_test.c \
    -o /tmp/wake_gate_logic_test
/tmp/wake_gate_logic_test
