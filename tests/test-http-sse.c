/*
 * test-http-sse.c - End-to-end tests for the HTTP transports' SSE stream
 *
 * Copyright (C) 2026 Copyleft Games
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The HTTP transports are covered elsewhere only by property and
 * construction tests, so nothing had ever driven a byte between them.
 * Everything here is about the stream after the first event: a response
 * that libsoup closes because nothing asked for chunked encoding, event
 * state kept in function-level statics that two clients share, and a
 * server whose SSE lines end in CRLF.
 */

#define MCP_COMPILATION
#include "mcp.h"
#include "mcp-http-transport.h"
#include "mcp-http-server-transport.h"
#undef MCP_COMPILATION

#include <libsoup/soup.h>
#include <string.h>

/* ========================================================================== */
/* Helpers                                                                    */
/* ========================================================================== */

typedef struct
{
    GPtrArray *received;    /* gchar * — serialised inbound frames */
    GError    *last_error;
} Peer;

static Peer *
peer_new (void)
{
    Peer *peer = g_new0 (Peer, 1);

    peer->received = g_ptr_array_new_with_free_func (g_free);
    return peer;
}

static void
peer_free (Peer *peer)
{
    g_ptr_array_unref (peer->received);
    g_clear_error (&peer->last_error);
    g_free (peer);
}

static void
on_peer_message (McpTransport *transport,
                 JsonNode     *message,
                 gpointer      user_data)
{
    Peer *peer = user_data;
    g_autoptr(JsonGenerator) generator = json_generator_new ();

    (void) transport;

    json_generator_set_root (generator, message);
    g_ptr_array_add (peer->received, json_generator_to_data (generator, NULL));
}

static void
on_peer_error (McpTransport *transport,
               GError       *error,
               gpointer      user_data)
{
    Peer *peer = user_data;

    (void) transport;

    g_clear_error (&peer->last_error);
    peer->last_error = g_error_copy (error);
}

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

static gboolean
pump_until_frames (Peer  *peer,
                   guint  count,
                   guint  milliseconds)
{
    gint64 deadline = g_get_monotonic_time () + milliseconds * 1000;

    while (peer->received->len < count && g_get_monotonic_time () < deadline)
    {
        if (!g_main_context_iteration (NULL, FALSE))
        {
            g_usleep (500);
        }
    }

    return peer->received->len >= count;
}

static JsonNode *
make_notification (const gchar *method)
{
    g_autoptr(JsonBuilder) builder = json_builder_new ();

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "jsonrpc");
    json_builder_add_string_value (builder, "2.0");
    json_builder_set_member_name (builder, "method");
    json_builder_add_string_value (builder, method);
    json_builder_end_object (builder);

    return json_builder_get_root (builder);
}

