"""Read-only MCP geometry queries against a nane project. No engine process."""
import argparse
from array import array
from bisect import bisect_right
from dataclasses import dataclass
import json
import math
from pathlib import Path
import struct

from editor_agents_mcp import schema, serve


TEXT = {"type": "string", "minLength": 1}
COMMON = {"project": TEXT, "scene": TEXT}
TOOLS = {
    "nodes": schema("Find authored nodes by name, UUID or asset substring. List child scene paths.",
                    {**COMMON, "search": {"type": "string"}, "offset": {"type": "integer", "minimum": 0}}, ["project"]),
    "bounds": schema("World bounds of the selected model's authored LOD0 geometry.", {**COMMON, "node": TEXT},
                     ["project", "node"]),
    "contacts": schema("Check two named model surfaces for world-space triangle contacts, including coplanar overlap.",
                       {**COMMON, "a": TEXT, "b": TEXT}, ["project", "a", "b"]),
    "support": schema("Probe the underside and the lowest footprint vertices against named supporting models.",
                      {**COMMON, "node": TEXT, "supports": {"type": "array", "items": TEXT, "minItems": 1, "maxItems": 16},
                       "tolerance_m": {"type": "number", "minimum": 0, "maximum": 1}},
                      ["project", "node", "supports"]),
}
EPS = 1e-6  # world-space metres
HEADER = struct.Struct("<8sIIQQII")


def inside(root, name):
    if not isinstance(name, str) or not name or Path(name).anchor or ".." in Path(name).parts:
        raise ValueError("Expected a relative path under the configured root")
    path = (root / name).resolve(strict=True)
    if not path.is_relative_to(root):
        raise ValueError("Reference escapes the configured root")
    return path


def document(file):
    if file.stat().st_size > 32 * 1024**2:
        raise ValueError("JSON exceeds the offline inspection limit")
    data = json.loads(file.read_bytes())
    if not isinstance(data, dict):
        raise ValueError(f"Expected a JSON object in {file.name}")
    return data


def triple(values):
    if not isinstance(values, (tuple, list)) or len(values) != 3 or not all(math.isfinite(n) for n in values):
        raise ValueError("Expected a finite three-component transform")
    return values


def validate_argument(key, value, rule):
    kind = rule["type"]
    if kind == "string":
        valid = isinstance(value, str) and len(value) >= rule.get("minLength", 0)
    elif kind == "array":
        valid = isinstance(value, list) and rule["minItems"] <= len(value) <= rule["maxItems"]
        if valid:
            for item in value:
                validate_argument(key, item, rule["items"])
    else:
        types = (int,) if kind == "integer" else (int, float)
        valid = type(value) in types and rule["minimum"] <= value <= rule.get("maximum", 2**53)
    if not valid:
        raise ValueError(f"Invalid value for {key}")


def local_matrix(t):
    x, y, z = map(math.radians, triple(t.get("rotation_degrees", (0, 0, 0))))
    sx, sy, sz = map(math.sin, (x, y, z))
    cx, cy, cz = map(math.cos, (x, y, z))
    a, b, c = triple(t.get("scale", (1, 1, 1)))
    px, py, pz = triple(t.get("translation", (0, 0, 0)))
    # GLM builds the quaternion from intrinsic XYZ Euler angles (Rz * Ry * Rx).
    return ((cz*cy*a, (cz*sy*sx-sz*cx)*b, (cz*sy*cx+sz*sx)*c, px),
            (sz*cy*a, (sz*sy*sx+cz*cx)*b, (sz*sy*cx-cz*sx)*c, py),
            (-sy*a, cy*sx*b, cy*cx*c, pz), (0, 0, 0, 1))


def world_matrix(nodes, index):
    matrix = local_matrix({})
    seen = set()
    while index is not None:
        if type(index) is not int or not 0 <= index < len(nodes) or index in seen:
            raise ValueError("Invalid scene parent or hierarchy cycle")
        seen.add(index)
        node = nodes[index]
        local = local_matrix(node.get("transform", {}))
        matrix = tuple(tuple(sum(row[k]*col[k] for k in range(4)) for col in zip(*matrix)) for row in local)
        index = node.get("parent")
    return matrix


