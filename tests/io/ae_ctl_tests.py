import contextlib
import json
import pathlib
import queue
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


RULE = b"\n" + b"-" * 72 + b"\n"
RICH_RULE = b"\n" + b"\x1b[2m" + ("─" * 72).encode() + b"\x1b[0m\n"
SGR = re.compile(rb"\x1b\[[0-9;]+m")


class Process:
    def __init__(self, *args):
        self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        self.output = queue.Queue()
        self.thread = threading.Thread(target=self.read_output, daemon=True)
        self.thread.start()

    def read_output(self):
        while True:
            byte = self.proc.stdout.read(1)
            self.output.put(byte)
            if not byte:
                return

    def until(self, suffix):
        deadline = time.monotonic() + 8
        data = bytearray()
        while not data.endswith(suffix):
            try:
                byte = self.output.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise AssertionError(f"Timed out waiting for {suffix!r}, received {data!r}") from None
            assert byte, (suffix, data)
            data.extend(byte)
        return data

    def send(self, command):
        self.proc.stdin.write((command + "\n").encode())
        self.proc.stdin.flush()

    def finish(self):
        self.proc.stdin.close()
        assert self.proc.wait(timeout=5) == 0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.thread.join(timeout=5)
        self.proc.stdin.close()
        self.proc.stdout.close()


def host_port(host):
    log = host.until(b"READY")
    match = re.fullmatch(rb"PORT=(\d+) READY", log)
    assert match, log
    return int(match[1])


def endpoint(port):
    return f"127.0.0.1:{port}"


def prompt(port):
    return f"ae:{port}> ".encode()


def dsp():
    with Process(HOST, "--dsp") as host:
        target = endpoint(host_port(host))

        def once(command):
            return subprocess.run([CLI, target, "-c", command], capture_output=True, timeout=5, check=True).stdout

        nodes = once("nodes UserDSP")
        assert nodes.count(b"UserDSP") == 2 and b"mic clean" in nodes and b"monitor" in nodes, nodes
        alerts = once("status")
        assert b'UserDSP @"mic clean"' in alerts and b"DSP OFFLINE" in alerts and b"monitor" not in alerts, alerts
        monitor = once("node @monitor")
        assert b'state="online"' in monitor and b"period_multiplier=1" in monitor, monitor
        report = once('node @"mic clean"')
        for field in (b"callback exception", b"period_multiplier=3", b"period_us=30000",
                      b"delay_frames=1440", b"last_us=", b"running_us=", b"missed_outputs="):
            assert field in report, report
        host.finish()


def live():
    for help_args in (("--help",), ("-h",), ("-r", "--help")):
        result = subprocess.run([CLI, *help_args], capture_output=True, timeout=5, check=True)
        assert b"Usage:" in result.stdout and b"dump" in result.stdout and b"watch" in result.stdout
        assert b"gain" in result.stdout and b"imute" in result.stdout and b"omute" in result.stdout
        assert b"meters" in result.stdout
        assert b"log save <file_path>" in result.stdout and b"--with-log" not in result.stdout
        assert b"ae>" not in result.stdout
        assert b"connect <ip>:<port>" in result.stdout and b"--color" not in result.stdout
    target = endpoint(12345)
    for args in ((), ("12345",), (":12345",), ("127.0.0.1",), ("127.0.0.1:",), (endpoint(0),),
                 (endpoint(65536),), (endpoint("123x"),), ("example.com:12345",), ("0.0.0.0:12345",),
                 (target, "status"), (target, target), ("-c", "status"), (target, "-c"), (target, "--cmd"),
                 (target, "-c", "", "--cmd", "status"),
                 ("--color=never", target), ("--color=auto", target), ("--color=always", target)):
        result = subprocess.run([CLI, *args], input=b"", capture_output=True, timeout=5)
        assert result.returncode == 1 and b"Usage:" in result.stderr and b"<ip>:<port>" in result.stderr, result
    with tempfile.TemporaryDirectory() as directory, contextlib.ExitStack() as stack:
        path = pathlib.Path(directory)
        original = path / "original.json"
        first = stack.enter_context(Process(HOST, str(original)))
        port = host_port(first)
        res = subprocess.run([CLI, endpoint(port), "-c", "   "], capture_output=True, timeout=5)
        assert res.returncode == 1 and b"Command must not be empty" in res.stderr, res
        original_bytes = original.read_bytes()
        # One-shot mode: raw dump without prompt/rule, and case-insensitive command execution.
        one_dump = subprocess.run([CLI, endpoint(port), "-c", "dump"], capture_output=True, timeout=5, check=True)
        assert one_dump.stdout == original_bytes and not one_dump.stderr, one_dump
        one_status = subprocess.run([CLI, "--cmd", "STATUS", endpoint(port)], capture_output=True, timeout=5, check=True)
        assert b"Engine  READY" in one_status.stdout and b"ae:" not in one_status.stdout and not one_status.stderr
        assert b"Audio Engine Diagnostics" not in one_status.stdout
        def once(command):
            return subprocess.run([CLI, endpoint(port), "-c", command], capture_output=True, timeout=5, check=True).stdout

        snapshot_doc = json.loads(original_bytes)
        assert snapshot_doc["version"] == 2 and "plan_order" not in snapshot_doc
        schedule = snapshot_doc["render_plan"]
        assert schedule["buffers"] == 2 and schedule["audio_bytes"] == 3 * 480 * 4, schedule
        assert schedule["silence_bytes"] == 480 * 4 and schedule["compile_ns"] >= 0
        assert [(s["inputs"], s["outputs"]) for s in schedule["steps"]] == [
            ([], [1]), ([1], [2]), ([2], [1]), ([1], [])], schedule
        plan = once("plan")
        assert b"Render Plan" in plan and b"2 buffers" in plan and b"compiled in" in plan, plan
        assert re.search(rb"Matrix +B2 +B1", plan), plan
        assert b"plan=1" in once("log")
        assert b"plan=1" in once("lg graph 1")
        assert b"showing 0" in once("log err")
        assert b"showing 0" in once("log #2")
        journal_path = path / "saved journal.json"
        assert b"Wrote" in once(f'log save "{journal_path}"')
        journal = json.loads(journal_path.read_bytes())
        assert journal["entries"][0]["module"] == "graph"
        once(f'dump "{path / "audio map.SVG"}"')
        svg = (path / "audio map.SVG").read_bytes()
        assert b"<svg " in svg and b"main mix" in svg and b"master" in svg, svg
        assert not (path / "audio map.log.json").exists()
        assert not (path / "audio map.json").exists()
        assert b"cleared" in once("log clear")
        assert b"showing 0" in once("log")
        saved = path / "snapshot with spaces.json"
        cli = stack.enter_context(Process(CLI, endpoint(port)))
        report = cli.until(prompt(port))
        assert report.startswith(f"Connected 127.0.0.1:{port}\nEngine  READY".encode()), report
        cli.send("LS MATRIX")
        report = cli.until(prompt(port))
        assert b"Matrix" in report and b"Mixer" not in report and b"gain=0.50" in report, report
        for invalid in ('""', "''", "--with-log", f'"{saved}" --with-log', f'{saved} --with-log'):
            cli.send(f"dump {invalid}")
            report = cli.until(prompt(port))
            assert b"Usage: dump [file_path]" in report and original_bytes not in report, report
        assert not saved.exists() and not pathlib.Path(str(saved) + " --with-log").exists()
        for invalid in ("", '""', "''"):
            cli.send(f"log save {invalid}")
            assert b"Usage: log save <file_path>" in cli.until(prompt(port))
        cli.send(f"lg SAVE '{journal_path}'")
        assert b"Wrote" in cli.until(prompt(port))
        assert json.loads(journal_path.read_bytes())["entries"] == []
        cli.send(f'dump "{saved}"')
        assert b"Wrote" in cli.until(prompt(port))
        assert saved.read_bytes() == original_bytes
        cli.send(f'dump "{saved.with_suffix(".svg")}"')
        assert b"Wrote" in cli.until(prompt(port))
        # Interactive and one-shot exports can straddle a second.
        timestamp = rb"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d UTC"
        assert re.sub(timestamp, b"", saved.with_suffix(".svg").read_bytes()) == re.sub(timestamp, b"", svg)
        assert saved.read_bytes() == original_bytes
        matrix = next(node["id"] for node in json.loads(original_bytes)["nodes"] if node["type"] == "Matrix")
        mixer = next(node["id"] for node in json.loads(original_bytes)["nodes"] if node["type"] == "Mixer")
        capture = next(node["id"] for node in json.loads(original_bytes)["nodes"] if node["type"] == "Capture")
        cli.send("find master")
        assert f"#{matrix} master".encode() in cli.until(prompt(port))
        cli.send('node @"main mix"')
        assert b'Mixer @"main mix"' in cli.until(prompt(port))
        cli.send("gain @master 0.6")
        assert b'Matrix @"master" gain=0.6' in cli.until(prompt(port))
        cli.send('imute @"main mix":0 off')
        assert b'Node @"main mix" I[0] unmuted' in cli.until(prompt(port))
        cli.send("find missing")
        assert b"ENODE" in cli.until(prompt(port))
        cli.send(f"gain #{matrix} 0.75")
        assert f"Matrix #{matrix} gain=0.75\n".encode() in cli.until(prompt(port))
        cli.send("ls matrix")
        assert b"gain=0.75" in cli.until(prompt(port))
        cli.send(f"imute #{mixer} on")
        assert f"Node #{mixer} I[0] muted\n".encode() in cli.until(prompt(port))
        cli.send(f"n #{mixer}")
        assert b"[MUTE]" in cli.until(prompt(port))
        cli.send(f"omute #{capture} on")
        assert f"Node #{capture} O[0] muted\n".encode() in cli.until(prompt(port))
        cli.send("ls capture")
        assert b"omute:[0]" in cli.until(prompt(port))
        cli.send("g")
        assert b"MUTE" in cli.until(prompt(port))
        cli.send(f"imute #{mixer}:0 off")
        assert f"Node #{mixer} I[0] unmuted\n".encode() in cli.until(prompt(port))
        cli.send(f"omute #{capture}:0 off")
        assert f"Node #{capture} O[0] unmuted\n".encode() in cli.until(prompt(port))
        cli.send(f"n #{mixer}")
        assert b"[MUTE]" not in cli.until(prompt(port))
        cli.send(f"m #{matrix}")
        report = cli.until(prompt(port))
        meter = re.search(rb"Meter #(\d+) attached to #" + str(matrix).encode() + rb":0", report)
        assert meter, report
        cli.send(f"n #{meter[1].decode()}")
        report = cli.until(prompt(port))
        assert b"Meter  IN-PLAN" in report and b"Matrix" in report and b"\nLevel\n" in report, report
        cli.send("meters")
        report = cli.until(prompt(port))
        assert b"Meters (1)" in report and b"Matrix" in report, report
        cli.send(f"mr #{meter[1].decode()}")
        assert b"ok\n" in cli.until(prompt(port))
        cli.send("um all")
        assert b"Removed 1 meter(s)" in cli.until(prompt(port))
        cli.send("ms")
        assert b"No meters attached." in cli.until(prompt(port))
        if sys.platform.startswith("linux"):
            once("log clear")
            follower = stack.enter_context(Process(CLI, endpoint(port), "-c", "log follow err"))
            header_part = follower.until(b"DETAIL\n")
            assert b"showing 0" in header_part, header_part
            hdr_line = header_part.splitlines()[-1]
        first.send("change")
        first.until(b"CHANGED")
        if sys.platform.startswith("linux"):
            followed = follower.until(b"fixture offline")
            assert b"plan=" not in followed and b"Journal (" not in followed, followed
            stream_line = followed.splitlines()[-1]
            assert hdr_line.index(b"UPTIME") == stream_line.index(b"+"), (hdr_line, stream_line)
            assert hdr_line.index(b"LVL") == stream_line.index(b"ERR"), (hdr_line, stream_line)
            assert hdr_line.index(b"DETAIL") == stream_line.index(b"fixture offline"), (hdr_line, stream_line)
            follower.send("q")
            follower.finish()
        assert b"fixture offline" in once("log err")
        assert b"fixture offline" in once(f"log #{matrix}")
        assert b"fixture offline" in once(f"node {matrix}")
        assert b"1 error recorded (run 'log err' to inspect)" in once("status")
        cli.send("ls matrix")
        assert b"gain=0.25" in cli.until(prompt(port))
        first.finish()
        cli.send("st")
        assert b"Disconnected" in cli.until(b"ae> ")
        cli.send("dc")
        assert b"Not connected." in cli.until(b"ae> ")
        cli.send("graph")
        assert b"not connected" in cli.until(b"ae> ")
        for invalid in ("12345", ":12345", "127.0.0.1:70000"):
            cli.send(f"c {invalid}")
            assert b"Usage: connect <ip>:<port>" in cli.until(b"ae> ")
        second = stack.enter_context(Process(HOST, str(path / "other.json")))
        port = host_port(second)
        cli.send(f"c {endpoint(port)}")
        assert b"Engine  READY" in cli.until(prompt(port))
        cli.send("g")
        report = cli.until(prompt(port))
        assert b"Plan Order" in report and b"Off-Plan Nodes" not in report, report
        cli.send("dc")
        assert cli.until(b"ae> ") == b"Disconnected.\n\nae> "
        cli.send("q")
        cli.finish()
        second.finish()


