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


CASE, CLI, HOST = sys.argv[1:]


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
    match = re.search(rb"diag server listening on 127\.0\.0\.1:(\d+)", log)
    assert match, log
    return int(match[1])


def prompt(port):
    return f"ae:{port}> ".encode()


def live():
    for invalid in ("0", "70000", "example.com", "-1", "123x"):
        result = subprocess.run([CLI, invalid], capture_output=True, timeout=5)
        assert result.returncode == 1 and b"Usage:" in result.stderr, result
    with tempfile.TemporaryDirectory() as directory, contextlib.ExitStack() as stack:
        path = pathlib.Path(directory)
        original = path / "original.json"
        first = stack.enter_context(Process(HOST, str(original)))
        port = host_port(first)
        original_bytes = original.read_bytes()
        cli = stack.enter_context(Process(CLI, str(port)))
        assert b"Engine  [READY]" in cli.until(prompt(port))
        cli.send("ls MATRIX")
        report = cli.until(prompt(port))
        assert b"Matrix" in report and b"Mixer" not in report and b"gain=0.50" in report, report
        for empty_path in ('""', "''"):
            cli.send(f"dump {empty_path}")
            report = cli.until(prompt(port))
            assert b"Usage: dump [file_path]" in report and original_bytes not in report, report
        saved = path / "snapshot with spaces.json"
        cli.send(f'dump "{saved}"')
        assert b"Wrote" in cli.until(prompt(port))
        assert saved.read_bytes() == original_bytes
        first.send("change")
        first.until(b"CHANGED")
        cli.send("ls matrix")
        assert b"gain=0.25" in cli.until(prompt(port))
        first.finish()
        cli.send("st")
        assert b"Disconnected" in cli.until(b"ae> ")
        cli.send("graph")
        assert b"not connected" in cli.until(b"ae> ")
        cli.send("c 70000")
        assert b"Usage: connect <port>" in cli.until(b"ae> ")
        second = stack.enter_context(Process(HOST, str(path / "other.json")))
        port = host_port(second)
        cli.send(f"c {port}")
        assert b"Engine  [READY]" in cli.until(prompt(port))
        cli.send("g")
        report = cli.until(prompt(port))
        assert b"Plan Order" in report and b"Off-Plan Nodes" not in report, report
        cli.send("dc")
        cli.until(b"ae> ")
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


def run_peer(responses, commands):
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
                    for response in responses:
                        assert recv_exact(connection, 8) == b"AE\x01\x01\0\0\0\0"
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
            result = subprocess.run([CLI, str(port)], input=commands, capture_output=True, timeout=12)
        finally:
            finished.set()
            thread.join(timeout=11)
        assert not thread.is_alive() and not error, error
    assert result.returncode == 0, result
    return result.stdout, result.stderr


def snapshot():
    return dict(version=1, engine=dict(state="Running", period_ms=10, plan=4, tick=12840,
                                       tick_us=142, missed_periods=2, dirty=True),
                nodes=[], connections=[], backends=[], plan_order=[])


