"""MCP stdio adapter for one participant in a running editor."""
import argparse
import json
import os
import sys
from multiprocessing.connection import Client

PREFIX = "nane-editor-agents-"
if os.name == "nt":
    PIPE_DIR, FAMILY = "\\\\.\\pipe\\", "AF_PIPE"
else:
    # The editor binds an owner-only Unix socket in the user's runtime directory.
    PIPE_DIR, FAMILY = os.path.join(os.environ.get("XDG_RUNTIME_DIR", ""), ""), "AF_UNIX"
PROTOCOLS = ("2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05")
TEXT = {"type": "string"}
COUNT = {"type": "integer", "minimum": 0}


def schema(description, properties=None, required=()):
    return {
        "description": description,
        "inputSchema": {"type": "object", "properties": properties or {},
                        "required": list(required), "additionalProperties": False},
    }


TOOLS = {
    "status": schema("List participants, reservations and events after a cursor. Renews your session.",
                     {"after": COUNT}),
    "nodes": schema("Read a page of authored nodes including their UUID and local transform.",
                    {"offset": COUNT, "limit": {"type": "integer", "minimum": 1, "maximum": 64}}),
    "claim": schema("Reserve one node, or an entire branch of up to 256 nodes. Read its state before editing.",
                    {"uuid": TEXT, "subtree": {"type": "boolean"}}, ["uuid"]),
    "create_branch": schema("Create and reserve a new top-level folder, including in an empty scene. Supply a new UUID.",
                            {"uuid": TEXT, "name": TEXT}, ["uuid", "name"]),
    "release": schema("Release your current reservation.", {"ticket": TEXT}, ["ticket"]),
    "commit": schema(
        "Atomically apply up to 64 edits inside your reservation. Use the returned ticket for the next call. "
        "update accepts name, visible, translation, rotation_degrees, scale, intensity_candela and range. "
        "create requires a new UUID, parent UUID, name and kind (folder, cube, point_light, spot_light). "
        "delete needs a reserved ancestor. reparent needs a destination parent inside the same reserved branch.",
        {"ticket": TEXT, "operations": {"type": "array", "minItems": 1, "maxItems": 64,
         "items": {"type": "object", "properties": {"op": {"enum": ["update", "create", "delete", "reparent"]},
                   "uuid": TEXT}, "required": ["op", "uuid"]}}}, ["ticket", "operations"]),
    "undo": schema("Reverse your latest transaction while the reservation and document are still current.",
                   {"ticket": TEXT}, ["ticket"]),
    "reconnect": schema("Open a fresh session after expiry. Any previous reservation is released."),
    "snapshot": schema("Export the current authored scene for a separate game playtest. Valid until session ends."),
}


def endpoint(pid):
    if not PIPE_DIR:
        raise ValueError("XDG_RUNTIME_DIR is not set; the editor publishes its endpoint there")
    if pid is None:
        names = [s for s in os.listdir(PIPE_DIR) if s.startswith(PREFIX) and s[len(PREFIX):].isdigit()]
        if len(names) != 1:
            raise ValueError("Select a sharing editor with --editor-pid. Active endpoints: " + ", ".join(names))
        return PIPE_DIR + names[0]
    return PIPE_DIR + PREFIX + str(pid)


def call(address, message):
    payload = json.dumps(message, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if len(payload) > 65536:
        raise ValueError("Editor request exceeds 65536 bytes")
    with Client(address, family=FAMILY) as pipe:
        pipe.send_bytes(payload)
        if not pipe.poll(60):
            raise TimeoutError("Editor did not acknowledge request; inspect status before retrying")
        reply = json.loads(pipe.recv_bytes(1024 * 1024))
    if not reply["ok"]:
        raise ValueError(reply["error"])
    return reply["result"]


class Participant:
    def __init__(self, address, name, ttl):
        self.address = address
        self.name = name
        self.ttl = ttl
        self.key = None

    def close(self):
        if self.key:
            try:
                call(self.address, {"action": "leave", "session": self.key})
            except (OSError, ValueError):
                pass
            self.key = None

    def tool(self, action, args):
        if action not in TOOLS or not isinstance(args, dict):
            raise ValueError("Unknown agent tool or invalid arguments")
        if set(args) - TOOLS[action]["inputSchema"]["properties"].keys():
            raise ValueError("Unknown argument")
        if action == "reconnect":
            self.close()
        if self.key is None:
            joined = call(self.address, {"action": "join", "name": self.name, "ttl": self.ttl})
            self.key = joined["session"]
        if action == "reconnect":
            action = "status"
        return call(self.address, {**args, "action": action, "session": self.key})


def serve(participant, *, prefix="agent.", server="nane-editor-agents", tools=TOOLS):
    for line in sys.stdin.buffer:
        request_id = None
        try:
            message = json.loads(line)
            if not isinstance(message, dict):
                raise ValueError("Expected JSON-RPC object")
            if "id" not in message:
                continue
            request_id = message["id"]
            method = message["method"]
            params = message.get("params", {})
            if not isinstance(params, dict):
                raise ValueError("Expected an object for JSON-RPC params")
            if method == "initialize":
                version = params.get("protocolVersion")
                result = {"protocolVersion": version if version in PROTOCOLS else PROTOCOLS[0],
                          "capabilities": {"tools": {}}, "serverInfo": {"name": server, "version": "1"}}
            elif method == "ping":
                result = {}
            elif method == "tools/list":
                result = {"tools": [{"name": prefix + k, **v} for k, v in tools.items()]}
            elif method == "tools/call":
                try:
                    if not isinstance(params.get("name"), str) or not params["name"].startswith(prefix):
                        raise ValueError("Unknown tool")
                    data = participant.tool(params["name"][len(prefix):], params.get("arguments", {}))
                    result = {"content": [{"type": "text", "text": json.dumps(data, ensure_ascii=False)}],
                              "structuredContent": data}
                except (OSError, ValueError) as error:
                    result = {"isError": True, "content": [{"type": "text", "text": str(error)}]}
            else:
                response = {"error": {"code": -32601, "message": "Method not found"}}
                result = None
            if result is not None:
                response = {"result": result}
        except (TypeError, ValueError, KeyError) as error:
            response = {"error": {"code": -32600, "message": str(error)}}
        response.update(jsonrpc="2.0", id=request_id)
        sys.stdout.buffer.write(json.dumps(response).encode("utf-8") + b"\n")
        sys.stdout.buffer.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--editor-pid", type=int, help="PID from Window > Participants (defaults to sole sharing editor)")
    parser.add_argument("--name", required=True)
    parser.add_argument("--ttl", type=int, choices=range(3, 301), metavar="3..300", default=90)
    parser.add_argument("--playtest", action="store_true", help="Serve runtime MCP in a private snapshot of this editor")
    args = parser.parse_args()
    participant = Participant(endpoint(args.editor_pid), args.name, args.ttl)
    try:
        if args.playtest:
            from editor_agent_playtest import playtest
            playtest(participant)
        else:
            serve(participant)
    finally:
        participant.close()


if __name__ == "__main__":
    main()
