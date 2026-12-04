"""Native Windows integration check. All projects, desktops and test processes are private."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import uuid

SCRIPTS = Path(__file__).resolve().parents[1] / "scripts"
ADAPTER = SCRIPTS / "editor_agents_mcp.py"
sys.path.insert(0, str(SCRIPTS))
from editor_agents_mcp import PIPE_DIR, PREFIX


class Rpc:
    def __init__(self, proc):
        self.proc = proc
        self.counter = 0

    def request(self, method, params):
        self.counter += 1
        self.proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.counter, "method": method, "params": params}) + "\n")
        self.proc.stdin.flush()
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError(f"MCP process stopped during {method} (exit={self.proc.poll()})")
        r = json.loads(line)
        assert r["id"] == self.counter and "error" not in r, r
        return r["result"]

    def tool(self, tool, args=None, error=None):
        result = self.request("tools/call", {"name": tool, "arguments": args or {}})
        if error:
            assert result.get("isError") and error.lower() in str(result).lower(), result
            return
        assert not result.get("isError"), result
        return result["structuredContent"]


@contextmanager
def rpc(argv, cwd):
    proc = subprocess.Popen(argv, cwd=cwd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            text=True, encoding="utf-8", creationflags=subprocess.CREATE_NO_WINDOW)
    try:
        client = Rpc(proc)
        client.request("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                      "clientInfo": {"name": "editor-agents-smoke", "version": "1"}})
        proc.stdin.write('{"jsonrpc":"2.0","method":"notifications/initialized"}\n')
        proc.stdin.flush()
        yield client
    finally:
        proc.stdin.close()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        proc.stdout.close()


def host(exe, work):
    launcher = ("import sys;sys.path.insert(0,sys.argv[1]);from editor_agent_playtest import run_private;"
                "raise SystemExit(run_private(sys.argv[2:],'.'))")
    return rpc([sys.executable, "-B", "-c", launcher, str(SCRIPTS), str(exe), "--agent-host",
                "--mcp-stdio", "--project", str(work), "--no-audio", "--width", "640", "--height", "480"], work)


def run(exe, work):
    (work / "assets" / "scenes").mkdir(parents=True)
    (work / "project.naneproject.json").write_text(json.dumps({
        "format": "nane_project", "version": 1, "name": "Coordination smoke"}))
    existing = set(os.listdir(PIPE_DIR))
    with ExitStack() as stack:
        human = stack.enter_context(host(exe, work))
        human.tool("editor.get_state")
        endpoints = [v for v in set(os.listdir(PIPE_DIR)) - existing if v.startswith(PREFIX)]
        assert len(endpoints) == 1, endpoints
        args = [sys.executable, "-B", str(ADAPTER), "--editor-pid", endpoints[0][len(PREFIX):]]
        with ExitStack() as clients:
            a = clients.enter_context(rpc([*args, "--name", "Deck"], work))
            b = clients.enter_context(rpc([*args, "--name", "Lights"], work))
            rows = a.tool("agent.nodes", {"limit": 64})["nodes"]
            by_name = {n["name"]: n["uuid"] for n in rows}
            geometry, ground = by_name["Geometry"], by_name["Ground"]
            light, sky = by_name["Sun"], by_name["Sky"]
            node = human.tool("editor.scene.find_by_uuid", {"uuid": sky})["node"]
            human.tool("editor.selection.set", {"id": node["id"]})
            geom = a.tool("agent.claim", {"uuid": geometry, "subtree": True})["ticket"]
            b.tool("agent.claim", {"uuid": ground}, error="reserved by Deck")
            b.tool("agent.claim", {"uuid": by_name["World"], "subtree": True}, error="reserved by Deck")
            sun = b.tool("agent.claim", {"uuid": light})["ticket"]
            new_id = str(uuid.uuid4())
            deck_edit = [{"op": "create", "uuid": new_id, "kind": "cube", "name": "Door", "parent": geometry},
                         {"op": "update", "uuid": new_id, "translation": [4, 2, 0]}]
            a.tool("agent.commit", {"ticket": geom, "operations": [*deck_edit,
                   {"op": "delete", "uuid": sky}]}, error="outside reservation")
            assert new_id not in [n["uuid"] for n in a.tool("agent.nodes", {"limit": 64})["nodes"]]
            with ThreadPoolExecutor(max_workers=2) as pool:
                first = pool.submit(a.tool, "agent.commit", {"ticket": geom, "operations": deck_edit})
                second = pool.submit(b.tool, "agent.commit", {"ticket": sun, "operations": [
                    {"op": "update", "uuid": light, "name": "Lighting agent sun"}]})
                geom2, sun2 = first.result()["ticket"], second.result()["ticket"]
            a.tool("agent.commit", {"ticket": geom, "operations": deck_edit}, error="stale")
            lid = human.tool("editor.scene.find_by_uuid", {"uuid": light})["node"]["id"]
            human.tool("editor.scene.update_node", {"id": lid, "visible": False}, error="reserved")
            human.tool("editor.scene.update_node", {"id": node["id"], "name": "Human sky"})
            assert human.tool("editor.get_state")["selection"] == node["id"]
            b.tool("agent.undo", {"ticket": sun2}, error="latest")
            ticket = a.tool("agent.commit", {"ticket": geom2, "operations": [
                {"op": "update", "uuid": new_id, "name": "Temporary"}]})["ticket"]
            geom2 = a.tool("agent.undo", {"ticket": ticket})["ticket"]
            door = human.tool("editor.scene.find_by_uuid", {"uuid": new_id})["node"]
            assert door["name"] == "Door" and door["transform"]["translation"] == [4, 2, 0]
            a.tool("agent.release", {"ticket": geom2})
            branch_id = str(uuid.uuid4())
            branch = a.tool("agent.create_branch", {"uuid": branch_id, "name": "Props"})["ticket"]
            a.tool("agent.release", {"ticket": branch})
            a.tool("agent.create_branch", {"uuid": branch_id, "name": "Duplicate"}, error="already exists")
            parent = a.tool("agent.claim", {"uuid": by_name["World"]})["ticket"]
            a.tool("agent.commit", {"ticket": parent, "operations": [
                {"op": "update", "uuid": by_name["World"], "translation": [1, 0, 0]}]}, error="Descendant reserved")
            a.tool("agent.release", {"ticket": parent})
            assert {n["name"] for n in a.tool("agent.status")["participants"]} == {"Deck", "Lights"}
            before = work / "assets/scenes/editor_scene.json"
            assert not before.exists()
            with rpc([*args, "--name", "QA", "--playtest"], work) as game:
                state = game.tool("debug.get_state")
                assert state and human.tool("editor.get_state")["mode"] == "edit"
                game.tool("engine.quit")
            assert not before.exists(), "Playtest wrote into the original project"
            b.tool("agent.release", {"ticket": sun2})
            with rpc([*args, "--name", "Lost", "--ttl", "3"], work) as lost:
                lost.tool("agent.claim", {"uuid": light})
                lost.proc.kill()
            time.sleep(3.3)
            b.tool("agent.claim", {"uuid": light})
            assert "expired" in [e["action"] for e in b.tool("agent.status")["events"]]
            human.tool("editor.scene.save")
        human.tool("engine.quit")
    with host(exe, work) as reopened:
        for uid, expected in ((new_id, "Door"), (light, "Lighting agent sun"), (sky, "Human sky")):
            assert reopened.tool("editor.scene.find_by_uuid", {"uuid": uid})["node"]["name"] == expected
        reopened.tool("engine.quit")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("editor", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="nane-agent-smoke-") as scratch:
        run(args.editor.resolve(), Path(scratch))
    print("PASS: two agents and editor owner, atomicity, fences, undo, expiry, private runtime, save/reopen")
