/*
 * mcp-origin-util.h - Which web origins may talk to a server transport
 *
 * Copyright (C) 2026 Copyleft Games
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal helper.  `static inline`, so nothing new is exported.
 *
 * A server on 127.0.0.1 is not private: every web page the user opens can
 * reach it.  Browsers do not apply the same-origin policy to a WebSocket
 * connect, and DNS rebinding makes the page same-origin for HTTP: the
 * attacker's name is pointed at 127.0.0.1 after the page has loaded.  Two
 * headers give it away, and a page cannot forge either one:
 *
 *  - Origin names the page's own site.  A client that is not a browser
 *    does not send it.
 *  - Host names what the page asked for.  A rebound request carries the
 *    attacker's name there; one really meant for a loopback listener
 *    carries "localhost" or an address.  It is the only sign on a
 *    same-origin GET, which has no Origin.
 *
 * "Origin equals Host" is not a test: under rebinding they are equal.
 */

#ifndef MCP_ORIGIN_UTIL_H
#define MCP_ORIGIN_UTIL_H

#include <gio/gio.h>
#include <libsoup/soup.h>
#include <string.h>

G_BEGIN_DECLS

/* In an allowlist: any origin and any Host, which is no check at all. */
#define MCP_ORIGIN_ANY "*"

/*
 * mcp_origin_plain_address:
 * @address: an address
 *
 * An IPv4 peer of a dual-stack socket shows as ::ffff:a.b.c.d, which is
 * neither loopback nor equal to the IPv4 literal it stands for.
 *
 * Returns: (transfer full): @address, or the IPv4 address it maps
 */
static inline GInetAddress *
mcp_origin_plain_address (GInetAddress *address)
{
    static const guint8 mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    const guint8 *bytes = g_inet_address_to_bytes (address);

    if (g_inet_address_get_family (address) == G_SOCKET_FAMILY_IPV6 &&
        memcmp (bytes, mapped, sizeof mapped) == 0)
    {
        return g_inet_address_new_from_bytes (bytes + sizeof mapped,
                                              G_SOCKET_FAMILY_IPV4);
    }

    return g_object_ref (address);
}

/*
 * mcp_origin_host_is_listener:
 * @host: (nullable): a host, as a URI gives it (no brackets, no port)
 * @bound_host: (nullable): the host the transport was told to bind
 * @local: (nullable): the address the connection arrived on
 *
 * Whether @host can only mean this listener.  A name proves nothing in
 * itself -- DNS is the attacker's -- so apart from the configured name
 * only "localhost", which browsers never look up, and address literals
 * count.
 *
 * Returns: %TRUE if @host names the listener
 */
static inline gboolean
mcp_origin_host_is_listener (const gchar  *host,
                             const gchar  *bound_host,
                             GInetAddress *local)
{
    g_autoptr(GInetAddress) literal = NULL;
    g_autoptr(GInetAddress) named = NULL;

    if (host == NULL || host[0] == '\0')
    {
        return FALSE;
    }

    if (bound_host != NULL && g_ascii_strcasecmp (host, bound_host) == 0)
    {
        return TRUE;
    }

    if (local == NULL)
    {
        return FALSE;
    }

    if (g_ascii_strcasecmp (host, "localhost") == 0)
    {
        return g_inet_address_get_is_loopback (local);
    }

    literal = g_inet_address_new_from_string (host);
    if (literal == NULL)
    {
        return FALSE;
    }
    named = mcp_origin_plain_address (literal);

    return g_inet_address_equal (named, local) ||
           (g_inet_address_get_is_loopback (named) &&
            g_inet_address_get_is_loopback (local));
}

/*
 * mcp_origin_port:
 *
 * Returns: the port of @uri, or its scheme's default
 */
static inline gint
mcp_origin_port (GUri *uri)
{
    gint port = g_uri_get_port (uri);

    if (port > 0)
    {
        return port;
    }

    return g_strcmp0 (g_uri_get_scheme (uri), "https") == 0 ? 443 : 80;
}

/*
 * mcp_origin_check:
 * @msg: the request
 * @allowed: (nullable) (array zero-terminated=1): origins allowed besides
 *   the listener's own; %MCP_ORIGIN_ANY allows everything
 * @bound_host: (nullable): the host the transport was told to bind
 * @tls: whether the listener speaks TLS
 * @check_host: whether a loopback listener's Host header is checked too
 *
 * Returns: %TRUE if the request may go on
 */
static inline gboolean
mcp_origin_check (SoupServerMessage   *msg,
                  const gchar * const *allowed,
                  const gchar         *bound_host,
                  gboolean             tls,
                  gboolean             check_host)
{
    SoupMessageHeaders *headers = soup_server_message_get_request_headers (msg);
    GSocketAddress *address = soup_server_message_get_local_address (msg);
    g_autoptr(GInetAddress) local = NULL;
    const gchar *origin;
    const gchar *host;
    guint port = 0;
    guint i;

    if (allowed != NULL && g_strv_contains (allowed, MCP_ORIGIN_ANY))
    {
        return TRUE;
    }

    if (address != NULL && G_IS_INET_SOCKET_ADDRESS (address))
    {
        GInetSocketAddress *inet = G_INET_SOCKET_ADDRESS (address);

        local = mcp_origin_plain_address (g_inet_socket_address_get_address (inet));
        port = g_inet_socket_address_get_port (inet);
    }

    /* get_list, not get_one: a repeated header is joined, so it matches
     * nothing rather than being judged by one of its values. */
    origin = soup_message_headers_get_list (headers, "Origin");
    if (origin != NULL &&
        !(allowed != NULL && g_strv_contains (allowed, origin)))
    {
        g_autoptr(GUri) uri = g_uri_parse (origin, G_URI_FLAGS_NONE, NULL);

        /* "null", a sandboxed page, does not parse and is refused. */
        if (uri == NULL ||
            g_strcmp0 (g_uri_get_scheme (uri), tls ? "https" : "http") != 0 ||
            mcp_origin_port (uri) != (gint) port ||
            !mcp_origin_host_is_listener (g_uri_get_host (uri), bound_host, local))
        {
            return FALSE;
        }
    }

    /* Off loopback a Host may be any name the machine is known by, and
     * only the application knows them. */
    if (!check_host || local == NULL || !g_inet_address_get_is_loopback (local))
    {
        return TRUE;
    }

    /* Only HTTP/1.0 may leave Host out, and no browser does. */
    host = soup_message_headers_get_list (headers, "Host");
    if (host != NULL)
    {
        g_autofree gchar *url = g_strconcat ("http://", host, "/", NULL);
        g_autoptr(GUri) uri = g_uri_parse (url, G_URI_FLAGS_NONE, NULL);

        if (uri == NULL)
        {
            return FALSE;
        }
        if (mcp_origin_host_is_listener (g_uri_get_host (uri), bound_host, local))
        {
            return TRUE;
        }

        /* Behind a reverse proxy Host is the public name, which is the
         * one the allowed origin has. */
        for (i = 0; allowed != NULL && allowed[i] != NULL; i++)
        {
            g_autoptr(GUri) entry = g_uri_parse (allowed[i], G_URI_FLAGS_NONE, NULL);

            if (entry != NULL && g_uri_get_host (entry) != NULL &&
                g_ascii_strcasecmp (g_uri_get_host (entry), g_uri_get_host (uri)) == 0)
            {
                return TRUE;
            }
        }

        return FALSE;
    }

    return TRUE;
}

G_END_DECLS

#endif /* MCP_ORIGIN_UTIL_H */