def world_point(matrix, x, y, z):
    p = tuple(row[0]*x+row[1]*y+row[2]*z+row[3] for row in matrix[:3])
    if not all(map(math.isfinite, p)):
        raise ValueError("Non-finite world vertex")
    return p


def bounds(points):
    axes = list(zip(*points))
    return tuple(min(axis) for axis in axes), tuple(max(axis) for axis in axes)


def overlaps(a, b):
    return all(a[1][i] + EPS >= b[0][i] and b[1][i] + EPS >= a[0][i] for i in range(3))


def sub(a, b):
    return a[0]-b[0], a[1]-b[1], a[2]-b[2]


def cross(a, b):
    return a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]


def dot(a, b):
    return a[0]*b[0]+a[1]*b[1]+a[2]*b[2]


@dataclass
class Model:
    node: dict
    vertices: list
    indices: array
    parts: list
    box: tuple
    reflected: bool

    def triangles(self):
        for first, count, mat in self.parts:
            for offset in range(first, first+count, 3):
                yield offset//3, mat, tuple(self.vertices[self.indices[j]] for j in range(offset, offset+3))


def read_model(assets, nodes, index):
    node = nodes[index]
    matrix = world_matrix(nodes, index)
    basis = [row[:3] for row in matrix[:3]]
    reflected = dot(basis[0], cross(basis[1], basis[2])) < 0
    if node.get("kind") in ("cube", "ground"):
        # Built-in renderer geometry has a half extent of one local unit.
        corners = [(x, y, z) for y in (-1, 1) for z in (-1, 1) for x in (-1, 1)]
        faces = ((2,3,7,6),(1,0,4,5),(3,1,5,7),(0,2,6,4),(6,7,5,4),(0,1,3,2))
        if node["kind"] == "ground":
            corners = [(-1,0,1),(1,0,1),(1,0,-1),(-1,0,-1)]
            faces = ((0,1,2,3),)
        vertices = [world_point(matrix, *p) for p in corners]
        indices = array("I", (face[k] for face in faces for k in (0,1,2,2,3,0)))
        return Model(node, vertices, indices, [(0,len(indices),None)], bounds(vertices), reflected)
    path = inside(assets, node["asset_path"])
    data = document(path)
    if data.get("kind") != "model":
        raise ValueError("The selected asset has no inspectable model mesh")
    file = inside(assets, str((path.parent/Path(data["mesh"])).relative_to(assets)))
    with file.open("rb") as f:
        magic, version, stride, nv, ni, ns, flags = HEADER.unpack(f.read(HEADER.size))
        if magic != b"VCRMESH\0" or version not in (1, 2, 3) or stride != 48 or flags:
            raise ValueError(f"Unsupported VCRMESH header in {file.name}")
        record_size = 24 + {1: 0, 2: 4, 3: 6}[version]*12
        if not (0 < nv <= 1_000_000 and 0 < ni <= 12_000_000 and 0 < ns <= 8192):
            raise ValueError("Mesh exceeds offline inspection limits or is empty")
        if file.stat().st_size != HEADER.size + record_size*ns + stride*nv + ni*4:
            raise ValueError("Mesh payload length does not match its header")
        parts = []
        for _ in range(ns):
            first, count, mat, reserved = struct.unpack_from("<QQII", f.read(record_size))
            if first+count > ni or first%3 or not count or count%3 or reserved:
                raise ValueError("Invalid LOD0 submesh range")
            parts.append((first, count, data["materials"][mat]))
        vertices = [world_point(matrix, *p) for p in struct.iter_unpack("<3f36x", f.read(stride*nv))]
        indices = array("I")
        indices.fromfile(f, ni)  # Native Windows x64 is little-endian.
    used = set()
    for first, count, _ in parts:
        used.update(indices[first:first+count])
    if max(used) >= nv:
        raise ValueError("Invalid vertex reference")
    return Model(node, vertices, indices, parts, bounds(vertices[i] for i in used), reflected)