def views():
    doc = snapshot()
    spec = dict(rate=44100, channels=2, format="F32P")
    convert = dict(rate=11025, channels=2, format="S16LE")

    def node(id, type, inputs, outputs, paused=False, in_plan=True, **fields):
        return dict(id=id, type=type, inputs=inputs, outputs=outputs, paused=paused,
                    in_plan=in_plan, **fields)

    def route(id, src, dst, in_plan=True):
        return dict(id=id, **{"from": src, "to": dst}, in_plan=in_plan)

    def slot(high=False, muted=False, suppressed=False):
        return dict(high=high, muted=muted, suppressed=suppressed)

    idle = dict(online=False, high=False, frames=None)
    idle_voice = dict(phase="idle", file=None, high=False, gain=None)
    doc["nodes"] = [
        node(1, "Capture", [], [spec], paused=True, in_plan=False,
             queue=dict(capacity=1920, frames=960, underrun=480),
             device_status=dict(state="waiting", error="DEVLOST", device="Mic\x1b\u4f60")),
        node(3, "Mixer", [spec] * 3, [spec],
             slots=[slot(suppressed=True), slot(high=True), slot(muted=True)]),
        node(4, "Matrix", [spec], [spec], gain=0.5),
        node(5, "Player", [], [spec, spec], paused=True,
             player=dict(capacity=1920, slots=[dict(online=True, high=True, frames=1152)] + [idle] * 8),
             player_status=dict(online=True, gain=1, voices=[dict(phase="playing", file="alarm.wav", high=True,
                                                                  gain=0.8)] + [idle_voice] * 8)),
        node(6, "Playback", [spec], [], queue=dict(capacity=1920, frames=None, overflow=256)),
        node(7, "Playback", [spec], [], paused=True, in_plan=False),
        node(10, "Convert", [spec], [convert], in_plan=False),
    ]
    doc["plan_order"] = [5, 3, 4, 9, 6]
    doc["connections"] = [route(1, [1, 0], [3, 0], False), route(2, [5, 1], [3, 1]), route(3, [5, 0], [3, 2]),
                          route(4, [3, 0], [4, 0]), route(5, [4, 0], [6, 0]), route(6, [3, 0], [7, 0], False)]
    doc["backends"] = [dict(node=6, type="WasapiPlayback", state="Running", active=True,
                            **{"async": True}, device=spec, max_frames=480, fir=True, channel_map=True,
                            drift_ppm=-8.1, error="IOFAILED", operation="GetBuffer", hresult=0xABCD),
                       dict(node=None, type="WavCapture", state="Stopped", active=True, device=spec,
                            max_frames=441, fir=True, file="intro.wav", error="EOS")]
    raw = json.dumps(doc, ensure_ascii=False).encode("utf-8") + b"\n"
    commands = b"st\nls\nn 3\nn 5\nn 6\nb\ng\nexit\n"
    out, err = run_peer([frame(raw)] * 8, commands)
    assert not err, err
    out.decode("ascii")
    assert b"\x1b" not in out
    for marker in (b"[DIRTY]", b"Alerts (", b"missed periods=2", b"u:480f", b"o:256f",
                   b"Mic\\x1B\\xE4\\xBD\\xA0", b"[#####-----] 50%", b"[----------]  -%",
                   b"waiting (DEVLOST)", b"44.1k/2ch F32P -> 11.025k/2ch S16LE", b"rate+fmt",
                   b"[HIGH]", b"[MUTE]", b"[SUPP]", b"gain=0.50", b"[PAUSE*]", b"OFF-PLAN",
                   b"1152/1920", b"alarm.wav", b"8 idle slots omitted", b"FIR,MAP", b"drift=-8.1ppm",
                   b"operation=GetBuffer", b"hresult=0x0000ABCD", b"intro.wav (det.)",
                   b"Pending remove (in plan until commit): #9", b"Off-Plan Nodes (3)",
                   b"from PAUSE*", b"to PAUSED"):
        assert marker in out, (marker, out)
    assert re.search(rb"#1:0 Capture +#3:0 Mixer +44\.1k/2ch F32P +no +SUPP from PAUSED\r?$", out, re.M), out
    heading = next(line for line in out.splitlines() if b"TYPE" in line and b"PORTS" in line)
    row = next(line for line in out.splitlines() if b"Convert" in line and b"rate+fmt" in line)
    # The prompt shares the first row. Discard it before comparing column offsets.
    heading = heading.split(b"> ")[-1]
    assert heading.index(b"TYPE") == row.index(b"Convert"), (heading, row)
    assert heading.index(b"ID") + 2 == row.index(b"10") + 2, (heading, row)
    dumped, err = run_peer([frame(raw), frame(raw)], b"dump\n")
    assert raw in dumped and not err, (dumped, err)
    empty = frame(json.dumps(snapshot()).encode())
    out, err = run_peer([empty] * 3, b"status\ngraph\n")
    assert b"Endpoints & Devices\n  (none)\n" in out and b"Off-Plan Nodes" not in out and not err, (out, err)


def protocol():
    def stall_body(connection, finished):
        time.sleep(3)
        connection.sendall(frame(b"stall")[:8])
        assert finished.wait(4.5), "Response body reset the request deadline"

    raw = json.dumps(snapshot()).encode()
    out, err = run_peer([frame(raw), frame(b"ESTATE diagnostic unavailable\x1b", 0x82), frame(raw),
                         frame(b"{"), frame(b'{"version":2}'), frame(raw)],
                        b"st\nst\nst\nst\nst\nq\n")
    assert b"ESTATE diagnostic unavailable\\x1B" in err and b"Disconnected" not in err, err
    assert b"Invalid diagnostics JSON" in err and b"Unsupported diagnostics schema version" in err, err
    assert out.count(b"[RUNNING]") == 3, out
    for response in (b"XX\x01\x81\x00\x00\x00\x00", b"AE\x01\x02\x00\x00\x00\x00",
                     frame(b"truncated")[:-3],
                     struct.pack("!2sBBI", b"AE", 1, 0x81, 16 * 1024 * 1024 + 1), stall_body):
        out, err = run_peer([frame(raw), response], b"st\nq\n")
        assert b"Disconnected" in err and out.endswith(b"ae> "), (out, err)
        if response is stall_body:
            assert b"timed out" in err, err


{"live": live, "views": views, "protocol": protocol}[CASE]()
