#!/bin/bash
# Production generator, simulated U-Boot commands, and regular-file Linux I/O.
exec python3 -m pytest -q "$(dirname "$0")/test_ota.py" "$@"