def recv_exact(connection, length):
    data = bytearray()
    while len(data) < length:
        part = connection.recv(length - len(data))
        assert part, data
        data.extend(part)
    return data


def frame(payload, opcode=0x81):
    return struct.pack("!2sBBI", b"AE", 1, opcode, len(payload)) + payload


def run_peer(responses, commands, requests=None, *, before_port=(), after_port=(), cli=None, exit_code=0):
    if requests is None:
        requests = [frame(b"", 0x01)] * len(responses)
    assert len(requests) == len(responses)
    error = []
    finished = threading.Event()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(10)
        port = listener.getsockname()[1]

        def peer():
            try:
                with listener.accept()[0] as connection:
                    connection.settimeout(10)
                    for request, response in zip(requests, responses):
                        assert recv_exact(connection, len(request)) == request
                        if callable(response):
                            response(connection, finished)
                        else:
                            connection.sendall(response[:5])
                            connection.sendall(response[5:])
            except (AssertionError, OSError) as failure:
                error.append(failure)

        thread = threading.Thread(target=peer, daemon=True)
        thread.start()
        try:
            result = subprocess.run([cli or CLI, *before_port, endpoint(port), *after_port], input=commands,
                                    capture_output=True, timeout=12)
        finally:
            finished.set()
            thread.join(timeout=11)
        assert not thread.is_alive() and not error, error
    assert result.returncode == exit_code, result
    return result.stdout, result.stderr


def render_plan(ids):
    return dict(steps=[dict(node=node_id) for node_id in ids])


def snapshot():
    return dict(version=2, engine=dict(state="Running", period_ms=10, plan=4, tick=12840,
                                       tick_us=142, missed_periods=2, dirty=True),
                nodes=[], connections=[], backends=[], render_plan=render_plan([]))


def strip_page(page):
    if page.endswith(RULE):
        body = page[:-len(RULE)]
        assert body.count(b"\n") > 2, page
        return body
    assert page.endswith(b"\n\n"), page
    body = page[:-1]
    assert body.count(b"\n") <= 2, page
    return body


def render(doc, *commands):
    raw = frame(json.dumps(doc, ensure_ascii=False).encode())
    requests = 1 + sum(command != "help" for command in commands)
    out, err = run_peer([raw] * requests, ("\n".join(commands) + "\nq\n").encode())
    assert not err, err
    out.decode("ascii")
    pages = re.split(rb"ae:\d+> ", out)[1:-1]
    return [strip_page(page) for page in pages]


def check_sections(report, *headings):
    sections = report.strip(b"\n").split(b"\n\n")
    assert len(sections) == len(headings), report
    for section, heading in zip(sections, headings):
        title, *body = section.split(b"\n")
        assert title.startswith(heading) and body and all(line.startswith(b"  ") for line in body), section


