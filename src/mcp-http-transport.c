/*
 * mcp-http-transport.c - HTTP transport implementation
 *
 * Copyright (C) 2025 Copyleft Games
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include "mcp-http-transport.h"
#include "mcp-error.h"
#include "mcp-redirect-util.h"
#undef MCP_COMPILATION

#include <string.h>

/**
 * SECTION:mcp-http-transport
 * @title: McpHttpTransport
 * @short_description: HTTP transport implementation
 *
 * #McpHttpTransport provides an HTTP-based transport for MCP communication.
 * It uses HTTP POST requests to send messages and Server-Sent Events (SSE)
 * for receiving messages from the server.
 */

struct _McpHttpTransport
{
    GObject parent_instance;

    /* Configuration */
    gchar *base_url;
    gchar *auth_token;
    gchar *sse_endpoint;
    gchar *post_endpoint;
    guint  timeout_seconds;
    gboolean reconnect_enabled;
    guint    reconnect_delay_ms;

    /* Session state */
    gchar *session_id;
    gchar *last_event_id;

    /* Where the server's "endpoint" event said to POST, until the GET
     * stream it came on ends */
    gchar *announced_url;

    /* Soup session */
    SoupSession *session;
    gboolean owns_session;

    /* Cap on one line, one SSE event or one JSON answer, in bytes */
    gsize max_message_bytes;

    /* SSE connection */
    SoupMessage *sse_message;
    GCancellable *sse_cancellable;

    /* The GET was refused for want of a session; asked again when a POST's
     * answer brings one */
    gboolean sse_wants_session;
    gboolean sse_sent_session;

    /* The GET stream being read.  Its event state is its own (and so is
     * each POST stream's): that state was once three function-level
     * `static GString *` in the line callback, which is process-global,
     * so two transports reading on the same main loop interleaved their
     * lines and handed each other's payloads over. */
    struct _SseStream *sse;

    /* POSTs in flight (SendMessageData, not owned) and the SSE answers
     * still streaming in from POSTs already delivered (owned). */
    GPtrArray *posts;
    GPtrArray *post_streams;

    /* State */
    McpTransportState state;

    /* Pending reconnect */
    guint reconnect_timeout_id;
};

static void mcp_http_transport_iface_init (McpTransportInterface *iface);

G_DEFINE_TYPE_WITH_CODE (McpHttpTransport, mcp_http_transport, G_TYPE_OBJECT,
                         G_IMPLEMENT_INTERFACE (MCP_TYPE_TRANSPORT,
                                                mcp_http_transport_iface_init))

enum
{
    PROP_0,
    PROP_BASE_URL,
    PROP_AUTH_TOKEN,
    PROP_SESSION_ID,
    PROP_TIMEOUT,
    PROP_SSE_ENDPOINT,
    PROP_POST_ENDPOINT,
    PROP_RECONNECT_ENABLED,
    PROP_RECONNECT_DELAY,
    PROP_MAX_MESSAGE_BYTES,
    N_PROPERTIES
};

static GParamSpec *properties[N_PROPERTIES];

/* Forward declarations */
static void start_sse_connection (McpHttpTransport *self);
static void stop_sse_connection (McpHttpTransport *self);
static void schedule_reconnect (McpHttpTransport *self);
static void retry_sse_with_session (McpHttpTransport *self);
static void cancel_posts (McpHttpTransport *self);

static void
set_state (McpHttpTransport  *self,
           McpTransportState  new_state)
{
    McpTransportState old_state;

    if (self->state == new_state)
    {
        return;
    }

    old_state = self->state;
    self->state = new_state;

    mcp_transport_emit_state_changed (MCP_TRANSPORT (self), old_state, new_state);
}

static gchar *
build_url (McpHttpTransport *self,
           const gchar      *endpoint)
{
    if (endpoint == NULL || endpoint[0] == '\0')
    {
        return g_strdup (self->base_url);
    }

    if (endpoint[0] == '/')
    {
        /* Absolute path - append to base URL origin */
        g_autoptr(GUri) base_uri = NULL;
        g_autoptr(GUri) new_uri = NULL;

        base_uri = g_uri_parse (self->base_url, G_URI_FLAGS_NONE, NULL);
        if (base_uri == NULL)
        {
            return g_strconcat (self->base_url, endpoint, NULL);
        }

        new_uri = g_uri_build (g_uri_get_flags (base_uri),
                               g_uri_get_scheme (base_uri),
                               g_uri_get_userinfo (base_uri),
                               g_uri_get_host (base_uri),
                               g_uri_get_port (base_uri),
                               endpoint,
                               g_uri_get_query (base_uri),
                               g_uri_get_fragment (base_uri));

        return g_uri_to_string (new_uri);
    }

    /* Relative path - append to base URL */
    if (g_str_has_suffix (self->base_url, "/"))
    {
        return g_strconcat (self->base_url, endpoint, NULL);
    }
    else
    {
        return g_strconcat (self->base_url, "/", endpoint, NULL);
    }
}

/*
 * Whether a request from @self will carry a credential: the bearer token
 * or the session id.  Asked before the message is built, so
 * mcp_redirect_message_new() can set the flag up front.
 */
static gboolean
carries_credentials (McpHttpTransport *self)
{
    return (self->auth_token != NULL && self->auth_token[0] != '\0') ||
           (self->session_id != NULL && self->session_id[0] != '\0');
}

/*
 * Adds the bearer token and the session id, and marks a message that
 * carries either one SOUP_MESSAGE_NO_REDIRECT.  The message was already
 * built with the flag when carries_credentials() said so; setting it
 * again here covers a session id that arrived in between.
 *
 * libsoup follows a 3xx by default and copies the request headers onto
 * the redirected message.  Releases before 3.6.6 sent Authorization
 * wherever Location pointed, another host included; every release still
 * sends Mcp-Session-Id there, and the session id is a credential -- it
 * is what lets a peer speak inside this session.  A refused redirect
 * comes back from mcp_redirect_check() as an error naming the address
 * to configure instead.
 *
 * Returns: %TRUE if @message carries a credential
 */
static gboolean
add_auth_header (McpHttpTransport *self,
                 SoupMessage      *message)
{
    SoupMessageHeaders *headers;
    gboolean credentialed;

    headers = soup_message_get_request_headers (message);
    credentialed = FALSE;

    if (self->auth_token != NULL && self->auth_token[0] != '\0')
    {
        g_autofree gchar *auth_value = NULL;
        auth_value = g_strdup_printf ("Bearer %s", self->auth_token);
        soup_message_headers_replace (headers, "Authorization", auth_value);
        credentialed = TRUE;
    }

    if (self->session_id != NULL && self->session_id[0] != '\0')
    {
        soup_message_headers_replace (headers, "Mcp-Session-Id", self->session_id);
        credentialed = TRUE;
    }

    if (credentialed)
    {
        soup_message_add_flags (message, SOUP_MESSAGE_NO_REDIRECT);
    }

    return credentialed;
}

