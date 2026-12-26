/*
 * test-http-peers.c - The HTTP and WebSocket transports against real peers
 *
 * Copyright (C) 2026 Copyleft Games
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Three groups: which web origins and Host headers a server transport
 * takes, what a client does with a Streamable HTTP server's session and
 * endpoint, and what happens to a connection that is abandoned before it
 * is made.  Requests a browser would send are written to a plain socket,
 * so that what is on the wire is exactly what the test says.
 */

#define MCP_COMPILATION
#include "mcp.h"
#include "mcp-http-transport.h"
#include "mcp-http-server-transport.h"
#include "mcp-websocket-transport.h"
#include "mcp-websocket-server-transport.h"
#undef MCP_COMPILATION

#include <libsoup/soup.h>
#include <string.h>

/* ========================================================================== */
/* Helpers                                                                    */
/* ========================================================================== */

static void
pump (guint milliseconds)
{
    gint64 deadline = g_get_monotonic_time () + milliseconds * 1000;

    while (g_get_monotonic_time () < deadline)
    {
        if (!g_main_context_iteration (NULL, FALSE))
        {
            g_usleep (500);
        }
    }
}

/* Turn the loop until @condition, for at most 5 s. */
#define PUMP_UNTIL(condition)                                               \
    G_STMT_START {                                                          \
        gint64 deadline_ = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;    \
        while (!(condition) && g_get_monotonic_time () < deadline_)         \
        {                                                                   \
            if (!g_main_context_iteration (NULL, FALSE))                    \
                g_usleep (500);                                             \
        }                                                                   \
        g_assert_true (condition);                                          \
    } G_STMT_END

/*
 * Sends @request, with every %PORT% in it replaced, to the loopback port
 * and returns the start of the answer.  The connect is blocking: the
 * kernel completes it before the server, on this thread, accepts.
 */
static gchar *
exchange (guint        port,
          const gchar *request)
{
    g_autoptr(GSocketClient) socket_client = g_socket_client_new ();
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GString) wire = g_string_new (request);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *port_text = g_strdup_printf ("%u", port);
    gchar buffer[8192];
    gssize n;
    GSocket *raw;

    g_string_replace (wire, "%PORT%", port_text, 0);

    connection = g_socket_client_connect_to_host (socket_client, "127.0.0.1",
                                                  (guint16) port, NULL, &error);
    g_assert_no_error (error);
    g_assert_true (g_output_stream_write_all (
        g_io_stream_get_output_stream (G_IO_STREAM (connection)),
        wire->str, wire->len, NULL, NULL, &error));
    g_assert_no_error (error);

    raw = g_socket_connection_get_socket (connection);
    PUMP_UNTIL (g_socket_condition_check (raw, G_IO_IN) & G_IO_IN);
    /* Headers and body may be two writes. */
    pump (50);

    n = g_socket_receive (raw, buffer, sizeof buffer - 1, NULL, &error);
    g_assert_no_error (error);
    g_assert_cmpint (n, >, 0);
    buffer[n] = '\0';

    return g_strdup (buffer);
}

static void
assert_status (guint        port,
               const gchar *request,
               guint        status)
{
    g_autofree gchar *answer = exchange (port, request);
    g_autofree gchar *prefix = g_strdup_printf ("HTTP/1.1 %u ", status);

    if (!g_str_has_prefix (answer, prefix))
    {
        g_error ("expected %u for:\n%s\ngot:\n%s", status, request, answer);
    }
}

static McpHttpServerTransport *
start_http_server (const gchar *host)
{
    McpHttpServerTransport *transport;

    transport = mcp_http_server_transport_new_full (host, 0);
    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (mcp_transport_is_connected (MCP_TRANSPORT (transport)));

    return transport;
}

static McpWebSocketServerTransport *
start_websocket_server (const gchar *origin)
{
    McpWebSocketServerTransport *transport;

    transport = mcp_websocket_server_transport_new (0);
    mcp_websocket_server_transport_set_origin (transport, origin);
    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (mcp_transport_is_connected (MCP_TRANSPORT (transport)));

    return transport;
}

static void
stop_transport (gpointer transport)
{
    mcp_transport_disconnect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    pump (50);
}

/* ========================================================================== */
/* Which origins and hosts a server takes                                     */
/* ========================================================================== */

#define PING "{\"jsonrpc\":\"2.0\",\"method\":\"x\"}"

