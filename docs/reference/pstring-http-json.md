# JSON bodies through pstring-serde.

Installed when the library is built with the `json` option; link
`pstring-serde` as well. The same `pserde_fn` that describes a struct
loads it from a request and saves it into a response:

```c
static int user_fields(pserde_t *s, void *value) {
    struct user *u = value;
    return pserde_pstring(s, "name", &u->name)
        || pserde_int_range(s, "age", 0, 200, &u->age);
}

static int create_user(pstrhttp_ctx_t *ctx) {
    struct user u = { 0 };
    int rc = pstrhttp_json_body(ctx, user_fields, &u);
    if (rc != PSTRHTTP_NEXT)
        return rc; // 400 or 415, already described
    ...
    return pstrhttp_json_send(ctx, 201, user_fields, &u);
}
```

- [`pstrhttp_json_body`](#pstrhttp_json_body) — Loads `value` from the buffered request body.
- [`pstrhttp_json_send`](#pstrhttp_json_send) — Responds with `value` saved as JSON and `Content-Type: application/json`.
- [`pstrhttp_json_errors`](#pstrhttp_json_errors) — ERROR hook that renders failures as `{"status": 404, "message": "..."}`.

<a id="pstrhttp_json_body"></a>

## `pstrhttp_json_body`

```c
int pstrhttp_json_body(pstrhttp_ctx_t *ctx, pserde_fn fn, void *value);
```

Loads `value` from the buffered request body. Everything loaded is
allocated from the exchange arena, so it lives until the end of the
exchange and needs no `pserde_release`. Owned strings in `value` are
freed when they are replaced; fields missing from the body are left as
they were. On failure `value` is released.
Returns `PSTRHTTP_NEXT`, or `PSTRHTTP_ERROR` after failing the exchange
with 415 (not `application/json`) or 400 (with the message of the first
error and its JSON Pointer, such as `/age: expected an integer`), or a
negative errno code.

<a id="pstrhttp_json_send"></a>

## `pstrhttp_json_send`

```c
int pstrhttp_json_send(
    pstrhttp_ctx_t *ctx, int status, pserde_fn fn, const void *value
);
```

Responds with `value` saved as JSON and `Content-Type:
application/json`. Returns `PSTRHTTP_END`, or a negative errno code.

<a id="pstrhttp_json_errors"></a>

## `pstrhttp_json_errors`

```c
int pstrhttp_json_errors(pstrhttp_ctx_t *ctx);
```

ERROR hook that renders failures as `{"status": 404, "message": "..."}`.
Attach it with `pstrhttp_use(node, PSTRHTTP_PHASE_ERROR,
pstrhttp_json_errors)`.