/*
 * take_session_id:
 * @message: an answered request
 *
 * Remembers the session a response names.  A Streamable HTTP server names
 * it in the answer to the initialize POST, and refuses every later request
 * that does not repeat it.
 */
static void
take_session_id (McpHttpTransport *self,
                 SoupMessage      *message)
{
    const gchar *session_id;

    session_id = soup_message_headers_get_one (
        soup_message_get_response_headers (message), "Mcp-Session-Id");
    if (session_id == NULL || session_id[0] == '\0' ||
        g_strcmp0 (session_id, self->session_id) == 0)
    {
        return;
    }

    g_free (self->session_id);
    self->session_id = g_strdup (session_id);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_SESSION_ID]);
}

static gint
uri_effective_port (GUri *uri)
{
    gint port = g_uri_get_port (uri);

    if (port > 0)
    {
        return port;
    }

    return g_ascii_strcasecmp (g_uri_get_scheme (uri), "https") == 0 ? 443 : 80;
}

/*
 * take_endpoint:
 * @data: the data of an "endpoint" event: a URL, usually relative
 *
 * A server of the older HTTP+SSE transport names the URL to POST to, with
 * the session in its query.  Taken only on the origin that was configured:
 * the bearer token goes wherever the POSTs go.  A post-endpoint the
 * application set itself wins.
 */
static void
take_endpoint (McpHttpTransport *self,
               const gchar      *data)
{
    g_autoptr(GUri) base = NULL;
    g_autoptr(GUri) target = NULL;
    g_autofree gchar *sse_url = NULL;

    if (self->post_endpoint != NULL && self->post_endpoint[0] != '\0')
    {
        return;
    }

    sse_url = build_url (self, self->sse_endpoint);
    base = g_uri_parse (sse_url, G_URI_FLAGS_ENCODED, NULL);
    if (base != NULL)
    {
        target = g_uri_parse_relative (base, data, G_URI_FLAGS_ENCODED, NULL);
    }

    if (target == NULL ||
        g_uri_get_host (target) == NULL ||
        g_ascii_strcasecmp (g_uri_get_scheme (target), g_uri_get_scheme (base)) != 0 ||
        g_ascii_strcasecmp (g_uri_get_host (target), g_uri_get_host (base)) != 0 ||
        uri_effective_port (target) != uri_effective_port (base))
    {
        /* Not an error: the configured URL is still there to try, and a
         * server behind a proxy may name an address only it knows.  The
         * URL may carry a session, so it is not repeated here. */
        g_debug ("Ignored the server's message endpoint: it is not on the "
                 "server's own origin");
        return;
    }

    g_free (self->announced_url);
    self->announced_url = g_uri_to_string (target);
}

/* SSE parsing */

static void
process_sse_event (McpHttpTransport *self,
                   const gchar      *event_type,
                   const gchar      *data,
                   const gchar      *event_id)
{
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *root;

    /* Update last event ID for reconnection */
    if (event_id != NULL && event_id[0] != '\0')
    {
        g_free (self->last_event_id);
        self->last_event_id = g_strdup (event_id);
    }

    /* Skip if no data */
    if (data == NULL || data[0] == '\0')
    {
        return;
    }

    /*
     * The SSE stream carries control events as well as messages.  The
     * "endpoint" event -- the first thing every MCP SSE server sends --
     * has a URL for its data, not JSON, so parsing it warns on every
     * connection.  Only "message" (the SSE default when no event name is
     * given) is a JSON-RPC frame.  sse_stream_line() takes the endpoint.
     */
    if (event_type != NULL && g_strcmp0 (event_type, "message") != 0)
    {
        return;
    }

    /* Parse JSON data */
    parser = json_parser_new ();
    if (!json_parser_load_from_data (parser, data, -1, &error))
    {
        g_autoptr(GError) parse_error = NULL;

        /* Reported rather than logged: the text comes from the peer, and
         * a g_warning per malformed event is a remote log-flooding
         * lever -- fatal, at that, under any caller that makes warnings
         * fatal. */
        parse_error = g_error_new (MCP_ERROR, MCP_ERROR_PARSE_ERROR,
                                   "Failed to parse SSE data as JSON: %s",
                                   error->message);
        mcp_transport_emit_error (MCP_TRANSPORT (self), parse_error);
        return;
    }

    root = json_parser_get_root (parser);
    if (root == NULL)
    {
        return;
    }

    /* Emit message-received signal */
    mcp_transport_emit_message_received (MCP_TRANSPORT (self), root);
}

/*
 * One text/event-stream being read: the GET stream, or the answer to a
 * POST that a Streamable HTTP server chose to send as SSE.
 *
 * It used to be a GDataInputStream read a line at a time, which grows
 * its buffer until it finds a newline -- so a server that never sent one
 * was handed all the memory it asked for -- and the event's data lines
 * were joined into a GString with no bound either.  This reads fixed
 * chunks and refuses a line or an event past max_message_bytes.
 *
 * The stream is not a reference on the transport: the transport detaches
 * it (sse_stream_detach()) on disconnect and dispose, and a read in
 * flight then finds transport NULL and only drops its own reference.
 * The old reader was handed a bare self and read self's buffers before
 * looking at the error, after dispose had freed them.
 */

#define SSE_READ_CHUNK (8192)

typedef struct _SseStream
{
    gint              refs;
    McpHttpTransport *transport;    /* not a reference; NULL once detached */
    GInputStream     *stream;
    GCancellable     *cancellable;
    gboolean          main_stream;  /* the GET stream, whose end moves the state */
    gboolean          skip_lf;      /* the last chunk ended in CR: a LF next is its pair */
    GString          *line;
    GString          *event_type;
    GString          *event_data;
    GString          *event_id;
    guint8            buffer[SSE_READ_CHUNK];
} SseStream;

static SseStream *
sse_stream_new (McpHttpTransport *transport,
                GInputStream     *stream,
                gboolean          main_stream)
{
    SseStream *sse = g_new0 (SseStream, 1);

    sse->refs = 1;
    sse->transport = transport;
    sse->stream = g_object_ref (stream);
    sse->cancellable = g_cancellable_new ();
    sse->main_stream = main_stream;
    sse->line = g_string_new (NULL);
    sse->event_type = g_string_new (NULL);
    sse->event_data = g_string_new (NULL);
    sse->event_id = g_string_new (NULL);

    return sse;
}

static SseStream *
sse_stream_ref (SseStream *sse)
{
    sse->refs++;
    return sse;
}

static void
sse_stream_unref (SseStream *sse)
{
    if (--sse->refs > 0)
    {
        return;
    }

    g_object_unref (sse->stream);
    g_object_unref (sse->cancellable);
    g_string_free (sse->line, TRUE);
    g_string_free (sse->event_type, TRUE);
    g_string_free (sse->event_data, TRUE);
    g_string_free (sse->event_id, TRUE);
    g_free (sse);
}

/* The transport lets go of a stream: whatever it reads from now on is
 * nobody's.  A GDestroyNotify, so the POST streams' array can own them. */