/* A POST with the given Host and extra header lines. */
#define POST(host, extra)                       \
    "POST / HTTP/1.1\r\n"                       \
    "Host: " host "\r\n"                        \
    extra                                       \
    "Content-Type: application/json\r\n"        \
    "Content-Length: 30\r\n\r\n" PING

G_STATIC_ASSERT (sizeof PING - 1 == 30);

/*
 * There was no Origin or Host check at all, so once a page's own name had
 * been pointed at 127.0.0.1 the page could use the server like any client.
 */
static void
test_http_refuses_web_pages (void)
{
    g_autoptr(McpHttpServerTransport) server = start_http_server ("127.0.0.1");
    guint port = mcp_http_server_transport_get_actual_port (server);

    /* No browser: no Origin, whatever name for loopback was used. */
    assert_status (port, POST ("127.0.0.1:%PORT%", ""), 202);
    assert_status (port, POST ("localhost:%PORT%", ""), 202);
    assert_status (port, POST ("[::1]:%PORT%", ""), 202);

    /* The server's own pages. */
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: http://127.0.0.1:%PORT%\r\n"), 202);
    assert_status (port, POST ("localhost:%PORT%",
                               "Origin: http://localhost:%PORT%\r\n"), 202);

    /* A page elsewhere, and one that has rebound its name. */
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: https://evil.example\r\n"), 403);
    assert_status (port, POST ("evil.example:%PORT%",
                               "Origin: http://evil.example:%PORT%\r\n"), 403);
    /* A sandboxed page, another local port, the wrong scheme, a lookalike
     * and two Origins. */
    assert_status (port, POST ("127.0.0.1:%PORT%", "Origin: null\r\n"), 403);
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: http://localhost:1\r\n"), 403);
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: https://localhost:%PORT%\r\n"), 403);
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: http://127.0.0.1.evil.example:%PORT%\r\n"), 403);
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: http://127.0.0.1:%PORT%\r\n"
                               "Origin: http://evil.example\r\n"), 403);

    /* A rebound page's GET has no Origin; Host gives it away. */
    assert_status (port,
                   "GET /sse HTTP/1.1\r\n"
                   "Host: evil.example:%PORT%\r\n"
                   "Accept: text/event-stream\r\n\r\n", 403);
    g_assert_false (mcp_http_server_transport_has_client (server));

    stop_transport (server);
}

static void
test_http_allowed_origins (void)
{
    const gchar * const one[] = { "https://app.example", NULL };
    const gchar * const any[] = { "*", NULL };
    g_autoptr(McpHttpServerTransport) server = start_http_server ("127.0.0.1");
    g_auto(GStrv) read_back = NULL;
    guint port = mcp_http_server_transport_get_actual_port (server);

    g_assert_null (mcp_http_server_transport_get_allowed_origins (server));

    mcp_http_server_transport_set_allowed_origins (server, one);
    g_object_get (server, "allowed-origins", &read_back, NULL);
    g_assert_cmpstrv (read_back, one);

    /* The page itself, and the reverse proxy it is served through. */
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: https://app.example\r\n"), 202);
    assert_status (port, POST ("app.example",
                               "Origin: https://app.example\r\n"), 202);
    assert_status (port, POST ("127.0.0.1:%PORT%",
                               "Origin: https://evil.example\r\n"), 403);
    assert_status (port, POST ("evil.example", ""), 403);

    mcp_http_server_transport_set_allowed_origins (server, any);
    assert_status (port, POST ("evil.example",
                               "Origin: https://evil.example\r\n"), 202);

    /* A token is something a rebound page does not have, so Host is left
     * alone -- but a foreign page is still not a client. */
    mcp_http_server_transport_set_allowed_origins (server, NULL);
    mcp_http_server_transport_set_auth_token (server, "secret");
    mcp_http_server_transport_set_require_auth (server, TRUE);
    assert_status (port, POST ("mcp.example",
                               "Authorization: Bearer secret\r\n"), 202);
    assert_status (port, POST ("mcp.example",
                               "Authorization: Bearer secret\r\n"
                               "Origin: https://evil.example\r\n"), 403);

    stop_transport (server);
}

