# mcp-glib Development Guide

## Project Overview

mcp-glib is a GLib/GObject implementation of the Model Context Protocol (MCP) for building MCP servers and clients in C.

**Status:** Complete - Full MCP 2025-03-26 protocol implementation
**License:** AGPLv3
**Language:** C (gnu89)
**Dependencies:** glib-2.0, gobject-2.0, gio-2.0, gio-unix-2.0, libdex-1, json-glib-1.0, libsoup-3.0

## Building

```bash
# Build library
make

# Run tests
make test

# Build examples
make examples

# Generate GObject Introspection data
make gir

# Install (default: /usr/local)
sudo make install

# Clean build
make clean
```

## Dependencies (Fedora 43)

```bash
sudo dnf install gcc make pkgconfig glib2-devel json-glib-devel \
    libsoup3-devel libdex-devel gobject-introspection-devel
```

## Cross-Compilation

```bash
# Windows x64 (requires mingw64-* packages)
make WINDOWS=1

# Linux ARM64 (requires sysroot setup first)
make LINUX_ARM64=1

# Custom cross-compiler
make CROSS=x86_64-w64-mingw32

# Show build configuration
make info
```

### Windows Cross-Compilation Packages (Fedora)

```bash
sudo dnf install mingw64-gcc mingw64-glib2 mingw64-json-glib mingw64-pkg-config
```

### ARM64 Linux Cross-Compilation Setup

```bash
# Install cross-compiler and base sysroot
sudo dnf install gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu sysroot-aarch64-fc41-glibc

# Add required libraries to sysroot
sudo ./scripts/setup-arm64-sysroot.sh
```

### Platform-Specific Defines

| Define | Effect |
|--------|--------|
| `MCP_NO_LIBSOUP` | Excludes HTTP/WebSocket transports |
| `MCP_NO_STDIO_TRANSPORT` | Excludes stdio transport |

### Windows Build Limitations

mingw cross-compilation excludes transports (stdio, HTTP, WebSocket) due to missing headers/packages in Fedora's mingw repositories. Core MCP types are fully available.

## Directory Structure

```
mcp-glib/
├── mcp/          # Public headers (installed)
├── src/          # Implementation files
├── tests/        # GTest unit tests (13 suites, 170+ tests)
├── examples/     # Example programs
├── docs/         # Documentation (markdown)
└── build/        # Build output (library, tests, GIR)
```

## Code Style

- Use gnu89 C standard
- 4-space indentation with TABs
- All public symbols prefixed with `mcp_` or `Mcp`
- Properties use kebab-case: `input-schema`
- Signals use kebab-case: `tool-called`
- Block comments only: `/* comment */`
- Full GObject Introspection annotations on all public APIs
- Use `g_autoptr()` for automatic cleanup
- Use `g_steal_pointer()` for ownership transfer

## Key Types

### Core Classes (GObject)

| Class | Description |
|-------|-------------|
| `McpServer` | MCP server - exposes tools, resources, prompts |
| `McpClient` | MCP client - connects to servers |
| `McpSession` | Base class for server/client |
| `McpTool` | Tool definition with JSON schema |
| `McpResource` | Resource definition (URI, name, mime-type) |
| `McpResourceTemplate` | URI template for dynamic resources |
| `McpPrompt` | Prompt template with arguments |
| `McpTask` | Long-running operation (experimental) |
| `McpToolCall` | A tools/call a deferred tool answers later (progress, cancellation) |
| `McpStdioTransport` | Stdio-based transport |

### Boxed Types (Reference Counted)

| Type | Description |
|------|-------------|
| `McpToolResult` | Result from tool invocation |
| `McpResourceContents` | Content from resource read |
| `McpPromptResult` | Result from prompt get |
| `McpPromptMessage` | Message in prompt result |
| `McpImplementation` | Server/client implementation info |

### Enumerations