def views():
    fixture = pathlib.Path(__file__).parents[1] / "data" / "mixed_snapshot.json"
    status, nodes, graph, backends = render(json.loads(fixture.read_text()), "status", "nodes", "graph", "backends")
    assert b"[DIRTY]" in status and b"notice.wav" in status, status
    assert b"NetTx" in nodes and b"PAUSED" in nodes, nodes
    assert b"nodes=3/4" in status and b"conns=2/3" in status
    assert re.search(rb"Playback +IN-PLAN +.*waiting", nodes) and b"[----------]" not in status
    assert b"removed" in graph.lower(), graph
    assert b"archive.wav" in backends, backends

    without_order = json.loads(fixture.read_text())
    del without_order["render_plan"]
    graph, = render(without_order, "graph")
    assert b"Plan Order" not in graph and b"Connections" in graph, graph

    doc = snapshot()
    spec = dict(rate=44100, channels=2, format="F32P")
    mono = dict(spec, channels=1)
    converted = dict(rate=11025, channels=2, format="S16LE")
    guid = "{0.0.0.00000000}.{803f7ed0-9b80-4264-8bdc-ea14a7a14a2f}"
    short_guid = b"{0.0.0...a7a14a2f}"

    def node(id, type, inputs, outputs, paused=False, in_plan=True, **fields):
        return dict(id=id, type=type, inputs=inputs, outputs=outputs, paused=paused,
                    in_plan=in_plan, **fields)

    def route(id, src, dst, in_plan=True):
        return dict(id=id, **{"from": src, "to": dst}, in_plan=in_plan)

    def slot(high=False, muted=False, suppressed=False):
        return dict(high=high, muted=muted, suppressed=suppressed)

    idle = dict(online=False, high=False, frames=None)
    idle_voice = dict(phase="idle", file=None, high=False, gain=None)
    player = dict(capacity=1920, slots=[dict(online=True, high=True, frames=1152), idle] + [idle] * 6)
    doc["nodes"] = [
        node(16, "Convert", [spec], [spec], in_plan=False),
        node(1, "Capture", [], [spec], paused=True, in_plan=False,
             queue=dict(capacity=1920, frames=960, underrun=480, bound=True, online=False, steady=False),
             device_status=dict(state="waiting", error="DEVLOST", device="Mic\x1b\u4f60")),
        node(2, "Capture", [], [spec], in_plan=False, name="USB Input",
             queue=dict(capacity=1920, frames=0, underrun=0, bound=True, online=False, steady=False),
             device_status=dict(state="failed", error="IOFAILED", device=guid)),
        node(3, "Mixer", [spec] * 8, [spec],
             slots=[slot(suppressed=True), slot(high=True), slot(muted=True), slot(muted=True)] + [slot()] * 4),
        node(4, "Matrix", [spec], [mono], weights=[0.5, -0.25], gain=0.0, summary="gain=0.00 [MUTE]"),
        node(5, "Player", [], [spec, spec], paused=True, player=player,
             player_status=dict(online=True, voices=[
                 dict(phase="playing", file="alarm.wav", high=True, gain=0.8),
                 dict(phase="playing", file="ding.wav", high=False, gain=1.0),
             ] + [idle_voice] * 6)),
        node(6, "Playback", [mono], [], queue=dict(capacity=1920, frames=None, overflow=256),
             name="default", device_status=dict(state="online", error="OK", device=guid)),
        node(7, "Playback", [spec], [], paused=True, in_plan=False),
        node(8, "Player", [], [spec, spec], player=dict(capacity=1920, slots=[idle]),
             player_status=dict(online=False, voices=[dict(phase="draining", file="aux.wav", high=False, gain=1.0)])),
        node(10, "Convert", [spec], [converted], in_plan=False),
        node(11, "Capture", [], [spec], in_plan=False),
        node(12, "Capture", [], [spec], in_plan=False),
    ]
    doc["render_plan"] = render_plan([5, 8, 3, 4, 9, 6])
    doc["connections"] = [
        route(1, [1, 0], [3, 0], False), route(2, [5, 1], [3, 1]), route(3, [5, 0], [3, 2]),
        route(4, [3, 0], [4, 0]), route(5, [4, 0], [6, 0]), route(6, [3, 0], [7, 0], False),
        route(7, [11, 0], [10, 0], False),
        route(8, [12, 0], [3, 4], False),
    ]
    doc["backends"] = [dict(node=6, type="WasapiPlayback", state="Running", active=True,
                            **{"async": True}, device=dict(mono, format="F32LE"), max_frames=480,
                            fir=True, channel_map=True, drift_ppm=-8.1, error="IOFAILED", operation="GetBuffer",
                            hresult=0xABCD, error_message='GetBuffer\nfailed "again"'),
                       dict(node=None, type="WavCapture", state="Stopped", active=True, device=spec,
                            max_frames=441, fir=True, file="intro.wav", error="EOS"),
                       dict(node=25, type="PullSink", state="Stopped", device=converted, max_frames=110)]

    # Saving requests only the journal and preserves every entry and the original bytes.
    with tempfile.TemporaryDirectory() as directory:
        output = pathlib.Path(directory) / "all events.json"
        command = ("-c", f'log save "{output}"')
        events = [dict(seq=i, detail="测试") for i in range(1, 61)]
        journal = json.dumps(dict(entries=events, next_seq=61), ensure_ascii=False).encode() + b"\n"
        out, err = run_peer([frame(journal)], b"", [frame(b"log", 2)], after_port=command)
        assert b"Wrote" in out and not err and output.read_bytes() == journal
        _, err = run_peer([frame(b"{}")], b"", [frame(b"log", 2)], after_port=command, exit_code=1)
        assert b"Invalid journal response" in err and output.read_bytes() == journal
        _, err = run_peer([frame(journal)], b"", [frame(b"log", 2)],
                          after_port=("-c", f'log save "{directory}"'), exit_code=1)
        assert b"Could not write" in err

    # Direct, clear, and node-detail queries must reject damaged journal replies.
    raw = frame(json.dumps(dict(doc, engine=dict(doc["engine"], journal_seq=1))).encode())
    _, err = run_peer([raw, frame(b"{"), raw, frame(b'{"entries":[]}'), frame(b"unexpected")],
                      b"log\nnode 3\nlog clear\nq\n",
                      [frame(b"", 1), frame(b"log", 2), frame(b"", 1), frame(b"log", 2), frame(b"log-clear", 2)])
    assert err.count(b"Invalid journal response") == 2 and b"Invalid log clear response" in err, err

    status, nodes, mixer, matrix, player_view, playback, capture, convert_view, passthrough, backends, graph = render(
        doc, "st", "ls", "n 3", "n 4", "n 5", "n 6", "n 2", "n 10", "n 16", "b", "g")
    for report in (status, nodes, mixer, matrix, player_view, playback, capture, convert_view, passthrough, backends, graph):
        assert max(map(len, report.splitlines())) <= 105, report
    for marker in (b"10ms  plan=#4  up 02m 08s  cost=142us (1.4%)  [MISSED=2]  [DIRTY]",
                   b"Alerts (", b"underrun=11ms (480f)", b"ovf=6ms (256f)", b"Mic\\x1B\\xE4\\xBD\\xA0",
                   b"waiting (DEVLOST)", b"(failed)", b"[#####-----]  50%", b"Endpoints & Devices (6)",
                   b"BACKEND", b"TARGET", b"INFO", b"Players (3 active / 9 slots)", b"#5:0", b"#5:1", b"#8:0"):
        assert marker in status, (marker, status)
    assert b"EOS" not in status and b"uncommitted changes" not in status and b"Network" not in status
    assert status.count(b"\nPlayers") == 1
    assert re.search(rb"WASAPI +" + re.escape(short_guid) + rb" +\-8\.1ppm", status), status
    assert b'dev="' + short_guid + b'"' in status

    heading, *rows = nodes.splitlines()
    assert heading.split() == [b"ID", b"TYPE", b"NAME", b"STATE", b"IO", b"SPEC", b"SUMMARY"], nodes
    assert re.search(rb"^ 1 +Capture +- +PAUSED +0->1 +44\.1k/2ch +q: 50%  waiting  \S+\n +\[DEVLOST\] u:11ms \(480f\)$",
                     nodes, re.M), nodes
    assert b"4/8 I high:[1] mute:[2,3] supp:[0]" in nodes
    assert b"44.1k 2->1ch" in nodes and b"gain=0.00 [MUTE]" in nodes
    assert b"2/8 active (alarm.wav +1)" in nodes and b"1/1 active (aux.wav) [OFFLINE]" in nodes
    assert b"44.1k/2ch -> 11.025k S16LE" in nodes and b"passthrough" in nodes
    assert b"F32P" not in nodes and guid.encode() not in nodes and b"USB Input" in nodes and short_guid in nodes
    assert b"q:   -  WASAPI" in nodes
    convert_row = next(line for line in rows if b"11.025k" in line)
    assert heading.index(b"TYPE") == convert_row.index(b"Convert"), (heading, convert_row)
    assert re.match(rb"10 +Convert", convert_row), convert_row
    assert rows[-1].startswith(b"16"), rows

    assert b"Routing (4/8 I connected)" in mixer and b"I[5..7]" in mixer and b"(3 unconnected)" in mixer
    assert re.search(rb"I\[3\] *<- +\(unconnected\) +\[MUTE\]", mixer), mixer
    assert b"[SUPP]  [off-plan]" in mixer and b"[HIGH]" in mixer
    assert re.search(rb"O\[0\] *-> +#4:0 Matrix", mixer), mixer
    assert re.search(rb"^ +-> +#7:0 Playback +\[off-plan\]", mixer, re.M), mixer
    assert b"F32P" in mixer.splitlines()[0] and b"F32P" not in b"\n".join(mixer.splitlines()[1:])
    assert b"gain=0.00 [MUTE]" in matrix.splitlines()[0] and matrix.count(b"gain=") == 1, matrix
    assert b"\nState\n" not in matrix and b"\nRouting\n" in matrix, matrix
    assert b"\nChannel Map\n  Out 1  <-  In 1 * 0.5 - In 2 * 0.25\n" in matrix, matrix

    assert b"[PAUSE*]  44.1k/2ch F32P" in player_view and b"Voices (2/8 active, cap=1920f)" in player_view
    assert b"[######----]  60% (1152)" in player_view and b"playing [OFFLINE]" in player_view
    assert b"alarm.wav" in player_view and b"ding.wav" in player_view
    assert b" idle" not in player_view and b"(normal)" in player_view and b"(high)" in player_view

    assert b'"' + guid.encode() + b'"' in playback and b'@default' in playback
    assert b"cap=1920f  ovf=6ms (256f)" in playback
    assert b"44.1k/1ch F32LE  max=480f  FIR MAP" in playback and b"-8.1ppm" in playback
    assert b'op=GetBuffer  hresult=0x0000ABCD' in playback
    assert b'[IOFAILED]  "GetBuffer\\x0Afailed \\"again\\""' in playback
    assert b"WasapiPlayback Running  async" in playback
    assert b'(no backend) [failed]' in capture and b'@"USB Input"' in capture and b"[OFFLINE]" in capture
    assert b"44.1k/2ch F32P -> 11.025k/2ch S16LE" in convert_view
    assert re.search(rb"I\[0\] +44\.1k/2ch F32P +<-", convert_view), convert_view
    assert re.search(rb"O\[0\] +11\.025k/2ch S16LE +->", convert_view), convert_view
    assert b"OFF-PLAN  passthrough" in passthrough
    for card, headings in ((mixer, (b"Routing",)), (player_view, (b"Routing", b"Voices")),
                           (playback, (b"Routing", b"Queue", b"Backend")),
                           (capture, (b"Routing", b"Queue", b"Backend")),
                           (convert_view, (b"Routing",)), (passthrough, (b"Routing",))):
        banner, sections = card.split(b"\n\n", 1)
        assert b"\n" not in banner and banner.startswith(b"Node #"), card
        check_sections(sections, *headings)

    summary, sections = status.split(b"\n\n", 1)
    assert len(summary.splitlines()) == 2 and summary.splitlines()[1].startswith(b"Graph"), status
    check_sections(sections, b"Alerts", b"Endpoints & Devices", b"Players")

    assert b"WasapiPlayback" in backends, backends
    check_sections(backends, b"Backends (1)", b"Offline Devices (2)", b"Detached Backends (2)")
    _, header, *backend_rows = backends.split(b"\n\n", 1)[0].splitlines()
    assert header.lstrip().startswith(b"ID  ") and re.match(rb"^ +6 +WasapiPlayback", backend_rows[0]), backends
    flags_column, target_column = header.index(b"FLAGS"), header.index(b"TARGET")
    assert b"".join(row[flags_column:target_column].strip() for row in backend_rows) == b"async,FIR,MAP", backends
    error_column = header.index(b"ERROR")
    assert b" ".join(row[error_column:].strip() for row in backend_rows) == b"IOFAILED (0x0000ABCD)", backends
    assert b"Offline Devices (2)" in backends and b"Detached Backends (2)" in backends
    assert b"intro.wav" in backends and b"EOS" in backends and b"PullSink" in backends
    assert guid.encode() not in backends and short_guid in backends and b"USB Input" not in backends

    assert re.search(rb"#1:0 Capture +#3:0 Mixer +44\.1k/2ch +no +SUPP, from PAUSED, src OFFLINE", graph), graph
    assert b"from PAUSE*" in graph and b"to PAUSED" in graph
    assert b"Pending remove (in plan until commit): #9" in graph and b"Off-Plan Nodes (7)" in graph, graph
    assert re.search(rb"^ +7 +Playback +PAUSED +\(1I, 0O\)", graph, re.M), graph
    assert re.search(rb"^ +11 +Capture +OFF-PLAN +\(no active sink\)", graph, re.M), graph
    assert re.search(rb"^ +12 +Capture +OFF-PLAN +\(pending commit\)", graph, re.M), graph
    assert re.search(rb"^ +16 +Convert +OFF-PLAN +\(unconnected\)", graph, re.M), graph
    check_sections(graph, b"Plan Order", b"Connections", b"Off-Plan Nodes")

    plan_ids = range(100, 130)
    long_plan = dict(doc, nodes=[node(id, "Playback", [spec], []) for id in plan_ids],
                     render_plan=render_plan(plan_ids), connections=[], backends=[])
    plan, = render(long_plan, "g")
    order, _ = plan.split(b"\n\n", 1)
    assert max(map(len, order.splitlines())) <= 90 and b"\n  -> #" in order and b"Off-Plan Nodes" not in plan
    assert [int(id) for id in re.findall(rb"#(\d+) Playback", order)] == list(plan_ids)

    doc["engine"].update(tick=259200000, missed_periods=1200000000)
    doc["nodes"][1]["queue"]["underrun"] = 5184000
    status, = render(doc, "st")
    assert b"up 30d 00h 00m" in status and b"MISSED=1.20G" in status
    assert b"underrun=01m 57s (5.18M)" in status

    entries = [dict(seq=i, uptime_ms=ms, level="INF", module="graph", code="START", detail="ok")
               for i, ms in enumerate((3599999, 3600000, 86400000), 1)]
    journal = frame(json.dumps(dict(entries=entries, next_seq=4)).encode())
    log, err = run_peer([frame(json.dumps(doc).encode()), journal], b"lg\nq\n", [frame(b"", 1), frame(b"log", 2)])
    assert not err and all(t in log for t in (b"+59:59.999", b"+01:00:00", b"+1d 00:00:00"))

    raw = json.dumps(doc, ensure_ascii=False).encode("utf-8") + b"\n"
    dumped, err = run_peer([frame(raw), frame(raw)], b"dump\n")
    assert raw in dumped and not err, (dumped, err)

    clean = snapshot()
    clean["engine"].update(missed_periods=0, dirty=True)
    status, graph, backends = render(clean, "status", "graph", "backends")
    assert b"[DIRTY]" in status and b"Alerts" not in status and b"MISSED" not in status
    assert b"Endpoints & Devices" not in status and b"Off-Plan Nodes" not in graph
    assert backends == b"Backends (0)\n  (none)\n", backends

    clean["nodes"] = [node(2, "Player", [], [spec, spec], player=dict(capacity=1920, slots=[idle] * 2),
                           player_status=dict(online=False, voices=[idle_voice] * 2)),
                      node(1, "Capture", [], [spec], name="default",
                           queue=dict(capacity=1920, frames=0, bound=True, online=True, steady=False),
                           device_status=dict(state="online", error="OK", device="default"))]
    clean["backends"] = [dict(node=1, type="AlsaCapture", state="Running", active=True, device=spec,
                              max_frames=441, error="OK")]
    status, idle_player, capture = render(clean, "st", "n 2", "n 1")
    assert b"\n\nPlayers\n  0 active / 2 slots\n" in status
    assert b"\n\nVoices (0/2 active, cap=1920f)\n  (idle)" in idle_player
    assert b"[OFFLINE]" in idle_player and b"[----------]   0% (0/1920)  [PREFILL]" in capture
    assert b"ALSA" in status and b"AlsaCapture" in capture
    assert all(marker not in capture for marker in (b"Cfg", b"Error", b"FIR", b"MAP"))

    input_guid = guid.replace("{0.0.0.", "{0.0.1.")
    capture_id = b"{0.0.1...a7a14a2f}"
    long_file = "mix.stage1.hardware_long_recording.wav"
    short_file = b"mix.stage1...recording.wav"
    wav_file = b"story_long_s16le_16000.wav"
    ready_queue = dict(capacity=1920, frames=921, online=True)
    drift_fixture = dict(clean, nodes=[
        node(1, "Capture", [], [spec], queue=dict(ready_queue, frames=0),
             device_status=dict(state="waiting", error="DEVLOST", device=input_guid)),
        node(2, "Playback", [spec], [], queue=ready_queue, name="default",
             device_status=dict(state="online", error="OK", device=guid)),
        node(3, "Capture", [], [spec], queue=dict(ready_queue, frames=2000)),
        node(4, "Playback", [spec], [], queue=dict(ready_queue, frames=0)),
        node(5, "Capture", [], [spec], queue=dict(ready_queue, frames=None)),
        node(6, "Capture", [], [spec], queue=ready_queue, name="Studio Input",
             device_status=dict(state="online", error="OK", device="hw:0"))],
        backends=[
            dict(node=2, type="WasapiPlayback", state="Running", active=True, **{"async": True},
                 device=dict(spec, format="F32LE"), max_frames=441, drift_ppm=-1500.0, error="OK"),
            dict(node=3, type="WavCapture", state="Running", active=True, device=converted, max_frames=441,
                 file=long_file, error="OK"),
            dict(node=4, type="WavPlayback", state="Stopped", active=True, device=converted, max_frames=441,
                 file=wav_file.decode(), error="EOS"),
            dict(node=5, type="UsrCapture", state="Running", active=True, **{"async": True},
                 device=spec, max_frames=441, drift_ppm=1700.0, error="OK"),
            dict(node=6, type="AlsaCapture", state="Running", active=True, **{"async": True},
                 device=dict(spec, format="F32LE"), max_frames=441, drift_ppm=1499.9, error="OK", recoveries=3)])
    status, nodes, backends, hardware, wav = render(drift_fixture, "st", "ls", "b", "n 6", "n 3")
    assert b"Recoveries" in hardware and b"3" in hardware, hardware
    assert b"Alerts (2)" in status and b'#2 Playback @default  drift=-1500.0ppm  dev="' + short_guid + b'"' in status
    assert b'dev="' + capture_id + b'"' in status
    for overview in (status, nodes):
        assert all(target in overview for target in (short_guid, capture_id, short_file, wav_file, b"hw:0")), overview
        assert b"Studio" in overview and b"Input" in overview, overview
        assert b"...." not in overview and long_file.encode() not in overview and guid.encode() not in overview
        assert max(map(len, overview.splitlines())) <= 105, overview
    assert b"Studio Input" in nodes, nodes
    assert all(target in backends for target in (short_guid, capture_id, short_file, wav_file, b"hw:0")), backends
    assert b"Studio Input" not in backends and max(map(len, backends.splitlines())) <= 105, backends
    endpoints = status.split(b"Endpoints & Devices (6)\n")[1].splitlines()
    assert b"NAME" in endpoints[0] and b"TARGET" in endpoints[0], endpoints[0]
    queue_start = endpoints[0].index(b"QUEUE")
    endpoint_rows = [row for row in endpoints[1:] if row[:4].strip()]
    assert [row[queue_start:queue_start + 17] for row in endpoint_rows] == [
        b"[----------]   0%", b"[#####-----]  48%", b"[##########] 100%",
        b"[----------]   0%", b"-".ljust(17), b"[#####-----]  48%"], status
    assert b"WAV(Stopped)" in nodes and b"q:100%  WAV" in nodes and b"q:   -  Callback" in nodes
    assert b"[Stopped]" in status and b"WasapiPlayback" in backends and b"UsrCapture" in backends
    assert re.search(rb'Device +"hw:0"', hardware) and hardware.count(b'@"Studio Input"') == 1
    assert re.search(rb'File +"' + re.escape(long_file.encode()) + b'"', wav)

    # Long file names wrap under their label without losing the tail of the path.
    full_path = "/recordings/" + "session/" * 26 + "final.wav"
    drift_fixture["backends"][1]["file"] = full_path
    wav, = render(drift_fixture, "n 3")
    rows = wav.split(b"  File ", 1)[1].split(b"\n  Format ", 1)[0].splitlines()
    assert len(rows) > 1 and b"".join(row.strip() for row in rows) == b'"' + full_path.encode() + b'"'
    assert max(map(len, wav.splitlines())) <= 105, wav

    plugins = dict(snapshot(), nodes=[
        node(12, "ExampleSource", [], [spec], summary="level=0.30", signal=dict(reference=1.0, level=0.300000012)),
        node(13, "Meter", [spec], [], summary="peak=-12.0dB rms=-15.1dB hold=-6.0dB",
             alerts=["clip=4", "nonfinite=1"], meter=dict(active=True, peak_dbfs=-12.0411998, rms_dbfs=-15.05,
                 hold_dbfs=-6.02, peak=0.25, rms=0.176776692, hold=0.5, clip_samples=4, nonfinite_samples=1)),
        node(14, "ExampleEQ", [spec], [spec], levels_live=dict(z_first=1, a_second=None), z_mode="on\x1b",
             b_count=3, a_missing=None, extra=2.5e-10, alerts=["first\nline", "second"],
             channels=[dict(z_index=0, a_label="left", gain=12.2500001), dict(a_label="right", z_index=10)]),
        node(15, "Playback", [spec], [], in_plan=False),
        node(16, "Meter", [spec], [], in_plan=False),
        node(17, "Meter", [spec], [], in_plan=False, paused=True, alerts=["", None, 5, "clip=2"]),
        node(18, "Matrix", [spec], [spec], in_plan=False, gain=0.300000012)],
        connections=[route(1, [12, 0], [13, 0])], render_plan=render_plan([12, 13]))
    status, nodes, source, meter, custom, legacy_matrix, graph, meters_view, off_plan_nodes, alert_nodes, play_nodes, empty_nodes = render(
        plugins, "st", "ls", "n 12", "n 13", "n 14", "n 18", "g", "meters", "ls off-plan", "ls alerts", "ls play", "ls nonexistent")
    assert re.search(rb"\[!\] #13 Meter +clip=4  nonfinite=1", status) and b"[!] #14 ExampleEQ  first\\x0Aline  second" in status
    assert b"Meters (3)" in status and b"#12:0 ExampleSource" in status
    assert b"Meters (3)" in meters_view and b"#12:0 ExampleSource" in meters_view and b"-12.0dB" in meters_view
    assert b"Playback" in off_plan_nodes and b"ExampleSource" not in off_plan_nodes
    assert b"ExampleEQ" in alert_nodes and b"Meter" in alert_nodes and b"ExampleSource" not in alert_nodes
    assert b"Playback" in play_nodes and b"ExampleSource" not in play_nodes
    assert empty_nodes == b"No matching nodes.\n", empty_nodes
    assert b"NAME" not in nodes.splitlines()[0], nodes
    assert b"level=0.30" in nodes and b"peak=-12.0dB rms=-15.1dB hold=-6.0dB" in nodes
    assert re.search(rb"\[clip=4\]\s+\[nonfinite=1\]", nodes), nodes
    assert re.search(rb"\[first\\x0Aline\]\s+\[second\]", nodes), nodes
    assert re.search(rb"^17 +Meter +PAUSED +1->0 +44\.1k/2ch +\[clip=2\]$", nodes, re.M), nodes
    assert b'z_mode="on\\x1B"  b_count=3  a_missing=-' in nodes and b"extra=" not in nodes
    assert b"level=0.30" in source.splitlines()[0] and b"\nSignal\n  reference=1  level=0.3\n" in source
    assert b"peak=-12.0dB" in meter.splitlines()[0] and b"\nLevel\n" in meter
    assert b"[###################--|--]  peak=-12.0dB  rms=-15.1dB  hold=-6.0dB" in meter, meter
    assert b"[!] clip=4  nonfinite=1" in meter and b"peak=0.2500  rms=0.1768  hold=0.5000" in meter, meter
    assert b"clip=4  nonfinite=1" in meter, meter
    assert b"gain=0.3" in legacy_matrix.splitlines()[0] and legacy_matrix.count(b"gain=") == 1, legacy_matrix
    assert b"\nState\n" not in legacy_matrix and b"Channel Map" not in legacy_matrix
    assert b"\n\nLevels live\n  z_first=1  a_second=-\n\nState\n" in custom
    assert b'z_mode="on\\x1B"  b_count=3  a_missing=-  extra=2.5e-10' in custom
    columns, left, right = custom.split(b"\nChannels\n")[1].splitlines()
    assert re.fullmatch(rb"  Z INDEX  A LABEL\s+GAIN", columns), columns
    assert left.index(b'"left"') == right.index(b'"right"') == columns.index(b"A LABEL"), custom
    index_end = columns.index(b"Z INDEX") + len(b"Z INDEX")
    assert left[:index_end].strip() == b"0" and right[:index_end].strip() == b"10", custom
    assert left[index_end - 1:index_end] == b"0" and right[index_end - 2:index_end] == b"10", custom
    assert left.endswith(b"12.25"), custom
    assert custom.endswith(b"-\n"), custom
    for card in (source, meter, custom):
        banner, sections = card.split(b"\n\n", 1)
        assert banner.startswith(b"Node #") and sections.startswith(b"Routing\n"), card
    for id, kind in ((15, b"Playback"), (16, b"Meter")):
        assert re.search(rb"^ +%d +%s +OFF-PLAN +\(pending commit\)" % (id, kind), graph, re.M), graph
    assert re.search(rb"^ +17 +Meter +PAUSED +\(unconnected\)", graph, re.M), graph


