# HTML pages and fragments through pstring-template.

Installed when the library is built with the `template` option, which
needs `pstring-serde` and `pstring-template` 2.2.0. Templates are
compiled when the server starts and rendered with the same `pserde_fn`
that describes a struct for `pstring/http/json.h`:

```c
static int list_users(pstrhttp_ctx_t *ctx) {
    struct users *users = pstrhttp_get(ctx, &USERS);
    return pstrhttp_render(ctx, 200, NULL, users_fields, users);
}

static int init(pstrhttp_node_t *root, void *user) {
    struct pstrhttp_templates t = {
        .dir = "views",
        .layout = "layouts/main",
        .fragment = pstrhttp_htmx_fragment,
    };
    pstrhttp_use_templates(root, &t);
    pstrhttp_template(
        pstrhttp_route(root, PSTRHTTP_GET, "/users", list_users),
        "users/list"
    );
    return 0;
}
```

The syntax is described in `<pstring/template.h>`. Values are encoded as
HTML, and `{{>name}}` writes another template of the same set.

A layout is the template around a page, which it writes with
`{{>content}}`. Both see the same values:

```html
<title>{{title}}</title>
<main>{{>content}}</main>
```

Don't leave `{{>content}}` alone on an indented line: the indentation
would be added to every line of the page, also inside `<pre>` and
`<textarea>`.

A template that can't be rendered is logged and fails the exchange with
500; nothing of it is sent. That includes a `{{>name}}` that doesn't
exist, which isn't noticed before.

