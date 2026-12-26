/*
 * test-server-wire.c - Server tests that put replies on the wire
 *
 * Copyright (C) 2026 Copyleft Games
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every other server test in this tree hands JsonNodes between a server
 * and a client in memory, so a reply that cannot be *serialised* passes
 * them all: json_node_new (JSON_NODE_OBJECT) answers
 * JSON_NODE_HOLDS_OBJECT() with TRUE, and /integration/ping was green
 * against a ping that killed the process the moment a real transport
 * tried to write it out.
 *
 * So these tests drive McpServer over McpMuxTransport and run every
 * outbound frame through JsonGenerator, which is what a stdio, HTTP or
 * WebSocket transport does.  They also feed the server the frames a
 * hostile or merely sloppy peer sends: members of the wrong JSON type,
 * where a presence check says "present" and the typed reader hands back
 * NULL.
 */

#define MCP_COMPILATION
#include "mcp.h"
#include "mcp-mux-transport.h"
#undef MCP_COMPILATION

/* ========================================================================== */
/* Fixture                                                                    */
/* ========================================================================== */

typedef struct
{
    GMainContext    *context;
    McpMuxTransport *transport;
    McpServer       *server;
    GPtrArray       *sent;        /* gchar * — serialised outbound frames */
} WireFixture;

/*
 * Serialise the frame here, in the send callback, because that is where a
 * real transport does it.  A test that only inspects the JsonNode tree
 * cannot tell an empty object from an object-typed node holding nothing.
 */
static void
on_send (McpMuxTransport *transport,
         JsonNode        *frame,
         gpointer         user_data)
{
    WireFixture *fixture = user_data;
    g_autoptr(JsonGenerator) generator = NULL;
    gchar *text;

    (void) transport;

    generator = json_generator_new ();
    json_generator_set_root (generator, frame);
    text = json_generator_to_data (generator, NULL);

    g_ptr_array_add (fixture->sent, text);
}

static void dispatch_json (WireFixture *fixture, const gchar *json);
static void pump_for_frames (WireFixture *fixture, guint count);

static void
wire_fixture_set_up (WireFixture   *fixture,
                     gconstpointer  user_data)
{
    (void) user_data;

    fixture->context = g_main_context_new ();
    g_main_context_push_thread_default (fixture->context);

    fixture->sent = g_ptr_array_new_with_free_func (g_free);
    fixture->transport = mcp_mux_transport_new (fixture->context);
    mcp_mux_transport_set_send_callback (fixture->transport, on_send, fixture, NULL);

    fixture->server = mcp_server_new ("wire-test", "1.0.0");
    mcp_server_set_transport (fixture->server, MCP_TRANSPORT (fixture->transport));
    mcp_server_start_async (fixture->server, NULL, NULL, NULL);

    mcp_mux_transport_set_connected (fixture->transport, TRUE);

    /* Let mcp_server_start_async()'s completion land.  It sets the session
     * to CONNECTING from a GTask callback, so a request dispatched before
     * that runs is answered and then has the session state it advanced
     * walked back underneath it. */
    {
        gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;

        while (mcp_session_get_state (MCP_SESSION (fixture->server))
                   != MCP_SESSION_STATE_CONNECTING
               && g_get_monotonic_time () < deadline)
        {
            g_main_context_iteration (fixture->context, FALSE);
        }
    }
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"id\":999,\"method\":\"initialize\","
                   "\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
                   "\"clientInfo\":{\"name\":\"test\",\"version\":\"1\"}}}");
    pump_for_frames (fixture, 1);
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    while (g_main_context_iteration (fixture->context, FALSE)) {}
    g_ptr_array_set_size (fixture->sent, 0);
}

static void
wire_fixture_tear_down (WireFixture   *fixture,
                        gconstpointer  user_data)
{
    (void) user_data;

    mcp_mux_transport_set_send_callback (fixture->transport, NULL, NULL, NULL);
    g_clear_object (&fixture->server);
    g_clear_object (&fixture->transport);
    g_ptr_array_unref (fixture->sent);

    g_main_context_pop_thread_default (fixture->context);
    g_main_context_unref (fixture->context);
}

