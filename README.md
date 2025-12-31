<!--
    pstrhttp -- Pstring wrapper for libmicrohttpd

    Copyright 2025 Предраг Јовановић
    SPDX-FileCopyrightText: 2025 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
-->

# pstrhttp -- pstring wrapper for libmicrohttpd

**pstrhttp** wraps **libmicrohttpd** library, introducing a
modern interface for easily crafting REST server-side applications.

**pstrhttp** provides dictionaries, per-request memory pools,
authentication, routing and even a simple HTTP fetching utility.

```c
#include <pstring/http.h>
#include <pstring/pstring.h>
#include <pstring/io.h>

int route_root(pstrhttp_req_t *req, pstrhttp_res_t *res) {
    pstrcats(res->body, "Hello, world!", 0);
    return 200;
}

int route_user(pstrhttp_req_t *req, pstrhttp_res_t *res) {
    const char *name = pstrhttp_get_param(req, "user");

    pstrhttp_set_header(res, "Username", name);
    pstrio_printf(res->body, "Hello, %s!", name);

    return 200;
}

int route_not_found(pstrhttp_req_t *req, pstrhttp_res_t *res) {
    /* Buffer that is valid until the next request. */
    pstring_t *buf = pstrhttp_buffer(res);
    pstrcats(buf, "404: Not Found\n", 0);

    res->body = buf;
    return 404;
}

int main(void) {
    struct pstrhttp_opt opt = { 0 };
    opt.defaultRoute = route_not_found;

    pstrhttp_t *srv = pstrhttp_open(&opt);

    pstrhttp_route(srv, "/", 0, route_root);
    pstrhttp_route(srv, "/users/:user", 0, route_user);

    getchar();
    pstrhttp_close(srv);
    return 0;
}
```

## Building

**pstrhttp** relies on Meson for building:

```sh
meson setup build && cd build
meson compile
```

## License

See [LICENSE](./LICENSE) file for more information.