- `McpTransportState` - Transport connection state
- `McpLogLevel` - Logging levels (debug, info, warning, error, etc.)
- `McpContentType` - Content types (text, image, audio, resource)
- `McpRole` - Message roles (user, assistant)
- `McpTaskStatus` - Task status (working, completed, failed, etc.)
- `McpMessageType` - JSON-RPC message types
- `McpErrorCode` - Error codes (JSON-RPC and MCP-specific)

### Error Handling

- Error domain: `MCP_ERROR`
- Error codes follow JSON-RPC 2.0 and MCP specification
- Use `g_error_matches(error, MCP_ERROR, MCP_ERROR_*)` to check errors

## Handler Function Signatures

```c
/* Tool handler - returns McpToolResult */
typedef McpToolResult *(*McpToolHandler) (McpServer *server,
                                          const gchar *name,
                                          JsonObject *arguments,
                                          gpointer user_data);

/* Deferred tool handler - keeps the call, answers later with
 * mcp_tool_call_return_result () (mcp_server_add_deferred_tool ()) */
typedef void (*McpDeferredToolHandler) (McpServer *server,
                                        McpToolCall *call,
                                        gpointer user_data);

/* Resource handler - returns GList of McpResourceContents */
typedef GList *(*McpResourceHandler) (McpServer *server,
                                      const gchar *uri,
                                      gpointer user_data);

/* Prompt handler - returns McpPromptResult */
typedef McpPromptResult *(*McpPromptHandler) (McpServer *server,
                                              const gchar *name,
                                              GHashTable *arguments,
                                              gpointer user_data);
```

## Testing

Tests use GLib's GTest framework:

```bash
# Run all tests
make test

# Run specific test with verbose output
./build/test-enums -v

# Run specific test case
./build/test-enums -p /mcp/enums/log-level/to-string

# List test cases
./build/test-server -l
```

### Test Suites

| Test | Description |
|------|-------------|
| `test-enums` | Enumeration serialization |
| `test-error` | Error codes and domain |
| `test-content` | Content types |
| `test-tool` | Tool definitions |
| `test-resource` | Resources and templates |
| `test-prompt` | Prompts and arguments |
| `test-task` | Task lifecycle |
| `test-message` | JSON-RPC messages |
| `test-capabilities` | Capability negotiation |
| `test-transport-mock` | Mock transport |
| `test-server` | Server with mock transport |
| `test-client` | Client with mock transport |
| `test-integration` | End-to-end server+client |
| `test-server-wire` | Server replies that are actually serialised, and inbound members of the wrong JSON type |
| `test-client-handshake` | The connect task on a failing handshake |
| `test-stdio-transport` | Framing, the line cap, and teardown with I/O in flight |
| `test-http-sse` | HTTP/WebSocket: SSE streaming, per-instance event state, overlapping POSTs, event-stream answers to a POST, the size cap on SSE lines, events and JSON answers, POSTs abandoned by a disconnect, host binding |
| `test-http-peers` | HTTP/WebSocket against real peers: the Origin and Host checks, the default bind, notifications sent while a POST is answered, a Streamable HTTP server's session, `endpoint` and 405/400, connections dropped before they are made |
| `test-backoff` | Reconnect backoff arithmetic |
| `test-redirects` | A credentialed request never follows a redirect: the decision, the constructor's policy, then each transport against two loopback servers |
| `test-deferred-tools` | Deferred tools over a real socket pair: answers later, progress, errors, cancellation, disconnect |

**No test that passes `JsonNode`s between a mock server and a mock client
can see a reply that will not serialise**: `json_node_new
(JSON_NODE_OBJECT)` answers `JSON_NODE_HOLDS_OBJECT()` with TRUE, so
`/integration/ping` was green against a `ping` that killed the process the
moment a real transport wrote it out. `test-server-wire` runs every
outbound frame through `JsonGenerator`, which is what a real transport
does.

### Outbound HTTP: never a bare `soup_message_new*()`