static void
sse_stream_detach (gpointer data)
{
    SseStream *sse = data;

    sse->transport = NULL;
    g_cancellable_cancel (sse->cancellable);
    sse_stream_unref (sse);
}

static GError *
sse_too_large (McpHttpTransport *self)
{
    return g_error_new (MCP_ERROR, MCP_ERROR_INVALID_REQUEST,
                        "SSE event exceeds the %" G_GSIZE_FORMAT
                        "-byte message limit",
                        self->max_message_bytes);
}

/*
 * sse_stream_end:
 * @error: (nullable): why it ended; %NULL at end of stream
 * @refused: the stream broke the size limit
 *
 * A POST's stream just goes.  The GET stream's end is the transport's:
 * a size refusal stops it for good -- reconnecting would be sent the same
 * event again -- and anything else reconnects as it always has.
 */
static void
sse_stream_end (SseStream *sse,
                GError    *error,
                gboolean   refused)
{
    McpHttpTransport *self = sse->transport;
    gboolean cancelled;

    cancelled = error != NULL &&
                g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

    if (error != NULL && !cancelled)
    {
        mcp_transport_emit_error (MCP_TRANSPORT (self), error);
    }

    /* An error handler may have disconnected, which detached us. */
    if (sse->transport == NULL)
    {
        return;
    }

    if (!sse->main_stream)
    {
        g_ptr_array_remove (self->post_streams, sse);
        return;
    }

    if (cancelled)
    {
        return;
    }

    if (refused)
    {
        stop_sse_connection (self);
        set_state (self, MCP_TRANSPORT_STATE_ERROR);
        return;
    }

    if (self->reconnect_enabled && self->state == MCP_TRANSPORT_STATE_CONNECTED)
    {
        schedule_reconnect (self);
        return;
    }

    stop_sse_connection (self);
    set_state (self, error != NULL ? MCP_TRANSPORT_STATE_ERROR
                                   : MCP_TRANSPORT_STATE_DISCONNECTED);
}

/*
 * sse_stream_line:
 *
 * One whole line, in sse->line.
 *
 * Returns: %TRUE to keep reading
 */
static gboolean
sse_stream_line (SseStream *sse)
{
    McpHttpTransport *self = sse->transport;
    GString *line = sse->line;
    gboolean keep = TRUE;

    if (line->len == 0)
    {
        /* Empty line = dispatch event */
        if (sse->event_data->len > 0)
        {
            /* Remove trailing newline from data if present */
            if (sse->event_data->str[sse->event_data->len - 1] == '\n')
            {
                g_string_truncate (sse->event_data, sse->event_data->len - 1);
            }

            /* Where to POST is the GET stream's to say. */
            if (sse->main_stream && g_str_equal (sse->event_type->str, "endpoint"))
            {
                take_endpoint (self, sse->event_data->str);
            }

            /* Only the GET stream is resumed with Last-Event-ID, so only
             * its ids are remembered. */
            process_sse_event (self,
                               sse->event_type->len > 0 ? sse->event_type->str : "message",
                               sse->event_data->str,
                               sse->main_stream && sse->event_id->len > 0
                               ? sse->event_id->str : NULL);
        }

        /* Reset for next event */
        g_string_truncate (sse->event_type, 0);
        g_string_truncate (sse->event_data, 0);
        g_string_truncate (sse->event_id, 0);

        /* A message-received handler may have disconnected. */
        keep = sse->transport != NULL;
    }
    else if (line->str[0] == ':')
    {
        /* Comment - ignore */
    }
    else if (g_str_has_prefix (line->str, "event:"))
    {
        const gchar *value = line->str + 6;
        while (*value == ' ') value++;
        g_string_assign (sse->event_type, value);
    }
    else if (g_str_has_prefix (line->str, "data:"))
    {
        const gchar *value = line->str + 5;
        gsize value_len;

        while (*value == ' ') value++;
        value_len = line->len - (gsize) (value - line->str);

        /* Each line is under the limit; a run of them with no blank line
         * between is one event, and is held whole until it ends. */
        if (self->max_message_bytes > 0 &&
            sse->event_data->len + value_len + 1 > self->max_message_bytes)
        {
            g_autoptr(GError) error = sse_too_large (self);

            g_string_truncate (line, 0);
            g_string_truncate (sse->event_data, 0);
            sse_stream_end (sse, error, TRUE);
            return FALSE;
        }

        if (sse->event_data->len > 0)
        {
            g_string_append_c (sse->event_data, '\n');
        }
        g_string_append_len (sse->event_data, value, (gssize) value_len);
    }
    else if (g_str_has_prefix (line->str, "id:"))
    {
        const gchar *value = line->str + 3;
        while (*value == ' ') value++;
        g_string_assign (sse->event_id, value);
    }
    else if (sse->main_stream && g_str_has_prefix (line->str, "retry:"))
    {
        const gchar *value = line->str + 6;
        while (*value == ' ') value++;
        self->reconnect_delay_ms = (guint) g_ascii_strtoull (value, NULL, 10);
    }

    g_string_truncate (line, 0);
    return keep;
}

/*
 * sse_stream_feed:
 * @length: bytes just read into sse->buffer
 *
 * SSE ends a line with CRLF, LF or CR, and the blank separator line is
 * how an event ends -- a CRLF server's separator read as "\r" would
 * never dispatch anything.  A CR at the end of one chunk and its LF at
 * the start of the next are one terminator, hence skip_lf.
 *
 * Returns: %TRUE to keep reading
 */
static gboolean
sse_stream_feed (SseStream *sse,
                 gsize      length)
{
    const gchar *p = (const gchar *) sse->buffer;
    const gchar *end = p + length;

    while (p < end)
    {
        const gchar *q;
        gsize max = sse->transport->max_message_bytes;

        if (sse->skip_lf)
        {
            sse->skip_lf = FALSE;
            if (*p == '\n')
            {
                p++;
                continue;
            }
        }

        for (q = p; q < end && *q != '\r' && *q != '\n'; q++)
            ;

        /* The bound is on what is held while looking for the end of the
         * line, so it is checked before the bytes are kept. */
        if (max > 0 && sse->line->len + (gsize) (q - p) > max)
        {
            g_autoptr(GError) error = sse_too_large (sse->transport);

            g_string_truncate (sse->line, 0);
            sse_stream_end (sse, error, TRUE);
            return FALSE;
        }

        g_string_append_len (sse->line, p, (gssize) (q - p));

        if (q == end)
        {
            break;
        }

        sse->skip_lf = (*q == '\r');
        p = q + 1;

        if (!sse_stream_line (sse))
        {
            return FALSE;
        }
    }

    return TRUE;
}

static void sse_stream_read_cb (GObject      *source,
                                GAsyncResult *result,
                                gpointer      user_data);

static void
sse_stream_read (SseStream *sse)
{
    g_input_stream_read_async (sse->stream,
                               sse->buffer,
                               sizeof sse->buffer,
                               G_PRIORITY_DEFAULT,
                               sse->cancellable,
                               sse_stream_read_cb,
                               sse_stream_ref (sse));
}