#define UPGRADE(extra)                                      \
    "GET / HTTP/1.1\r\n"                                    \
    "Host: 127.0.0.1:%PORT%\r\n"                            \
    "Connection: Upgrade\r\n"                               \
    "Upgrade: websocket\r\n"                                \
    "Sec-WebSocket-Version: 13\r\n"                         \
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"       \
    extra "\r\n"

/* A browser lets any page open a WebSocket to anywhere, and by default
 * every one was taken. */
static void
test_websocket_refuses_web_pages (void)
{
    g_autoptr(McpWebSocketServerTransport) server = start_websocket_server (NULL);
    guint port = mcp_websocket_server_transport_get_actual_port (server);

    assert_status (port, UPGRADE ("Origin: https://evil.example\r\n"), 403);
    assert_status (port, UPGRADE ("Origin: null\r\n"), 403);
    g_assert_false (mcp_websocket_server_transport_has_client (server));

    assert_status (port, UPGRADE ("Origin: http://127.0.0.1:%PORT%\r\n"), 101);
    PUMP_UNTIL (!mcp_websocket_server_transport_has_client (server));
    assert_status (port, UPGRADE (""), 101);

    stop_transport (server);
}

static void
test_websocket_origin_setting (void)
{
    g_autoptr(McpWebSocketServerTransport) one = start_websocket_server ("https://app.example");
    g_autoptr(McpWebSocketServerTransport) any = start_websocket_server ("*");
    guint port = mcp_websocket_server_transport_get_actual_port (one);

    assert_status (port, UPGRADE ("Origin: https://evil.example\r\n"), 403);
    assert_status (port, UPGRADE (""), 403);
    assert_status (port, UPGRADE ("Origin: https://app.example\r\n"), 101);

    port = mcp_websocket_server_transport_get_actual_port (any);
    assert_status (port, UPGRADE ("Origin: https://evil.example\r\n"), 101);
    PUMP_UNTIL (!mcp_websocket_server_transport_has_client (any));
    assert_status (port, UPGRADE (""), 101);

    stop_transport (one);
    stop_transport (any);
}

/* Every address @server listens on is loopback, or not every one is. */
static gboolean
listens_on_loopback_only (SoupServer *server)
{
    GSList *listeners = soup_server_get_listeners (server);
    GSList *l;
    gboolean only = TRUE;

    g_assert_nonnull (listeners);
    for (l = listeners; l != NULL; l = l->next)
    {
        g_autoptr(GSocketAddress) address = NULL;

        address = g_socket_get_local_address (l->data, NULL);
        g_assert_nonnull (address);
        only = only && g_inet_address_get_is_loopback (
            g_inet_socket_address_get_address (G_INET_SOCKET_ADDRESS (address)));
    }
    g_slist_free (listeners);

    return only;
}

/* No host used to mean every network the machine is on. */
static void
test_default_host_is_loopback (void)
{
    g_autoptr(McpHttpServerTransport) http = start_http_server (NULL);
    g_autoptr(McpHttpServerTransport) wide = start_http_server ("*");
    g_autoptr(McpWebSocketServerTransport) ws = start_websocket_server (NULL);

    g_assert_true (listens_on_loopback_only (
        mcp_http_server_transport_get_soup_server (http)));
    g_assert_true (listens_on_loopback_only (
        mcp_websocket_server_transport_get_soup_server (ws)));
    g_assert_false (listens_on_loopback_only (
        mcp_http_server_transport_get_soup_server (wide)));

    stop_transport (http);
    stop_transport (wide);
    stop_transport (ws);
}

/* ========================================================================== */
/* A notification from inside a handler                                       */
/* ========================================================================== */

static McpToolResult *
chatty_tool (McpServer   *server,
             const gchar *name,
             JsonObject  *arguments,
             gpointer     user_data)
{
    McpToolResult *result;

    (void) name;
    (void) arguments;
    (void) user_data;

    mcp_server_send_progress (server, "tok", 0.5, 1);

    result = mcp_tool_result_new (FALSE);
    mcp_tool_result_add_text (result, "the-result");
    return result;
}

static gchar *
post_json (guint        port,
           const gchar *accept,
           const gchar *json)
{
    g_autofree gchar *request = NULL;

    request = g_strdup_printf ("POST / HTTP/1.1\r\n"
                               "Host: 127.0.0.1\r\n"
                               "Accept: %s\r\n"
                               "Content-Type: application/json\r\n"
                               "Content-Length: %" G_GSIZE_FORMAT "\r\n\r\n%s",
                               accept, strlen (json), json);
    return exchange (port, request);
}