def protocol():
    def stall_body(connection, finished):
        time.sleep(3)
        connection.sendall(frame(b"stall")[:8])
        assert finished.wait(4.5), "Response body reset the request deadline"

    raw = json.dumps(snapshot()).encode()
    out, err = run_peer([frame(raw), frame(b"ESTATE diagnostic unavailable\x1b", 0x82), frame(raw),
                         frame(b"{"), frame(b'{"version":1}'), frame(raw)],
                        b"st\nst\nst\nst\nst\nq\n")
    assert b"ESTATE diagnostic unavailable\\x1B" in err and b"Disconnected" not in err, err
    assert b"Invalid diagnostics JSON" in err and b"Unsupported diagnostics schema version" in err, err
    assert out.count(b"Engine  RUNNING") == 3, out
    for response in (b"XX\x01\x81\x00\x00\x00\x00", b"AE\x01\x02\x00\x00\x00\x00",
                     frame(b"truncated")[:-3],
                     struct.pack("!2sBBI", b"AE", 1, 0x81, 16 * 1024 * 1024 + 1), stall_body):
        out, err = run_peer([frame(raw), response], b"st\nq\n")
        assert b"Disconnected" in err and out.endswith(b"ae> "), (out, err)
        if response is stall_body:
            assert b"timed out" in err, err


