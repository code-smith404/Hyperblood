#!/bin/sh
# Everything the native core can prove in a sandbox: types, unit tests, lint,
# then a real client over a real socket.
set -eu
cd "$(dirname "$0")/.."
export PATH="$HOME/bin:$HOME/.blood/bin:$PATH"
blood check
blood test
blood lint
blood build --release --opt 3
python3 test/protocol_smoke.py