Build every `SoupMessage` with `mcp_redirect_message_new()` from
`src/mcp-redirect-util.h` and pass its `McpRedirectPolicy`:
`MCP_REDIRECT_NEVER` (the zero value) for a request that will carry the
auth token or the `Mcp-Session-Id`, and for every POST;
`MCP_REDIRECT_FOLLOW` only for one that carries nothing (a keyless SSE GET
or WebSocket handshake). The flag is set before the message is returned,
so it cannot lose to a header added first. Turn a refused 3xx into an
error with `mcp_redirect_check()`.

Make every `SoupSession` mcp-glib owns with `mcp_http_session_new()` from
the same header, which switches libsoup's connection idle timer off.
libsoup 3.8's `idle_timeout()` disconnects a connection a request has just
taken from the pool when both fall in one main-loop iteration: the request
hangs for ever, or the process aborts in
`soup_message_io_get_response_istream()` (VENTURE #839; clawtilla #396,
ai-glib #765). Never re-arm it.

`tests/check-http-constructors.sh` runs first in `make test` (also `make
check-http-constructors`): it fails on a bare `soup_message_new*()`,
`soup_session_new*()`, `g_object_new(SOUP_TYPE_SESSION, ...)`,
`soup_session_set_idle_timeout()` or an `"idle-timeout"` property in
`src/`, `tools/` or `examples/` outside `mcp-redirect-util.h`, and when
that header stops setting the timer to 0, after
blanking comments and string literals, and its `--self-test` proves it
still catches probes. `tests/` is not scanned (loopback servers).

### Server transports: closed by default

`host` NULL binds loopback and `"*"` every interface
(`src/mcp-listen-util.h`). Both server transports refuse a foreign
`Origin`, and the HTTP one a foreign `Host` on loopback
(`src/mcp-origin-util.h`): any web page can reach a local server. The
opt-outs are explicit: `origin` `"*"` (WebSocket), `allowed-origins`
(HTTP). A new server transport must call the same two helpers.

## Example Programs

| Example | Description |
|---------|-------------|
| `simple-server` | Echo tool, readme resource, greeting prompt |
| `simple-client` | Connects to server, exercises all features |
| `calculator-server` | Math tools (add, subtract, multiply, divide, sqrt, power) |
| `filesystem-server` | Serves files using resource templates |

## Protocol Version

- Latest: `MCP_PROTOCOL_VERSION` = "2025-11-25"
- Default negotiated: `MCP_DEFAULT_NEGOTIATED_VERSION` = "2025-03-26"

## Common Patterns

### Creating a Server

```c
g_autoptr(McpServer) server = mcp_server_new ("my-server", "1.0.0");
mcp_server_set_instructions (server, "...");

/* Add tool */
g_autoptr(McpTool) tool = mcp_tool_new ("name", "description");
mcp_server_add_tool (server, tool, handler, user_data, NULL);

/* Set transport and start */
g_autoptr(McpStdioTransport) transport = mcp_stdio_transport_new ();
mcp_server_set_transport (server, MCP_TRANSPORT (transport));
mcp_server_start_async (server, NULL, NULL, NULL);
```

### Creating a Client

```c
client = mcp_client_new ("my-client", "1.0.0");

/* Spawn server subprocess */
g_autoptr(McpStdioTransport) transport =
    mcp_stdio_transport_new_subprocess_simple ("./server", &error);
mcp_client_set_transport (client, MCP_TRANSPORT (transport));
mcp_client_connect_async (client, NULL, on_connected, NULL);
```

### Async Pattern

```c
/* Start async operation */
mcp_client_call_tool_async (client, "tool", args, NULL, on_complete, user_data);

/* In callback */
static void
on_complete (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GError) error = NULL;
    McpToolResult *tool_result;

    tool_result = mcp_client_call_tool_finish (MCP_CLIENT (source), result, &error);
    if (error != NULL)
    {
        /* Handle error */
        return;
    }

    /* Process result */
    mcp_tool_result_unref (tool_result);
}
```

## GObject Introspection

Generate GIR and typelib:

```bash
make gir
# Creates: build/Mcp-1.0.gir, build/Mcp-1.0.typelib
```

Use from Python:

```python
import gi
gi.require_version('Mcp', '1.0')
from gi.repository import Mcp
```
