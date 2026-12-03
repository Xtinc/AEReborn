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
        node(2, "NetRx", [], [spec, spec], net_rx=dict(recv_token=0, listen_port=12345, sources=[])),
        node(3, "Mixer", [spec] * 3, [spec],
             slots=[slot(suppressed=True), slot(high=True), slot(muted=True)]),
        node(4, "Matrix", [spec], [spec], gain=0.5),
        node(5, "Player", [], [spec, spec], paused=True,
             player=dict(capacity=1920, slots=[dict(online=True, high=True, frames=1152)] + [idle] * 8),
             player_status=dict(online=True, gain=1, voices=[dict(phase="playing", file="alarm.wav", high=True,
                                                                  gain=0.8)] + [idle_voice] * 8)),
        node(6, "Playback", [spec], [], queue=dict(capacity=1920, frames=None, overflow=256)),
        node(7, "Playback", [spec], [], paused=True, in_plan=False),
        node(8, "NetTx", [spec], [], net_tx=dict(send_token=255, packet_period_ms=5),
             queue=dict(capacity=1920, frames=240)),
        node(10, "Convert", [spec], [convert], in_plan=False),
    ]
    doc["plan_order"] = [5, 3, 4, 9, 6, 2, 8]
    doc["connections"] = [route(1, [1, 0], [3, 0], False), route(2, [5, 1], [3, 1]), route(3, [5, 0], [3, 2]),
                          route(4, [3, 0], [4, 0]), route(5, [4, 0], [6, 0]), route(6, [3, 0], [7, 0], False),
                          route(7, [2, 1], [8, 0])]
    doc["backends"] = [dict(node=6, type="WasapiPlayback", state="Running", active=True,
                            **{"async": True}, device=spec, max_frames=480, fir=True, channel_map=True,
                            drift_ppm=-8.1, error="IOFAILED", operation="GetBuffer", hresult=0xABCD),
                       dict(node=None, type="WavCapture", state="Stopped", active=True, device=spec,
                            max_frames=441, fir=True, file="intro.wav", error="EOS")]
    raw = json.dumps(doc, ensure_ascii=False).encode("utf-8") + b"\n"
    commands = b"st\nls\nn 3\nn 5\nn 6\nn 2\nn 8\nb\ng\nexit\n"
    out, err = run_peer([frame(raw)] * 10, commands)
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
    assert b"Node #2  NetRx  [RUN]  tok=0" in out and b"Node #8  NetTx  [RUN]  tok=255" in out, out
    assert b"out[0] 44.1k/2ch F32P  (unconnected)  (normal)" in out, out
    assert b"out[1] 44.1k/2ch F32P  -> #8:0 NetTx  (high priority)" in out, out
    assert b"#2:1 NetRx" in out and b"Sources (0)" in out, out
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


def network_views():
    def render(doc, *commands):
        raw = frame(json.dumps(doc).encode())
        requests = 1 + sum(command != "help" for command in commands)
        out, err = run_peer([raw] * requests, ("\n".join(commands) + "\nq\n").encode())
        assert not err, err
        return re.split(rb"ae:\d+> ", out)[1:-1]

    view, status = render(snapshot(), "net", "status")
    assert b"Network not configured (no NetTx/NetRx nodes)." in view and b"Network (" not in status

    spec = dict(rate=48000, channels=2, format="F32P")
    tx = dict(id=9, type="NetTx", in_plan=True, paused=False, inputs=[spec], outputs=[],
              queue=dict(capacity=960, frames=192, overflow=480),
              net_tx=dict(send_token=255, high_priority=True, listen_port=9000, session_ip="192.168.1.20",
                          packet_period_ms=5, packets_sent=18420, send_errors=3,
                          destinations=[dict(ip="192.168.1.11", port=9000, recv_token=0),
                                        dict(ip="192.168.1.12", port=9001, recv_token=1)]))
    source = dict(session_ip="192.168.100.124", gateway_ip="10.0.0.1", send_token=3, phase="priming",
                  high=True, muted=True, rate=16000, channels=1, target_ms=22.0, buffered_ms=15.0,
                  jitter_buffer_ms=15.0, playout_buffer_ms=0.0, drift_ppm=-1500.0,
                  jitter_avg_ms=4.1, jitter_max_ms=11.2, rx_packets=316, lost_packets=4,
                  ooo_packets=2, late_packets=1, duplicate_packets=1, dropped_packets=2)
    standby = dict(session_ip="0.0.0.0", gateway_ip="0.0.0.0", send_token=4, phase="standby", rate=48000, channels=2,
                   buffered_ms=0, target_ms=8.5, drift_ppm=0, jitter_avg_ms=0, jitter_max_ms=0,
                   rx_packets=3, lost_packets=0)
    rx = dict(id=11, type="NetRx", in_plan=True, paused=False, inputs=[], outputs=[spec, spec],
              net_rx=dict(recv_token=0, listen_port=9000, receive_errors=5, dropped_invalid_packets=2,
                          mute_rules=[dict(session_ip="", gateway_ip="10.0.0.1", send_token=3)],
                          sources=[source, standby]))
    second_rx = dict(rx, id=12, net_rx=dict(recv_token=1, listen_port=9000, receive_errors=6, sources=[]))

    view, = render(dict(snapshot(), nodes=[tx]), "nt")
    assert b"udp=:9000  session_ip=192.168.1.20" in view and b"rx_err=" not in view
    assert b"Senders (1)" in view and b"Receivers (" not in view and b"192.168.1.11" not in view
    view, = render(dict(snapshot(), nodes=[rx]), "net")
    assert b"udp=:9000  rx_err=5" in view and b"session_ip=" not in view and b"Senders (" not in view

    doc = dict(snapshot(), nodes=[tx, rx, second_rx])
    view, status, nodes, senders, receivers, tx_node, rx_node, help_text = render(
        doc, "net", "status", "nodes net", "nodes nettx", "nodes netrx", "node 9", "node 11", "help")
    assert b"rx_err=6" in view and view.count(b"rx_err=") == 1
    assert b"Active Sources (1)" in view and b"Standby Sources (1)" in view
    assert b"session=192.168.100.124  gw=10.0.0.1" in view and b"session=0.0.0.0  gw=0.0.0.0" in view
    assert b"[HIGH, MUTE]" in view and b"jb=15.0ms  playout=0.0ms" in view and b"loss=1.25%" in view
    assert b"rx=316  lost=4  ooo=2  late=1  dup=1  drop=2" in view
    assert status.count(b"socket_rx_errors=") == 1 and b"socket_rx_errors=6" in status
    assert b"send_errors=3  overflow=480f" in status and b"drop(codec/inv/src)=0/2/0" in status
    assert b"tok=3 (192.168.100.124 / 10.0.0.1)" in status and b"drift=-1500.0ppm" in status
    assert b"tx=1, rx=2, 1 active sources" in status and b"worst_loss=1.25%" in status
    assert b"NetTx" in nodes and b"NetRx" in nodes and b"tok=255 5ms" in nodes and b"tok=0 | src:2" in nodes
    assert b"NetTx" in senders and b"NetRx" not in senders and b"NetRx" in receivers and b"NetTx" not in receivers
    assert b"[RUN]  tok=255  5ms  [HIGH]" in tx_node and b"Destinations (2)" in tx_node
    assert re.search(rb"192\.168\.1\.12\s+9001\s+1", tx_node), tx_node
    assert b"Mute Rules (1)" in rx_node and re.search(rb"\*\s+10\.0\.0\.1\s+3", rx_node), rx_node
    assert b"Sources (2)" in rx_node and b"192.168.100.124" not in rx_node
    assert b"net (nt)" in help_text
    assert max(len(line) for report in (view, status, nodes, tx_node, rx_node) for line in report.splitlines()) <= 105

    drift_only = dict(source, lost_packets=0, dropped_packets=0, session_ip="10.0.0.1")
    below_threshold = dict(drift_only, send_token=8, drift_ppm=1499.9)
    rx = dict(rx, net_rx=dict(rx["net_rx"], sources=[drift_only, below_threshold]))
    status, = render(dict(snapshot(), nodes=[rx]), "status")
    assert b"tok=3 (10.0.0.1)" in status and b"tok=8" not in status


