#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
# SPDX-License-Identifier: Apache-2.0
#
# Installs a build into a temporary directory, then compiles and runs a
# program against it with pkg-config, as a user would.
#
#   tools/check-install.sh BUILD_DIR
#
# Dependencies that the build took from subprojects/ are installed along;
# the others must be on the system.

set -euo pipefail

build=$(realpath "${1:?usage: $0 BUILD_DIR}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

prefix=$(meson introspect --buildoptions "$build" | python3 -c '
import json, sys
print(next(o["value"] for o in json.load(sys.stdin) if o["name"] == "prefix"))')

meson install -C "$build" --destdir "$work/root" --quiet
root=$work/root$prefix

pcdir=$(dirname "$(find "$root" -name pstrhttp.pc)")
libdir=$(dirname "$pcdir")
# The installed .pc files name the final prefix, not the temporary one. The
# ones of dependencies elsewhere are right as they are.
sed -i "s|^prefix=.*|prefix=$root|" "$pcdir"/*.pc
export PKG_CONFIG_PATH=$pcdir${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}

pkg-config --print-errors --exists pstrhttp
echo "pstrhttp $(pkg-config --modversion pstrhttp), requires:" \
    $(pkg-config --print-requires pstrhttp)

for header in "$root"/include/pstring/http.h "$root"/include/pstring/http/*.h; do
    name=${header#"$root"/include/}
    echo "#include <$name>"
done > "$work/main.c"
cat >> "$work/main.c" <<'C'
#include <stdio.h>
#include <string.h>

static int hello(pstrhttp_ctx_t *ctx) {
    return pstrhttp_send(ctx, 200, NULL, "installed", 9);
}

static int init(pstrhttp_node_t *root, void *user) {
    (void)user;
    pstrhttp_route(root, PSTRHTTP_GET, "/", hello);
    return 0;
}

int main(void) {
    struct pstrhttp_opt opt = { .address = "127.0.0.1", .init = init };
    struct pstrhttp_request req = { .url = "/" };
    struct pstrhttp_response res;
    pstrhttp_t *srv = pstrhttp_open(&opt);
    int ok;

    if (!srv) {
        perror("pstrhttp_open");
        return 1;
    }
    ok = !pstrhttp_dispatch(srv, &req, &res) && res.status == 200
        && pstrlen(&res.body) == 9;
    pstrhttp_response_free(&res);
    pstrhttp_close(srv);
    puts(ok ? "ok" : "failed");
    return !ok;
}
C

sed 's/^/    /' < <(grep '^#include <pstring' "$work/main.c")
# shellcheck disable=SC2046 # flags are meant to be split
${CC:-cc} -std=c11 -Wall -Wextra -Werror "$work/main.c" -o "$work/main" \
    $(pkg-config --cflags pstrhttp) -L"$libdir" $(pkg-config --libs pstrhttp)
LD_LIBRARY_PATH=$libdir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH} "$work/main"
