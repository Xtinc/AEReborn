"""Exercise SVG export through ae-ctl against a local diagnostics peer."""
import itertools
import json
import pathlib
import re
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

from ae_ctl_tests import frame, run_peer

ROOT = pathlib.Path(__file__).resolve().parents[2]
EXE = pathlib.Path(sys.argv.pop(1)).resolve()
REFERENCE = ROOT / "tests/data/sankey_reference.json"
SPEC = dict(rate=48000, channels=2, format="F32P")


def node(i, kind, inputs=0, outputs=0, spec=SPEC, **data):
    return dict(id=i, type=kind, inputs=[spec] * inputs, outputs=[spec] * outputs, in_plan=True, **data)


def edge(i, src, dst, port=0, slot=0, active=True):
    return {"id": i, "from": [src, port], "to": [dst, slot], "in_plan": active}


def find(root, name):
    element = root.find(f".//*[@id='{name}']")
    if element is None:
        raise AssertionError(f"Missing {name}")
    return element


def labels(root):
    return [e.text for e in root.iter("text")]


def geometry(root, i):
    group = find(root, f"node-{i}")
    x, y = map(float, group.get("transform")[10:-1].split())
    card = group.find("rect[@class='card']")
    return x, y, float(card.get("width")), float(card.get("height"))


def endpoints(root, i):
    path = find(root, f"edge-{i}").get("d")
    # A band goes out along its upper cubic and returns along its lower cubic.
    coords = lambda s: list(map(float, re.findall(r"-?[0-9.]+", s)))
    if path.endswith("Z"):
        upper, lower = map(coords, path.split("L"))
        return (upper[0], (upper[1] + lower[-1]) / 2), (upper[-2], (upper[-1] + lower[1]) / 2)
    values = coords(path)
    return tuple(values[:2]), tuple(values[-2:])