def terminal_modes():
    spec = dict(rate=48000, channels=1, format="F32P")
    tx = dict(id=2, type="NetTx", in_plan=True, inputs=[spec], outputs=[],
              queue=dict(capacity=960, frames=480, overflow=3),
              net_tx=dict(send_token=2, listen_port=9000, packet_period_ms=5, packets_sent=123, send_errors=2))
    second_tx = dict(tx, id=3, queue=dict(capacity=960, frames=0), net_tx=dict(tx["net_tx"], send_errors=0))
    custom = dict(id=1, type="ExampleSource", in_plan=False, inputs=[], outputs=[spec],
                  alerts=["long alert " * 12 + "你好\x1b"])
    doc = dict(snapshot(), nodes=[custom, tx, second_tx])

    with tempfile.TemporaryDirectory() as directory:
        saved = pathlib.Path(directory) / "original snapshot.json"
        commands = f'st\nn 2\nls\nb\ng\nnet\n\n\nunknown\ndump\ndump "{saved}"\ncls\ndc\nq\n'.encode()
        for rich, flags in ((False, {}), (True, {"before_port": ("-r",)}), (True, {"after_port": ("--rich",)})):
            # Verify a payload with and without its own final newline. Both include literal UTF-8.
            raw = b" \n" + json.dumps(doc, ensure_ascii=False).encode() + (b"\n" if "after_port" in flags else b"")
            out, err = run_peer([frame(raw)] * 9, commands, **flags)
            assert saved.read_bytes() == raw
            rule = RICH_RULE if rich else RULE
            connected = rb"\x1b\[1;36mae:\d+>\x1b\[0m " if rich else rb"ae:\d+> "
            disconnected = b"\x1b[2mae>\x1b[0m " if rich else b"ae> "
            start, status, card, nodes, backends, graph, net, empty, whitespace, error, dump, saved_page, clear, end = (
                re.split(connected, out))
            assert not empty and not whitespace and error == b"\n", out
            assert dump == raw + (b"" if raw.endswith(b"\n") else b"\n") + b"\n", dump
            assert saved_page.startswith(b"Wrote ") and saved_page.endswith(b"\n\n") and rule not in saved_page, saved_page
            assert end == b"Disconnected.\n\n" + disconnected, end
            assert clear == (b"\x1b[2J\x1b[H" if rich else b"Clear requires --rich.\n\n"), clear
            assert b"Unknown command: unknown" in err, err
            assert SGR.sub(b"", backends) == b"Backends (0)\n  (none)\n\n" and rule not in backends, backends
            for page in (start, status, card, nodes, graph, net):
                assert page.endswith(rule) and page.count(rule) == 1, page
                for line in page.splitlines():
                    codes = SGR.findall(line)
                    assert not codes or codes[-1] == b"\x1b[0m", line
                    assert len(SGR.sub(b"", line).decode()) <= 105, line
            clean_net = SGR.sub(b"", net).decode()
            sender_lines = clean_net.split("Senders (2)\n", 1)[1].splitlines()
            if rich:
                header, sep, row1, row2 = sender_lines[:4]
                assert "─" in sep and len(sep) <= 105, sep
            else:
                header, row1, row2 = sender_lines[:3]
            assert header.index("QUEUE") == row1.index("█" if rich else "[") == row2.index("░" if rich else "[")
            assert row1.index("123") == row2.index("123"), clean_net
            if rich:
                assert b"\x1b[1;31mUnknown command" in err and b"\x1b[1mRouting" in card
                assert b"\x1b[2;1mSTATE\x1b[0m" in net and b"\x1b[2m-\x1b[0m" in net
                assert b"\x1b[32m" + "● RUNNING".encode("utf-8") + b"\x1b[0m" in status, status
                assert b"\x1b[32m" + ("█" * 5).encode() + b"\x1b[0m\x1b[2m" + ("░" * 5).encode() in net
                assert sum(b"\x1b[1;31m" in line for line in nodes.splitlines()) >= 2, nodes
                # Rich mode preserves valid printable UTF-8 while still escaping control bytes.
                assert "你好\\x1B".encode("utf-8") in status, status
                assert b"\x1b[1mAlerts  \x1b[0m\x1b[1;31m[2 ACTIVE]\x1b[0m" in start, start
            else:
                out.replace(raw, b"", 1).decode("ascii")
                assert b"\x1b" not in out.replace(raw, b"", 1) + err, (out, err)
                assert b"\\xE4\\xBD\\xA0\\xE5\\xA5\\xBD\\x1B" in status, status
                assert b"Alerts  [2 ACTIVE]" in start, start

    # Verify cost warning/error colors, boundary queue bar warning colors, watch command, and UTF-8 column alignment.
    rich_doc = dict(snapshot(), engine=dict(state="Running", period_ms=10, plan=1, tick=10,
                                            tick_us=10500, missed_periods=0, dirty=False),
                    nodes=[
                        dict(id=1, type="Capture", in_plan=True, paused=False, inputs=[], outputs=[spec],
                             name="麦克风", queue=dict(capacity=100, frames=100),
                             device_status=dict(state="online", error="OK", device="麦克风")),
                        dict(id=2, type="Playback", in_plan=True, paused=False, inputs=[spec], outputs=[],
                             name="Speaker", queue=dict(capacity=100, frames=50),
                             device_status=dict(state="online", error="OK", device="Speaker")),
                    ],
                    connections=[dict(id=1, **{"from": [1, 0], "to": [2, 0]}, in_plan=True)],
                    render_plan=render_plan([1, 99, 2]),
                    backends=[])
    raw_rich = frame(json.dumps(rich_doc, ensure_ascii=False).encode("utf-8"))
    out, err = run_peer([raw_rich] * 4, b"st\ng\nw 100 st\nw 50 st\nw quit\nq\n", before_port=("--rich",))
    assert b"\x1b[1;31m(105.0%)\x1b[0m" in out, out
    assert b"\x1b[33m" + ("█" * 10).encode() + b"\x1b[0m" in out, out
    assert "麦克风".encode("utf-8") in out, out
    assert b"\x1b[1;31m#99\x1b[0m" in out and b"\x1b[32myes\x1b[0m" in out, out
    assert b"Watching  " in out and b"every 100 ms  #1" in out, out
    assert b"Usage: watch [interval_ms" in err and b"Watch supports:" in err, err

    # Verify CJK display width alignment in Rich table columns.
    clean_out = SGR.sub(b"", out).decode("utf-8")
    ep_block = clean_out.split("Endpoints & Devices (2)\n", 1)[1].splitlines()
    assert "─" in ep_block[1], ep_block
    row_cn = ep_block[2]
    row_en = ep_block[3]
    def disp_width(s):
        return sum(2 if ord(ch) >= 0x2E80 else 1 for ch in s)
    assert disp_width(row_cn[:row_cn.rindex("-")]) == disp_width(row_en[:row_en.rindex("-")]), (row_cn, row_en)

    # Verify interactive TTY features (tab completion, history, cursor edit, Ctrl-C, watch stop) via pty on POSIX.
    try:
        import fcntl
        import os
        import pty
        import select
        import termios
    except ImportError:
        return

    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(10)
        port = listener.getsockname()[1]

        def pty_peer(response):
            with listener.accept()[0] as conn:
                conn.settimeout(10)
                while True:
                    try:
                        recv_exact(conn, 8)
                        conn.sendall(response)
                    except (AssertionError, OSError):
                        return

        @contextlib.contextmanager
        def terminal(response, *flags):
            pending = bytearray()

            def read_until(marker, timeout=5.0):
                end = time.monotonic() + timeout
                while True:
                    idx = pending.find(marker)
                    if idx >= 0:
                        split = idx + len(marker)
                        result = bytes(pending[:split])
                        del pending[:split]
                        return result
                    rem = end - time.monotonic()
                    assert rem > 0, f"Timed out waiting for {marker!r}, got {bytes(pending)!r}"
                    ready, _, _ = select.select([master], [], [], rem)
                    if not ready:
                        continue
                    chunk = os.read(master, 4096)
                    assert chunk, bytes(pending)
                    pending.extend(chunk)

            peer = threading.Thread(target=pty_peer, args=(response,), daemon=True)
            peer.start()
            master, slave = pty.openpty()
            proc = None
            try:
                fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
                proc = subprocess.Popen([CLI, *flags, endpoint(port)], stdin=slave, stdout=slave, stderr=slave)
                os.close(slave)
                slave = -1
                yield master, read_until, pending
                os.write(master, b"quit\r")
                assert proc.wait(timeout=5) == 0
            finally:
                if proc and proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5)
                if slave >= 0:
                    os.close(slave)
                os.close(master)
                peer.join(timeout=5)

        with terminal(raw_rich, "-r") as (master, read_until, pending):
            pty_rule = ("─" * 80).encode("utf-8") + b"\x1b[0m\r\n"
            raw_prompt = f"\x1b[1;36mae:{port}>\x1b[0m ".encode()
            next_prompt = pty_rule + raw_prompt
            first_screen = read_until(next_prompt)
            assert "█▀▀█ █▀▀▀".encode("utf-8") in first_screen, first_screen
            assert "Audio Engine Diagnostics · ae-ctl v".encode("utf-8") in first_screen, first_screen
            assert b"Engine" in first_screen, first_screen
            # Tab completion: "sta<TAB>" -> "status "
            os.write(master, b"sta\t\r")
            st_page = read_until(next_prompt)
            assert b"status " in st_page and b"Endpoints & Devices" in st_page, st_page
            # Up arrow repeats "status "
            os.write(master, b"\x1b[A\r")
            st_again = read_until(next_prompt)
            assert b"Endpoints & Devices" in st_again, st_again
            # Cursor left edit: type "node 2", move left onto '2', Delete, type "1" -> "node 1"
            os.write(master, b"node 2\x1b[D\x1b[3~1\r")
            node1_page = read_until(next_prompt)
            assert b"Node #1" in node1_page and "麦克风".encode("utf-8") in node1_page, node1_page
            assert b"\x1b[2mDriver" in node1_page, node1_page
            # Ctrl-C clears line without exiting
            os.write(master, b"badcmd\x03")
            ctrl_c = read_until(b"^C\r\n" + raw_prompt)
            assert b"^C" in ctrl_c and b"Unknown command" not in ctrl_c, ctrl_c
            # Live watch uses alt-screen, synchronized output, line-level diff, Space pause, and clean restore on 'q'
            os.write(master, b"w 100 st\r")
            frame1 = read_until(b"\x1b[?2026l")
            assert b"\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[?2026h" in frame1, frame1
            assert b"\x1b[2J" not in frame1, frame1
            assert b"Watching" in frame1 and b"#1" in frame1 and ("─" * 80).encode("utf-8") in frame1 and b"Endpoints & Devices" in frame1, frame1
            frame2 = read_until(b"\x1b[?2026l")
            assert b"\x1b[?2026h" in frame2 and b"#2" in frame2 and b"\x1b[2J" not in frame2, frame2
            assert b"Endpoints & Devices" not in frame2, frame2
            # Navigation sequences must not stop watch or swallow the pause key.
            os.write(master, b"\x1b[A\x1b[1;5D\x1bOF ")
            paused_frame = read_until(b"\x1b[?2026l")
            assert b"[PAUSED]" in paused_frame and b"Endpoints & Devices" not in paused_frame, paused_frame
            assert not pending and not select.select([master], [], [], 0.2)[0], pending
            fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 96, 0, 0))
            resized = read_until(b"\x1b[?2026l")
            assert b"\x1b[2J" in resized and b"#2" in resized and b"[PAUSED]" in resized, resized
            assert b"Endpoints & Devices" in resized, resized
            os.write(master, b" ")
            resumed_frame = read_until(b"\x1b[?2026l")
            assert b"#3" in resumed_frame and b"[PAUSED]" not in resumed_frame, resumed_frame
            os.write(master, b"q")
            stopped = read_until(raw_prompt)
            assert b"\x1b[?7h\x1b[?25h\x1b[?1049l" in stopped and b"Stopped watching st" in stopped, stopped
            assert pty_rule not in stopped, stopped

        # Exercise the compact sender table and full IPv4 addresses at 80 columns.
        source = dict(session_ip="192.168.100.124", gateway_ip="192.168.200.254", send_token=255,
                      high=True, phase="draining", rate=48000, channels=2, codec="opus",
                      buffered_ms=15, target_ms=22, jitter_avg_ms=4.1, jitter_max_ms=11.2, clock_ppm=123.4)
        rx = dict(id=11, type="NetRx", in_plan=True, inputs=[], outputs=[spec],
                  net_rx=dict(recv_token=1, sources=[source]))
        plain_doc = dict(snapshot(), nodes=[dict(tx, name="tx.monitor"), rx])
        with terminal(frame(json.dumps(plain_doc).encode())) as (master, read_until, _):
            buf = read_until(prompt(port))
            assert rb"/_/ \_\ |___|" in buf and b"Audio Engine Diagnostics - ae-ctl v" in buf, buf
            assert b"Connected " in buf and b"AEReborn diagnostics" not in buf, buf
            os.write(master, b"net\r")
            read_until(b"Network ")
            page = read_until(prompt(port))
            assert max(map(len, page.splitlines())) <= 80, page
            assert b"tx.monitor" in page and b"50%" in page and b"[#####-----]" not in page, page
            assert b"ip=192.168.100.124  gw=192.168.200.254" in page and b"jit=4.1/11.2ms" in page, page