static gboolean
peer_saw (Peer        *peer,
          const gchar *needle)
{
    guint i;

    for (i = 0; i < peer->received->len; i++)
    {
        if (strstr (g_ptr_array_index (peer->received, i), needle) != NULL)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/* Connect a transport and turn the loop until it says so. */
static gboolean
connect_transport (McpTransport *transport,
                   guint         milliseconds)
{
    gint64 deadline;

    mcp_transport_connect_async (transport, NULL, NULL, NULL);

    deadline = g_get_monotonic_time () + milliseconds * 1000;
    while (!mcp_transport_is_connected (transport)
           && g_get_monotonic_time () < deadline)
    {
        if (!g_main_context_iteration (NULL, FALSE))
        {
            g_usleep (500);
        }
    }

    return mcp_transport_is_connected (transport);
}

/* ========================================================================== */
/* A server-initiated stream is more than one event                           */
/* ========================================================================== */

/*
 * The SSE handler set the status, appended the endpoint event and
 * unpaused -- but never asked libsoup for chunked encoding, so libsoup
 * took the body length at handler return as the Content-Length and
 * finished the response.  The client saw the endpoint event and then EOF,
 * and every later server-initiated message came back "No client
 * connected".
 */
static void
test_server_sends_more_than_one_event (void)
{
    g_autoptr(McpHttpServerTransport) server = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autofree gchar *url = NULL;
    Peer *peer = peer_new ();
    g_autoptr(JsonNode) first = make_notification ("first");
    g_autoptr(JsonNode) second = make_notification ("second");

    server = mcp_http_server_transport_new_full ("127.0.0.1", 0);
    g_assert_true (connect_transport (MCP_TRANSPORT (server), 2000));

    url = g_strdup_printf ("http://127.0.0.1:%u",
                           mcp_http_server_transport_get_actual_port (server));
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_signal_connect (client, "message-received", G_CALLBACK (on_peer_message), peer);
    g_signal_connect (client, "error", G_CALLBACK (on_peer_error), peer);

    g_assert_true (connect_transport (MCP_TRANSPORT (client), 2000));

    /* Let the endpoint event land so the server knows it has a client. */
    pump (200);
    g_assert_true (mcp_http_server_transport_has_client (server));

    mcp_transport_send_message_async (MCP_TRANSPORT (server), first, NULL, NULL, NULL);
    mcp_transport_send_message_async (MCP_TRANSPORT (server), second, NULL, NULL, NULL);

    g_assert_true (pump_until_frames (peer, 2, 3000));
    g_assert_true (peer_saw (peer, "\"first\""));
    g_assert_true (peer_saw (peer, "\"second\""));

    mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    mcp_transport_disconnect_async (MCP_TRANSPORT (server), NULL, NULL, NULL);
    pump (100);

    peer_free (peer);
}

/* ========================================================================== */
/* Two clients must not share one event buffer                                */
/* ========================================================================== */

/*
 * read_sse_line_cb() accumulated the event type, data and id in three
 * function-level `static GString *`, which is process-global.  Two
 * clients against two servers interleave their reads on one main loop and
 * hand each other's payloads over.
 */
static void
test_two_clients_do_not_share_event_state (void)
{
    g_autoptr(McpHttpServerTransport) server_a = NULL;
    g_autoptr(McpHttpServerTransport) server_b = NULL;
    g_autoptr(McpHttpTransport) client_a = NULL;
    g_autoptr(McpHttpTransport) client_b = NULL;
    g_autofree gchar *url_a = NULL;
    g_autofree gchar *url_b = NULL;
    Peer *peer_a = peer_new ();
    Peer *peer_b = peer_new ();
    g_autoptr(JsonNode) for_a = make_notification ("only-for-a");
    g_autoptr(JsonNode) for_b = make_notification ("only-for-b");

    server_a = mcp_http_server_transport_new_full ("127.0.0.1", 0);
    server_b = mcp_http_server_transport_new_full ("127.0.0.1", 0);
    g_assert_true (connect_transport (MCP_TRANSPORT (server_a), 2000));
    g_assert_true (connect_transport (MCP_TRANSPORT (server_b), 2000));

    url_a = g_strdup_printf ("http://127.0.0.1:%u",
                             mcp_http_server_transport_get_actual_port (server_a));
    url_b = g_strdup_printf ("http://127.0.0.1:%u",
                             mcp_http_server_transport_get_actual_port (server_b));

    client_a = mcp_http_transport_new (url_a);
    client_b = mcp_http_transport_new (url_b);
    mcp_http_transport_set_sse_endpoint (client_a, "/sse");
    mcp_http_transport_set_sse_endpoint (client_b, "/sse");
    g_signal_connect (client_a, "message-received", G_CALLBACK (on_peer_message), peer_a);
    g_signal_connect (client_b, "message-received", G_CALLBACK (on_peer_message), peer_b);

    g_assert_true (connect_transport (MCP_TRANSPORT (client_a), 2000));
    g_assert_true (connect_transport (MCP_TRANSPORT (client_b), 2000));
    pump (200);

    mcp_transport_send_message_async (MCP_TRANSPORT (server_a), for_a, NULL, NULL, NULL);
    mcp_transport_send_message_async (MCP_TRANSPORT (server_b), for_b, NULL, NULL, NULL);

    g_assert_true (pump_until_frames (peer_a, 1, 3000));
    g_assert_true (pump_until_frames (peer_b, 1, 3000));

    g_assert_true (peer_saw (peer_a, "only-for-a"));
    g_assert_false (peer_saw (peer_a, "only-for-b"));
    g_assert_true (peer_saw (peer_b, "only-for-b"));
    g_assert_false (peer_saw (peer_b, "only-for-a"));

    mcp_transport_disconnect_async (MCP_TRANSPORT (client_a), NULL, NULL, NULL);
    mcp_transport_disconnect_async (MCP_TRANSPORT (client_b), NULL, NULL, NULL);
    mcp_transport_disconnect_async (MCP_TRANSPORT (server_a), NULL, NULL, NULL);
    mcp_transport_disconnect_async (MCP_TRANSPORT (server_b), NULL, NULL, NULL);
    pump (100);

    peer_free (peer_a);
    peer_free (peer_b);
}

/* ========================================================================== */
/* A server whose SSE lines end in CRLF                                       */
/* ========================================================================== */

/*
 * The SSE reader left GDataInputStream at its default LF newline type, so
 * a CRLF server's blank separator line arrives as "\r" -- length 1, not
 * 0 -- and the "dispatch the event" branch is never taken.  No event ever
 * fires and the accumulated data grows for the life of the connection.
 * mcp-stdio-transport.c sets the newline type; this one did not.
 */
typedef struct
{
    SoupServer *server;
    guint       port;
} CrlfServer;

static void
crlf_sse_handler (SoupServer        *server,
                  SoupServerMessage *msg,
                  const char        *path,
                  GHashTable        *query,
                  gpointer           user_data)
{
    SoupMessageHeaders *headers;
    SoupMessageBody *body;
    const gchar *event =
        "event: message\r\n"
        "data: {\"jsonrpc\":\"2.0\",\"method\":\"crlf\"}\r\n"
        "\r\n";

    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    headers = soup_server_message_get_response_headers (msg);
    soup_message_headers_replace (headers, "Content-Type", "text/event-stream");
    soup_message_headers_set_encoding (headers, SOUP_ENCODING_CHUNKED);
    soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);

    body = soup_server_message_get_response_body (msg);
    soup_message_body_append (body, SOUP_MEMORY_COPY, event, strlen (event));
}

static void
test_crlf_line_endings (void)
{
    g_autoptr(SoupServer) raw = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *url = NULL;
    Peer *peer = peer_new ();
    GSList *uris;
    guint port;

    raw = soup_server_new (NULL, NULL);
    soup_server_add_handler (raw, "/sse", crlf_sse_handler, NULL, NULL);
    g_assert_true (soup_server_listen_local (raw, 0, 0, &error));
    g_assert_no_error (error);

    uris = soup_server_get_uris (raw);
    g_assert_nonnull (uris);
    port = (guint) g_uri_get_port (uris->data);
    g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

    url = g_strdup_printf ("http://127.0.0.1:%u", port);
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_signal_connect (client, "message-received", G_CALLBACK (on_peer_message), peer);
    g_signal_connect (client, "error", G_CALLBACK (on_peer_error), peer);

    g_assert_true (connect_transport (MCP_TRANSPORT (client), 2000));
    g_assert_true (pump_until_frames (peer, 1, 3000));
    g_assert_true (peer_saw (peer, "\"crlf\""));

    mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    pump (100);
    soup_server_disconnect (raw);

    peer_free (peer);
}

/* ========================================================================== */
/* Two POSTs in flight at once                                                */
/* ========================================================================== */

typedef struct
{
    gboolean finished;
    gboolean ok;
    GError  *error;
} PostOutcome;

static void
on_post_done (GObject      *source,
              GAsyncResult *result,
              gpointer      user_data)
{
    PostOutcome *outcome = user_data;

    outcome->ok = mcp_transport_send_message_finish (MCP_TRANSPORT (source),
                                                     result, &outcome->error);
    outcome->finished = TRUE;
}

/*
 * The per-request SoupMessage was parked on the *shared* SoupSession with
 * g_object_set_data_full ("current-message"), and both POSTs are started
 * back to back before either callback runs -- so the first request's
 * callback read the second request's status and body, and the first
 * SoupMessage was unreffed while libsoup still held it.
 *
 * Two responses that differ is what makes that visible: a server that
 * answers both the same way cannot tell the versions apart, which is why
 * this drives a raw SoupServer that refuses one POST and accepts the
 * other.
 */
static void
discriminating_post_handler (SoupServer        *server,
                             SoupServerMessage *msg,
                             const char        *path,
                             GHashTable        *query,
                             gpointer           user_data)
{
    g_autoptr(GBytes) body = NULL;
    const gchar *data;
    gsize len;

    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    body = soup_message_body_flatten (soup_server_message_get_request_body (msg));
    data = g_bytes_get_data (body, &len);

    if (data != NULL && g_strstr_len (data, (gssize) len, "post-one") != NULL)
    {
        soup_server_message_set_status (msg, SOUP_STATUS_INTERNAL_SERVER_ERROR, NULL);
        return;
    }

    soup_server_message_set_status (msg, SOUP_STATUS_ACCEPTED, NULL);
}

static void
test_overlapping_posts (void)
{
    g_autoptr(SoupServer) raw = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(JsonNode) one = make_notification ("post-one");
    g_autoptr(JsonNode) two = make_notification ("post-two");
    PostOutcome outcome_one = { FALSE, FALSE, NULL };
    PostOutcome outcome_two = { FALSE, FALSE, NULL };
    GSList *uris;
    guint port;
    gint64 deadline;

    raw = soup_server_new (NULL, NULL);
    soup_server_add_handler (raw, "/", discriminating_post_handler, NULL, NULL);
    soup_server_add_handler (raw, "/sse", crlf_sse_handler, NULL, NULL);
    g_assert_true (soup_server_listen_local (raw, 0, 0, &error));
    g_assert_no_error (error);

    uris = soup_server_get_uris (raw);
    g_assert_nonnull (uris);
    port = (guint) g_uri_get_port (uris->data);
    g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

    url = g_strdup_printf ("http://127.0.0.1:%u", port);
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_assert_true (connect_transport (MCP_TRANSPORT (client), 2000));
    pump (100);

    /* Both start before either callback runs, which is the whole point:
     * whatever the shared session was carrying is already the second
     * request's by the time the first is answered. */
    mcp_transport_send_message_async (MCP_TRANSPORT (client), one, NULL,
                                      on_post_done, &outcome_one);
    mcp_transport_send_message_async (MCP_TRANSPORT (client), two, NULL,
                                      on_post_done, &outcome_two);

    deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
    while ((!outcome_one.finished || !outcome_two.finished)
           && g_get_monotonic_time () < deadline)
    {
        if (!g_main_context_iteration (NULL, FALSE))
        {
            g_usleep (500);
        }
    }

    g_assert_true (outcome_one.finished);
    g_assert_true (outcome_two.finished);

    /* The refused POST must report its own 500, not the other one's 202. */
    g_assert_false (outcome_one.ok);
    g_assert_error (outcome_one.error, MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR);
    g_assert_nonnull (strstr (outcome_one.error->message, "500"));

    g_assert_true (outcome_two.ok);
    g_assert_no_error (outcome_two.error);

    mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    pump (100);
    soup_server_disconnect (raw);

    g_clear_error (&outcome_one.error);
    g_clear_error (&outcome_two.error);
}

/* ========================================================================== */
/* Answers to a POST, bounds, and abandoned POSTs (VENTURE #824)             */
/* ========================================================================== */

/* One raw loopback server: @post at "/", @sse at "/sse". */
static SoupServer *
raw_server_new (SoupServerCallback  post,
                SoupServerCallback  sse,
                gpointer            user_data,
                gchar             **url)
{
    SoupServer *raw;
    g_autoptr(GError) error = NULL;
    GSList *uris;
    guint port;

    raw = soup_server_new (NULL, NULL);
    soup_server_add_handler (raw, "/", post, user_data, NULL);
    soup_server_add_handler (raw, "/sse", sse, user_data, NULL);
    g_assert_true (soup_server_listen_local (raw, 0, 0, &error));
    g_assert_no_error (error);

    uris = soup_server_get_uris (raw);
    g_assert_nonnull (uris);
    port = (guint) g_uri_get_port (uris->data);
    g_slist_free_full (uris, (GDestroyNotify) g_uri_unref);

    *url = g_strdup_printf ("http://127.0.0.1:%u", port);
    return raw;
}

/* Wait for a POST's outcome, for at most @milliseconds. */
static gboolean
pump_until_finished (PostOutcome *outcome,
                     guint        milliseconds)
{
    gint64 deadline = g_get_monotonic_time () + milliseconds * 1000;

    while (!outcome->finished && g_get_monotonic_time () < deadline)
    {
        if (!g_main_context_iteration (NULL, FALSE))
        {
            g_usleep (500);
        }
    }

    return outcome->finished;
}

/* Wait for the transport's error signal, for at most @milliseconds. */
static gboolean
pump_until_error (Peer  *peer,
                  guint  milliseconds)
{
    gint64 deadline = g_get_monotonic_time () + milliseconds * 1000;

    while (peer->last_error == NULL && g_get_monotonic_time () < deadline)
    {
        if (!g_main_context_iteration (NULL, FALSE))
        {
            g_usleep (500);
        }
    }

    return peer->last_error != NULL;
}

/* Over MCP_HTTP_TRANSPORT_DEFAULT_MAX_MESSAGE_BYTES, by a megabyte. */
#define OVER_THE_LIMIT ((gsize) (17 * 1024 * 1024))

/* A GET stream that stays open and says nothing. */
static void
quiet_sse_handler (SoupServer        *server,
                   SoupServerMessage *msg,
                   const char        *path,
                   GHashTable        *query,
                   gpointer           user_data)
{
    SoupMessageHeaders *headers;

    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    headers = soup_server_message_get_response_headers (msg);
    soup_message_headers_replace (headers, "Content-Type", "text/event-stream");
    soup_message_headers_set_encoding (headers, SOUP_ENCODING_CHUNKED);
    soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
}

/*
 * A Streamable HTTP server may answer a POST with an event stream, and
 * the POST asks for one in its Accept header -- but only an
 * application/json body was ever read, so the reply was dropped and the
 * request it answered waited for ever.  The stream is left open, as a
 * server's is while it has more to say, and the reply's line endings are
 * CRLF.
 */
static void
sse_answer_handler (SoupServer        *server,
                    SoupServerMessage *msg,
                    const char        *path,
                    GHashTable        *query,
                    gpointer           user_data)
{
    SoupMessageHeaders *headers;
    const gchar *event =
        ": a comment first\r\n"
        "event: message\r\n"
        "data: {\"jsonrpc\":\"2.0\",\"method\":\"post-sse\"}\r\n"
        "\r\n";

    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    headers = soup_server_message_get_response_headers (msg);
    soup_message_headers_replace (headers, "Content-Type", "text/event-stream");
    soup_message_headers_set_encoding (headers, SOUP_ENCODING_CHUNKED);
    soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
    soup_message_body_append (soup_server_message_get_response_body (msg),
                              SOUP_MEMORY_COPY, event, strlen (event));
}

static void
test_post_answered_with_event_stream (void)
{
    g_autoptr(SoupServer) raw = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(JsonNode) request = make_notification ("ask");
    PostOutcome outcome = { FALSE, FALSE, NULL };
    Peer *peer = peer_new ();

    raw = raw_server_new (sse_answer_handler, quiet_sse_handler, NULL, &url);
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_signal_connect (client, "message-received", G_CALLBACK (on_peer_message), peer);
    g_signal_connect (client, "error", G_CALLBACK (on_peer_error), peer);
    g_assert_true (connect_transport (MCP_TRANSPORT (client), 2000));

    mcp_transport_send_message_async (MCP_TRANSPORT (client), request, NULL,
                                      on_post_done, &outcome);

    g_assert_true (pump_until_finished (&outcome, 5000));
    g_assert_no_error (outcome.error);
    g_assert_true (outcome.ok);

    g_assert_true (pump_until_frames (peer, 1, 5000));
    g_assert_true (peer_saw (peer, "\"post-sse\""));
    g_assert_no_error (peer->last_error);

    /* The answer's stream is still open; disconnecting lets it go. */
    mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    pump (100);
    soup_server_disconnect (raw);

    peer_free (peer);
}

/* An SSE line that never ends. */
static void
endless_line_sse_handler (SoupServer        *server,
                          SoupServerMessage *msg,
                          const char        *path,
                          GHashTable        *query,
                          gpointer           user_data)
{
    gchar *line;

    quiet_sse_handler (server, msg, path, query, user_data);

    line = g_malloc (OVER_THE_LIMIT);
    memcpy (line, "data: ", 6);
    memset (line + 6, 'x', OVER_THE_LIMIT - 6);
    soup_message_body_append (soup_server_message_get_response_body (msg),
                              SOUP_MEMORY_TAKE, line, OVER_THE_LIMIT);
}

/* An SSE event that never ends: short data lines and no blank one. */
static void
endless_event_sse_handler (SoupServer        *server,
                           SoupServerMessage *msg,
                           const char        *path,
                           GHashTable        *query,
                           gpointer           user_data)
{
    GString *event = g_string_sized_new (OVER_THE_LIMIT + 1024);
    gchar filler[1024];
    gsize length;

    quiet_sse_handler (server, msg, path, query, user_data);

    memset (filler, 'x', sizeof filler - 1);
    filler[sizeof filler - 1] = '\0';
    while (event->len < OVER_THE_LIMIT)
    {
        g_string_append (event, "data: ");
        g_string_append (event, filler);
        g_string_append_c (event, '\n');
    }

    length = event->len;
    soup_message_body_append (soup_server_message_get_response_body (msg),
                              SOUP_MEMORY_TAKE,
                              g_string_free_and_steal (event), length);
}

static void
post_accepted_handler (SoupServer        *server,
                       SoupServerMessage *msg,
                       const char        *path,
                       GHashTable        *query,
                       gpointer           user_data)
{
    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    soup_server_message_set_status (msg, SOUP_STATUS_ACCEPTED, NULL);
}

/*
 * The GET stream was read with g_data_input_stream_read_line_async(),
 * which grows its buffer until it finds a newline, and its data lines
 * were joined with no bound: a server could hand the client all the
 * memory it liked.  Past the limit the transport must say so and stop,
 * rather than wait for an end that may never come.
 */
static void
check_stream_refused (SoupServerCallback sse)
{
    g_autoptr(SoupServer) raw = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autofree gchar *url = NULL;
    Peer *peer = peer_new ();

    raw = raw_server_new (post_accepted_handler, sse, NULL, &url);
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_signal_connect (client, "message-received", G_CALLBACK (on_peer_message), peer);
    g_signal_connect (client, "error", G_CALLBACK (on_peer_error), peer);
    g_assert_true (connect_transport (MCP_TRANSPORT (client), 5000));

    g_assert_true (pump_until_error (peer, 20000));
    g_assert_error (peer->last_error, MCP_ERROR, MCP_ERROR_INVALID_REQUEST);
    g_assert_nonnull (strstr (peer->last_error->message, "limit"));
    g_assert_cmpint (mcp_transport_get_state (MCP_TRANSPORT (client)), ==,
                     MCP_TRANSPORT_STATE_ERROR);
    g_assert_cmpuint (peer->received->len, ==, 0);

    soup_server_disconnect (raw);
    peer_free (peer);
}

static void
test_endless_line_refused (void)
{
    check_stream_refused (endless_line_sse_handler);
}

static void
test_endless_event_refused (void)
{
    check_stream_refused (endless_event_sse_handler);
}

/* A JSON answer over the limit; valid, so only the size can refuse it. */
static void
huge_json_handler (SoupServer        *server,
                   SoupServerMessage *msg,
                   const char        *path,
                   GHashTable        *query,
                   gpointer           user_data)
{
    GString *json = g_string_sized_new (OVER_THE_LIMIT + 128);
    gsize length;

    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    g_string_append (json, "{\"jsonrpc\":\"2.0\",\"method\":\"huge\",\"params\":{\"p\":\"");
    while (json->len < OVER_THE_LIMIT)
    {
        g_string_append (json, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    }
    g_string_append (json, "\"}}");

    soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
    length = json->len;
    soup_server_message_set_response (msg, "application/json",
                                      SOUP_MEMORY_TAKE,
                                      g_string_free_and_steal (json), length);
}

static void
broken_json_handler (SoupServer        *server,
                     SoupServerMessage *msg,
                     const char        *path,
                     GHashTable        *query,
                     gpointer           user_data)
{
    const gchar *body = "{\"jsonrpc\":\"2.0\",";

    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    soup_server_message_set_status (msg, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response (msg, "application/json",
                                      SOUP_MEMORY_COPY, body, strlen (body));
}

/*
 * The JSON answer was read whole by soup_session_send_and_read_async()
 * -- however large -- and one that did not parse was dropped in silence
 * with the POST reported delivered, so the request it answered waited
 * for ever.  Both must fail the send.
 */
static void
check_json_answer_refused (SoupServerCallback post,
                           gint               code)
{
    g_autoptr(SoupServer) raw = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(JsonNode) request = make_notification ("ask");
    PostOutcome outcome = { FALSE, FALSE, NULL };
    Peer *peer = peer_new ();

    raw = raw_server_new (post, quiet_sse_handler, NULL, &url);
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_signal_connect (client, "message-received", G_CALLBACK (on_peer_message), peer);
    g_assert_true (connect_transport (MCP_TRANSPORT (client), 2000));

    mcp_transport_send_message_async (MCP_TRANSPORT (client), request, NULL,
                                      on_post_done, &outcome);

    g_assert_true (pump_until_finished (&outcome, 20000));
    g_assert_false (outcome.ok);
    g_assert_error (outcome.error, MCP_ERROR, code);
    g_assert_cmpuint (peer->received->len, ==, 0);

    mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    pump (100);
    soup_server_disconnect (raw);

    g_clear_error (&outcome.error);
    peer_free (peer);
}

static void
test_huge_json_answer_refused (void)
{
    check_json_answer_refused (huge_json_handler, MCP_ERROR_INVALID_REQUEST);
}

static void
test_broken_json_answer_fails (void)
{
    check_json_answer_refused (broken_json_handler, MCP_ERROR_PARSE_ERROR);
}

/* A POST the server never answers.  The message is paused, not kept:
 * the client hanging up is what ends it. */
static void
silent_post_handler (SoupServer        *server,
                     SoupServerMessage *msg,
                     const char        *path,
                     GHashTable        *query,
                     gpointer           user_data)
{
    (void) server;
    (void) path;
    (void) query;
    (void) user_data;

    soup_server_message_pause (msg);
}

/*
 * A POST was sent with the caller's cancellable and nothing else, and
 * the session sends with none: a disconnect left it waiting for ever on
 * a server that might never answer, and an answer that did come was
 * still delivered as a message on a transport told to stop.  A
 * disconnect now abandons it with MCP_ERROR_CONNECTION_CLOSED; the
 * caller's own cancellable still reads as a cancellation.
 */
static void
check_post_abandoned (gboolean by_caller)
{
    g_autoptr(SoupServer) raw = NULL;
    g_autoptr(McpHttpTransport) client = NULL;
    g_autoptr(GCancellable) cancellable = g_cancellable_new ();
    g_autofree gchar *url = NULL;
    g_autoptr(JsonNode) request = make_notification ("never-answered");
    PostOutcome outcome = { FALSE, FALSE, NULL };

    raw = raw_server_new (silent_post_handler, quiet_sse_handler, NULL, &url);
    client = mcp_http_transport_new (url);
    mcp_http_transport_set_sse_endpoint (client, "/sse");
    g_assert_true (connect_transport (MCP_TRANSPORT (client), 2000));

    mcp_transport_send_message_async (MCP_TRANSPORT (client), request,
                                      cancellable, on_post_done, &outcome);
    pump (200);
    g_assert_false (outcome.finished);

    if (by_caller)
    {
        g_cancellable_cancel (cancellable);
    }
    else
    {
        mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    }

    g_assert_true (pump_until_finished (&outcome, 5000));
    g_assert_false (outcome.ok);
    if (by_caller)
    {
        g_assert_error (outcome.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        mcp_transport_disconnect_async (MCP_TRANSPORT (client), NULL, NULL, NULL);
    }
    else
    {
        g_assert_error (outcome.error, MCP_ERROR, MCP_ERROR_CONNECTION_CLOSED);
    }

    pump (100);
    soup_server_disconnect (raw);
    g_clear_error (&outcome.error);
}

static void
test_disconnect_abandons_post (void)
{
    check_post_abandoned (FALSE);
}

static void
test_caller_cancel_abandons_post (void)
{
    check_post_abandoned (TRUE);
}

static void
test_max_message_bytes_property (void)
{
    g_autoptr(McpHttpTransport) client = mcp_http_transport_new ("http://127.0.0.1:1");
    guint64 value = 0;

    g_assert_cmpuint (mcp_http_transport_get_max_message_bytes (client), ==,
                      MCP_HTTP_TRANSPORT_DEFAULT_MAX_MESSAGE_BYTES);

    mcp_http_transport_set_max_message_bytes (client, 4096);
    g_object_get (client, "max-message-bytes", &value, NULL);
    g_assert_cmpuint (value, ==, 4096);

    g_object_set (client, "max-message-bytes", (guint64) 0, NULL);
    g_assert_cmpuint (mcp_http_transport_get_max_message_bytes (client), ==, 0);
}

/* ========================================================================== */
/* A named host is the address it binds, not a comment                        */
/* ========================================================================== */

/*
 * Both server transports listened on 127.0.0.1 for "localhost" and on
 * *everything* for anything else, with a comment saying the handler would
 * filter -- and no filter was ever written.  require-auth defaults to
 * FALSE, so naming an interface published the server to every network the
 * machine is on.
 */
static gboolean
can_connect (const gchar *address,
             guint        port)
{
    g_autoptr(GSocketClient) socket_client = g_socket_client_new ();
    g_autoptr(GSocketConnection) connection = NULL;
    g_autoptr(GError) error = NULL;

    g_socket_client_set_timeout (socket_client, 2);
    connection = g_socket_client_connect_to_host (socket_client, address, port,
                                                  NULL, &error);

    return connection != NULL;
}

static void
test_named_host_binds_only_that_host (void)
{
    g_autoptr(McpHttpServerTransport) server = NULL;
    guint port;

    /* 127.0.0.2 is inside the loopback network, so this stays local. */
    server = mcp_http_server_transport_new_full ("127.0.0.2", 0);
    g_assert_true (connect_transport (MCP_TRANSPORT (server), 2000));

    port = mcp_http_server_transport_get_actual_port (server);
    g_assert_cmpuint (port, >, 0);

    g_assert_true (can_connect ("127.0.0.2", port));
    g_assert_false (can_connect ("127.0.0.1", port));

    mcp_transport_disconnect_async (MCP_TRANSPORT (server), NULL, NULL, NULL);
    pump (100);
}

static void
test_websocket_named_host_binds_only_that_host (void)
{
    g_autoptr(McpWebSocketServerTransport) server = NULL;
    guint port;

    server = mcp_websocket_server_transport_new_full ("127.0.0.2", 0, NULL);
    g_assert_true (connect_transport (MCP_TRANSPORT (server), 2000));

    port = mcp_websocket_server_transport_get_actual_port (server);
    g_assert_cmpuint (port, >, 0);

    g_assert_true (can_connect ("127.0.0.2", port));
    g_assert_false (can_connect ("127.0.0.1", port));

    mcp_transport_disconnect_async (MCP_TRANSPORT (server), NULL, NULL, NULL);
    pump (100);
}

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

int
main (int argc, char *argv[])
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/mcp/http-sse/server-sends-more-than-one-event",
                     test_server_sends_more_than_one_event);
    g_test_add_func ("/mcp/http-sse/two-clients-do-not-share-event-state",
                     test_two_clients_do_not_share_event_state);
    g_test_add_func ("/mcp/http-sse/crlf-line-endings",
                     test_crlf_line_endings);
    g_test_add_func ("/mcp/http-sse/overlapping-posts",
                     test_overlapping_posts);
    g_test_add_func ("/mcp/http-sse/post-answered-with-event-stream",
                     test_post_answered_with_event_stream);
    g_test_add_func ("/mcp/http-sse/endless-line-refused",
                     test_endless_line_refused);
    g_test_add_func ("/mcp/http-sse/endless-event-refused",
                     test_endless_event_refused);
    g_test_add_func ("/mcp/http-sse/huge-json-answer-refused",
                     test_huge_json_answer_refused);
    g_test_add_func ("/mcp/http-sse/broken-json-answer-fails",
                     test_broken_json_answer_fails);
    g_test_add_func ("/mcp/http-sse/disconnect-abandons-post",
                     test_disconnect_abandons_post);
    g_test_add_func ("/mcp/http-sse/caller-cancel-abandons-post",
                     test_caller_cancel_abandons_post);
    g_test_add_func ("/mcp/http-sse/max-message-bytes-property",
                     test_max_message_bytes_property);
    g_test_add_func ("/mcp/http-server-transport/named-host-binds-only-that-host",
                     test_named_host_binds_only_that_host);
    g_test_add_func ("/mcp/websocket-server-transport/named-host-binds-only-that-host",
                     test_websocket_named_host_binds_only_that_host);

    return g_test_run ();
}
