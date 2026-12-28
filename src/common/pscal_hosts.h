#ifndef PSCAL_HOSTS_H
#define PSCAL_HOSTS_H

#include <netdb.h>
#include <stdbool.h>

/* Portable wrapper that consults the iOS container hosts file when available.
 *
 * Some builds provide a custom implementation (e.g. iOS interposer), but the
 * API surface remains the same. */
int pscalHostsGetAddrInfo(const char *node, const char *service,
                          const struct addrinfo *hints, struct addrinfo **res);
void pscalHostsFreeAddrInfo(struct addrinfo *ai);
#if defined(PSCAL_TARGET_IOS)
/* The system's getaddrinfo, given as lookup, with its freeaddrinfo. It holds libc's locks while it waits for a name server,
 * so it runs on a thread that no kill reaches: the task that asked can end at once. */
int pscalHostsSystemLookup(int (*lookup)(const char *, const char *, const struct addrinfo *, struct addrinfo **),
                           void (*release)(struct addrinfo *),
                           const char *node, const char *service,
                           const struct addrinfo *hints, struct addrinfo **res);
#endif
const char *pscalHostsGetContainerPath(void);
bool pscalHostsLogEnabled(void);
void pscalHostsSetLogEnabled(int enabled); /* -1 auto/env, 0 off, 1 on */

#endif /* PSCAL_HOSTS_H */
