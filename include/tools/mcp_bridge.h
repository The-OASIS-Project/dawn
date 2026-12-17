/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * By contributing to this project, you agree to license your contributions
 * under the GPLv3 (or any later version) or any future licenses chosen by
 * the project author(s).
 *
 * MCP bridge: registers upstream MCP tools as native DAWN tools and dispatches
 * LLM tool calls to the right MCP server (auth-checked, denylist-gated).
 */

#ifndef MCP_BRIDGE_H
#define MCP_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>

#include "tools/mcp_bridge_schema.h"
#include "tools/mcp_client.h"
#include "tools/tool_registry.h" /* tool_action_kind_t */

/*
 * Lifecycle FSM lives in mcp_client (see mcp_client.h). The bridge owns the
 * slot table that maps registered DAWN tools to upstream MCP tools.
 *
 * Slot capacity matches the JSON-RPC pending cap and the pre-generated
 * trampoline count: one trampoline per slot (a bridged tool's callback must be
 * a plain function pointer, so the dispatch target is selected by a compile-time
 * trampoline index rather than a closure).
 *
 * THREADING / OWNERSHIP (config-agnostic core, Phase 1):
 *  - Registration and shutdown take the bridge slot lock briefly.
 *  - dispatch() resolves the caller's user_id from session_get_command_context()
 *    (a thread-local snapshot), re-checks MCP access on EVERY call (sec-H4), and
 *    gates denylisted tools on admin.
 *  - The orchestrator must never hold a code_projects row lock across a bridge
 *    call (arch-C2) -- enforced when the code-projects layer lands (Step 9+).
 */

#define MCP_BRIDGE_MAX_SLOTS 64

/**
 * @brief Initialize the bridge: connect to every enabled server in [[mcp.server]]
 *        and register their tools. A missing/unreachable server is logged and
 *        skipped (non-fatal). No-op (returns SUCCESS) when [mcp] is disabled.
 * @return SUCCESS.
 */
int mcp_bridge_init(void);

/** @brief Free all slot-owned resources and clear the slot table. */
void mcp_bridge_shutdown(void);

/**
 * @brief Register one upstream MCP tool as a DAWN tool.
 *
 * Wraps @p description for safe LLM exposure, builds tool_metadata_t pointing at
 * slot-owned (stable) storage, and registers it with the tool registry. The
 * bridge takes ownership of *@p params (moved; the caller's set is zeroed). The
 * @p client must outlive the registration (owned by the bridge's server table
 * once Step 7 lands; owned by the caller in unit tests).
 *
 * @param dangerous If true, register with TOOL_CAP_DANGEROUS and gate invocation
 *                  on admin (the cbm mutating-tool denylist, sec-M1).
 * @param kind      The tool's kind of action (mcp_bridge_tool_kind).
 * @param max_result_chars The tool's own result size hint (its
 *                  `_meta["anthropic/maxResultSizeChars"]`, capped at
 *                  MCP_BRIDGE_MAX_RESULT_CHARS); 0 for none.
 * @return SUCCESS or FAILURE.
 */
int mcp_bridge_register_tool(mcp_client_t *client,
                             const char *server_alias,
                             const char *upstream_tool_name,
                             const char *dawn_tool_name,
                             const char *description,
                             mcp_param_set_t *params,
                             bool dangerous,
                             tool_action_kind_t kind,
                             size_t max_result_chars);

/**
 * @brief An upstream tool's kind of action.  cbm's mutating tools act; on the
 *        server under alias "cbm", its known lookups read and any other tool
 *        acts; on another server, every tool fetches when the operator declared
 *        it read_only ([[mcp.server]] capabilities) and acts otherwise.
 */
tool_action_kind_t mcp_bridge_tool_kind(const char *alias, const char *upstream, bool read_only);

struct json_object;

/* The largest result size hint an MCP tool may declare (Claude Code's own cap). */
#define MCP_BRIDGE_MAX_RESULT_CHARS ((size_t)500000)

/**
 * @brief A tool's result size hint from its tools/list entry:
 *        `_meta["anthropic/maxResultSizeChars"]`, capped at
 *        MCP_BRIDGE_MAX_RESULT_CHARS; 0 when absent or not a positive integer.
 */
size_t mcp_bridge_result_size_hint(struct json_object *tool);

