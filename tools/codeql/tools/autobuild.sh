#!/bin/sh
set -eu
exec "${JVAV_MAMBA:-mamba}" --emit-codeql --project .