def contact_kind(a, b):
    ea = [sub(a[(i+1)%3], a[i]) for i in range(3)]
    eb = [sub(b[(i+1)%3], b[i]) for i in range(3)]
    na, nb = cross(ea[0], ea[1]), cross(eb[0], eb[1])
    la, lb = math.hypot(*na), math.hypot(*nb)
    if min(la, lb) <= 1e-14:
        return None
    coplanar = (math.hypot(*cross(na, nb)) <= 1e-9*la*lb and
                all(abs(dot(na, sub(p, a[0]))) <= EPS*la for p in b))
    axes = ([cross(na, edge) for edge in ea+eb] if coplanar else
            [na, nb] + [cross(u, v) for u in ea for v in eb])
    boundary = False
    for axis in axes:
        length = math.hypot(*axis)
        if length < 1e-15:
            continue
        pa, pb = [dot(p, axis) for p in a], [dot(p, axis) for p in b]
        overlap = min(max(pa), max(pb))-max(min(pa), min(pb))
        if overlap < -EPS*length:
            return None
        if overlap <= EPS*length:
            boundary = True
    if coplanar:
        return "edge_or_point" if boundary else "coplanar_area"
    return "noncoplanar_contact"


def contacts(a, b):
    result = {"bounds_overlap": overlaps(a.box, b.box), "contacts": [], "complete": True}
    if not result["bounds_overlap"]:
        return result
    candidates = []
    for i, mat, tri in b.triangles():
        box = bounds(tri)
        if overlaps(a.box, box):
            candidates.append((box, i, mat, tri))
    candidates.sort(key=lambda c: c[0][0][0])
    starts = [row[0][0][0] for row in candidates]
    inspected = 0
    for i, mat, tri in a.triangles():
        box = bounds(tri)
        if not overlaps(box, b.box):
            continue
        for n in range(bisect_right(starts, box[1][0]+EPS)):
            other, j, other_mat, other_tri = candidates[n]
            inspected += 1
            if inspected > 2_000_000:
                result.update(complete=False, limit="candidate_budget")
                return result
            if overlaps(box, other):
                kind = contact_kind(tri, other_tri)
                if kind:
                    result["contacts"].append({"kind": kind, "triangles": [i, j], "materials": [mat, other_mat]})
                    if len(result["contacts"]) == 64:
                        result.update(complete=False, limit="contact_limit")
                        return result
    return result


def vertical_hit(x, z, tri, upward_only=False):
    a, b, c = tri
    u, v = sub(b, a), sub(c, a)
    det = u[0]*v[2]-u[2]*v[0]
    if abs(det) < 1e-12 or (upward_only and det >= 0):
        return None
    dx, dz = x-a[0], z-a[2]
    s, t = (dx*v[2]-dz*v[0])/det, (u[0]*dz-u[2]*dx)/det
    if min(s, t, 1-s-t) < -1e-8:
        return None
    return a[1]+s*u[1]+t*v[1]


def support(model, floors, tolerance):
    lo, hi = model.box
    probes = []
    for u in (.08, .5, .92):
        for v in (.08, .5, .92):
            x, z = lo[0]+u*(hi[0]-lo[0]), lo[2]+v*(hi[2]-lo[2])
            probes.append({"xz": [x, z], "underside_y": None, "surface_y": None})
    # The AABB grid may hit a projecting lip or a seat cushion. Also sample the
    # actual lowest vertices at the extremes of the bearing footprint.
    directions = ((-1, -1), (-1, 1), (1, -1), (1, 1))
    extreme = {}
    for _, _, tri in model.triangles():
        for vertex in tri:
            x, y, z = vertex
            if y <= lo[1]+EPS:
                for dx, dz in directions:
                    key = dx, dz
                    projection = dx*x+dz*z
                    if key not in extreme or projection > extreme[key][0]:
                        extreme[key] = (projection, vertex)
        for p in probes:
            y = vertical_hit(*p["xz"], tri)
            if y is not None and (p["underside_y"] is None or y < p["underside_y"]):
                p["underside_y"] = y
    bearing = [{"xz": [x, z], "underside_y": y, "surface_y": None}
               for x, y, z in dict.fromkeys(point for _, point in extreme.values())]
    for floor in floors:
        active = [p for p in probes+bearing if p["underside_y"] is not None and
                  all(floor.box[0][i]-EPS <= v <= floor.box[1][i]+EPS for i, v in zip((0, 2), p["xz"]))]
        if not active:
            continue
        for _, mat, tri in floor.triangles():
            if floor.reflected:
                tri = tri[::-1]
            for p in active:
                y = vertical_hit(*p["xz"], tri, upward_only=True)
                if y is not None and y <= p["underside_y"]+tolerance+EPS and (p["surface_y"] is None or y > p["surface_y"]):
                    p.update(surface_y=y, material=mat, support_uuid=floor.node.get("uuid"))
    for p in probes+bearing:
        gap = None if p["surface_y"] is None else p["underside_y"]-p["surface_y"]
        p.update(gap_m=gap, supported=gap is not None and abs(gap) <= tolerance+EPS)
    return {"tolerance_m": tolerance, "bearing_probes": bearing, "supported_probes": sum(p["supported"] for p in probes),
            "occupied_probes": sum(p["underside_y"] is not None for p in probes), "probes": probes}