def meter_commands():
    exchanges = [
        (b"m 3", b"meter 3 0", b"id=14"),
        (b"m 5:1", b"meter 5 1", b"id=15"),
        (b"mr 14", b"meter-reset 14", b"ok"),
        (b"meter reset 15", b"meter-reset 15", b"ok"),
        (b"um 14", b"unmeter 14", b"removed=1"),
        (b"um all", b"unmeter all", b"removed=1"),
        (b"unmeter all", b"unmeter all", b"removed=0"),
    ]
    raw = frame(json.dumps(snapshot()).encode())
    requests = [frame(b"", 0x01)] + [frame(request, 0x02) for _, request, _ in exchanges]
    responses = [raw] + [frame(reply) for _, _, reply in exchanges]
    requests += [frame(b"meter 3 0", 0x02)]
    responses += [frame(b"ESTATE draft has uncommitted changes", 0x82)]
    commands = [command for command, _, _ in exchanges] + [
        b"meter 3", b"m bad", b"m 5:", b"m 5:65535", b"m 5:1:2", b"m 5 1",
        b"m 281474976710656", b"mr", b"mr 14:0", b"meter reset 14 extra", b"um bad", b"um all extra",
        b"help", b"q",
    ]
    out, err = run_peer(responses, b"\n".join(commands) + b"\n", requests)
    assert b"Meter #14 attached to #3:0" in out and b"Meter #15 attached to #5:1" in out, out
    assert out.count(b"ok\n") == 2 and out.count(b"Removed 1 meter(s)") == 2 and b"Removed 0 meter(s)" in out, out
    assert b"meter <id>[:port] (m)" in out and b"unmeter <id>|all (um)" in out and b"meter reset <id> (mr)" in out, out
    assert b"ESTATE draft has uncommitted changes" in err.splitlines() and b"Disconnected" not in err, err
    assert err.count(b"Usage: meter <node_id>") == 6, err
    assert err.count(b"Usage: meter reset <meter_id>") == 3 and err.count(b"Usage: unmeter") == 2, err


def control_commands():
    # The peer accepts exactly one frame per command, including targets with spaces and colons.
    raw = frame(json.dumps(snapshot()).encode())
    name = "主控: A".encode()
    prefix = struct.pack("!H", len(name)) + name
    _, err = run_peer([raw, frame(b"ok"), frame(b"ok"), frame(b"id=42"), frame(b"ok"), frame(b"ok"), frame(b"ok")],
                      ('gain @"主控: A" 0.5\nimute @"主控: A":1 on\nmeter @"主控: A":1\n'
                       'play @"主控: A" "/tmp/my sound.wav" repeat=-1 high gain=-6dB\n'
                       'stop @"主控: A" "/tmp/my sound.wav"\nstop @"主控: A"\nq\n').encode(),
                      [frame(b"", 0x01)] + [frame(prefix + cmd, 0x03) for cmd in (
                          b"gain 0.5", b"imute 1 on", b"meter 1",
                          b"play -1 on 0.501187205 /tmp/my sound.wav",
                          b"stop-play /tmp/my sound.wav", b"stop-play")])
    assert not err, err

    exchanges = [
        (b"gain 3 0.5", b"gain 3 0.5", b"ok"),
        (b"gain #3 0", b"gain 3 0", b"ok"),
        (b"gain 3 -1.25", b"gain 3 -1.25", b"ok"),
        (b"gain 3 0dB", b"gain 3 1", b"ok"),
        (b"gain 3 20db", b"gain 3 10", b"ok"),
        (b"gain 3 -6dB", b"gain 3 0.501187205", b"ok"),
        (b"imute 2 on", b"imute 2 0 on", b"ok"),
        (b"imute #2:1 ON", b"imute 2 1 on", b"ok"),
        (b"imute 2:1 off", b"imute 2 1 off", b"ok"),
        (b"omute 1 on", b"omute 1 0 on", b"ok"),
        (b"omute #5:1 OFF", b"omute 5 1 off", b"ok"),
        (b"play 4 /tmp/a.wav", b"play 4 0 off 1 /tmp/a.wav", b"ok"),
        (b'play #4 "/tmp/my sound.wav" repeat=2 high gain=0.5', b"play 4 2 on 0.5 /tmp/my sound.wav", b"ok"),
        (b"play 4 /tmp/b.wav repeat=-1 high=off gain=0dB", b"play 4 -1 off 1 /tmp/b.wav", b"ok"),
        (b"stop 4", b"stop-play 4", b"ok"),
        (b'stop #4 "/tmp/my sound.wav"', b"stop-play 4 /tmp/my sound.wav", b"ok"),
        (b"stopplay 4", b"stop-play 4", b"ok"),
        (rb'play 4 "C:\Audio Files\demo.wav"', rb"play 4 0 off 1 C:\Audio Files\demo.wav", b"ok"),
        (rb'stop 4 "\\host\audio files\demo.wav"', rb"stop-play 4 \\host\audio files\demo.wav", b"ok"),
    ]
    requests = [frame(b"", 0x01)] + [frame(request, 0x02) for _, request, _ in exchanges]
    responses = [raw] + [frame(reply) for _, _, reply in exchanges]
    requests += [
        frame(b"gain 2 0.5", 0x02),
        frame(b"imute 1 0 on", 0x02),
        frame(b"gain 3 1", 0x02),
        frame(b"imute 2 0 on", 0x02),
        frame(b"omute 1 0 on", 0x02),
        frame(b"play 4 0 off 1 /tmp/a.wav", 0x02),
        frame(b"stop-play 4", 0x02),
    ]
    responses += [
        frame(b"ETYPE unexpected node type", 0x82),
        frame(b"EPORT Capture#1 input port 0 out of range (count=0)", 0x82),
        frame(b"unexpected"),
        frame(b"unexpected"),
        frame(b"unexpected"),
        frame(b"unexpected"),
        frame(b"unexpected"),
    ]
    commands = [command for command, _, _ in exchanges] + [
        b"gain 2 0.5", b"imute 1 on", b"gain 3 1", b"imute 2 on", b"omute 1 on",
        b"play 4 /tmp/a.wav", b"stop 4",
        b"gain", b"gain 3", b"gain 3 0.5 extra", b"gain bad 0.5", b"gain 3:0 0.5",
        b"gain 3 nan", b"gain 3 inf", b"gain 3 db", b"gain 3 1000db",
        b"imute", b"imute 2", b"imute bad on", b"imute 2: on", b"imute 2:65535 on",
        b"imute 2 maybe", b"imute 2 on extra",
        b"omute", b"omute 1", b"omute 1:0 yes", b"omute 1 off extra",
        b"play", b"play 4", b'play 4 ""', b'play 4 "/tmp/a.wav', b'play 4 "/tmp/a.wav"high',
        b"play 4 /tmp/a.wav bad", b"play 4 /tmp/a.wav high high",
        b"play 4 /tmp/a.wav gain=-1", b"play 4 /tmp/a.wav repeat=abc",
        b"stop", b"stop bad", b'stop 4 ""', b'stop 4 "/tmp/a.wav', b'stop 4 "/tmp/a.wav"extra',
        b"stop 4 /tmp/a.wav extra",
        b"help", b"q",
    ]
    out, err = run_peer(responses, b"\n".join(commands) + b"\n", requests)
    assert b"Matrix #3 gain=0.5\n" in out and b"Matrix #3 gain=0 [MUTE]\n" in out, out
    assert b"Matrix #3 gain=-1.25\n" in out and b"Matrix #3 gain=1\n" in out and b"Matrix #3 gain=10\n" in out, out
    assert b"Matrix #3 gain=0.501187\n" in out, out
    assert b"Node #2 I[0] muted\n" in out and b"Node #2 I[1] muted\n" in out and b"Node #2 I[1] unmuted\n" in out, out
    assert b"Node #1 O[0] muted\n" in out and b"Node #5 O[1] unmuted\n" in out, out
    assert b"Player #4 playing /tmp/a.wav\n" in out, out
    assert b"Player #4 playing /tmp/my sound.wav repeat=2 [HIGH] gain=0.5\n" in out, out
    assert b"Player #4 playing /tmp/b.wav repeat=loop\n" in out, out
    assert b"Player #4 stopped all voices\n" in out and b"Player #4 stopped /tmp/my sound.wav\n" in out, out
    assert b"gain <id> <value>" in out and b"imute <id>[:port] on|off" in out and b"omute <id>[:port] on|off" in out, out
    assert b"play <id> <path>" in out and b"stop <id> [path] (stopplay)" in out, out
    assert b"ETYPE unexpected node type" in err and b"EPORT Capture#1 input port 0" in err and b"Disconnected" not in err, err
    assert all(msg in err for msg in (b"Invalid gain response", b"Invalid imute response",
                                      b"Invalid omute response",
                                      b"Invalid play response", b"Invalid stop response")), err
    assert err.count(b"Usage: gain <node_id> <linear|dB>") == 9, err
    assert err.count(b"Usage: imute <node_id>[:<input_port>] on|off") == 7, err
    assert err.count(b"Usage: omute <node_id>[:<output_port>] on|off") == 4, err
    assert err.count(b"Usage: play <player_id> <path> [repeat=<n>] [high] [gain=<linear|dB>]") == 9, err
    assert err.count(b"Usage: stop <player_id> [path]") == 6, err