static void
sse_stream_read_cb (GObject      *source,
                    GAsyncResult *result,
                    gpointer      user_data)
{
    SseStream *sse = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(McpHttpTransport) self = NULL;
    gssize n;

    n = g_input_stream_read_finish (G_INPUT_STREAM (source), result, &error);

    /* Detached: nobody wants what it read. */
    if (sse->transport == NULL)
    {
        sse_stream_unref (sse);
        return;
    }

    /* A handler run from here may drop the last reference to the
     * transport; it must outlive this callback. */
    self = g_object_ref (sse->transport);

    if (n < 0)
    {
        sse_stream_end (sse, error, FALSE);
    }
    else if (n == 0)
    {
        sse_stream_end (sse, NULL, FALSE);
    }
    else if (sse_stream_feed (sse, (gsize) n))
    {
        sse_stream_read (sse);
    }

    sse_stream_unref (sse);
}

/*
 * One GET in flight.  Cancelling it does not stop its callback, which
 * comes from the main loop later -- after a disconnect, after another
 * connect, or after the transport is gone.  It was handed a bare self and
 * read whatever self->sse_message was by then.
 */
typedef struct
{
    GWeakRef      transport;
    GCancellable *cancellable;      /* which attempt this is */
} SseSendOp;

static void
sse_send_op_free (SseSendOp *op)
{
    g_weak_ref_clear (&op->transport);
    g_object_unref (op->cancellable);
    g_free (op);
}

static void
sse_send_cb (GObject      *source,
             GAsyncResult *result,
             gpointer      user_data)
{
    SseSendOp *op = user_data;
    g_autoptr(McpHttpTransport) self = g_weak_ref_get (&op->transport);
    g_autoptr(GError) error = NULL;
    g_autoptr(GInputStream) stream = NULL;
    gboolean current;
    SseStream *sse;
    guint status;

    stream = soup_session_send_finish (SOUP_SESSION (source), result, &error);

    current = self != NULL && self->sse_cancellable == op->cancellable;
    sse_send_op_free (op);
    if (!current)
    {
        return;
    }

    if (stream == NULL)
    {
        if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
            g_warning ("SSE connection failed: %s", error->message);
            mcp_transport_emit_error (MCP_TRANSPORT (self), error);

            /* An error handler may have disconnected. */
            if (self->sse_cancellable == NULL)
            {
                return;
            }

            if (self->reconnect_enabled)
            {
                schedule_reconnect (self);
            }
            else
            {
                set_state (self, MCP_TRANSPORT_STATE_ERROR);
            }
        }
        return;
    }

    status = soup_message_get_status (self->sse_message);

    /*
     * A redirect the stream was not allowed to follow is a configuration
     * error, not a network one: reconnecting would ask the same URL and
     * be refused the same way, forever, so this stops here.
     */
    {
        g_autoptr(GError) refusal = NULL;

        refusal = mcp_redirect_check (self->sse_message);
        if (refusal != NULL)
        {
            g_message ("SSE connection refused: %s", refusal->message);
            mcp_transport_emit_error (MCP_TRANSPORT (self), refusal);
            stop_sse_connection (self);
            set_state (self, MCP_TRANSPORT_STATE_ERROR);
            return;
        }
    }

    /*
     * A Streamable HTTP server may have no GET stream at all, which it
     * says with a 405, or want the session that only the answer to
     * initialize brings, which it says with a 400.  Neither is a failure:
     * the POSTs carry their own answers.  Taken for one, it failed the
     * initialize that was on its way.
     */
    if (status == SOUP_STATUS_METHOD_NOT_ALLOWED ||
        (status == SOUP_STATUS_BAD_REQUEST && !self->sse_sent_session))
    {
        self->sse_wants_session = status == SOUP_STATUS_BAD_REQUEST;
        g_clear_object (&self->sse_cancellable);
        g_clear_object (&self->sse_message);
        set_state (self, MCP_TRANSPORT_STATE_CONNECTED);

        /* It may have come while this was being refused. */
        retry_sse_with_session (self);
        return;
    }

    if (status != SOUP_STATUS_OK)
    {
        g_autoptr(GError) http_error = NULL;

        http_error = g_error_new (MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR,
                                   "SSE connection failed with status %u: %s",
                                   status, soup_message_get_reason_phrase (self->sse_message));
        mcp_transport_emit_error (MCP_TRANSPORT (self), http_error);

        /* An error handler may have disconnected. */
        if (self->sse_cancellable == NULL)
        {
            return;
        }

        if (self->reconnect_enabled)
        {
            schedule_reconnect (self);
        }
        else
        {
            set_state (self, MCP_TRANSPORT_STATE_ERROR);
        }
        return;
    }

    /* Extract session ID from response headers */
    take_session_id (self, self->sse_message);

    /* Store stream for reading */
    sse = sse_stream_new (self, stream, TRUE);
    self->sse = sse;
    sse_stream_ref (sse);

    set_state (self, MCP_TRANSPORT_STATE_CONNECTED);

    /* Start reading SSE events, unless a state-changed handler has
     * already disconnected. */
    if (sse->transport != NULL)
    {
        sse_stream_read (sse);
    }
    sse_stream_unref (sse);
}

/*
 * retry_sse_with_session:
 *
 * Asks for the GET stream again if it was refused for want of a session
 * and there is one now.
 */
static void
retry_sse_with_session (McpHttpTransport *self)
{
    if (self->sse_wants_session && self->session_id != NULL &&
        self->state == MCP_TRANSPORT_STATE_CONNECTED)
    {
        start_sse_connection (self);
    }
}

static void
start_sse_connection (McpHttpTransport *self)
{
    g_autofree gchar *url = NULL;
    SoupMessageHeaders *headers;
    SseSendOp *op;

    url = build_url (self, self->sse_endpoint);

    /* Credentialed, it never follows; keyless, it follows as before. */
    self->sse_message = mcp_redirect_message_new ("GET", url,
                                                  carries_credentials (self)
                                                  ? MCP_REDIRECT_NEVER
                                                  : MCP_REDIRECT_FOLLOW);
    if (self->sse_message == NULL)
    {
        g_autoptr(GError) error = NULL;

        error = g_error_new (MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR,
                              "Invalid SSE URL: %s", url);
        mcp_transport_emit_error (MCP_TRANSPORT (self), error);
        set_state (self, MCP_TRANSPORT_STATE_ERROR);
        return;
    }

    headers = soup_message_get_request_headers (self->sse_message);
    soup_message_headers_replace (headers, "Accept", "text/event-stream");
    soup_message_headers_replace (headers, "Cache-Control", "no-cache");

    /* Add Last-Event-ID for reconnection */
    if (self->last_event_id != NULL && self->last_event_id[0] != '\0')
    {
        soup_message_headers_replace (headers, "Last-Event-ID", self->last_event_id);
    }

    add_auth_header (self, self->sse_message);
    self->sse_wants_session = FALSE;
    self->sse_sent_session = self->session_id != NULL && self->session_id[0] != '\0';

    g_clear_object (&self->sse_cancellable);
    self->sse_cancellable = g_cancellable_new ();

    op = g_new0 (SseSendOp, 1);
    g_weak_ref_init (&op->transport, self);
    op->cancellable = g_object_ref (self->sse_cancellable);

    soup_session_send_async (self->session,
                              self->sse_message,
                              G_PRIORITY_DEFAULT,
                              self->sse_cancellable,
                              sse_send_cb,
                              op);
}

