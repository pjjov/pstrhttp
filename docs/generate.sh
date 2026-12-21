#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0
#
# Regenerates docs/reference/*.md and docs/manual/*.3 from the public headers.
# Set NANODOC to use a nanodoc that is not in PATH.

set -euo pipefail
shopt -s globstar

cd "$(dirname "${BASH_SOURCE[0]}")/.."

nanodoc=${NANODOC:-nanodoc}

# Manual pages show only major.minor, so patch releases leave them unchanged.
version=$(sed -nE "s/^ *version: '([0-9]+\.[0-9]+).*/\1/p" meson.build)
if [[ -z $version ]]; then
    echo "$0: cannot read the project version from meson.build" >&2
    exit 1
fi

mkdir -p docs/reference docs/manual

for header in include/pstring/**/*.h; do
    # pstring/http/json.h -> pstring-http-json
    include=${header#include/}
    name=${include%.h}
    name=${name//\//-}

    echo "$name"
    "$nanodoc" --strict -k docs/nanodoc.keywords -f md \
        -o "docs/reference/$name.md" "$header"
    "$nanodoc" --strict -k docs/nanodoc.keywords -f man --synopsis \
        --man-source="pstrhttp $version" --man-manual="pstrhttp manual" \
        -o "docs/manual/$name.3" "$header"

    # nanodoc only knows the file name, not the path users include.
    sed -i "s|#include <${header##*/}>|#include <$include>|" \
        "docs/manual/$name.3"
done