/*
 * The first message sent while a POST was dispatched became its answer, so
 * a tool that reported progress answered its caller with that and the result
 * was lost.
 */
static void
test_notification_is_not_the_answer (void)
{
    g_autoptr(McpHttpServerTransport) transport = NULL;
    g_autoptr(McpServer) server = mcp_server_new ("chatty", "1.0.0");
    g_autoptr(McpTool) tool = mcp_tool_new ("chat", "Reports, then answers");
    guint port;
    guint i;

    transport = mcp_http_server_transport_new_full ("127.0.0.1", 0);
    mcp_server_add_tool (server, tool, chatty_tool, NULL, NULL);
    mcp_server_set_transport (server, MCP_TRANSPORT (transport));
    mcp_server_start_async (server, NULL, NULL, NULL);
    PUMP_UNTIL (mcp_session_get_state (MCP_SESSION (server)) == MCP_SESSION_STATE_CONNECTING);
    port = mcp_http_server_transport_get_actual_port (transport);

    {
        g_autofree gchar *answer = post_json (port, "application/json",
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
            "\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
            "\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}}");
        g_autofree gchar *ready = post_json (port, "application/json",
            "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

        g_assert_nonnull (strstr (answer, "\"serverInfo\""));
        g_assert_true (g_str_has_prefix (ready, "HTTP/1.1 202 "));
    }

    /* A client that reads event streams gets both, in order. */
    {
        g_autofree gchar *answer = post_json (port,
            "application/json, text/event-stream",
            "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
            "\"params\":{\"name\":\"chat\"}}");
        const gchar *progress = strstr (answer, "notifications/progress");
        const gchar *result = strstr (answer, "the-result");

        g_assert_nonnull (strstr (answer, "text/event-stream"));
        g_assert_nonnull (progress);
        g_assert_nonnull (result);
        g_assert_true (progress < result);
    }

    /* One that does not gets its result, whatever type its id has; the
     * progress has nowhere to go, which the server says. */
    for (i = 0; i < 3; i++)
    {
        const gchar * const ids[] = { "3", "\"four\"", "5.0" };
        g_autofree gchar *json = NULL;
        g_autofree gchar *answer = NULL;

        json = g_strdup_printf ("{\"jsonrpc\":\"2.0\",\"id\":%s,\"method\":\"tools/call\","
                                "\"params\":{\"name\":\"chat\"}}", ids[i]);
        g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "*No client connected*");
        answer = post_json (port, "application/json", json);
        g_test_assert_expected_messages ();

        g_assert_true (g_str_has_prefix (answer, "HTTP/1.1 200 "));
        g_assert_nonnull (strstr (answer, "the-result"));
        g_assert_null (strstr (answer, "notifications/progress"));
    }

    mcp_server_stop (server);
    pump (50);
}

/* ========================================================================== */
/* A client and a Streamable HTTP server's session                            */
/* ========================================================================== */

typedef struct
{
    guint        get_status;        /* for a GET that names no session */
    gboolean     sse_answers;
    const gchar *endpoint;          /* data of the GET's endpoint event */
    guint        gets_with_session;
    guint        posts_without_session;
    gchar       *last_target;       /* path?query of the last POST */
} StreamableServer;

