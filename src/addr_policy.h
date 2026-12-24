/* addr_policy.h - pure network-order address classification.
 *
 * The web_fetch non-public-address guard's predicate. No platform
 * headers: the caller passes the address bytes from getaddrinfo
 * (sin_addr.s_addr / sin6_addr.s6_addr, already network order).
 *
 * "Public" means globally routable unicast. Refused: loopback, private
 * (RFC 1918, IPv6 ULA fc00::/7), link-local (169.254/16, fe80::/10 and
 * the deprecated site-local fec0::/10), CGNAT 100.64/10, unspecified
 * 0/8 and ::, multicast 224/4 and ff00::/8, reserved 240/4, IETF /
 * documentation / benchmark ranges (192.0.0.0/24, 192.0.2.0/24,
 * 192.88.99.0/24, 198.18/15, 198.51.100/24, 203.0.113/24,
 * 2001:db8::/32, 2001:2::/48, 100::/64) and IPv4-mapped/compatible
 * IPv6 addresses (::ffff:a.b.c.d, ::a.b.c.d) classified by the embedded
 * IPv4 address (NAT64 64:ff9b::/96 is classified the same way).
 */

#ifndef NM_ADDR_POLICY_H
#define NM_ADDR_POLICY_H

/* af: 4 or 6; bytes: 4 or 16 network-order address bytes. Returns 1
 * when the address is public (globally routable unicast), 0 otherwise
 * (including an unsupported family). */
int nm_addr_is_public(int af, const unsigned char *bytes);

#endif /* NM_ADDR_POLICY_H */