/**
 * @brief Write a human-readable summary of connected servers (alias, tool
 *        count) into @p out. Used by the admin `mcp list/status` commands.
 * @param bytes_written_out If non-NULL, set to bytes written (excluding NUL).
 * @return SUCCESS or FAILURE.
 */
int mcp_bridge_status_text(char *out, size_t out_len, int *bytes_written_out);

/**
 * @brief Clear DISABLED state on all server clients and re-attempt connection
 *        (admin `mcp reset`).
 * @param connected_out If non-NULL, set to the number of servers now connected.
 * @return SUCCESS or FAILURE.
 */
int mcp_bridge_reconnect(int *connected_out);

/**
 * @brief Invoke an upstream tool on a connected server programmatically (bypasses
 *        the LLM dispatch path; used by the code-graph provider).
 *
 * Wraps the call as MCP `tools/call` {name, arguments}. NO per-user auth check —
 * this is a trusted internal call path, not an LLM-initiated one.
 *
 * @param args_json  Arguments object as JSON (may be NULL → {}).
 * @param timeout_ms Per-call timeout (0 = client default).
 * @param result_out Set to the tool's result as a model reads it (mcp_result.h:
 *                   JSON only when the tool sent JSON), malloc'd. Also set on
 *                   FAILURE when the tool itself reported the failure (isError):
 *                   its text. Always free it. May be NULL.
 * @return SUCCESS, or FAILURE (including a tool's own isError).
 */
int mcp_bridge_call_tool(const char *server_alias,
                         const char *tool_name,
                         const char *args_json,
                         long timeout_ms,
                         char **result_out);

/**
 * @brief Report whether an upstream server is registered and fully connected
 *        (handshake complete), without attempting a call or a reconnect.
 *
 * Lets callers distinguish "no code server configured/connected" from a genuine
 * tool failure before invoking @ref mcp_bridge_call_tool.
 *
 * @return SUCCESS if the alias is connected; FAILURE otherwise.
 */
int mcp_bridge_server_connected(const char *server_alias);

/**
 * @brief Ensure an upstream server is connected, reconnecting it if it wasn't
 *        ready at startup.
 *
 * Active counterpart to @ref mcp_bridge_server_connected: callers that gate a
 * code path on a server being usable (e.g. the code-graph provider's
 * availability check) should use this so a server that came up after DAWN
 * connects self-heals on first use instead of staying unavailable until a
 * daemon restart. Blocks for the connect handshake; call off the main loop.
 *
 * Restores the connection only — it does NOT register the server's LLM-facing
 * tools (those are registered at startup against the still-unlocked registry; a
 * server first reached after init exposes its tools on the next restart). This
 * is sufficient for direct programmatic callers such as @ref mcp_bridge_call_tool.
 *
 * @param server_alias Configured alias of the upstream server to connect.
 * @return SUCCESS if the alias is connected (already or after reconnect);
 *         FAILURE if it is not configured or the reconnect failed.
 */
int mcp_bridge_ensure_connected(const char *server_alias);

/**
 * @brief Abort every call in flight to one server and refuse new ones.
 *
 * For a caller that is shutting down and must not wait out a long call (a
 * long-poll): a blocked mcp_bridge_call_tool() returns with an error within
 * about a second. Latched until mcp_bridge_shutdown(): later calls to that
 * server fail at once instead of reconnecting.
 *
 * @param server_alias Configured server alias.
 * @return SUCCESS, or FAILURE if no such server.
 */
int mcp_bridge_interrupt(const char *server_alias);

/**
 * @brief Whether a server is an agent gateway DAWN may hand coding tasks to.
 *
 * True only for a server the operator declared (`role = "agent_gateway"`)
 * whose tools/list names `task_start` and `task_events`. A server listing them
 * undeclared never qualifies; one that lists them at startup has none of its
 * tools registered for the model either. Doesn't connect: a server that has
 * never connected reads false (call mcp_bridge_ensure_connected() first). Once
 * true, it stays true until shutdown; while false for a declared, connected
 * server, each call parses its tools/list again, so a polling caller should
 * keep its answer until the server reconnects.
 *
 * @param server_alias Configured server alias.
 * @return true if it is one; false if not, never connected, or no such server.
 */
bool mcp_bridge_is_agent_gateway(const char *server_alias);

#endif /* MCP_BRIDGE_H */
