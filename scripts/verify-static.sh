#!/usr/bin/env bash
set -euo pipefail
binary=${1:?Usage: verify-static.sh path/to/shotaradio-cli}
case "$(uname -s)" in
    Darwin)
        # Apple does not support fully static executables. Only OS libraries are allowed.
        otool -L "$binary"
        if otool -L "$binary" | tail -n +2 | awk '{print $1}' |
            grep -Ev '^(/usr/lib/|/System/Library/)'; then
            echo 'Unexpected non-system dynamic dependency' >&2
            exit 1
        fi
        ;;
    Linux)
        if readelf -l "$binary" | grep -q INTERP ||
            readelf -d "$binary" | grep -q NEEDED; then
            echo 'Linux executable is not fully static' >&2
            exit 1
        fi
        ;;
    *) exit 1 ;;
esac
"$binary" --version
"$binary" --help
