/*  pstrhttp -- Pstring wrapper for HTTP servers

    Copyright 2025-2026 Предраг Јовановић
    SPDX-FileCopyrightText: 2025-2026 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

/*  Accepting connections, on loop 0, within the connection limits.
*/

#include "backend/backend.h"
#include "backend/loop.h"
#include "backend/loop_private.h"
#include "backend/net.h"
#include "core/server.h"

#include <cpolyfill/errno.h>
#include <cpolyfill/random.h>
#include <cpolyfill/socket.h>
#include <cpolyfill/time.h>
#include <errno.h>
#include <iter/hash.h>
#include <string.h>

#define ACCEPTS_PER_EVENT 64

/* ------------------------------------------------------------------------ */
/* Connections per address                                                  */
/* ------------------------------------------------------------------------ */

static iter_hash_t address_hash(const void *key, void *user) {
    return (iter_hash_t)iter_siphash(user, key, sizeof(struct address));
}

static int address_eq(const void *a, const void *b, void *user) {
    (void)user;
    return memcmp(a, b, sizeof(struct address)) == 0;
}

int pstrhttp__addresses_init(struct pstrhttp__loops *h) {
    h->hashKey[0] = pf_random_u64();
    h->hashKey[1] = pf_random_u64();
    h->addresses = dictnew(
        struct address, size_t, address_hash, address_eq, h->srv->allocator
    );
    if (!h->addresses)
        return ENOMEM;
    dictcontext(h->addresses, h->hashKey);
    return 0;
}

/* Counts a connection of `address`; false if there are too many. */
static bool address_enter(struct pstrhttp__loops *h, const char *text) {
    struct address key;
    size_t *n;
    bool ok;

    if (!h->addresses || !text[0])
        return true; /* No limit, or not an IP connection */
    memcpy(key.text, text, sizeof(key.text));

    pf_mtx_lock(&h->addressLock);
    n = dictptr(h->addresses, &key);
    if (!n)
        n = dictentry(h->addresses, &key, NULL);
    ok = n && *n < h->srv->opt.limits.maxPerAddress;
    if (ok)
        ++*n;
    pf_mtx_unlock(&h->addressLock);
    return ok;
}

void pstrhttp__address_leave(struct pstrhttp__loops *h, const char *text) {
    struct address key;
    size_t *n;

    if (!h->addresses || !text[0])
        return;
    memcpy(key.text, text, sizeof(key.text));

    pf_mtx_lock(&h->addressLock);
    n = dictptr(h->addresses, &key);
    if (n && --*n == 0)
        dictremove(h->addresses, &key, NULL, NULL);
    pf_mtx_unlock(&h->addressLock);
}

/* ------------------------------------------------------------------------ */
/* Accepting                                                                */
/* ------------------------------------------------------------------------ */

static void listen_set(struct pstrhttp__loops *h, bool on) {
    if (h->accepting != on) {
        h->accepting = on;
        pf_poller_modify(&h->loops[0].poller, h->listenId, on ? PF_POLL_IN : 0);
    }
}

/* True if there is room for one more connection. If not, whoever closes
   one wakes loop 0. */
static bool have_room(struct pstrhttp__loops *h) {
    size_t max = h->srv->opt.limits.maxConnections;

    if (!max || PF_ATOMIC_LOAD(&h->count) < max)
        return true;
    PF_ATOMIC_STORE(&h->full, 1);
    if (PF_ATOMIC_LOAD(&h->count) >= max)
        return false;
    PF_ATOMIC_STORE(&h->full, 0);
    return true;
}

static void new_conn(
    struct pstrhttp__loops *h, pf_socket_t sock, const pf_sockaddr_t *peer
) {
    struct pstrhttp__conn *c = NULL;

    if (!h->wire->admit || h->wire->admit(h->srv, peer))
        c = pstrhttp__alloc(h->srv, conn_size(h->wire)); /* Zeroed */
    if (!c) {
        pf_socket_close(sock);
        return;
    }
    if (h->wire->direct)
        pstrhttp__address_text(&peer->u.sa, c->address, sizeof(c->address));
    if (!address_enter(h, c->address)) {
        pf_socket_close(sock);
        pstrhttp__free(h->srv, c, conn_size(h->wire));
        return;
    }
    PF_ATOMIC_FETCH_ADD(&h->count, 1);

    /* Responses go out whole: waiting for more only adds latency. */
    pf_socket_set_nodelay(sock, true);

    c->sock = sock;
    c->fd = -1;
    c->fresh = true;
    c->timer = PSTRHTTP__T_NONE;
    c->loop = &h->loops[h->next];
    c->proto = c + 1;
    if (h->wire->init)
        h->wire->init(c);
    h->next = (h->next + 1) % h->loopCount;
    c->state = PSTRHTTP__CONN_NEW;
    if (c->loop == &h->loops[0])
        pstrhttp__conn_adopt(c);
    else
        pstrhttp__conn_post(c);
}

void pstrhttp__accept_all(struct pstrhttp__loops *h) {
    for (int i = 0; i < ACCEPTS_PER_EVENT; i++) {
        pf_sockaddr_t peer;
        pf_socket_t sock;
        int rc;

        if (!have_room(h)) {
            listen_set(h, false);
            return;
        }

        rc = pf_accept(h->listen, &sock, &peer, PF_SOCK_NONBLOCK);
        if (rc == PF_EAGAIN)
            return;
        if (rc == PF_ECONNABORTED)
            continue;
        if (rc) {
            /* Out of descriptors or memory, most likely. The connection
               stays queued, so without a pause this would spin. */
            pstrhttp__log(
                h->srv,
                PSTRHTTP_LOG_ERROR,
                "%s: can't accept connections: %s",
                h->srv->backend->name,
                pf_strerror(rc)
            );
            h->pauseUntil = pf_time_ns() + PSTRHTTP__ACCEPT_PAUSE_NS;
            listen_set(h, false);
            return;
        }
        new_conn(h, sock, &peer);
    }
}

void pstrhttp__accept_resume(struct pstrhttp__loops *h) {
    if (h->accepting)
        return;
    if (h->pauseUntil) {
        if (pf_time_ns() < h->pauseUntil)
            return;
        h->pauseUntil = 0;
    }
    if (have_room(h)) {
        PF_ATOMIC_STORE(&h->full, 0);
        listen_set(h, true);
    }
}
