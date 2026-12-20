/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Streamed responses, backend side. The consumer functions are called
    by the one thread sending the response. */

#ifndef PSTRHTTP_STREAM_H
#define PSTRHTTP_STREAM_H

#include <pstring/http.h>

#include <stdbool.h>
#include <stddef.h>

/** Results of `pstrhttp__stream_pull`. */
enum pstrhttp__pull {
    PSTRHTTP__PULL_DATA,   /** Bytes were copied */
    PSTRHTTP__PULL_WAIT,   /** Nothing yet: sleep, see below */
    PSTRHTTP__PULL_EOF,    /** `pstrhttp_stream_end` and all data sent */
    PSTRHTTP__PULL_CLOSED, /** Closed by shutdown: end with an error */
};

/** Copies up to `max` queued bytes into `buf`; `*n` gets the count. */
int pstrhttp__stream_pull(
    pstrhttp_stream_t *s, char *buf, size_t max, size_t *n
);

/** After PULL_WAIT, with the connection already parked: returns true if
    it stays parked until `backend->kick`, false if something arrived in
    the meantime (unpark it again and pull). */
bool pstrhttp__stream_sleep(pstrhttp_stream_t *s);

/** Closes the stream (shutdown): writes fail with EPIPE and pulls return
    PULL_CLOSED. Returns true if the consumer was asleep: the caller wakes
    it instead of a kick. Any thread; never calls user code. */
bool pstrhttp__stream_close(pstrhttp_stream_t *s);

/** The backend is done with the stream (from `pstrhttp__exchange_done`):
    tells the user if it was cut short, and drops the exchange's
    reference. */
void pstrhttp__stream_done(pstrhttp_stream_t *s);

#endif /* PSTRHTTP_STREAM_H */