static void
streamable_handler (SoupServer        *server,
                    SoupServerMessage *msg,
                    const char        *path,
                    GHashTable        *query,
                    gpointer           user_data)
{
    StreamableServer *self = user_data;
    SoupMessageHeaders *headers = soup_server_message_get_response_headers (msg);
    const gchar *session;
    const gchar *data;
    g_autoptr(GBytes) body = NULL;
    g_autofree gchar *reply = NULL;
    GUri *uri = soup_server_message_get_uri (msg);

    (void) server;
    (void) query;

    session = soup_message_headers_get_one (
        soup_server_message_get_request_headers (msg), "Mcp-Session-Id");

    if (g_strcmp0 (soup_server_message_get_method (msg), "GET") == 0)
    {
        if (session != NULL)
        {
            self->gets_with_session++;
        }
        if (self->get_status != SOUP_STATUS_OK &&
            (session == NULL || self->get_status == SOUP_STATUS_METHOD_NOT_ALLOWED))
        {
            soup_server_message_set_status (msg, self->get_status, NULL);
            return;
        }

        soup_message_headers_replace (headers, "Content-Type", "text/event-stream");
        soup_message_headers_set_encoding (headers, SOUP_ENCODING_CHUNKED);
        soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
        if (self->endpoint != NULL)
        {
            g_autofree gchar *event = NULL;

            event = g_strdup_printf ("event: endpoint\ndata: %s\n\n", self->endpoint);
            soup_message_body_append (soup_server_message_get_response_body (msg),
                                      SOUP_MEMORY_COPY, event, strlen (event));
        }
        return;
    }

    g_free (self->last_target);
    self->last_target = g_strconcat (path, g_uri_get_query (uri) != NULL ? "?" : "",
                                     g_uri_get_query (uri), NULL);

    body = soup_message_body_flatten (soup_server_message_get_request_body (msg));
    data = g_bytes_get_data (body, NULL);
    if (g_strstr_len (data, (gssize) g_bytes_get_size (body), "\"initialize\"") == NULL)
    {
        if (g_strcmp0 (session, "the-session") != 0)
        {
            self->posts_without_session++;
        }
        soup_server_message_set_status (msg, SOUP_STATUS_ACCEPTED, NULL);
        return;
    }

    /* mcp-glib's client counts its request ids from 1. */
    reply = g_strdup_printf ("%s{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"result\":{"
                             "\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
                             "\"serverInfo\":{\"name\":\"s\",\"version\":\"1\"}}}%s",
                             self->sse_answers ? "event: message\ndata: " : "",
                             self->sse_answers ? "\n\n" : "");
    soup_message_headers_replace (headers, "Mcp-Session-Id", "the-session");
    soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response (msg,
                                      self->sse_answers ? "text/event-stream"
                                                        : "application/json",
                                      SOUP_MEMORY_COPY, reply, strlen (reply));
}

static SoupServer *
listen_local (SoupServerCallback  handler,
              gpointer            user_data,
              gchar             **url)
{
    SoupServer *server = soup_server_new (NULL, NULL);
    g_autoptr(GError) error = NULL;
    GSList *uris;

    soup_server_add_handler (server, NULL, handler, user_data, NULL);
    g_assert_true (soup_server_listen_local (server, 0, 0, &error));
    g_assert_no_error (error);

    uris = soup_server_get_uris (server);
    *url = g_strdup_printf ("http://127.0.0.1:%d", g_uri_get_port (uris->data));
    g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

    return server;
}

typedef struct
{
    gboolean  finished;
    GError   *error;
} Outcome;

static void
on_client_connected (GObject      *source,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    Outcome *outcome = user_data;

    mcp_client_connect_finish (MCP_CLIENT (source), result, &outcome->error);
    outcome->finished = TRUE;
}

/*
 * The session a Streamable HTTP server hands out with its answer to
 * initialize was never read, so everything after it went without one; and
 * a server that refuses a GET before there is a session, or has none to
 * offer, failed the initialize that was on its way.
 */
static void
check_streamable (guint    get_status,
                  gboolean sse_answers)
{
    StreamableServer state = { get_status, sse_answers, NULL, 0, 0, NULL };
    g_autofree gchar *url = NULL;
    g_autoptr(SoupServer) server = listen_local (streamable_handler, &state, &url);
    g_autoptr(McpHttpTransport) transport = mcp_http_transport_new (url);
    g_autoptr(McpClient) client = mcp_client_new ("t", "1");
    Outcome outcome = { FALSE, NULL };

    mcp_client_set_transport (client, MCP_TRANSPORT (transport));
    mcp_client_connect_async (client, NULL, on_client_connected, &outcome);
    PUMP_UNTIL (outcome.finished);
    g_assert_no_error (outcome.error);

    g_assert_cmpstr (mcp_http_transport_get_session_id (transport), ==, "the-session");
    g_assert_nonnull (state.last_target);
    g_assert_cmpuint (state.posts_without_session, ==, 0);

    if (get_status == SOUP_STATUS_BAD_REQUEST)
    {
        PUMP_UNTIL (state.gets_with_session == 1);
    }

    g_object_run_dispose (G_OBJECT (client));
    stop_transport (transport);
    soup_server_disconnect (server);
    g_free (state.last_target);
}