- [`pstrhttp_template_def`](#pstrhttp_template_def) — A template that is part of the program.
- [`pstrhttp_templates`](#pstrhttp_templates) — Options for `pstrhttp_use_templates`.
- [`pstrhttp_use_templates`](#pstrhttp_use_templates) — Adds templates for `node` and its descendants.
- [`pstrhttp_template`](#pstrhttp_template) — Sets the template that `pstrhttp_render` uses for a route when it isn't given a name.
- [`pstrhttp_layout`](#pstrhttp_layout) — Sets the layout for the pages under `node`, or with NULL, that they have none.
- [`pstrhttp_template_vars`](#pstrhttp_template_vars) — Returns a dict with values for every template this request renders, for what layouts need: the user, a menu, a CSRF token.
- [`pstrhttp_render`](#pstrhttp_render) — Responds with the template `name`, or the one of the route if it's NULL, inside its layout.
- [`pstrhttp_render_add`](#pstrhttp_render_add) — Adds a template to the end of the response body, without a layout and keeping the status.
- [`pstrhttp_template_buffer`](#pstrhttp_template_buffer) — Adds a template to the end of `out`, without a layout or the values of a request.
- [`pstrhttp_template_errors`](#pstrhttp_template_errors) — ERROR hook that renders failures with the template `errors/<status>` (`errors/404`), or else `errors/error`, inside the layout.
- [`pstrhttp_htmx_fragment`](#pstrhttp_htmx_fragment) — For `fragment`: pages requested by htmx 2 or 4 are sent without their layout, except those that replace the whole page.

## Building the tree (initialization only)

<a id="pstrhttp_template_def"></a>

### `pstrhttp_template_def`

```c
struct pstrhttp_template_def {
    const char *name;
    const char *source;
};
```

A template that is part of the program.

<a id="pstrhttp_templates"></a>

### `pstrhttp_templates`

```c
struct pstrhttp_templates {
    const char *dir;
    const struct pstrhttp_template_def *defs;
    const char *layout;
    pstrhttp_fn *fragment;
    int strict;
    int reload;
};
```

Options for [`pstrhttp_use_templates`](#pstrhttp_use_templates). Zero-initialize, then set what you
need.

**Members**

- `dir` — Directory with templates, or NULL. Every `.html` file in it and in
  its subdirectories is one, named after its path: `users/list` for
  `users/list.html`. Names starting with `.` are skipped.
- `defs` — Templates from memory, ending with a zeroed entry, or NULL.
- `layout` — Layout for `node`, like [`pstrhttp_layout`](#pstrhttp_layout); NULL inherits it.
- `fragment` — Called for each page that has a layout. Returns non-zero to send the
  page without it, or a negative errno code to fail. A callback that
  depends on request headers has to add them to `Vary`. NULL inherits
  it. See [`pstrhttp_htmx_fragment`](#pstrhttp_htmx_fragment).
- `strict` — Writing a value that is missing fails, instead of writing nothing.
- `reload` — For development: read and compile the files of `dir` again whenever
  they are rendered. New files still need a restart.

<a id="pstrhttp_use_templates"></a>

### `pstrhttp_use_templates`

```c
int pstrhttp_use_templates(
    pstrhttp_node_t *node, const struct pstrhttp_templates *options
);
```

Adds templates for `node` and its descendants. The options are copied.

A name that isn't in the set of the nearest node is searched in the sets
above it, so a module can bring its own pages and use the layout of the
application. Add the sets of outer nodes first.

**Errors**

EINVAL (no templates, a syntax error, the reserved name
`content`), EEXIST (a name used twice), ENOENT (no such directory or
layout), ENOMEM, and errors from reading files.

<a id="pstrhttp_template"></a>

### `pstrhttp_template`

```c
int pstrhttp_template(pstrhttp_node_t *route, const char *name);
```

Sets the template that [`pstrhttp_render`](#pstrhttp_render) uses for a route when it isn't
given a name. Add the set first.

**Errors**

EINVAL, ENOENT (no such template), ENOMEM.

<a id="pstrhttp_layout"></a>

### `pstrhttp_layout`

```c
int pstrhttp_layout(pstrhttp_node_t *node, const char *name);
```

Sets the layout for the pages under `node`, or with NULL, that they have
none. The nearest node wins, and layouts don't nest. Add the set first.

**Errors**

EINVAL, ENOENT (no such template), ENOMEM.

## Rendering

<a id="pstrhttp_template_vars"></a>

### `pstrhttp_template_vars`

```c
pstrobj_t *pstrhttp_template_vars(pstrhttp_ctx_t *ctx);
```

Returns a dict with values for every template this request renders, for
what layouts need: the user, a menu, a CSRF token. It is empty at first
and lives in the exchange arena. NULL without memory.

```c
pstrobj_t *vars = pstrhttp_template_vars(ctx);
pstrobj_copy_string(pstrobj_dict_puts(vars, "user", 0), "Ana", 0);
```

<a id="pstrhttp_render"></a>

### `pstrhttp_render`

```c
int pstrhttp_render(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *name,
    pserde_fn fn,
    const void *value
);
```

Responds with the template `name`, or the one of the route if it's NULL,
inside its layout. The values are the fields of `value`, then those of
[`pstrhttp_template_vars`](#pstrhttp_template_vars); `fn` can be NULL if there are only the latter.
`Content-Type` becomes `text/html; charset=utf-8`, unless the response
already has one.
Returns `PSTRHTTP_END`, or a negative errno code.

<a id="pstrhttp_render_add"></a>

### `pstrhttp_render_add`

```c
int pstrhttp_render_add(
    pstrhttp_ctx_t *ctx, const char *name, pserde_fn fn, const void *value
);
```

Adds a template to the end of the response body, without a layout and
keeping the status. With [`pstrhttp_render`](#pstrhttp_render) before it, this sends several
fragments at once, such as the out-of-band swaps of htmx. A file or
stream body is replaced.
Returns `PSTRHTTP_END`, or a negative errno code, which leaves the body
as it was.

<a id="pstrhttp_template_buffer"></a>

### `pstrhttp_template_buffer`

```c
int pstrhttp_template_buffer(
    const pstrhttp_node_t *node,
    const char *name,
    pserde_fn fn,
    const void *value,
    pstring_t *out
);
```

Adds a template to the end of `out`, without a layout or the values of a
request. Finds it from `node`, such as `pstrhttp_root(srv)`. Callable
from any thread, for fragments sent with `pstrhttp_stream_event` or
`pstrhttp_ws_send`. On failure `out` is left as it was.

**Errors**

EINVAL, ENOENT (no such template), ENOMEM, and errors from
rendering.

## Hooks and callbacks

<a id="pstrhttp_template_errors"></a>

### `pstrhttp_template_errors`

```c
int pstrhttp_template_errors(pstrhttp_ctx_t *ctx);
```

ERROR hook that renders failures with the template `errors/<status>`
(`errors/404`), or else `errors/error`, inside the layout. The values are
`status`, `reason` (`Not Found`) and `message`, which is the reason if
there is none, and those of [`pstrhttp_template_vars`](#pstrhttp_template_vars). Without a template
the next hook gets the error. Requests that match no route use the
templates of the root.

<a id="pstrhttp_htmx_fragment"></a>

### `pstrhttp_htmx_fragment`

```c
int pstrhttp_htmx_fragment(pstrhttp_ctx_t *ctx);
```

For `fragment`: pages requested by htmx 2 or 4 are sent without their
layout, except those that replace the whole page. These are history
requests, those with `HX-Request-Type: full`, and without that header
(htmx 2) boosted links. Adds the headers it reads to `Vary`.

htmx 2 doesn't show responses with 4xx and 5xx by default, see its
`responseHandling` setting; htmx 4 does.