/* Pump the fixture context until @count frames have gone out, or 2 s. */
static void
pump_for_frames (WireFixture *fixture,
                 guint        count)
{
    gint64 deadline = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;

    while (fixture->sent->len < count && g_get_monotonic_time () < deadline)
    {
        g_main_context_iteration (fixture->context, FALSE);
    }
}

static void
dispatch_json (WireFixture *fixture,
               const gchar *json)
{
    g_autoptr(JsonParser) parser = json_parser_new ();
    g_autoptr(GError) error = NULL;

    g_assert_true (json_parser_load_from_data (parser, json, -1, &error));
    g_assert_no_error (error);

    mcp_mux_transport_dispatch_frame (fixture->transport,
                                      json_parser_get_root (parser));
}

/* The reply to request @id, parsed back from the bytes that were sent. */
static JsonObject *
find_frame_with_id (WireFixture  *fixture,
                    gint64        id,
                    JsonParser  **out_parser)
{
    guint i;

    for (i = 0; i < fixture->sent->len; i++)
    {
        JsonParser *parser = json_parser_new ();
        const gchar *text = g_ptr_array_index (fixture->sent, i);
        JsonObject *obj;

        if (!json_parser_load_from_data (parser, text, -1, NULL))
        {
            g_object_unref (parser);
            continue;
        }

        obj = json_node_get_object (json_parser_get_root (parser));
        if (obj != NULL && json_object_has_member (obj, "id") &&
            json_object_get_int_member (obj, "id") == id)
        {
            *out_parser = parser;
            return obj;
        }

        g_object_unref (parser);
    }

    return NULL;
}

/*
 * Pump until the reply to @id has been written, or 2 s.  Addressing the
 * reply by id rather than by position keeps the notifications a handler
 * may also emit from deciding what "the last frame" means.
 */
static JsonObject *
pump_for_reply (WireFixture  *fixture,
                gint64        id,
                JsonParser  **out_parser)
{
    gint64 deadline = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;
    JsonObject *obj;

    obj = find_frame_with_id (fixture, id, out_parser);
    while (obj == NULL && g_get_monotonic_time () < deadline)
    {
        g_main_context_iteration (fixture->context, FALSE);
        obj = find_frame_with_id (fixture, id, out_parser);
    }

    return obj;
}

/* ========================================================================== */
/* Replies that must survive serialisation                                    */
/* ========================================================================== */

/*
 * handle_ping() built its reply with json_node_new (JSON_NODE_OBJECT),
 * which is an object-shaped hole rather than {} — so this test does not
 * fail an assertion without the fix, it takes the process down inside
 * json_object_get_members_internal().
 */
static void
test_ping_serialises (WireFixture   *fixture,
                      gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");

    reply = pump_for_reply (fixture, 1, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "result"));
    g_assert_true (JSON_NODE_HOLDS_OBJECT (json_object_get_member (reply, "result")));
    g_assert_nonnull (json_object_get_object_member (reply, "result"));
}

static void
test_resources_subscribe_serialises (WireFixture   *fixture,
                                     gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"resources/subscribe\","
                   "\"params\":{\"uri\":\"file:///tmp/x\"}}");
    reply = pump_for_reply (fixture, 2, &parser);
    g_assert_nonnull (reply);
    g_assert_nonnull (json_object_get_object_member (reply, "result"));
}

static void
test_resources_unsubscribe_serialises (WireFixture   *fixture,
                                       gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"resources/unsubscribe\","
                   "\"params\":{\"uri\":\"file:///tmp/x\"}}");
    reply = pump_for_reply (fixture, 3, &parser);
    g_assert_nonnull (reply);
    g_assert_nonnull (json_object_get_object_member (reply, "result"));
}

static McpToolResult *
async_tool_handler (McpServer   *server,
                    McpTask     *task,
                    const gchar *name,
                    JsonObject  *arguments,
                    gpointer     user_data)
{
    (void) server;
    (void) task;
    (void) name;
    (void) arguments;
    (void) user_data;

    /* NULL means "still working", which is what leaves a task to cancel. */
    return NULL;
}