def routing():
    with Process(HOST, "--routing") as host, contextlib.ExitStack() as stack:
        port = host_port(host)
        result = subprocess.run([CLI, endpoint(port), "-c", "link 1 2"], capture_output=True, timeout=5)
        assert result.returncode == 1 and b"interactive session" in result.stderr
        plan = subprocess.check_output([CLI, endpoint(port), "-c", "plan"], timeout=5)
        assert b"S = silence" in plan and re.search(rb"Mixer +B\d+ B\d+ S +B\d+", plan), plan

        def session():
            cli = stack.enter_context(Process(CLI, endpoint(port)))
            cli.until(prompt(port))

            def command(line, pending=True):
                cli.send(line)
                return cli.until(f"ae:{port}*> ".encode() if pending else prompt(port))
            return command

        def read():
            return json.loads(subprocess.check_output([CLI, endpoint(port), "-c", "dump"], timeout=5))

        def routes(doc):
            return {tuple(c["to"]): (tuple(c["from"]), c["id"]) for c in doc["connections"]}

        def check_plan(plan):
            doc = read()
            assert doc["engine"]["plan"] == plan and not doc["engine"]["dirty"], doc["engine"]
            return doc

        a, b = session(), session()
        before = check_plan(1)
        nodes = {n["name"]: n["id"] for n in before["nodes"]}
        mix, mic, player = (nodes[key] for key in ("main mix", "mic", "player"))
        original = routes(before)
        assert b"Use unlink first" in a('link @player @"main mix"', False)
        assert b"Invalid input" in a(f"unlink #{mix}:3", False)
        assert b"Unknown node" in a("pause @absent on", False)
        assert b"Usage" in a("link @mic", False)
        assert b"Usage" in a("pause @master yes", False)
        assert b"No pending" in a("commit", False)

        # A new branch on a free input must preserve all existing connection IDs.
        a(f"link #{mic}:0 {mix}:2")
        assert b"Empty -> @mic:0" in a("diff")
        assert routes(check_plan(1)) == original
        assert b"Committed plan 2" in a("commit", False)
        added = routes(check_plan(2))
        assert added.pop((mix, 2))[0] == (mic, 0) and added == original
        a(f"unlink {mix}:2")
        a("commit", False)
        assert routes(check_plan(3)) == original

        # A net no-op releases the snapshot. Unrelated edges survive a two-input swap.
        a(f"link @mic {mix}:2")
        assert b"Use unlink first" in a(f"link @player {mix}:2")
        assert b"No pending" in a(f"unlink {mix}:2", False)
        a(f"unlink {mix}")
        assert b"not connected" in a(f"unlink {mix}")
        assert b"Invalid output" in a(f"link @player:99 {mix}")
        assert b"@mic:0 -> Empty" in a("diff")
        a(f"link @player {mix}")
        a(f"unlink {mix}")
        assert b"No pending" in a(f"link @mic {mix}", False)
        a("pause @master on")
        assert b"No pending" in a("pause @master off", False)
        b("pause @master on")
        a('unlink @"main mix":0')
        a(f"unlink {mix}:1")
        a('link @player @"main mix"')
        a(f"link #{mic} #{mix}:1")
        diff = a("diff")
        assert diff.count(b" -> ") == 2 and b"@mic:0 -> @player:0" in diff, diff
        assert routes(check_plan(3)) == original
        assert b"Committed plan 4" in a("commit", False)
        swapped = routes(check_plan(4))
        assert swapped[(mix, 0)][0] == (player, 0) and swapped[(mix, 1)][0] == (mic, 0)
        assert all(swapped[k] == v for k, v in original.items() if k[0] != mix)
        assert b"plan changed" in b("commit")
        assert b"pause off -> on" in b("diff")
        b("discard", False)

        # Engine-side cycle rejection rolls back the preceding disconnect.
        a(f"unlink {mix}")
        a(f"link @master {mix}")
        assert b"CYCLE" in a("commit")
        assert routes(check_plan(4)) == swapped
        assert b"@player:0 -> @master:0" in a("diff")
        a(f"unlink {mix}")
        a(f"link @mic {mix}")
        a("pause @master on")
        a("commit", False)
        paused = check_plan(5)
        assert next(n for n in paused["nodes"] if n["name"] == "master")["paused"]
        assert routes(paused)[(mix, 0)][0] == (mic, 0)
        a("pause @master off")
        a("commit", False)
        published = check_plan(6)
        assert not next(n for n in published["nodes"] if n["name"] == "master")["paused"]

        a(f"unlink {mix}")
        assert b"Usage: connect" in a("connect invalid:12345")
        assert b"@mic:0 -> Empty" in a("diff")
        assert b"Discarded" in a(f"connect {endpoint(port)}", False)
        assert b"No pending" in a("diff", False)
        a("pause @master on")
        host.send("dirty")
        host.until(b"DIRTY")
        assert b"uncommitted changes" in a("commit")
        assert b"uncommitted changes" in b("pause @master on", False)
        a("discard", False)
        dirty = read()
        assert dirty["engine"]["dirty"] and dirty["engine"]["plan"] == 6
        assert (nodes["master"], 0) not in routes(dirty)
        assert dirty["render_plan"] == published["render_plan"]
        assert b"Draft changes pending. Showing the published plan." in a("plan", False)