class Renderer(unittest.TestCase):
    def setUp(self):
        self.ref = json.loads(REFERENCE.read_text(encoding="utf-8"))
        self.doc = dict(version=self.ref["version"], engine=self.ref["engine"], nodes=[], connections=[], backends=[])
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.dest = pathlib.Path(work.name) / "audio graph.svg"

    def render(self, doc=None, error=None):
        raw = json.dumps(self.doc if doc is None else doc, ensure_ascii=False).encode()
        out, err = run_peer([frame(raw)], b"", cli=EXE, after_port=("-c", f'dump "{self.dest}"'),
                            exit_code=1 if error else 0)
        if error:
            self.assertIn(error, err.decode())
            return
        self.assertFalse(err)
        self.assertIn(b"Wrote", out)
        root = ET.parse(self.dest).getroot()
        self.assertEqual(root.tag, "{http://www.w3.org/2000/svg}svg")
        ids = []
        for e in root.iter():
            e.tag = e.tag.split("}")[-1]
            if "id" in e.attrib:
                ids.append(e.get("id"))
        self.assertEqual(len(ids), len(set(ids)))
        return root

    def test_automatic(self):
        root = self.render(self.ref)
        boxes = {n["id"]: geometry(root, n["id"]) for n in self.ref["nodes"]}
        active = {n["id"] for n in self.ref["nodes"] if n["in_plan"]}
        bottom = max(y + h for i, (_, y, _, h) in boxes.items() if i in active)
        for i in boxes.keys() - active:
            self.assertGreater(boxes[i][1], bottom)
        for (x, y, w, h), (a, b, u, v) in itertools.combinations(boxes.values(), 2):
            self.assertTrue(x + w <= a or a + u <= x or y + h <= b or b + v <= y)
        for e in self.ref["connections"]:
            start, end = endpoints(root, e["id"])
            for side, address, point in (("output", e["from"], start), ("input", e["to"], end)):
                i, port = address
                x, y, w, _ = boxes[i]
                marker = find(root, f"{side}-{i}-{port}").find("rect")
                self.assertAlmostEqual(point[0], x + (w if side == "output" else 0), places=2)
                top = y + float(marker.get("y"))
                self.assertLessEqual(top, point[1])
                self.assertLessEqual(point[1], top + float(marker.get("height")))
                if side == "input":
                    self.assertAlmostEqual(point[1], top + float(marker.get("height")) / 2, delta=.02)
        # The long 6 -> 10 ribbon clears the intermediate cards at its source
        # height. Change height just once in the last gap, then enter horizontally.
        upper = find(root, "edge-8").get("d").split("L")[0]
        points = [tuple(map(float, part.split()[-2:])) for part in upper[1:].split("C")]
        self.assertEqual(len(points), 4)
        start, bend, level, end = points
        self.assertEqual(start[1], bend[1])
        self.assertEqual(level[1], end[1])
        self.assertLess(level[1], bend[1])
        self.assertGreaterEqual(bend[0], max(boxes[i][0] + boxes[i][2] for i in (7, 8)))
        self.assertLess(bend[0], level[0])
        self.assertLess(level[0], end[0])

    def test_all_ports(self):
        self.ref["connections"].pop()
        root = self.render(self.ref)
        expected = {f"{side}-{n['id']}-{i}" for n in self.ref["nodes"] for side in ("input", "output")
                    for i in range(len(n[side + "s"]))}
        self.assertEqual(expected, {g.get("id") for g in root.iter("g") if g.get("id", "").startswith(("input-", "output-"))})
        for name in ("input-10-3", "output-11-0"):
            self.assertIn("0 connections", find(root, name).findtext("title"))
            self.assertEqual(find(root, name).find("rect").get("class"), "port empty")
        self.assertIn("2 connections", find(root, "output-1-0").findtext("title"))

    def test_backend(self):
        playback = dict(self.ref["nodes"][12], name="Speakers", device_status=dict(state="waiting", error="DEVLOST"))
        backend = dict(node=13, type="WasapiPlayback", device=dict(rate=44100, channels=2, format="F32LE"),
                       fir=True, drift_ppm=-43.5683975, max_frames=441, state="Stopped", error="DEVLOST",
                       error_message="Device disconnected", operation="GetBuffer", hresult=0x88890004)
        backend["async"] = True
        self.doc.update(nodes=[playback], backends=[backend])
        self.assertEqual(labels(find(self.render(), "node-13")), [
            "#13 WasapiPlayback (Speakers)", "48k/2ch/F32P", "Device 44.1k/2ch/F32LE", "ASRC -43.57 ppm · FIR",
            "Max batch 441f", "State Stopped", "Error DEVLOST", "Device disconnected",
            "GetBuffer · HRESULT 0x88890004", "Queue 1440/1920 (75%)", "WAITING"])

    def test_player(self):
        player = node(1, "Player", outputs=2)
        self.doc["nodes"] = [player]
        self.assertFalse(any(s.startswith("Voice ") for s in labels(self.render())))
        player["player_status"] = dict(voices=[dict(file=f) for f in ("提示 & <alarm>.wav", None, "music.wav", "next.wav")])
        self.assertEqual([s for s in labels(self.render()) if s.startswith("Voice ")],
                         ["Voice 0 · 提示 & <alarm>.wav", "Voice 2 · music.wav", "Voice 3 · next.wav"])

    def test_network(self):
        tx = node(2, "NetTx", 1, queue=dict(capacity=1920, frames=240), net_tx=dict(send_token=255))
        rx = node(3, "NetRx", 0, 2, net_rx=dict(recv_token=0))
        self.doc.update(nodes=[tx, rx], connections=[edge(1, 3, 2, 1)])
        root = self.render()
        self.assertTrue({"#2 NetTx [token 255]", "#3 NetRx [token 0]", "48k/2ch/F32P",
                         "Out 0 [Normal] [Empty]", "Out 1 [High]", "ONLINE"} <= set(labels(root)))
        self.assertIn("Out 1 [High]:", find(root, "output-3-1").findtext("title"))
        self.assertNotIn("steady:", find(root, "node-2").findtext("title"))
        self.assertIsNone(root.find(".//*[@class='target']"))

    def test_matrix(self):
        def matrix(i, rows):
            return dict(id=i, type="Matrix", in_plan=True, gain=1,
                        inputs=[dict(SPEC, channels=len(rows[0]))], outputs=[dict(SPEC, channels=len(rows))],
                        weights=list(itertools.chain.from_iterable(rows)))

        self.doc["nodes"] = [
            matrix(1, [[0] * 6, [0] * 6, [0, 0, 0, 0, 1, 0], [0, 0, 0, 0, 0, 1]]),
            matrix(2, [[1, 0], [0, 1]]),
            matrix(3, [[0.5, 0.5], [-1, 0]]),
            matrix(4, [[1]] * 8 + [[0], [1]]),
        ]
        root = self.render()
        bypass = find(root, "node-1")
        self.assertIn("Map [–, –, 5, 6]", labels(bypass))
        self.assertIn("Out 1 <- Silence\nOut 2 <- Silence\nOut 3 <- In 5\nOut 4 <- In 6", bypass.findtext("title"))
        self.assertFalse(any(s.startswith("Map") for s in labels(find(root, "node-2"))))
        mix = find(root, "node-3")
        self.assertIn("Map [Mix, Mix]", labels(mix))
        self.assertIn("Out 1 <- In 1 × 0.5 + In 2 × 0.5\nOut 2 <- -In 1", mix.findtext("title"))
        self.assertIn("Map 9–10 [–, 1]", labels(find(root, "node-4")))

    def test_mute_and_suppression(self):
        rx = node(1, "NetRx", 0, 2)
        mixer = node(2, "Mixer", 2, 1, slots=[{}, dict(suppressed=True)])
        rx["outputs"][0] = mixer["inputs"][1] = dict(SPEC, muted=True)
        self.doc.update(nodes=[rx, mixer], connections=[edge(1, 1, 2), edge(2, 1, 2, 1, 1)])
        root = self.render()
        self.assertTrue({"Out 0 [Normal] [MUTE]", "Slot 1 [MUTE]", "Muted"} <= set(labels(root)))
        for port in ("output-1-0", "input-2-1"):
            self.assertIn("[MUTE]", find(root, port).findtext("title"))
        self.assertNotIn("Suppressed", labels(root))
        mixer["inputs"][1] = SPEC
        self.assertIn("Suppressed", labels(self.render()))

    def test_parallel(self):
        self.doc.update(nodes=[node(1, "Node", 0, 2), node(2, "Mixer", 2, 1), node(3, "Node", 1)],
                        connections=[edge(1, 1, 2), edge(2, 1, 3, active=False), edge(3, 1, 2, 1, 1)])
        root = self.render()
        a, first = endpoints(root, 1)
        b, _ = endpoints(root, 2)
        c, second = endpoints(root, 3)
        self.assertEqual(a[0], b[0])
        self.assertAlmostEqual(abs(a[1] - b[1]), 9.75, delta=.02)
        self.assertGreater(c[1], max(a[1], b[1]))
        self.assertEqual(first[0], second[0])
        self.assertEqual(second[1] - first[1], 19)

        # A wide ribbon entering the final slot must clear the rounded corner.
        self.doc["connections"] = [edge(1, 1, 2, active=False), edge(3, 1, 2, 1, 1)]
        for channels in (8, 32):
            wide = dict(SPEC, channels=channels)
            self.doc["nodes"] = [node(1, "Node", outputs=2, spec=wide), node(2, "Mixer", 2, 1, spec=wide)]
            root = self.render()
            _, y, _, height = geometry(root, 2)
            radius = float(find(root, "node-2").find("rect").get("rx"))
            slot = find(root, "input-2-1").find("rect")
            bottom = float(slot.get("y")) + float(slot.get("height"))
            self.assertLessEqual(bottom, height - radius)
            lower = find(root, "edge-3").get("d").split("L")[1].split("C")[0]
            self.assertAlmostEqual(float(lower.split()[1]), y + bottom, delta=.02)

    def test_invalid(self):
        for key, message in [("nodes", "duplicate node ID"), ("connections", "duplicate connection ID")]:
            self.render({**self.ref, key: self.ref[key] + self.ref[key][:1]}, message)
        self.ref["connections"][0]["from"][1] = 999
        self.render(self.ref, "Invalid connection address")
        self.render(dict(self.doc, version=self.doc["version"] + 1), "Unsupported")
        self.doc["nodes"] = [node(1, "Matrix", 1, 1), node(2, "Matrix", 1, 1)]
        self.doc["connections"] = [edge(1, 1, 2), edge(2, 2, 1)]
        self.render(error="cycle")

    def test_mixed(self):
        root = self.render(json.loads((ROOT / "tests/data/mixed_snapshot.json").read_text(encoding="utf-8")))
        contents = "\n".join(labels(root))
        for s in ("PENDING COMMIT", "Nodes in plan 3/4", "Routes in plan 2/3", "Cost 120 µs (1.2%)",
                  "notice.wav", "#2 NetTx [token 13]", "WAITING", "#3 Matrix", "PAUSED", "archive.wav",
                  "Out 1 [High] [Off-plan]", "Inactive"):
            self.assertIn(s, contents)
        self.assertIn("2 connections", find(root, "output-1-0").findtext("title"))

    def test_reference(self):
        root = self.render(self.ref)
        self.assertEqual([s.split()[0] for s in labels(root) if s.startswith("#")],
                         [f"#{n['id']}" for n in self.ref["nodes"]])
        self.assertIn("Slot 3 [Off-plan]", labels(root))
        self.assertEqual(labels(find(root, "legend")), ["Audio", "High priority", "Muted", "Queue warning", "Inactive"])
        self.assertEqual(find(root, "edge-1").get("fill"), "#2DD4BF")
        self.assertEqual(find(root, "edge-10").get("fill"), "url(#warm)")

    def test_meter(self):
        self.doc["nodes"] = [node(3, "Meter", 1, summary="peak=-5dB rms=-12dB", alerts=["clip=4", "A & <B>", "x\x01y"])]
        self.doc["engine"]["missed_periods"] = 2
        root = self.render()
        self.assertTrue({"MISSED 2", "peak=-5dB rms=-12dB", "clip=4", "A & <B>", "x�y"} <= set(labels(root)))
        self.assertIsNone(root.find(".//*[@id='legend']"))

    def test_names(self):
        name = "主 <A&B>"
        self.doc.update(nodes=[node(17, "Capture", 0, 1, name=name), node(18, "Capture", 0, 1, name=name)])
        root = self.render()
        for i in (17, 18):
            self.assertEqual(find(root, f"node-{i}").get("data-name"), name)
        self.assertNotEqual(geometry(root, 17), geometry(root, 18))

    def test_dump(self):
        root = self.render()
        self.assertIn("No graph nodes", labels(root))
        stamp = root[-1]
        self.assertEqual(stamp.tag, "text")
        self.assertRegex(stamp.text, r"^Generated by AEReborn v\d+\.\d+\.\d+ · \d{4}-\d\d-\d\d \d\d:\d\d:\d\d UTC$")
        self.assertLess(float(stamp.get("y")), float(root.get("height")))
        before = self.dest.read_bytes()
        self.render(dict(self.doc, version=1), "Could not render SVG")
        self.assertEqual(self.dest.read_bytes(), before)
        raw = frame(json.dumps(self.doc).encode())
        _, err = run_peer([raw, frame(b"{}"), raw], f'dump "{self.dest}"\ndump\nq\n'.encode(), cli=EXE)
        self.assertIn(b"Could not render SVG", err)
        self.assertEqual(self.dest.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