def network_loopback():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as second:
        first.bind(("127.0.0.1", 0))
        second.bind(("127.0.0.1", 0))
        send_port, receive_port = first.getsockname()[1], second.getsockname()[1]
    with Process(HOST, "--network", str(send_port), str(receive_port)) as host:
        log = host.until(b"READY")
        send_diag, receive_diag = re.findall(rb"diag server listening on 127\.0\.0\.1:(\d+)", log)
        tx_id, rx_id = re.search(rb"TX_NODE=(\d+) RX_NODE=(\d+)", log).groups()
        for port, node_id, command, node_marker in ((send_diag, tx_id, b"net", b"Destinations (1)"),
                                                    (receive_diag, rx_id, b"nt", b"Mute Rules (1)")):
            result = subprocess.run([CLI, port.decode()],
                input=b"status\n" + command + b"\nnodes net\nnode " + node_id + b"\nq\n",
                capture_output=True, timeout=8)
            out = result.stdout
            assert result.returncode == 0 and not result.stderr, result
            udp = send_port if port == send_diag else receive_port
            assert f"udp=:{udp}".encode() in out and node_marker in out, out
            if port == send_diag:
                assert b"session_ip=127.0.0.2" in out and b"tok=9" in out and b"rx_err=" not in out, out
            else:
                assert b"session=127.0.0.2  gw=127.0.0.1" in out and b"tok=7" in out, out
                assert b"jb=" in out and b"playout=" in out and b"session_ip=" not in out, out
        host.finish()


def network():
    network_views()
    network_loopback()


def devices():
    heading = rb"DIRECTION +DEVICE +SELECTOR"
    unavailable = b"Hardware audio enumeration is unavailable in this build"
    statuses = []
    for command in ("devices", "dev"):
        result = subprocess.run([CLI, command], capture_output=True, timeout=5)
        statuses.append(result.returncode)
        if result.returncode == 0:
            header, *rows = result.stdout.splitlines()
            assert re.fullmatch(heading, header) and rows and not result.stderr, result
            if rows != [b"No hardware audio devices found."]:
                device_column = header.index(b"DEVICE")
                selector_column = header.index(b"SELECTOR")
                for row in rows:
                    assert row[:device_column].strip() in (b"Capture", b"Playback", b"Capture / Playback"), row
                    assert row[device_column:selector_column].strip() and row[selector_column:].strip(), row
        else:
            assert result.returncode == 1 and not result.stdout and unavailable in result.stderr, result
        assert b"ae> " not in result.stdout, result
    assert statuses[0] == statuses[1], statuses

    shell = subprocess.run([CLI], input=b"help\ndev extra\ndevices\ndev\nq\n", capture_output=True, timeout=5)
    assert shell.returncode == 0 and b"devices (dev)" in shell.stdout, shell
    assert b"Unexpected arguments for dev" in shell.stderr and b"not connected" not in shell.stderr, shell
    if statuses[0] == 0:
        assert len(re.findall(heading, shell.stdout)) == 2, shell
    else:
        assert shell.stderr.count(unavailable) == 2, shell


{"live": live, "views": views, "protocol": protocol, "network": network, "devices": devices}[CASE]()