static void
test_tasks_cancel_serialises (WireFixture   *fixture,
                              gconstpointer  user_data)
{
    g_autoptr(McpTool) tool = NULL;
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    tool = mcp_tool_new ("slow", "Never finishes");
    mcp_server_add_async_tool (fixture->server, tool, async_tool_handler, NULL, NULL);

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"slow\"}}");

    {
        g_autoptr(JsonParser) call_parser = NULL;
        g_assert_nonnull (pump_for_reply (fixture, 4, &call_parser));
    }

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tasks/cancel\","
                   "\"params\":{\"taskId\":\"task-1\"}}");

    reply = pump_for_reply (fixture, 5, &parser);
    g_assert_nonnull (reply);
    g_assert_nonnull (json_object_get_object_member (reply, "result"));
}

/* Calls the "slow" tool, which leaves a task working. */
static void
start_slow_task (WireFixture *fixture,
                 gint64       id)
{
    g_autofree gchar *json = NULL;
    g_autoptr(JsonParser) parser = NULL;

    json = g_strdup_printf ("{\"jsonrpc\":\"2.0\",\"id\":%" G_GINT64_FORMAT ","
                            "\"method\":\"tools/call\",\"params\":{\"name\":\"slow\"}}", id);
    dispatch_json (fixture, json);
    g_assert_nonnull (pump_for_reply (fixture, id, &parser));
}

static McpToolResult *
text_result (const gchar *text)
{
    McpToolResult *result = mcp_tool_result_new (FALSE);

    mcp_tool_result_add_text (result, text);
    return result;
}

/* A cancelled task became completed when its result came in, and a
 * completed one could be cancelled, which hid the result. */
static void
test_task_ends_once (WireFixture   *fixture,
                     gconstpointer  user_data)
{
    g_autoptr(McpTool) tool = mcp_tool_new ("slow", "Never finishes");
    g_autoptr(JsonParser) refused = NULL;
    g_autoptr(JsonParser) fetched = NULL;
    JsonObject *reply;

    (void) user_data;

    mcp_server_add_async_tool (fixture->server, tool, async_tool_handler, NULL, NULL);
    start_slow_task (fixture, 4);
    start_slow_task (fixture, 5);

    g_assert_true (mcp_server_cancel_task (fixture->server, "task-1"));
    g_assert_false (mcp_server_complete_task (fixture->server, "task-1",
                                              text_result ("late"), NULL));
    g_assert_false (mcp_server_fail_task (fixture->server, "task-1", "late"));
    g_assert_false (mcp_server_update_task_status (fixture->server, "task-1",
                                                   MCP_TASK_STATUS_WORKING, NULL));
    g_assert_cmpint (mcp_task_get_status (mcp_server_get_task (fixture->server, "task-1")),
                     ==, MCP_TASK_STATUS_CANCELLED);

    g_assert_true (mcp_server_complete_task (fixture->server, "task-2",
                                             text_result ("kept"), NULL));
    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tasks/cancel\","
                   "\"params\":{\"taskId\":\"task-2\"}}");
    reply = pump_for_reply (fixture, 6, &refused);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tasks/result\","
                   "\"params\":{\"taskId\":\"task-2\"}}");
    reply = pump_for_reply (fixture, 7, &fetched);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "result"));
}

static guint
count_tasks (McpServer *server)
{
    GList *tasks = mcp_server_list_tasks (server);
    guint n = g_list_length (tasks);

    g_list_free_full (tasks, g_object_unref);
    return n;
}

/* Finished tasks and their results were kept for as long as the server. */
static void
test_finished_tasks_go (WireFixture   *fixture,
                        gconstpointer  user_data)
{
    g_autoptr(McpTool) tool = mcp_tool_new ("slow", "Never finishes");
    McpToolResult *watched = text_result ("watched");
    guint i;

    (void) user_data;

    mcp_server_add_async_tool (fixture->server, tool, async_tool_handler, NULL, NULL);

    /* The ttl is counted from the end: a running task is never let go. */
    start_slow_task (fixture, 1000);
    mcp_task_set_ttl (mcp_server_get_task (fixture->server, "task-1"), 0);
    g_assert_cmpuint (count_tasks (fixture->server), ==, 1);
    g_assert_true (mcp_server_complete_task (fixture->server, "task-1", watched, NULL));
    g_assert_null (mcp_server_get_task (fixture->server, "task-1"));
    g_assert_cmpuint (count_tasks (fixture->server), ==, 0);

    /* With no ttl the oldest go once there are 256; task-2 keeps running. */
    start_slow_task (fixture, 1001);
    for (i = 3; i < 3 + 256 + 10; i++)
    {
        g_autofree gchar *id = g_strdup_printf ("task-%u", i);

        start_slow_task (fixture, 1000 + i);
        g_ptr_array_set_size (fixture->sent, 0);
        g_assert_true (mcp_server_complete_task (fixture->server, id,
                                                 text_result (id), NULL));
        g_assert_nonnull (mcp_server_get_task (fixture->server, id));
    }
    g_assert_cmpuint (count_tasks (fixture->server), ==, 257);
    g_assert_nonnull (mcp_server_get_task (fixture->server, "task-2"));
    g_assert_null (mcp_server_get_task (fixture->server, "task-3"));
}