static void
test_session_from_post (void)
{
    check_streamable (SOUP_STATUS_OK, FALSE);
    check_streamable (SOUP_STATUS_OK, TRUE);
}

static void
test_get_not_offered (void)
{
    check_streamable (SOUP_STATUS_METHOD_NOT_ALLOWED, TRUE);
}

static void
test_get_wants_session (void)
{
    check_streamable (SOUP_STATUS_BAD_REQUEST, TRUE);
}

/* The path a POST goes to when the GET stream announces @endpoint. */
static void
check_endpoint (const gchar *endpoint,
                const gchar *configured,
                const gchar *expected)
{
    StreamableServer state = { SOUP_STATUS_OK, FALSE, endpoint, 0, 0, NULL };
    g_autofree gchar *url = NULL;
    g_autoptr(SoupServer) server = listen_local (streamable_handler, &state, &url);
    g_autoptr(McpHttpTransport) transport = mcp_http_transport_new (url);
    g_autoptr(JsonNode) message = json_from_string (PING, NULL);

    mcp_http_transport_set_sse_endpoint (transport, "/events");
    mcp_http_transport_set_post_endpoint (transport, configured);
    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (mcp_transport_is_connected (MCP_TRANSPORT (transport)));
    pump (100);

    mcp_transport_send_message_async (MCP_TRANSPORT (transport), message,
                                      NULL, NULL, NULL);
    PUMP_UNTIL (state.last_target != NULL);
    g_assert_cmpstr (state.last_target, ==, expected);

    stop_transport (transport);
    soup_server_disconnect (server);
    g_free (state.last_target);
}

static void
test_endpoint_event (void)
{
    check_endpoint ("/messages?sessionId=a%2Fb", NULL, "/messages?sessionId=a%2Fb");
    /* What the application set is what it wants. */
    check_endpoint ("/messages?sessionId=1", "/mine", "/mine");
    /* The token would go there. */
    check_endpoint ("http://127.0.0.2:1/steal", NULL, "/");
    check_endpoint ("//evil.example/steal", NULL, "/");
}

/* ========================================================================== */
/* Connections abandoned before they are made                                 */
/* ========================================================================== */

/* Accepts a request and never answers it. */
static void
silent_handler (SoupServer        *server,
                SoupServerMessage *msg,
                const char        *path,
                GHashTable        *query,
                gpointer           user_data)
{
    guint *requests = user_data;

    (void) server;
    (void) path;
    (void) query;

    (*requests)++;
    soup_server_message_pause (msg);
}

/*
 * The GET's callback was handed a bare self, and comes from the main loop
 * after the cancel: dropping a transport that was still connecting had it
 * look at freed memory.
 */
static void
test_http_dropped_while_connecting (void)
{
    guint requests = 0;
    g_autofree gchar *url = NULL;
    g_autoptr(SoupServer) server = listen_local (silent_handler, &requests, &url);
    McpHttpTransport *transport = mcp_http_transport_new (url);

    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (requests == 1);

    g_object_add_weak_pointer (G_OBJECT (transport), (gpointer *) &transport);
    g_object_unref (transport);
    g_assert_null (transport);
    pump (100);

    soup_server_disconnect (server);
}

/* An abandoned attempt's answer is not the next attempt's. */
static void
test_http_reconnect_ignores_old_attempt (void)
{
    guint requests = 0;
    g_autofree gchar *url = NULL;
    g_autoptr(SoupServer) server = listen_local (silent_handler, &requests, &url);
    g_autoptr(McpHttpTransport) transport = mcp_http_transport_new (url);

    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (requests == 1);
    mcp_transport_disconnect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (requests == 2);
    g_assert_cmpint (mcp_transport_get_state (MCP_TRANSPORT (transport)), ==,
                     MCP_TRANSPORT_STATE_CONNECTING);

    stop_transport (transport);
    soup_server_disconnect (server);
}

static void
on_transport_connected (GObject      *source,
                        GAsyncResult *result,
                        gpointer      user_data)
{
    Outcome *outcome = user_data;

    mcp_transport_connect_finish (MCP_TRANSPORT (source), result, &outcome->error);
    outcome->finished = TRUE;
}

/*
 * A disconnect cancelled the handshake, and the cancelled branch answered
 * nobody: the connect callback never ran, and the task and the transport
 * kept each other alive.
 */
