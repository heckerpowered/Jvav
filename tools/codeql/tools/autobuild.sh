#!/bin/sh
set -eu
if [ "${JVAV_CODEQL_REPOSITORY:-}" = 1 ]; then
    exec python3 tools/code_scanning.py --emit-codeql "${JVAV_MAMBA:-mamba}"
fi
exec "${JVAV_MAMBA:-mamba}" --emit-codeql --project .