static GList *
template_handler (McpServer   *server,
                  const gchar *uri,
                  gpointer     user_data)
{
    (void) server;
    (void) user_data;

    return g_list_append (NULL, mcp_resource_contents_new_text (uri, "x", NULL));
}

/* Everything after a variable was looked for as it stood, braces and all,
 * so a template with a second variable matched nothing. */
static void
test_resource_template_variables (WireFixture   *fixture,
                                  gconstpointer  user_data)
{
    static const struct
    {
        const gchar *template;
        const gchar *uri;
        gboolean     matches;
    } cases[] = {
        { "logs://{date}/{service}", "logs://2026-01-01/web", TRUE },
        { "logs://{date}/{service}", "logs://2026-01-01/", FALSE },
        { "logs://{date}/{service}", "logs:///web", FALSE },
        { "logs://{date}/{service}", "logs://2026-01-01", FALSE },
        { "a:{x}-{y}.txt", "a:1-2.txt", TRUE },
        { "a:{x}-{y}.txt", "a:1-2.txt.txt", TRUE },
        { "a:{x}-{y}.txt", "a:1-2.txt.bak", FALSE },
        { "a:{x}-{y}.txt", "a:1-.txt", FALSE },
        { "a:{x}{y}", "a:12", TRUE },
        { "a:{x}{y}", "a:1", FALSE },
        { "a:{x}/end", "a:b/end/end", TRUE },
        { "a:{x}", "a:b/c", TRUE },
        { "a:{x}", "a:", FALSE },
        { "a:{x}", "b:c", FALSE },
        { "a:{x", "a:c", FALSE },
        { "a:b", "a:b", TRUE },
        { "a:b", "a:bc", FALSE },
    };
    guint i;

    (void) user_data;

    for (i = 0; i < G_N_ELEMENTS (cases); i++)
    {
        g_autoptr(McpResourceTemplate) template = NULL;
        g_autoptr(JsonParser) parser = NULL;
        g_autofree gchar *own = g_strdup_printf ("%u/%s", i, cases[i].template);
        g_autofree gchar *json = NULL;
        JsonObject *reply;

        /* A template cannot be removed, so each case has its own prefix. */
        template = mcp_resource_template_new (own, "t");
        mcp_server_add_resource_template (fixture->server, template,
                                          template_handler, NULL, NULL);

        json = g_strdup_printf ("{\"jsonrpc\":\"2.0\",\"id\":%u,\"method\":\"resources/read\","
                                "\"params\":{\"uri\":\"%u/%s\"}}", 100 + i, i, cases[i].uri);
        dispatch_json (fixture, json);
        reply = pump_for_reply (fixture, 100 + i, &parser);
        g_assert_nonnull (reply);
        if (json_object_has_member (reply, "result") != cases[i].matches)
        {
            g_error ("%s against %s: expected %s", cases[i].uri, cases[i].template,
                     cases[i].matches ? "a match" : "no match");
        }
    }
}

/* ========================================================================== */
/* Members of the wrong JSON type                                             */
/* ========================================================================== */

/*
 * {"params":{"name":123}} passed the has_member gate, and
 * json_object_get_string_member() handed back NULL for the number.  That
 * NULL went into g_hash_table_contains() on a g_str_hash table, which
 * dereferences it.
 */