static void
stop_sse_connection (McpHttpTransport *self)
{
    /* Half an event is not the first half of the next connection's:
     * the stream, and its event state, go with it. */
    if (self->sse != NULL)
    {
        sse_stream_detach (g_steal_pointer (&self->sse));
    }
    g_clear_pointer (&self->announced_url, g_free);
    self->sse_wants_session = FALSE;

    if (self->sse_cancellable != NULL)
    {
        g_cancellable_cancel (self->sse_cancellable);
        g_clear_object (&self->sse_cancellable);
    }

    g_clear_object (&self->sse_message);

    if (self->reconnect_timeout_id > 0)
    {
        g_source_remove (self->reconnect_timeout_id);
        self->reconnect_timeout_id = 0;
    }
}

static gboolean
reconnect_timeout_cb (gpointer user_data)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (user_data);

    self->reconnect_timeout_id = 0;

    if (self->state != MCP_TRANSPORT_STATE_DISCONNECTED)
    {
        start_sse_connection (self);
    }

    return G_SOURCE_REMOVE;
}

static void
schedule_reconnect (McpHttpTransport *self)
{
    stop_sse_connection (self);
    set_state (self, MCP_TRANSPORT_STATE_CONNECTING);

    self->reconnect_timeout_id = g_timeout_add (self->reconnect_delay_ms,
                                                 reconnect_timeout_cb,
                                                 self);
}

/* McpTransport interface implementation */

static McpTransportState
mcp_http_transport_get_state_impl (McpTransport *transport)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (transport);
    return self->state;
}

