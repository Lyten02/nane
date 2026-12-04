"""Regression tests for authored world-space geometry and the offline MCP transport."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from uuid import NAMESPACE_URL, uuid5

SCRIPTS = Path(__file__).resolve().parents[1] / "scripts"
sys.path.insert(0, str(SCRIPTS))
from scene_spatial_mcp import Inspector


def write_json(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def write_mesh(assets, name, points, parts):
    # Each submesh owns a named material and a contiguous range of LOD0 triangles.
    materials = [f"{material}.nanematerial.json" for material, _ in parts]
    indices = [index for _, group in parts for index in group]
    with (assets / f"{name}.nanemesh").open("wb") as mesh:
        mesh.write(struct.pack("<8sIIQQII", b"VCRMESH", 1, 48, len(points), len(indices), len(parts), 0))
        first = 0
        for material_index, (_, group) in enumerate(parts):
            mesh.write(struct.pack("<QQII", first, len(group), material_index, 0))
            first += len(group)
        for x, y, z in points:
            mesh.write(struct.pack("<12f", x, y, z, 0, 1, 0, 0, 0, 1, 0, 0, 1))
        mesh.write(struct.pack(f"<{len(indices)}I", *indices))
    write_json(assets / f"{name}.naneasset.json",
               dict(schema="nane.asset", version=1, kind="model", mesh=f"{name}.nanemesh", materials=materials))


def panel(x0, x1, z0, z1, y=0):
    return [(x0, y, z0), (x0, y, z1), (x1, y, z1), (x1, y, z0)]


QUAD = [0, 1, 2, 0, 2, 3]


def node(name, model=None, *, parent=None, **transform):
    data = dict(name=name, visible=True, uuid=str(uuid5(NAMESPACE_URL, "offline-level/" + name)),
                kind="model" if model else "folder", parent=parent, transform=transform)
    if model:
        data.update(asset_path=f"{model}.naneasset.json", components={"collider": {"enabled": True}})
    return data


class SceneSpatialTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix="nane-spatial-")
        cls.addClassCleanup(cls.scratch.cleanup)
        cls.root = Path(cls.scratch.name)
        project = cls.root / "ferry"
        assets = project / "assets"
        assets.mkdir(parents=True)
        write_json(project / "project.naneproject.json", {"startup_scene": "deck.json"})
        write_mesh(assets, "panels", panel(-4, -1, -3, 3) + panel(1, 4, -3, 3),
                   [("port", QUAD), ("starboard", [i + 4 for i in QUAD])])
        # Both the underside and the top are present. An unused exporter vertex
        # must not affect the world bounds or the placement of the support probes.
        write_mesh(assets, "counter", panel(0, 2, 0, 1) + panel(0, 2, 0, 1, 1) + [(900, 900, 900)],
                   [("cabinet", [0, 2, 1, 0, 3, 2] + [i + 4 for i in QUAD])])
        write_mesh(assets, "triangle", [(0, 0, 0), (0, 0, 2), (2, 0, 0)], [("copper", [0, 1, 2])])
        write_mesh(assets, "crossing", [(.3, -1, .3), (.3, 1, .3), (1, 0, .3)], [("steel", [0, 1, 2])])
        cls.nodes = [
            node("parent", translation=[10, 3, 20], rotation_degrees=[0, 90, 0], scale=[2, 3, 4]),
            node("rotated counter", "counter", parent=0, translation=[1, 2, 3],
                 rotation_degrees=[0, 0, 90], scale=[1, 2, .5]),
            node("deck", "panels"), node("lower deck", "panels", translation=[-3, -1, 0]),
            node("full", "counter", translation=[1.5, .02, 0]),
            node("partial", "counter", translation=[-2.25, .02, 0]),
            node("over opening", "counter", translation=[-.5, .02, 0], scale=[.5, 1, 1]),
            node("flat", "triangle"), node("overlap", "triangle", translation=[.25, 0, .25]),
            node("touching edge", "triangle", rotation_degrees=[0, 180, 0], translation=[2, 0, 2]),
            node("almost", "triangle", translation=[1.01, 0, 1.01]),
            node("above", "triangle", translation=[0, .004, 0]), node("crossing", "crossing"),
        ]
        cls.nodes.extend([dict(node("builtin plinth", translation=[1, 1, 1]), kind="cube"),
                          dict(node("mirrored ground", scale=[-4, 1, 4]), kind="ground")])
        write_json(assets / "deck.json", {"format": "nane_scene", "version": 1, "nodes": cls.nodes})
        cls.inspector = Inspector(cls.root)

    def query(self, action, **args):
        return self.inspector.tool(action, {"project": "ferry", **args})

    def test_transformed_bounds_and_node_lookup(self):
        match = self.query("nodes", search="ROTATED")
        self.assertEqual(match["total"], 1)
        uid = match["nodes"][0]["uuid"]
        for actual, expected in zip(match["nodes"][0]["world_position"], (22, 9, 18)):
            self.assertAlmostEqual(actual, expected)
        result = self.query("bounds", node=uid)
        self.assertEqual(result["triangles"], 4)
        self.assertEqual(result["collider"], {"enabled": True})
        # Composed world point = (22 + 2*z, 9 + 3*x, 18 + 4*y).
        for values, expected in zip(result["world_bounds"], ((22, 9, 18), (24, 15, 22))):
            for actual, wanted in zip(values, expected):
                self.assertAlmostEqual(actual, wanted)

    def test_support_resolves_hole_and_nearest_floor(self):
        for subject, expected in (("full", 9), ("partial", 6), ("over opening", 0)):
            with self.subTest(subject=subject):
                result = self.query("support", node=subject, supports=["lower deck", "deck"], tolerance_m=.03)
                self.assertEqual(result["occupied_probes"], 9)
                self.assertEqual(result["supported_probes"], expected)
                self.assertEqual(len(result["bearing_probes"]), 4)
                self.assertTrue(all(p["supported"] == (p["xz"][0] <= -1 or p["xz"][0] >= 1)
                                    for p in result["bearing_probes"]))
                for probe in result["probes"]:
                    x, _ = probe["xz"]
                    on_panel = x <= -1 or x >= 1
                    self.assertEqual(probe["supported"], on_panel)
                    self.assertAlmostEqual(probe["underside_y"], .02)
                    if on_panel:
                        self.assertAlmostEqual(probe["gap_m"], .02)
                        material = "port" if x < 0 else "starboard"
                        self.assertEqual(probe["material"], material + ".nanematerial.json")
                    else:
                        self.assertEqual(probe["surface_y"], -1)
                        self.assertAlmostEqual(probe["gap_m"], 1.02)
        self.assertEqual(self.query("support", node="full", supports=["deck"], tolerance_m=.01)["supported_probes"], 0)
        hole = self.query("support", node="over opening", supports=["deck"])
        self.assertTrue(all(p["surface_y"] is None and p["gap_m"] is None for p in hole["probes"]))

    def test_builtin_on_mirrored_ground(self):
        box = self.query("bounds", node="builtin plinth")
        self.assertEqual(box["world_bounds"], ((0, 0, 0), (2, 2, 2)))
        hits = self.query("support", node="builtin plinth", supports=["mirrored ground"])
        self.assertEqual(hits["supported_probes"], 9)

    def test_contacts_distinguish_narrow_phase_and_coplanar_boundaries(self):
        for other, broad, kind in (("overlap", True, "coplanar_area"), ("crossing", True, "noncoplanar_contact"),
                                   ("touching edge", True, "edge_or_point"), ("almost", True, None),
                                   ("above", False, None)):
            with self.subTest(other=other):
                result = self.query("contacts", a="flat", b=other)
                self.assertTrue(result["complete"])
                self.assertEqual(result["bounds_overlap"], broad)
                self.assertEqual([c["kind"] for c in result["contacts"]], [kind] if kind else [])
                if kind:
                    contact = result["contacts"][0]
                    self.assertEqual(contact["triangles"], [0, 0])
                    self.assertEqual(contact["materials"], ["copper.nanematerial.json",
                                                           ("steel" if other == "crossing" else "copper") + ".nanematerial.json"])

    def test_invalid_selections(self):
        for name, args in (("bounds", {"node": "parent"}), ("bounds", {"node": "missing"}),
                           ("contacts", {"a": "flat", "b": "flat"}),
                           ("support", {"node": "deck", "supports": ["deck"]}),
                           ("support", {"node": "full", "supports": []}),
                           ("support", {"node": "full", "supports": ["deck"], "tolerance_m": -1}),
                           ("support", {"node": "full", "supports": ["deck"], "tolerance_m": True}),
                           ("support", {"node": "full", "supports": [12]}),
                           ("nodes", {"search": None}), ("nodes", {"offset": True}),
                           ("nodes", {"offset": -1}), ("nodes", {"extra": True})):
            with self.subTest(name=name, args=args), self.assertRaises(ValueError):
                self.query(name, **args)

    def test_stdio_invalid_call_does_not_close_the_session(self):
        def request(number, method, params):
            return dict(jsonrpc="2.0", id=number, method=method, params=params)

        messages = [
            request(1, "initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                      "clientInfo": {"name": "spatial-test", "version": "1"}}),
            dict(jsonrpc="2.0", method="notifications/initialized"),
            request(2, "tools/list", {}),
            request(3, "tools/call", {"name": "level.nodes", "arguments": {"project": "ferry", "search": 123}}),
            request(4, "tools/call", {"name": "level.bounds", "arguments": {"project": "ferry", "node": "full"}}),
            request(5, "ping", {}),
        ]
        run = subprocess.run([sys.executable, "-B", str(SCRIPTS / "scene_spatial_mcp.py"), "--projects-root", str(self.root)],
                             input="".join(json.dumps(m) + "\n" for m in messages), capture_output=True, text=True,
                             cwd=self.root, timeout=15)
        self.assertEqual(run.returncode, 0, run.stderr)
        replies = [json.loads(line) for line in run.stdout.splitlines()]
        self.assertEqual([reply["id"] for reply in replies], [1, 2, 3, 4, 5])
        self.assertEqual(replies[0]["result"]["serverInfo"]["name"], "nane-scene-spatial")
        names = {tool["name"] for tool in replies[1]["result"]["tools"]}
        self.assertTrue({"level.nodes", "level.bounds", "level.contacts", "level.support"} <= names)
        self.assertTrue(replies[2]["result"]["isError"])
        self.assertEqual(replies[3]["result"]["structuredContent"]["triangles"], 4)
        self.assertEqual(replies[4]["result"], {})


if __name__ == "__main__":
    unittest.main()