static void
test_tools_call_non_string_name (WireFixture   *fixture,
                                 gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\","
                   "\"params\":{\"name\":123}}");

    reply = pump_for_reply (fixture, 6, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

static void
test_resources_read_non_string_uri (WireFixture   *fixture,
                                    gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"resources/read\","
                   "\"params\":{\"uri\":[1,2]}}");
    reply = pump_for_reply (fixture, 7, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

static void
test_prompts_get_non_string_name (WireFixture   *fixture,
                                  gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"prompts/get\","
                   "\"params\":{\"name\":{\"a\":1}}}");
    reply = pump_for_reply (fixture, 8, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

static void
test_resources_subscribe_non_string_uri (WireFixture   *fixture,
                                         gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"resources/subscribe\","
                   "\"params\":{\"uri\":false}}");
    reply = pump_for_reply (fixture, 9, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

static void
test_tasks_get_non_string_id (WireFixture   *fixture,
                              gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tasks/get\","
                   "\"params\":{\"taskId\":7}}");
    reply = pump_for_reply (fixture, 10, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

/*
 * completion/complete reads ref.type, ref.name, ref.uri and
 * argument.value, and every one of them was a presence check followed by
 * a typed read.
 */
static void
test_completion_non_string_ref_type (WireFixture   *fixture,
                                     gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":11,\"method\":\"completion/complete\","
                   "\"params\":{\"ref\":{\"type\":42},"
                   "\"argument\":{\"name\":\"x\",\"value\":\"y\"}}}");
    reply = pump_for_reply (fixture, 11, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

/*
 * A hostile clientInfo used to reach mcp_implementation_new() with a NULL
 * name, which trips a g_return_val_if_fail — fatal under GTest.
 */
static void
test_initialize_non_string_client_info (WireFixture   *fixture,
                                        gconstpointer  user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;
    mcp_session_set_state (MCP_SESSION (fixture->server), MCP_SESSION_STATE_CONNECTING);

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":12,\"method\":\"initialize\","
                   "\"params\":{\"clientInfo\":{\"name\":5,\"version\":\"1\"}}}");
    reply = pump_for_reply (fixture, 12, &parser);
    g_assert_nonnull (reply);
    g_assert_true (json_object_has_member (reply, "error"));
}

/* ========================================================================== */
/* Cancellation must not reach across id spaces                               */
/* ========================================================================== */

typedef struct
{
    gboolean  finished;
    GError   *error;
} SamplingOutcome;

static void
sampling_cb (GObject      *source,
             GAsyncResult *result,
             gpointer      user_data)
{
    SamplingOutcome *outcome = user_data;

    mcp_server_request_sampling_finish (MCP_SERVER (source), result, &outcome->error);
    outcome->finished = TRUE;
}

/*
 * "notifications/cancelled" carries the id of a *client-initiated*
 * request.  Looking it up in the server's own outbound request table
 * cancels whatever server request happens to wear the same number.
 */
static void
test_cancelled_does_not_kill_server_request (WireFixture   *fixture,
                                             gconstpointer  user_data)
{
    McpSamplingMessage *message;
    GList *messages = NULL;
    SamplingOutcome outcome = { FALSE, NULL };
    gint64 deadline;

    (void) user_data;

    /* Give the server a client so it is willing to send its own request. */
    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
                   "\"params\":{\"capabilities\":{\"sampling\":{}},"
                   "\"clientInfo\":{\"name\":\"c\",\"version\":\"1\"}}}");
    {
        g_autoptr(JsonParser) init_parser = NULL;
        g_assert_nonnull (pump_for_reply (fixture, 1, &init_parser));
    }

    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    pump_for_frames (fixture, 2);

    message = mcp_sampling_message_new (MCP_ROLE_USER);
    mcp_sampling_message_add_text (message, "hello");
    messages = g_list_append (messages, message);

    mcp_server_request_sampling_async (fixture->server, messages, NULL, NULL, 16,
                                       NULL, sampling_cb, &outcome);
    pump_for_frames (fixture, 2);

    /* The request must actually be in flight, or the test proves nothing
     * about what a cancellation can reach. */
    g_assert_false (outcome.finished);

    /* The client cancels *its own* request 1 — the initialize it already
     * got an answer to.  Nothing about the server's outbound request. */
    dispatch_json (fixture,
                   "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\","
                   "\"params\":{\"requestId\":\"1\"}}");

    deadline = g_get_monotonic_time () + G_USEC_PER_SEC / 2;
    while (!outcome.finished && g_get_monotonic_time () < deadline)
    {
        g_main_context_iteration (fixture->context, FALSE);
    }

    g_list_free_full (messages, (GDestroyNotify) mcp_sampling_message_unref);

    g_assert_false (outcome.finished);
    g_assert_no_error (outcome.error);
}

/* ========================================================================== */
/* Main                                                                       */
/* ========================================================================== */

/* A forged initialized notification cannot unlock tools; duplicate initialize
 * must leave a ready session and its negotiated capabilities intact. */
static void
test_handshake_order (WireFixture *fixture, gconstpointer user_data)
{
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;
    mcp_session_set_state (MCP_SESSION (fixture->server), MCP_SESSION_STATE_CONNECTING);
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"tools/list\"}");
    reply = pump_for_reply (fixture, 71, &parser);
    g_assert_true (json_object_has_member (reply, "error"));
    g_assert_cmpint (mcp_session_get_state (MCP_SESSION (fixture->server)), ==,
                    MCP_SESSION_STATE_CONNECTING);
    g_clear_object (&parser);
    mcp_session_set_state (MCP_SESSION (fixture->server), MCP_SESSION_STATE_READY);
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"initialize\","
                   "\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},"
                   "\"clientInfo\":{\"name\":\"test\",\"version\":\"1\"}}}");
    reply = pump_for_reply (fixture, 72, &parser);
    g_assert_true (json_object_has_member (reply, "error"));
    g_assert_cmpint (mcp_session_get_state (MCP_SESSION (fixture->server)), ==,
                    MCP_SESSION_STATE_READY);
}

/* Reject a supplied non-object argument envelope before invoking user code. */
static void
test_tool_argument_envelope (WireFixture *fixture, gconstpointer user_data)
{
    g_autoptr(McpTool) tool = mcp_tool_new ("guarded", "Validation probe");
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;
    mcp_server_add_tool (fixture->server, tool, NULL, NULL, NULL);
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"id\":73,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"guarded\",\"arguments\":[1]}}");
    reply = pump_for_reply (fixture, 73, &parser);
    g_assert_true (json_object_has_member (reply, "error"));
    g_assert_cmpint (json_object_get_int_member (json_object_get_object_member (reply, "error"),
                                               "code"), ==, MCP_ERROR_INVALID_PARAMS);
}

/* A stopped server must complete and release outstanding outbound tasks. */
static void
test_remove_async_tool (WireFixture *fixture, gconstpointer user_data)
{
    g_autoptr(McpTool) tool = mcp_tool_new ("replace", "Replacement probe");
    g_autoptr(JsonParser) parser = NULL;
    JsonObject *reply;

    (void) user_data;
    mcp_server_add_async_tool (fixture->server, tool, async_tool_handler, NULL, NULL);
    g_assert_true (mcp_server_remove_tool (fixture->server, "replace"));
    mcp_server_add_tool (fixture->server, tool, NULL, NULL, NULL);
    dispatch_json (fixture, "{\"jsonrpc\":\"2.0\",\"id\":74,\"method\":\"tools/call\",\"params\":{\"name\":\"replace\"}}");
    reply = pump_for_reply (fixture, 74, &parser);
    g_assert_false (json_object_has_member (json_object_get_object_member (reply, "result"), "task"));
}

static void
on_roots_closed (GObject *source, GAsyncResult *result, gpointer user_data)
{
    gboolean *completed = user_data;
    g_autoptr(GError) error = NULL;
    GList *roots = mcp_server_list_roots_finish (MCP_SERVER (source), result, &error);

    g_assert_null (roots);
    g_assert_error (error, MCP_ERROR, MCP_ERROR_CONNECTION_CLOSED);
    *completed = TRUE;
}

static void
test_pending_roots_shutdown (WireFixture *fixture, gconstpointer user_data)
{
    gboolean completed = FALSE;
    gint64 deadline;

    (void) user_data;
    mcp_server_list_roots_async (fixture->server, NULL, on_roots_closed, &completed);
    g_assert_cmpuint (mcp_session_get_pending_request_count (MCP_SESSION (fixture->server)), ==, 1);
    mcp_server_stop (fixture->server);
    deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
    while (!completed && g_get_monotonic_time () < deadline)
        g_main_context_iteration (fixture->context, FALSE);
    g_assert_true (completed);
    g_assert_cmpuint (mcp_session_get_pending_request_count (MCP_SESSION (fixture->server)), ==, 0);
}

/* Peer disconnect must provide the same completion guarantees as stop(). */
static void
test_pending_roots_disconnect (WireFixture *fixture, gconstpointer user_data)
{
    gboolean completed = FALSE;
    gint64 deadline;

    (void) user_data;
    mcp_server_list_roots_async (fixture->server, NULL, on_roots_closed, &completed);
    mcp_mux_transport_set_connected (fixture->transport, FALSE);
    deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
    while (!completed && g_get_monotonic_time () < deadline)
        g_main_context_iteration (fixture->context, FALSE);
    g_assert_true (completed);
    g_assert_cmpuint (mcp_session_get_pending_request_count (MCP_SESSION (fixture->server)), ==, 0);
}

/* Invalid envelopes are valid JSON and therefore are not parse errors. */
static void
test_invalid_envelope_code (WireFixture *fixture, gconstpointer user_data)
{
    g_autoptr(JsonParser) parser = json_parser_new ();
    JsonObject *reply;
    guint before = fixture->sent->len;

    (void) user_data;
    dispatch_json (fixture, "{\"jsonrpc\":\"9.0\",\"id\":7,\"method\":\"ping\"}");
    pump_for_frames (fixture, before + 1);
    g_assert_true (json_parser_load_from_data (parser, g_ptr_array_index (fixture->sent, before), -1, NULL));
    reply = json_node_get_object (json_parser_get_root (parser));
    g_assert_cmpint (json_object_get_int_member (json_object_get_object_member (reply, "error"), "code"), ==, MCP_ERROR_INVALID_REQUEST);
}

int
main (int argc, char *argv[])
{
    g_test_init (&argc, &argv, NULL);

#define WIRE_TEST(path, func) \
    g_test_add (path, WireFixture, NULL, wire_fixture_set_up, func, wire_fixture_tear_down)

    WIRE_TEST ("/mcp/server-wire/ping-serialises", test_ping_serialises);
    WIRE_TEST ("/mcp/server-wire/pending-roots-shutdown", test_pending_roots_shutdown);
    WIRE_TEST ("/mcp/server-wire/pending-roots-disconnect", test_pending_roots_disconnect);
    WIRE_TEST ("/mcp/server-wire/remove-async-tool", test_remove_async_tool);
    WIRE_TEST ("/mcp/server-wire/invalid-envelope-code", test_invalid_envelope_code);
    WIRE_TEST ("/mcp/server-wire/handshake-order", test_handshake_order);
    WIRE_TEST ("/mcp/server-wire/tool-argument-envelope", test_tool_argument_envelope);
    WIRE_TEST ("/mcp/server-wire/resources-subscribe-serialises",
               test_resources_subscribe_serialises);
    WIRE_TEST ("/mcp/server-wire/resources-unsubscribe-serialises",
               test_resources_unsubscribe_serialises);
    WIRE_TEST ("/mcp/server-wire/tasks-cancel-serialises",
               test_tasks_cancel_serialises);
    WIRE_TEST ("/mcp/server-wire/task-ends-once", test_task_ends_once);
    WIRE_TEST ("/mcp/server-wire/finished-tasks-go", test_finished_tasks_go);
    WIRE_TEST ("/mcp/server-wire/resource-template-variables",
               test_resource_template_variables);

    WIRE_TEST ("/mcp/server-wire/tools-call-non-string-name",
               test_tools_call_non_string_name);
    WIRE_TEST ("/mcp/server-wire/resources-read-non-string-uri",
               test_resources_read_non_string_uri);
    WIRE_TEST ("/mcp/server-wire/prompts-get-non-string-name",
               test_prompts_get_non_string_name);
    WIRE_TEST ("/mcp/server-wire/resources-subscribe-non-string-uri",
               test_resources_subscribe_non_string_uri);
    WIRE_TEST ("/mcp/server-wire/tasks-get-non-string-id",
               test_tasks_get_non_string_id);
    WIRE_TEST ("/mcp/server-wire/completion-non-string-ref-type",
               test_completion_non_string_ref_type);
    WIRE_TEST ("/mcp/server-wire/initialize-non-string-client-info",
               test_initialize_non_string_client_info);

    WIRE_TEST ("/mcp/server-wire/cancelled-does-not-kill-server-request",
               test_cancelled_does_not_kill_server_request);

#undef WIRE_TEST

    return g_test_run ();
}