static void
mcp_http_transport_connect_async (McpTransport        *transport,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (transport);
    GTask *task;

    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_source_tag (task, mcp_http_transport_connect_async);

    if (self->state != MCP_TRANSPORT_STATE_DISCONNECTED)
    {
        g_task_return_new_error (task, MCP_ERROR, MCP_ERROR_INTERNAL_ERROR,
                                  "Transport already connecting or connected");
        g_object_unref (task);
        return;
    }

    if (self->base_url == NULL || self->base_url[0] == '\0')
    {
        g_task_return_new_error (task, MCP_ERROR, MCP_ERROR_INTERNAL_ERROR,
                                  "No base URL set");
        g_object_unref (task);
        return;
    }

    set_state (self, MCP_TRANSPORT_STATE_CONNECTING);

    /* Start SSE connection */
    start_sse_connection (self);

    /* Return success immediately - the SSE connection will update state */
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
mcp_http_transport_connect_finish (McpTransport  *transport,
                                    GAsyncResult  *result,
                                    GError       **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
mcp_http_transport_disconnect_async (McpTransport        *transport,
                                      GCancellable        *cancellable,
                                      GAsyncReadyCallback  callback,
                                      gpointer             user_data)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (transport);
    GTask *task;

    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_source_tag (task, mcp_http_transport_disconnect_async);

    set_state (self, MCP_TRANSPORT_STATE_DISCONNECTING);

    stop_sse_connection (self);
    cancel_posts (self);

    /* Clear session state */
    g_clear_pointer (&self->session_id, g_free);
    g_clear_pointer (&self->last_event_id, g_free);

    set_state (self, MCP_TRANSPORT_STATE_DISCONNECTED);

    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static gboolean
mcp_http_transport_disconnect_finish (McpTransport  *transport,
                                       GAsyncResult  *result,
                                       GError       **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

/*
 * One POST in flight.  The SoupMessage used to be parked on the *shared*
 * SoupSession with g_object_set_data_full ("current-message"), so a
 * second POST replaced the first before the first had been answered:
 * both callbacks then read the second message's status and body, and the
 * first was unreffed while libsoup still held it.  For a room listing
 * two requests overlap immediately.
 *
 * Each POST has a cancellable of its own, cancelled by the caller's (if
 * any) and by a disconnect: before, a disconnect left every POST waiting
 * on a server that might never answer, and its reply could still arrive
 * as a message on a transport that had been told to stop.
 */
typedef struct
{
    McpHttpTransport *transport;
    GTask *task;
    SoupMessage *soup_message;
    gboolean credentialed;   /* carries a token or a session id */
    GCancellable *cancellable;
    GCancellable *caller;
    gulong caller_handler;
    gboolean closed;         /* the transport disconnected under it */
    GInputStream *body_stream;
    GByteArray *body;
    guint8 chunk[SSE_READ_CHUNK];
} SendMessageData;

static void
send_message_data_free (SendMessageData *data)
{
    /* Not from inside the caller's ::cancelled handler, which only
     * cancels our own cancellable, so this cannot deadlock. */
    if (data->caller_handler != 0)
    {
        g_cancellable_disconnect (data->caller, data->caller_handler);
    }
    g_clear_object (&data->caller);
    g_clear_object (&data->cancellable);
    g_clear_object (&data->body_stream);
    g_clear_pointer (&data->body, g_byte_array_unref);
    g_clear_object (&data->soup_message);
    g_object_unref (data->transport);
    g_free (data);
}

static void
on_caller_cancelled (GCancellable *cancellable,
                     gpointer      user_data)
{
    (void) cancellable;

    g_cancellable_cancel (G_CANCELLABLE (user_data));
}

/*
 * post_finish:
 * @error: (transfer full) (nullable): why it failed
 *
 * Answers the POST's task, exactly once, and frees it.  A cancellation
 * the transport caused says so: the caller did not ask for it.
 */
static void
post_finish (SendMessageData *data,
             GError          *error)
{
    g_ptr_array_remove (data->transport->posts, data);

    if (error != NULL &&
        data->closed &&
        g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    {
        g_clear_error (&error);
        error = g_error_new (MCP_ERROR, MCP_ERROR_CONNECTION_CLOSED,
                             "HTTP POST abandoned: the transport was "
                             "disconnected before it was answered");
    }

    if (error != NULL)
    {
        g_task_return_error (data->task, error);
    }
    else
    {
        g_task_return_boolean (data->task, TRUE);
    }

    g_object_unref (data->task);
    send_message_data_free (data);
}

/*
 * cancel_posts:
 *
 * Every POST still waiting is told the transport has gone.  The
 * cancellables are collected before any is cancelled, because a
 * cancellation may complete its POST -- and free it -- at once.
 */
static void
cancel_posts (McpHttpTransport *self)
{
    g_autoptr(GPtrArray) pending = NULL;
    guint i;

    pending = g_ptr_array_new_with_free_func (g_object_unref);
    for (i = 0; i < self->posts->len; i++)
    {
        SendMessageData *data = g_ptr_array_index (self->posts, i);

        data->closed = TRUE;
        g_ptr_array_add (pending, g_object_ref (data->cancellable));
    }

    for (i = 0; i < pending->len; i++)
    {
        g_cancellable_cancel (g_ptr_array_index (pending, i));
    }

    /* And every answer still streaming in as SSE. */
    g_ptr_array_set_size (self->post_streams, 0);
}

static void post_body_read (SendMessageData *data);

static void
post_body_cb (GObject      *source,
              GAsyncResult *result,
              gpointer      user_data)
{
    SendMessageData *data = user_data;
    McpHttpTransport *self = data->transport;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = NULL;
    gssize n;

    n = g_input_stream_read_finish (G_INPUT_STREAM (source), result, &error);

    if (n < 0)
    {
        post_finish (data, g_steal_pointer (&error));
        return;
    }

    if (n > 0)
    {
        /* soup_session_send_and_read_async() held whatever the server
         * sent, however much; this holds up to the limit and refuses. */
        if (self->max_message_bytes > 0 &&
            data->body->len + (gsize) n > self->max_message_bytes)
        {
            post_finish (data,
                         g_error_new (MCP_ERROR, MCP_ERROR_INVALID_REQUEST,
                                      "HTTP POST answer exceeds the %"
                                      G_GSIZE_FORMAT "-byte message limit",
                                      self->max_message_bytes));
            return;
        }

        g_byte_array_append (data->body, data->chunk, (guint) n);
        post_body_read (data);
        return;
    }

    if (data->body->len > 0)
    {
        /* An answer that does not parse used to be dropped in silence
         * and the POST reported delivered, so the request it answered
         * waited for ever.  Failing the send fails the request. */
        parser = json_parser_new ();
        if (!json_parser_load_from_data (parser,
                                         (const gchar *) data->body->data,
                                         (gssize) data->body->len,
                                         &error))
        {
            post_finish (data,
                         g_error_new (MCP_ERROR, MCP_ERROR_PARSE_ERROR,
                                      "HTTP POST answer is not JSON: %s",
                                      error->message));
            return;
        }

        if (json_parser_get_root (parser) != NULL)
        {
            mcp_transport_emit_message_received (MCP_TRANSPORT (self),
                                                 json_parser_get_root (parser));
        }
    }

    post_finish (data, NULL);
}

static void
post_body_read (SendMessageData *data)
{
    g_input_stream_read_async (data->body_stream,
                               data->chunk,
                               sizeof data->chunk,
                               G_PRIORITY_DEFAULT,
                               data->cancellable,
                               post_body_cb,
                               data);
}

static void
post_send_cb (GObject      *source,
              GAsyncResult *result,
              gpointer      user_data)
{
    SendMessageData *data = user_data;
    McpHttpTransport *self = data->transport;
    g_autoptr(GError) error = NULL;
    g_autoptr(GInputStream) stream = NULL;
    SoupMessageHeaders *headers;
    const gchar *content_type;
    guint status;
    SoupMessage *message = data->soup_message;

    stream = soup_session_send_finish (SOUP_SESSION (source), result, &error);

    if (stream == NULL)
    {
        post_finish (data, g_steal_pointer (&error));
        return;
    }

    status = soup_message_get_status (message);

    /*
     * Checked before the status range: with SOUP_MESSAGE_NO_REDIRECT a
     * 3xx is the final answer, and below 400 it would otherwise be taken
     * for success while the message was never delivered.
     */
    if (data->credentialed)
    {
        error = mcp_redirect_check (message);
    }

    if (error == NULL && SOUP_STATUS_IS_REDIRECTION (status))
    {
        /* Nothing credentialed rode on it, but nothing was delivered. */
        error = g_error_new (MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR,
                             "HTTP POST was answered %u, a redirect, and "
                             "the message was not delivered -- a JSON-RPC "
                             "POST is never repeated across a redirect; "
                             "configure the address it names instead",
                             status);
    }

    if (error == NULL && status >= 400)
    {
        error = g_error_new (MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR,
                             "HTTP POST failed with status %u: %s",
                             status, soup_message_get_reason_phrase (message));
    }

    if (error != NULL)
    {
        post_finish (data, g_steal_pointer (&error));
        return;
    }

    /* The GET's answer is the later word on the session when both name
     * one, whichever arrives first. */
    if (self->session_id == NULL && !data->closed)
    {
        take_session_id (self, message);
        retry_sse_with_session (self);
    }

    headers = soup_message_get_response_headers (message);
    content_type = soup_message_headers_get_content_type (headers, NULL);

    if (content_type != NULL &&
        g_ascii_strcasecmp (content_type, "text/event-stream") == 0)
    {
        SseStream *sse;

        /*
         * Streamable HTTP lets a server answer a POST with an event
         * stream -- the reply, and anything it sends before it -- and
         * this POST asked for that in its Accept header.  Only an
         * application/json body used to be read, so such a reply was
         * dropped and the request waited for ever.  The POST is
         * delivered now; what the stream carries arrives as messages,
         * like the GET stream's.
         */
        sse = sse_stream_new (self, stream, FALSE);
        g_ptr_array_add (self->post_streams, sse);
        sse_stream_ref (sse);

        /* May drop the last reference to the transport, which detaches
         * the stream. */
        post_finish (data, NULL);

        if (sse->transport != NULL)
        {
            sse_stream_read (sse);
        }
        sse_stream_unref (sse);
        return;
    }

    if (content_type != NULL &&
        g_ascii_strcasecmp (content_type, "application/json") == 0)
    {
        data->body_stream = g_steal_pointer (&stream);
        data->body = g_byte_array_new ();
        post_body_read (data);
        return;
    }

    /* 202 Accepted, or anything else with no message in it. */
    post_finish (data, NULL);
}

static void
mcp_http_transport_send_message_async (McpTransport        *transport,
                                        JsonNode            *message,
                                        GCancellable        *cancellable,
                                        GAsyncReadyCallback  callback,
                                        gpointer             user_data)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (transport);
    GTask *task;
    SendMessageData *data;
    g_autofree gchar *url = NULL;
    g_autofree gchar *json_data = NULL;
    g_autoptr(JsonGenerator) generator = NULL;
    SoupMessage *soup_msg;
    SoupMessageHeaders *headers;
    GBytes *body;
    gboolean credentialed;

    task = g_task_new (self, cancellable, callback, user_data);
    g_task_set_source_tag (task, mcp_http_transport_send_message_async);

    if (self->state != MCP_TRANSPORT_STATE_CONNECTED &&
        self->state != MCP_TRANSPORT_STATE_CONNECTING)
    {
        g_task_return_new_error (task, MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR,
                                  "Transport not connected");
        g_object_unref (task);
        return;
    }

    /* Serialize JSON */
    generator = json_generator_new ();
    json_generator_set_root (generator, message);
    json_data = json_generator_to_data (generator, NULL);

    /* Build URL */
    url = self->announced_url != NULL
          ? g_strdup (self->announced_url)
          : build_url (self, self->post_endpoint);

    /* Create POST request */
    /*
     * A POST never follows a redirect, credential or not: libsoup turns
     * one answered 301/302/303 into a GET without the body, and does not
     * follow a 307/308 at all -- either way the message is not
     * delivered, and post_send_cb() would have reported success.
     */
    soup_msg = mcp_redirect_message_new ("POST", url, MCP_REDIRECT_NEVER);
    if (soup_msg == NULL)
    {
        g_task_return_new_error (task, MCP_ERROR, MCP_ERROR_TRANSPORT_ERROR,
                                  "Invalid POST URL: %s", url);
        g_object_unref (task);
        return;
    }

    headers = soup_message_get_request_headers (soup_msg);
    soup_message_headers_replace (headers, "Content-Type", "application/json");
    soup_message_headers_replace (headers, "Accept", "application/json, text/event-stream");

    credentialed = add_auth_header (self, soup_msg);

    body = g_bytes_new (json_data, strlen (json_data));
    soup_message_set_request_body_from_bytes (soup_msg, "application/json", body);
    g_bytes_unref (body);

    data = g_new0 (SendMessageData, 1);
    data->transport = g_object_ref (self);
    data->task = task;
    data->soup_message = soup_msg;   /* takes the reference */
    data->credentialed = credentialed;
    data->cancellable = g_cancellable_new ();

    /* The caller's cancellable is watched through our own, which a
     * disconnect cancels as well.  An already-cancelled one runs the
     * handler at once and returns 0. */
    if (cancellable != NULL)
    {
        data->caller = g_object_ref (cancellable);
        data->caller_handler =
            g_cancellable_connect (cancellable,
                                   G_CALLBACK (on_caller_cancelled),
                                   g_object_ref (data->cancellable),
                                   g_object_unref);
    }

    g_ptr_array_add (self->posts, data);

    /* Sent, not sent-and-read: the answer may be an event stream that
     * stays open, and a JSON one is read under max_message_bytes. */
    soup_session_send_async (self->session,
                             soup_msg,
                             G_PRIORITY_DEFAULT,
                             data->cancellable,
                             post_send_cb,
                             data);
}

static gboolean
mcp_http_transport_send_message_finish (McpTransport  *transport,
                                         GAsyncResult  *result,
                                         GError       **error)
{
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
mcp_http_transport_iface_init (McpTransportInterface *iface)
{
    iface->get_state = mcp_http_transport_get_state_impl;
    iface->connect_async = mcp_http_transport_connect_async;
    iface->connect_finish = mcp_http_transport_connect_finish;
    iface->disconnect_async = mcp_http_transport_disconnect_async;
    iface->disconnect_finish = mcp_http_transport_disconnect_finish;
    iface->send_message_async = mcp_http_transport_send_message_async;
    iface->send_message_finish = mcp_http_transport_send_message_finish;
}

/* GObject implementation */

static void
mcp_http_transport_dispose (GObject *object)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (object);

    stop_sse_connection (self);

    /* A POST in flight holds a reference, so none is left by now; the
     * SSE answers of delivered POSTs do not, and are let go here. */
    g_ptr_array_set_size (self->post_streams, 0);

    if (self->owns_session)
    {
        g_clear_object (&self->session);
    }
    else
    {
        self->session = NULL;
    }

    G_OBJECT_CLASS (mcp_http_transport_parent_class)->dispose (object);
}

static void
mcp_http_transport_finalize (GObject *object)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (object);

    g_free (self->base_url);
    g_free (self->auth_token);
    g_free (self->sse_endpoint);
    g_free (self->post_endpoint);
    g_free (self->session_id);
    g_free (self->last_event_id);
    g_free (self->announced_url);

    g_ptr_array_unref (self->posts);
    g_ptr_array_unref (self->post_streams);

    G_OBJECT_CLASS (mcp_http_transport_parent_class)->finalize (object);
}

static void
mcp_http_transport_get_property (GObject    *object,
                                  guint       prop_id,
                                  GValue     *value,
                                  GParamSpec *pspec)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (object);

    switch (prop_id)
    {
        case PROP_BASE_URL:
            g_value_set_string (value, self->base_url);
            break;
        case PROP_AUTH_TOKEN:
            g_value_set_string (value, self->auth_token);
            break;
        case PROP_SESSION_ID:
            g_value_set_string (value, self->session_id);
            break;
        case PROP_TIMEOUT:
            g_value_set_uint (value, self->timeout_seconds);
            break;
        case PROP_SSE_ENDPOINT:
            g_value_set_string (value, self->sse_endpoint);
            break;
        case PROP_POST_ENDPOINT:
            g_value_set_string (value, self->post_endpoint);
            break;
        case PROP_RECONNECT_ENABLED:
            g_value_set_boolean (value, self->reconnect_enabled);
            break;
        case PROP_RECONNECT_DELAY:
            g_value_set_uint (value, self->reconnect_delay_ms);
            break;
        case PROP_MAX_MESSAGE_BYTES:
            g_value_set_uint64 (value, (guint64) self->max_message_bytes);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
            break;
    }
}

static void
mcp_http_transport_set_property (GObject      *object,
                                  guint         prop_id,
                                  const GValue *value,
                                  GParamSpec   *pspec)
{
    McpHttpTransport *self = MCP_HTTP_TRANSPORT (object);

    switch (prop_id)
    {
        case PROP_BASE_URL:
            mcp_http_transport_set_base_url (self, g_value_get_string (value));
            break;
        case PROP_AUTH_TOKEN:
            mcp_http_transport_set_auth_token (self, g_value_get_string (value));
            break;
        case PROP_TIMEOUT:
            mcp_http_transport_set_timeout (self, g_value_get_uint (value));
            break;
        case PROP_SSE_ENDPOINT:
            mcp_http_transport_set_sse_endpoint (self, g_value_get_string (value));
            break;
        case PROP_POST_ENDPOINT:
            mcp_http_transport_set_post_endpoint (self, g_value_get_string (value));
            break;
        case PROP_RECONNECT_ENABLED:
            mcp_http_transport_set_reconnect_enabled (self, g_value_get_boolean (value));
            break;
        case PROP_RECONNECT_DELAY:
            mcp_http_transport_set_reconnect_delay (self, g_value_get_uint (value));
            break;
        case PROP_MAX_MESSAGE_BYTES:
            mcp_http_transport_set_max_message_bytes (self,
                (gsize) MIN (g_value_get_uint64 (value), (guint64) G_MAXSIZE));
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
            break;
    }
}

static void
mcp_http_transport_class_init (McpHttpTransportClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);

    object_class->dispose = mcp_http_transport_dispose;
    object_class->finalize = mcp_http_transport_finalize;
    object_class->get_property = mcp_http_transport_get_property;
    object_class->set_property = mcp_http_transport_set_property;

    properties[PROP_BASE_URL] =
        g_param_spec_string ("base-url",
                             "Base URL",
                             "The base URL for the MCP server",
                             NULL,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_AUTH_TOKEN] =
        g_param_spec_string ("auth-token",
                             "Auth Token",
                             "The authentication token",
                             NULL,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_SESSION_ID] =
        g_param_spec_string ("session-id",
                             "Session ID",
                             "The MCP session ID from the server",
                             NULL,
                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

    properties[PROP_TIMEOUT] =
        g_param_spec_uint ("timeout",
                           "Timeout",
                           "Request timeout in seconds",
                           0, G_MAXUINT, 30,
                           G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_SSE_ENDPOINT] =
        g_param_spec_string ("sse-endpoint",
                             "SSE Endpoint",
                             "The SSE endpoint path",
                             NULL,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_POST_ENDPOINT] =
        g_param_spec_string ("post-endpoint",
                             "POST Endpoint",
                             "The POST endpoint path",
                             NULL,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_RECONNECT_ENABLED] =
        g_param_spec_boolean ("reconnect-enabled",
                              "Reconnect Enabled",
                              "Whether automatic reconnection is enabled",
                              TRUE,
                              G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    properties[PROP_RECONNECT_DELAY] =
        g_param_spec_uint ("reconnect-delay",
                           "Reconnect Delay",
                           "Reconnect delay in milliseconds",
                           0, G_MAXUINT, 3000,
                           G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * McpHttpTransport:max-message-bytes:
     *
     * The cap on one SSE line, one SSE event or one JSON answer to a
     * POST, in bytes, or 0 for none.
     */
    properties[PROP_MAX_MESSAGE_BYTES] =
        g_param_spec_uint64 ("max-message-bytes",
                             "Max Message Bytes",
                             "Cap on one SSE event or JSON answer",
                             0, G_MAXUINT64,
                             MCP_HTTP_TRANSPORT_DEFAULT_MAX_MESSAGE_BYTES,
                             G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties (object_class, N_PROPERTIES, properties);
}

static void
mcp_http_transport_init (McpHttpTransport *self)
{
    self->state = MCP_TRANSPORT_STATE_DISCONNECTED;
    self->timeout_seconds = 30;
    self->reconnect_enabled = TRUE;
    self->reconnect_delay_ms = 3000;
    self->max_message_bytes = MCP_HTTP_TRANSPORT_DEFAULT_MAX_MESSAGE_BYTES;
    self->posts = g_ptr_array_new ();
    self->post_streams = g_ptr_array_new_with_free_func (sse_stream_detach);
}

/* Public API */

McpHttpTransport *
mcp_http_transport_new (const gchar *base_url)
{
    McpHttpTransport *self;

    g_return_val_if_fail (base_url != NULL, NULL);

    self = g_object_new (MCP_TYPE_HTTP_TRANSPORT, NULL);
    self->base_url = g_strdup (base_url);
    self->session = mcp_http_session_new ();
    self->owns_session = TRUE;

    return self;
}

McpHttpTransport *
mcp_http_transport_new_with_session (const gchar *base_url,
                                      SoupSession *session)
{
    McpHttpTransport *self;

    g_return_val_if_fail (base_url != NULL, NULL);
    g_return_val_if_fail (SOUP_IS_SESSION (session), NULL);

    self = g_object_new (MCP_TYPE_HTTP_TRANSPORT, NULL);
    self->base_url = g_strdup (base_url);
    self->session = session;
    self->owns_session = FALSE;

    return self;
}

const gchar *
mcp_http_transport_get_base_url (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), NULL);
    return self->base_url;
}

void
mcp_http_transport_set_base_url (McpHttpTransport *self,
                                  const gchar      *base_url)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));
    g_return_if_fail (self->state == MCP_TRANSPORT_STATE_DISCONNECTED);

    g_free (self->base_url);
    self->base_url = g_strdup (base_url);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_BASE_URL]);
}

