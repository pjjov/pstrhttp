# One route for HTML and JSON.

Installed when the library is built with the `json` option. A handler sets
a view, which is a value and its `pserde_fn`, and hooks answer with what
the client asked for: a page from a template (see
`<pstring/http/template.h>`) or JSON:

```c
static int list_users(pstrhttp_ctx_t *ctx) {
    struct users *users = ...; // in pstrhttp_arena(ctx)
    return pstrhttp_view(ctx, 200, "users/list", users_fields, users);
}

static int init(pstrhttp_node_t *root, void *user) {
    struct pstrhttp_templates t = { .dir = "views", .layout = "main" };
    struct pstrhttp_views v = { .query = "format" };

    pstrhttp_use_templates(root, &t);
    pstrhttp_use_views(root, &v);
    pstrhttp_route(root, PSTRHTTP_GET, "/users", list_users);
    return 0;
}
```

Browsers get the page at `/users`, and programs that send `Accept:
application/json` the same fields as JSON, as does `/users?format=json`.
Failures are answered in the same format.

Everything is JSON if the library is built without the `template` option.

- [`pstrhttp_format`](#pstrhttp_format) — What a view is rendered as.
- [`pstrhttp_views`](#pstrhttp_views) — Options for `pstrhttp_use_views`.
- [`pstrhttp_use_views`](#pstrhttp_use_views) — Answers views and failures under `node` in the format that the client asks for.
- [`pstrhttp_view`](#pstrhttp_view) — Responds with a view: the template `name`, or the one of the route if it's NULL (`pstrhttp_template`), or JSON without it.
- [`pstrhttp_format`](#pstrhttp_format-2) — Returns the format that a view or failure of this request is rendered in, for example to have it in an `ETag`.

<a id="pstrhttp_format"></a>

## `pstrhttp_format`

```c
enum pstrhttp_format {
    PSTRHTTP_FORMAT_HTML = 1,
    PSTRHTTP_FORMAT_FRAGMENT,
    PSTRHTTP_FORMAT_JSON,
};
```

What a view is rendered as.

**Values**

- `PSTRHTTP_FORMAT_FRAGMENT` — HTML without the layout

<a id="pstrhttp_views"></a>

## `pstrhttp_views`

```c
struct pstrhttp_views {
    const char *query;
    int jsonOnly;
};
```

Options for [`pstrhttp_use_views`](#pstrhttp_use_views). Zero-initialize, then set what you
need.

**Members**

- `query` — Name of a query parameter that chooses the format before `Accept`
  does: `html`, `fragment` or `json`. Anything else in it is answered
  with 400. NULL for none.
- `jsonOnly` — Always answer with JSON.

<a id="pstrhttp_use_views"></a>

## `pstrhttp_use_views`

```c
int pstrhttp_use_views(
    pstrhttp_node_t *node, const struct pstrhttp_views *options
);
```

Answers views and failures under `node` in the format that the client asks
for. The options are copied, NULL means the defaults, and the nearest
node's apply. For requests that match no route, those of the root do.

It adds a BEFORE hook that checks the query, an AFTER hook that renders the
view and an ERROR hook, which is `pstrhttp_json_errors` or
`pstrhttp_template_errors`. AFTER hooks that need the body have to be added
after this call, or to a node above. ERROR hooks that only change
something, such as removing headers, have to be added before it.

**Errors**

EINVAL, ENOMEM.

<a id="pstrhttp_view"></a>

## `pstrhttp_view`

```c
int pstrhttp_view(
    pstrhttp_ctx_t *ctx,
    int status,
    const char *name,
    pserde_fn fn,
    const void *value
);
```

Responds with a view: the template `name`, or the one of the route if it's
NULL (`pstrhttp_template`), or JSON without it. `name` and `value` have to
live as long as the exchange, so allocate them from `pstrhttp_arena`. It is
rendered by the AFTER hook, with the status of the response at that time,
and replaces any other body. The last view set counts, and none does if the
exchange fails.

Values that only the page needs belong in `pstrhttp_template_vars`.
Returns `PSTRHTTP_END`, or a negative errno code: `-EINVAL` also if there
is no [`pstrhttp_use_views`](#pstrhttp_use_views) above the route.

<a id="pstrhttp_format-2"></a>

## `pstrhttp_format`

```c
enum pstrhttp_format pstrhttp_format(pstrhttp_ctx_t *ctx);
```

Returns the format that a view or failure of this request is rendered in,
for example to have it in an `ETag`. The query parameter counts first. Then
it is JSON if `Accept` prefers that to HTML, or names it and has HTML only
in a wildcard; without a preference it is HTML. Adds `Vary: Accept` the
first time that the header is read.

A page can also be sent without its layout if this returns
`PSTRHTTP_FORMAT_HTML`: the `fragment` callback of
`struct pstrhttp_templates` still decides, such as for htmx.