class Inspector:
    def __init__(self, projects):
        self.projects = projects.resolve(strict=True)

    def tool(self, action, args):
        if action not in TOOLS or not isinstance(args, dict):
            raise ValueError("Unknown level tool or invalid arguments")
        definition = TOOLS[action]["inputSchema"]
        if set(args)-definition["properties"].keys() or set(definition["required"])-args.keys():
            raise ValueError("Invalid tool arguments")
        for key, value in args.items():
            validate_argument(key, value, definition["properties"][key])
        try:
            return self.query(action, args)
        except (AttributeError, KeyError, IndexError, TypeError, struct.error, OverflowError, EOFError) as error:
            raise ValueError(f"Unsupported or malformed scene data or arguments: {error}") from error

    def query(self, action, args):
        root = inside(self.projects, args["project"])
        project = document(inside(root, "project.naneproject.json"))
        assets = inside(root, "assets")
        scene = document(inside(assets, args.get("scene", project["startup_scene"])))
        nodes = scene["nodes"]
        if scene.get("format") != "nane_scene" or not isinstance(nodes, list):
            raise ValueError("Expected a nane scene")
        if action == "nodes":
            text = args.get("search", "").casefold()
            start = args.get("offset", 0)
            found = [i for i, n in enumerate(nodes)
                     if any(text in str(n.get(k, "")).casefold() for k in ("name", "uuid", "asset_path"))]
            page = []
            for i in found[start:start+64]:
                record = {k: nodes[i].get(k) for k in ("name", "uuid", "kind", "asset_path", "parent", "visible", "transform")}
                record["world_position"] = [row[3] for row in world_matrix(nodes, i)[:3]]
                page.append(record)
            return {"total": len(found), "nodes": page, "sublevels": scene.get("sublevels", [])}

        def model(key):
            matches = [i for i, n in enumerate(nodes) if key in (n.get("uuid"), n.get("name"))]
            if len(matches) != 1 or nodes[matches[0]].get("kind") not in ("model", "cube", "ground"):
                raise ValueError(f"Expected one model named {key!r}. Use a unique node UUID.")
            return read_model(assets, nodes, matches[0])

        if action == "bounds":
            m = model(args["node"])
            return {"uuid": m.node.get("uuid"), "name": m.node.get("name"), "world_bounds": m.box,
                    "collider": m.node.get("components", {}).get("collider"), "triangles": sum(n//3 for _, n, _ in m.parts)}
        if action == "contacts":
            a, b = model(args["a"]), model(args["b"])
            if a.node is b.node:
                raise ValueError("Choose two different models")
            return contacts(a, b)
        names = args["supports"]
        tol = args.get("tolerance_m", .05)
        subject = model(args["node"])
        def floors():
            for name in dict.fromkeys(names):
                floor = model(name)
                if floor.node is subject.node:
                    raise ValueError("A model cannot be its own support")
                yield floor
        return support(subject, floors(), tol)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--projects-root", type=Path, required=True)
    args = parser.parse_args()
    serve(Inspector(args.projects_root), prefix="level.", server="nane-scene-spatial", tools=TOOLS)