const gchar *
mcp_http_transport_get_auth_token (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), NULL);
    return self->auth_token;
}

void
mcp_http_transport_set_auth_token (McpHttpTransport *self,
                                    const gchar      *token)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    g_free (self->auth_token);
    self->auth_token = g_strdup (token);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_AUTH_TOKEN]);
}

const gchar *
mcp_http_transport_get_session_id (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), NULL);
    return self->session_id;
}

SoupSession *
mcp_http_transport_get_soup_session (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), NULL);
    return self->session;
}

void
mcp_http_transport_set_timeout (McpHttpTransport *self,
                                 guint             timeout_seconds)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    self->timeout_seconds = timeout_seconds;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_TIMEOUT]);
}

guint
mcp_http_transport_get_timeout (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), 0);
    return self->timeout_seconds;
}

void
mcp_http_transport_set_sse_endpoint (McpHttpTransport *self,
                                      const gchar      *endpoint)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    g_free (self->sse_endpoint);
    self->sse_endpoint = g_strdup (endpoint);
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_SSE_ENDPOINT]);
}

const gchar *
mcp_http_transport_get_sse_endpoint (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), NULL);
    return self->sse_endpoint;
}

void
mcp_http_transport_set_post_endpoint (McpHttpTransport *self,
                                       const gchar      *endpoint)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    g_free (self->post_endpoint);
    self->post_endpoint = g_strdup (endpoint);

    /* Setting one is choosing it over the server's. */
    if (endpoint != NULL && endpoint[0] != '\0')
    {
        g_clear_pointer (&self->announced_url, g_free);
    }
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_POST_ENDPOINT]);
}

