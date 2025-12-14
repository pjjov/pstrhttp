/*  pstrhttp -- Pstring wrapper for libmicrohttpd

    Copyright 2025 Предраг Јовановић
    SPDX-FileCopyrightText: 2025 Предраг Јовановић
    SPDX-License-Identifier: Apache-2.0
*/

#ifndef PSTRING_HTTP_H
#define PSTRING_HTTP_H

#ifndef PSTR_INLINE
    #define PSTR_INLINE static inline
#endif

#ifndef PSTR_API
    #define PSTR_API
#endif

typedef struct pstrhttp_t pstrhttp_t;

typedef struct allocator_t allocator_t;
typedef struct pstring_t pstring_t;
typedef struct pstrdict_t pstrdict_t;

struct pstrhttp_opt {
    int port;
    int daemonFlags;
    allocator_t *allocator;
};

/** Opens HTTP server socket using provided options. **/
PSTR_API pstrhttp_t *pstrhttp_open(struct pstrhttp_opt *options);

/** Closes the previously opened `server`, if not `NULL`. **/
PSTR_API void pstrhttp_close(pstrhttp_t *server);

#endif