static void
test_websocket_disconnect_while_connecting (void)
{
    guint requests = 0;
    g_autofree gchar *url = NULL;
    g_autofree gchar *ws_url = NULL;
    g_autoptr(SoupServer) server = listen_local (silent_handler, &requests, &url);
    McpWebSocketTransport *transport;
    Outcome outcome = { FALSE, NULL };

    ws_url = g_strconcat ("ws", url + strlen ("http"), NULL);
    transport = mcp_websocket_transport_new (ws_url);
    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL,
                                 on_transport_connected, &outcome);
    PUMP_UNTIL (requests == 1);

    mcp_transport_disconnect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (outcome.finished);
    g_assert_error (outcome.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error (&outcome.error);
    pump (50);

    g_object_add_weak_pointer (G_OBJECT (transport), (gpointer *) &transport);
    g_object_unref (transport);
    g_assert_null (transport);

    soup_server_disconnect (server);
}

/* The first handshake is refused, and the second never answered. */
static void
refuse_once_handler (SoupServer        *server,
                     SoupServerMessage *msg,
                     const char        *path,
                     GHashTable        *query,
                     gpointer           user_data)
{
    silent_handler (server, msg, path, query, user_data);

    if (*(guint *) user_data == 1)
    {
        soup_server_message_set_status (msg, SOUP_STATUS_SERVICE_UNAVAILABLE, NULL);
        soup_server_message_unpause (msg);
    }
}

/* Nothing holds a transport that is reconnecting, so dropping it there had
 * the handshake's answer written into freed memory. */
static void
test_websocket_dropped_while_reconnecting (void)
{
    guint requests = 0;
    g_autofree gchar *url = NULL;
    g_autofree gchar *ws_url = NULL;
    g_autoptr(SoupServer) server = listen_local (refuse_once_handler, &requests, &url);
    McpWebSocketTransport *transport;

    ws_url = g_strconcat ("ws", url + strlen ("http"), NULL);
    transport = mcp_websocket_transport_new (ws_url);
    mcp_websocket_transport_set_reconnect_delay (transport, 1);

    g_test_expect_message (NULL, G_LOG_LEVEL_WARNING, "WebSocket connection failed*");
    mcp_transport_connect_async (MCP_TRANSPORT (transport), NULL, NULL, NULL);
    PUMP_UNTIL (requests == 2);
    g_test_assert_expected_messages ();

    g_object_add_weak_pointer (G_OBJECT (transport), (gpointer *) &transport);
    g_object_unref (transport);
    g_assert_null (transport);
    pump (100);

    soup_server_disconnect (server);
}

int
main (int argc, char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/mcp/http-peers/origin/http-refuses-web-pages",
                     test_http_refuses_web_pages);
    g_test_add_func ("/mcp/http-peers/origin/http-allowed-origins",
                     test_http_allowed_origins);
    g_test_add_func ("/mcp/http-peers/origin/websocket-refuses-web-pages",
                     test_websocket_refuses_web_pages);
    g_test_add_func ("/mcp/http-peers/origin/websocket-origin-setting",
                     test_websocket_origin_setting);
    g_test_add_func ("/mcp/http-peers/origin/default-host-is-loopback",
                     test_default_host_is_loopback);
    g_test_add_func ("/mcp/http-peers/server/notification-is-not-the-answer",
                     test_notification_is_not_the_answer);
    g_test_add_func ("/mcp/http-peers/client/session-from-post",
                     test_session_from_post);
    g_test_add_func ("/mcp/http-peers/client/get-not-offered",
                     test_get_not_offered);
    g_test_add_func ("/mcp/http-peers/client/get-wants-session",
                     test_get_wants_session);
    g_test_add_func ("/mcp/http-peers/client/endpoint-event",
                     test_endpoint_event);
    g_test_add_func ("/mcp/http-peers/abandoned/http-dropped-while-connecting",
                     test_http_dropped_while_connecting);
    g_test_add_func ("/mcp/http-peers/abandoned/http-reconnect-ignores-old-attempt",
                     test_http_reconnect_ignores_old_attempt);
    g_test_add_func ("/mcp/http-peers/abandoned/websocket-disconnect-while-connecting",
                     test_websocket_disconnect_while_connecting);
    g_test_add_func ("/mcp/http-peers/abandoned/websocket-dropped-while-reconnecting",
                     test_websocket_dropped_while_reconnecting);

    return g_test_run ();
}