const gchar *
mcp_http_transport_get_post_endpoint (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), NULL);
    return self->post_endpoint;
}

void
mcp_http_transport_set_reconnect_enabled (McpHttpTransport *self,
                                           gboolean          enabled)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    self->reconnect_enabled = enabled;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_RECONNECT_ENABLED]);
}

gboolean
mcp_http_transport_get_reconnect_enabled (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), FALSE);
    return self->reconnect_enabled;
}

void
mcp_http_transport_set_reconnect_delay (McpHttpTransport *self,
                                         guint             delay_ms)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    self->reconnect_delay_ms = delay_ms;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_RECONNECT_DELAY]);
}

guint
mcp_http_transport_get_reconnect_delay (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), 0);
    return self->reconnect_delay_ms;
}

gsize
mcp_http_transport_get_max_message_bytes (McpHttpTransport *self)
{
    g_return_val_if_fail (MCP_IS_HTTP_TRANSPORT (self), 0);
    return self->max_message_bytes;
}

void
mcp_http_transport_set_max_message_bytes (McpHttpTransport *self,
                                           gsize             max_message_bytes)
{
    g_return_if_fail (MCP_IS_HTTP_TRANSPORT (self));

    if (self->max_message_bytes == max_message_bytes)
    {
        return;
    }

    self->max_message_bytes = max_message_bytes;
    g_object_notify_by_pspec (G_OBJECT (self), properties[PROP_MAX_MESSAGE_BYTES]);
}