def network_views():
    view, status = render(snapshot(), "net", "status")
    assert b"Network not configured (no NetTx/NetRx nodes)." in view and b"Network" not in status

    spec = dict(rate=48000, channels=2, format="F32P")
    tx = dict(id=9, type="NetTx", in_plan=True, paused=False, inputs=[spec], outputs=[],
              queue=dict(capacity=960, frames=192, overflow=480),
              net_tx=dict(send_token=255, high_priority=True, listen_port=9000, session_ip="192.168.1.20",
                          codec="opus", packet_period_ms=10, packets_sent=18420, send_errors=3,
                          destinations=[dict(ip="192.168.1.11", port=9000, recv_token=0),
                                        dict(ip="192.168.1.12", port=9001, recv_token=1)]))
    pcm_tx = dict(tx, id=10, net_tx=dict(tx["net_tx"], send_token=254, codec="pcm", packet_period_ms=5))
    source = dict(session_ip="192.168.100.124", gateway_ip="192.168.200.254", send_token=3, phase="priming",
                  high=True, rate=16000, channels=1, codec="opus", target_ms=22.0, buffered_ms=15.0,
                  jitter_buffer_ms=15.0, playout_buffer_ms=0.0, clock_ppm=-1500.0, drift_ppm=-1800.0,
                  jitter_avg_ms=4.1, jitter_max_ms=11.2, overflow_drops=2, wsola_expansions=5, wsola_compressions=8,
                  concealed_packets=3, rebuffer_count=1, underrun_frames=48)
    standby = dict(session_ip="0.0.0.0", gateway_ip="0.0.0.0", send_token=4, phase="standby", rate=48000, channels=2,
                   buffered_ms=0, target_ms=8.5, drift_ppm=0, jitter_avg_ms=0, jitter_max_ms=0)
    direct = dict(standby, session_ip="192.168.100.123", gateway_ip="192.168.100.123", send_token=1,
                  phase="draining", codec="pcm")
    rx = dict(id=11, type="NetRx", in_plan=True, paused=False, inputs=[], outputs=[spec, spec],
              net_rx=dict(recv_token=0, listen_port=9000, receive_errors=5, dropped_invalid_packets=2,
                          sources=[source, standby, direct]))
    second_rx = dict(rx, id=12, net_rx=dict(recv_token=1, listen_port=9000, receive_errors=6, sources=[]))

    view, = render(dict(snapshot(), nodes=[tx]), "net")
    assert b"udp=:9000  ip=192.168.1.20" in view and b"rx_err=" not in view
    assert b"Senders (1)" in view and b"Receivers (" not in view and b"192.168.1.11" not in view
    view, = render(dict(snapshot(), nodes=[rx]), "net")
    assert view.startswith(b"Network udp=:9000\n") and b"rx_err=5" in view and b"Senders (" not in view

    doc = dict(snapshot(), nodes=[tx, pcm_tx, rx, second_rx])
    view, status, nodes, senders, receivers, tx_node, pcm_node, rx_node, help_text = render(
        doc, "net", "status", "nodes net", "nodes nettx", "nodes netrx", "node 9", "node 10", "node 11", "help")
    alerts = view.split(b"\n\n")[1]
    assert alerts.startswith(b"Alerts (5)") and alerts in status
    assert b"rx_err=6" in alerts and alerts.count(b"rx_err=") == 1
    assert b"send_err=3  ovf=10ms (480f)" in alerts and b"drop(codec/inv/src)=0/2/0" in alerts
    assert b"[0] tok=3  rebuf=1" in alerts and b"clk=-1500.0ppm" in alerts
    assert b"underrun=1ms (48f)  ovf=2" in alerts
    assert b"ip=" not in alerts and b"gw=" not in alerts and len(alerts.splitlines()) == 6, alerts
    assert b"Endpoints & Devices" not in status
    assert b"standby" not in view
    address = b"ip=192.168.100.124  gw=192.168.200.254"
    assert address in view and b"ip=192.168.100.123" in view and view.count(b"gw=") == 1, view
    assert b"opus/10ms" in view and b"pcm/5ms" in view
    assert b"16k/1ch opus" in view and b"48k/2ch pcm" in view
    assert b"[HIGH]" in view and b"jit=4.1/11.2ms" in view and b"clk=-1500.0ppm" in view
    assert view.count(b"SPEC") == 2 and b"PRIO" in view and b"F32P" not in view
    assert re.search(rb"12 +IN-PLAN +1 +48k/2ch +0\n", view), view
    assert b"Network udp=:9000  ip=192.168.1.20" in status and b"jit_p99=11.2ms" in status
    assert b"tok=255  opus  10ms" in status and b"tok=254  pcm  5ms" in status
    assert b"NetTx" in nodes and b"NetRx" in nodes and b"q: 20%  tok=255  dst=2" in nodes and b"tok=0  src=3" in nodes
    assert b"(1 draining, 1 priming)" in nodes and b"draining" in view and b"draining" in rx_node
    assert b"NetTx" in senders and b"NetRx" not in senders and b"NetRx" in receivers and b"NetTx" not in receivers
    assert b"IN-PLAN  48k/2ch F32P  tok=255  opus  10ms  [HIGH]" in tx_node and b"Destinations (2)" in tx_node
    assert b"tok=254  pcm  5ms" in pcm_node
    assert b"[##--------]  20% (192/960)" in tx_node
    assert re.search(rb"192\.168\.1\.12\s+9001\s+1", tx_node), tx_node
    assert b"Sources (3)" in rx_node and b"ip=0.0.0.0" in rx_node
    assert b"16k/1ch opus" in rx_node and b"48k/2ch pcm" in rx_node
    assert b"buf=15.0/22.0ms (jb=15.0 po=0.0)  clk=-1500.0ppm" in rx_node
    assert b"jit(p50/p99)=4.1/11.2ms  drift=-1800.0ppm  wsola(exp/cmp)=5/8" in rx_node
    assert b"rebuf=1  underrun=1ms (48f)  ovf=2  conceal=3" in rx_node
    assert address in rx_node and rx_node.count(b"gw=") == 1
    assert b"-ppm" not in rx_node and b"underrun=0" not in rx_node
    _, tx_sections = tx_node.split(b"\n\n", 1)
    check_sections(tx_sections, b"Routing", b"Tx", b"Destinations")
    _, rx_sections = rx_node.split(b"\n\n", 1)
    check_sections(rx_sections, b"Routing", b"Drops", b"Sources (3)", b"  | [1]", b"  | [2]")
    assert re.search(rb"\n\nSenders .*\n  ID  STATE", view), view
    assert re.search(rb"\n\nReceivers .*\n  ID  STATE", view), view
    # The source index stays the same as in node details when standby sources are skipped.
    sources = view.split(b"Active Sources (2)  jit=p50/p99\n", 1)[1].split(b"\n\n")
    assert len(sources) == 2
    for group, index in zip(sources, (0, 2)):
        heading, metrics = group.splitlines()
        assert heading.startswith(f"  | #11[{index}]  tok=".encode()) and b"ip=" in heading, heading
        assert metrics.startswith(b"  |         ") and b"buf=" in metrics and b"jit=" in metrics, metrics
    for report, width in ((view, 80), (nodes, 80), (rx_node, 80), (status, 105), (tx_node, 105)):
        assert max(map(len, report.splitlines())) <= width, report
    assert re.search(rb"^  net +Show network audio", help_text, re.M), help_text

    # Mixed named/unnamed senders and receivers keep pure numeric ID column and add a NAME column.
    named_doc = dict(snapshot(), nodes=[dict(tx, name="tx.main"), pcm_tx, dict(rx, name="rx.main"), second_rx])
    named_net, = render(named_doc, "net")
    tx_tbl = named_net.split(b"Senders (2)\n", 1)[1].split(b"\n\n", 1)[0].splitlines()
    rx_tbl = named_net.split(b"Receivers (2)\n", 1)[1].split(b"\n\n", 1)[0].splitlines()
    assert tx_tbl[0].split()[:3] == [b"ID", b"NAME", b"STATE"] and rx_tbl[0].split()[:3] == [b"ID", b"NAME", b"STATE"]
    assert re.match(rb"^ +9  tx\.main  IN-PLAN", tx_tbl[1]) and re.match(rb"^ +10  - +IN-PLAN", tx_tbl[2]), tx_tbl
    assert re.match(rb"^ +11  rx\.main  IN-PLAN", rx_tbl[1]) and re.match(rb"^ +12  - +IN-PLAN", rx_tbl[2]), rx_tbl
    assert b"@tx.main" not in b"\n".join(tx_tbl) and b"@rx.main" not in b"\n".join(rx_tbl)

    drift_only = dict(source, overflow_drops=0, rebuffer_count=0, underrun_frames=0, session_ip=source["gateway_ip"])
    below_threshold = dict(drift_only, send_token=8, clock_ppm=1499.9)
    rx = dict(rx, net_rx=dict(rx["net_rx"], dropped_invalid_packets=0, sources=[drift_only, below_threshold]))
    overflow_tx = dict(tx, net_tx=dict(tx["net_tx"], send_errors=0))
    status, alert_nodes = render(dict(snapshot(), nodes=[overflow_tx, rx, second_rx]), "status", "nodes alerts")
    assert b"[0] tok=3  clk=" in status and b"tok=8" not in status
    assert re.findall(rb"^ *(\d+) +Net[TR]x", alert_nodes, re.M) == [b"9", b"11"], alert_nodes

    healthy_tx = dict(tx, queue=dict(capacity=960, frames=0, overflow=0),
                      net_tx=dict(tx["net_tx"], high_priority=False, send_errors=0))
    healthy_rx = dict(rx, net_rx=dict(recv_token=0, listen_port=9000, receive_errors=0, sources=[standby]))
    healthy = dict(snapshot(), nodes=[healthy_tx, healthy_rx])
    healthy["engine"].update(dirty=False, missed_periods=0)
    view, status, tx_node, rx_node = render(healthy, "net", "status", "n 9", "n 11")
    assert all(marker not in view for marker in (b"rx_err=", b"Active Sources", b"Standby Sources"))
    assert re.search(rb"\[----------\]   0% +18\.4k +-", view), view
    assert all(marker not in status for marker in (b"Alerts", b"send_err="))
    assert b"[HIGH]" not in tx_node
    assert b"Drops" not in rx_node
    assert b"ovf=" not in tx_node and b"err=" not in tx_node
    # A partial report should only show metrics actually present in the snapshot.
    sparse = dict(send_token=7, session_ip="10.0.0.5", phase="playing", jitter_max_ms=4.5)
    healthy_rx["net_rx"]["sources"] = [sparse]
    net, rx_node = render(healthy, "net", "n 11")
    for report in (net, rx_node):
        assert b"jit_p99=4.5ms" in report and b"ip=10.0.0.5" in report
        assert not any(key in report for key in (b"clk=", b"buf=", b"drift=", b"-ms", b"-ppm"))


def network_loopback():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as second:
        first.bind(("127.0.0.1", 0))
        second.bind(("127.0.0.1", 0))
        send_port, receive_port = first.getsockname()[1], second.getsockname()[1]
    with Process(HOST, "--network", str(send_port), str(receive_port)) as host:
        log = host.until(b"READY")
        send_diag, receive_diag = re.findall(rb"PORT=(\d+)", log)
        tx_id, rx_id = re.search(rb"TX_NODE=(\d+) RX_NODE=(\d+)", log).groups()
        for port, node_id, node_marker in ((send_diag, tx_id, b"Destinations (1)"),
                                           (receive_diag, rx_id, b"Sources (1)")):
            result = subprocess.run([CLI, endpoint(port.decode())],
                input=b"status\nnet\nnodes net\nnode " + node_id + b"\nq\n",
                capture_output=True, timeout=8)
            out = result.stdout
            assert result.returncode == 0 and not result.stderr, result
            udp = send_port if port == send_diag else receive_port
            assert f"udp=:{udp}".encode() in out and node_marker in out, out
            if port == send_diag:
                assert b"ip=127.0.0.2" in out and b"tok=9" in out and b"rx_err=" not in out, out
            else:
                assert b"ip=127.0.0.2  gw=127.0.0.1" in out and b"tok=7" in out, out
                assert b"(jb=" in out and b" po=" in out and b"Network udp=:" + str(udp).encode() + b"  ip=" not in out, out
        host.finish()


def network():
    network_views()
    network_loopback()


def devices():
    heading = rb"DIRECTION +DEVICE +SELECTOR"
    unavailable = b"Hardware audio enumeration is unavailable in this build"
    for flags in ([], ["--rich"]):
        stdout, stderr = run_peer([frame(json.dumps(snapshot()).encode())],
                                  b"dc\nhelp\ndev extra\ndevices\ndev\nwatch 100 dev\nq\n", before_port=flags)
        out = SGR.sub(b"", stdout)
        intro, help_text, _, full, short, watched, _ = out.split(b"ae> ")
        assert b"Disconnected." in intro and b"Audio Engine Diagnostics" not in intro
        assert b"devices (dev)" in help_text
        check_sections(help_text.rsplit(b"\n\n", 1)[0],
                       b"Session", b"Inspect", b"Control", b"Graph edits", b"Meters", b"Shell")
        assert b"Unexpected arguments for dev" in stderr and b"not connected" not in stderr
        if unavailable in stderr:
            assert stderr.count(unavailable) == 3 and b"Watching" not in watched
            continue
        assert (b"\x1b[2;1mDIRECTION" in stdout) == bool(flags)
        watch_heading, watch_rule, watch_page = watched.split(b"\n", 2)
        assert b"Watching  dev  every 100 ms  #1" in watch_heading, watched
        assert watch_rule == (("─" if flags else "-") * 105).encode("utf-8"), watch_rule
        for page in (full, short, watch_page):
            header, *rows = page.split(b"\n\n", 1)[0].splitlines()
            assert re.fullmatch(heading, header) and rows, page
            if flags:
                assert "─".encode("utf-8") in rows[0], rows
                rows = rows[1:]
            if rows == [b"No hardware audio devices found."]:
                continue
            device = header.index(b"DEVICE")
            selector = header.index(b"SELECTOR")
            for row in rows:
                assert row[:device].strip() in (b"Capture", b"Playback", b"Capture / Playback"), row
                assert row[device:selector].strip() and row[selector:].strip(), row


if __name__ == "__main__":
    CASE, CLI, HOST = sys.argv[1:]
    {"dsp": dsp, "live": live, "views": views, "protocol": protocol, "terminal": terminal_modes, "network": network, "devices": devices,
     "meter": meter_commands, "control": control_commands, "routing": routing}[CASE]()
