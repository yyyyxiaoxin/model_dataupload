"""Capture the same button-selected IMU session on USB and compare it with its cloud export."""

import argparse
from collections import Counter, deque
from contextlib import ExitStack
import csv
from dataclasses import dataclass, field
from io import StringIO
import json
import os
from pathlib import Path
from queue import Empty, SimpleQueue
import re
from statistics import median
from struct import Struct
import sys
from threading import Event, Thread
import time
from urllib.parse import urlencode
from urllib.request import Request, urlopen


HANDS = ("left", "right")
AXES = tuple(f"ch{channel}_{axis}" for channel in range(11)
             for axis in ("ax", "ay", "az", "gx", "gy", "gz")) + (
    "ch10_mx", "ch10_my", "ch10_mz",
)
FRAME_FIELDS = ("source_us", "aligned_us", "scheduled_us", "sync_valid", "valid_mask", "mag_mask")
CSV_FIELDS = ("session", "hand", "sequence", *FRAME_FIELDS,
              "serial_dropped", "host_read_monotonic_ns", *AXES)
MARKERS = {
    "CAPTURE_START": ("left_start_us",),
    "CAPTURE_STOP": ("left_stop_us",),
    "CAPTURE_TAIL": ("left_first_seq", "left_last_seq", "right_first_seq", "right_last_seq"),
    "SERVER_STOP_ACK": ("left_stop_us", "ack_rx_us", "server_stop_rx_us"),
    "SERVER_CAPTURE_ACK": ("ack_rx_us", "status"),
}
SESSION_ID = re.compile(r"[0-9a-f]{16}\Z")
ROLLING_FRAMES = 6000  # Two minutes of 50 Hz frames per hand.
USB_DRAIN_NS = 2_000_000_000
TAIL_TIMEOUT_NS = 15_000_000_000
SERVER_EXPORT = "https://yeyouzzz.cn/imu/validate/export.csv"
SERVER_SESSION = "https://yeyouzzz.cn/imu/validate/session"
GIM1_HEADER = Struct("<4sBBBBHH")
GIM1_FRAME = Struct("<IqqqHHHH69h")


@dataclass(frozen=True)
class Frame:
    sequence: int
    fields: tuple[int, ...]
    serial_dropped: int
    read_ns: int
    axes: tuple[int, ...]


@dataclass
class Session:
    events: dict = field(default_factory=dict)
    status: str | None = None
    diagnostics: dict = field(default_factory=dict)
    directory: Path | None = None


class Capture:
    def __init__(self, output):
        self.output = output
        self.frames = {hand: deque(maxlen=ROLLING_FRAMES) for hand in HANDS}
        self.pending = {hand: None for hand in HANDS}
        self.sessions = {}
        self.active = set()
        self.errors = Counter()

    def line(self, hand, line, read_ns):
        if line.startswith("[DATA]"):
            if self.pending[hand] is not None:
                self.errors[f"{hand}_data_without_meta"] += 1
            self.pending[hand] = None
            parts = line[6:].split(",")
            try:
                if len(parts) != 2 + len(AXES) or parts[1] != hand:
                    raise ValueError
                timestamp = int(parts[0])
                axes = tuple(map(int, parts[2:]))
                if timestamp < 0 or any(value < -32768 or value > 32767 for value in axes):
                    raise ValueError
                self.pending[hand] = timestamp, axes
            except ValueError:
                self.errors[f"{hand}_invalid_data"] += 1
        elif line.startswith("[FRAME_META]"):
            self.frame_meta(hand, line[12:], read_ns)
        elif hand == "left" and line.startswith("["):
            marker, close, payload = line[1:].partition("]")
            if close and marker in MARKERS:
                self.marker(marker, payload, read_ns)
        self.tick(read_ns)

    def frame_meta(self, hand, payload, read_ns):
        pending = self.pending[hand]
        self.pending[hand] = None
        parts = payload.split(",")
        try:
            if len(parts) < 9 or parts[0] != hand:
                raise ValueError
            seq, source, aligned, scheduled, synced, mask, mag, dropped = map(int, parts[1:9])
            if pending is None or pending[0] != scheduled // 1000:
                self.errors[f"{hand}_meta_without_matching_data"] += 1
                return
            if not (0 <= seq <= 0xFFFFFFFF and scheduled >= 0 and synced in (0, 1)
                    and 0 <= mask <= 0x7FF and mag in (0, 1) and dropped >= 0):
                raise ValueError
        except ValueError:
            self.errors[f"{hand}_invalid_meta"] += 1
            return
        fields = (source, aligned, scheduled, synced, mask, mag << 10)
        self.frames[hand].append(Frame(seq, fields, dropped, read_ns, pending[1]))

    def marker(self, marker, payload, read_ns):
        sid, *values = payload.split(",")
        keys = MARKERS[marker]
        try:
            if not SESSION_ID.fullmatch(sid) or len(values) != len(keys):
                raise ValueError
            event = {key: (value if key == "status" else int(value))
                     for key, value in zip(keys, values)}
            if any(not value for value in values) or any(
                isinstance(value, int) and value < 0 for value in event.values()
            ):
                raise ValueError
            if marker == "CAPTURE_TAIL":
                for hand in HANDS:
                    first, last = event[f"{hand}_first_seq"], event[f"{hand}_last_seq"]
                    if not 0 <= first <= last <= 0xFFFFFFFF or last - first >= ROLLING_FRAMES:
                        raise ValueError
        except ValueError:
            self.errors[f"invalid_{marker.lower()}"] += 1
            return

        event["host_read_monotonic_ns"] = read_ns
        session = self.sessions.setdefault(sid, Session())
        if marker in session.events:
            if any(session.events[marker][key] != event[key] for key in keys):
                self.errors[f"conflicting_{marker.lower()}"] += 1
            return
        session.events[marker] = event
        if marker == "CAPTURE_TAIL" or (session.status is None and marker in ("CAPTURE_START", "CAPTURE_STOP")):
            self.active.add(sid)
        if session.directory is not None:
            self.save_summary(sid, session)
        print(f"{sid} {marker} " + " ".join(f"{key}={event[key]}" for key in keys), flush=True)

    def tick(self, now_ns, closing=False):
        for sid in list(self.active):
            session = self.sessions[sid]
            tail = session.events.get("CAPTURE_TAIL")
            stop = session.events.get("CAPTURE_STOP")
            if tail:
                last_seen = all(tail[f"{hand}_last_seq"] == 0 or (
                    self.frames[hand] and self.frames[hand][-1].sequence >= tail[f"{hand}_last_seq"]
                ) for hand in HANDS)
                if closing or last_seen or now_ns - tail["host_read_monotonic_ns"] >= USB_DRAIN_NS:
                    self.save_frames(sid, session, tail)
                    self.active.remove(sid)
            elif closing or (stop and now_ns - stop["host_read_monotonic_ns"] >= TAIL_TIMEOUT_NS):
                session.status = "unsealed"
                self.save_summary(sid, session)
                self.active.remove(sid)
                print(f"{sid} local unsealed: CAPTURE_TAIL missing", flush=True)

    def directory(self, sid, session):
        if session.directory is None:
            self.output.mkdir(parents=True, exist_ok=True)
            path = self.output / sid
            path.mkdir()  # Existing captures must never be overwritten.
            session.directory = path
        return session.directory

    def save_frames(self, sid, session, tail):
        path = self.directory(sid, session)
        diagnostics = {}
        slots = {}
        aligned_times = {}
        with (path / "local.csv.tmp").open("x", encoding="utf-8", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(CSV_FIELDS)
            for hand in HANDS:
                first, last = tail[f"{hand}_first_seq"], tail[f"{hand}_last_seq"]
                expected = set(range(first, last + 1)) if first or last else set()
                rows = sorted((frame for frame in self.frames[hand] if frame.sequence in expected),
                              key=lambda frame: frame.sequence)
                seen = Counter(frame.sequence for frame in rows)
                aligned_times[hand] = {frame.fields[2]: frame.fields[1] for frame in rows}
                slots[hand] = set(aligned_times[hand])
                off_grid = [frame.sequence for frame in rows if frame.fields[2] % 20000]
                broken_intervals = [
                    [first.sequence, second.sequence, second.fields[2] - first.fields[2]]
                    for first, second in zip(rows, rows[1:])
                    if second.fields[2] - first.fields[2] != 20000
                ]
                diagnostics[hand] = {
                    "expected": len(expected), "rows": len(rows),
                    "missing_sequences": sorted(expected - seen.keys()),
                    "duplicate_sequences": sorted(seq for seq, count in seen.items() if count > 1),
                    "duplicate_scheduled_us": len(rows) - len(slots[hand]),
                    "off_grid_sequences": off_grid,
                    "scheduled_intervals_not_20ms": broken_intervals,
                }
                for frame in rows:
                    writer.writerow((sid, hand, frame.sequence, *frame.fields,
                                     frame.serial_dropped, frame.read_ns, *frame.axes))
        (path / "local.csv.tmp").replace(path / "local.csv")
        paired = slots["left"] & slots["right"]
        skew = [abs(aligned_times["left"][slot] - aligned_times["right"][slot]) for slot in paired]
        session.status = "complete" if paired and all(
            item["expected"] and not item["missing_sequences"] and not item["duplicate_sequences"]
            and not item["duplicate_scheduled_us"] and not item["off_grid_sequences"]
            and not item["scheduled_intervals_not_20ms"] for item in diagnostics.values()
        ) else "incomplete"
        session.diagnostics = {
            "hands": diagnostics,
            "paired_scheduled_slots": len(paired),
            "paired_abs_aligned_timestamp_skew_median_us": median(skew) if skew else None,
            "paired_abs_aligned_timestamp_skew_max_us": max(skew) if skew else None,
            "unmatched_scheduled_slots": {
                "left": sorted(slots["left"] - slots["right"]),
                "right": sorted(slots["right"] - slots["left"]),
            },
        }
        self.save_summary(sid, session)
        print(f"{sid} local {session.status}: "
              + ", ".join(f"{hand} {diagnostics[hand]['rows']}/{diagnostics[hand]['expected']}" for hand in HANDS)
              + f", {session.diagnostics['paired_scheduled_slots']} aligned slots, {path}", flush=True)

    def save_summary(self, sid, session):
        path = self.directory(sid, session)
        summary = {
            "session": sid, "local_status": session.status, "events": session.events,
            "coverage": session.diagnostics, "stream_errors_since_open": dict(self.errors),
        }
        stop = session.events.get("CAPTURE_STOP")
        stop_ack = session.events.get("SERVER_STOP_ACK")
        final_ack = session.events.get("SERVER_CAPTURE_ACK")
        if stop_ack and (not stop or stop["left_stop_us"] == stop_ack["left_stop_us"]):
            elapsed = stop_ack["ack_rx_us"] - stop_ack["left_stop_us"]
            if elapsed >= 0:
                summary["stop_to_server_receipt_ack_us"] = elapsed
        if stop and final_ack and final_ack["ack_rx_us"] >= stop["left_stop_us"]:
            summary["stop_to_final_server_ack_us"] = final_ack["ack_rx_us"] - stop["left_stop_us"]
        temporary = path / "session.json.tmp"
        temporary.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
        temporary.replace(path / "session.json")


def read_uart(hand, port, inbox, stopping):
    pending = bytearray()
    oversized = False
    try:
        while not stopping.is_set():
            block = port.read(max(port.in_waiting, 1))
            read_ns = time.monotonic_ns()
            parts = block.split(b"\n")
            for piece in parts[:-1]:
                if not oversized and len(pending) + len(piece) <= 4096:
                    pending.extend(piece)
                    inbox.put((hand, pending.decode("utf-8", errors="replace").rstrip("\r"), read_ns))
                pending.clear()
                oversized = False
            pending.extend(parts[-1])
            if len(pending) > 4096:
                pending.clear()
                oversized = True
    except OSError as exc:
        if not stopping.is_set():
            inbox.put(exc)


def live(args):
    import serial

    capture = Capture(args.output)
    inbox = SimpleQueue()
    stopping = Event()
    threads = []
    with ExitStack() as resources:
        for hand in HANDS:
            port = serial.Serial(baudrate=args.baud, timeout=0.1)
            port.dtr = False
            port.rts = False
            port.port = getattr(args, hand)
            port.open()
            resources.callback(port.close)
            threads.append(Thread(target=read_uart, args=(hand, port, inbox, stopping), daemon=True))
        trace = (resources.enter_context(args.trace.open("x", encoding="utf-8"))
                 if args.trace else None)
        for thread in threads:
            thread.start()
        print(f"Left {args.left}, right {args.right}, {args.baud} baud. Waiting for the left glove button.",
              flush=True)
        try:
            while True:
                try:
                    item = inbox.get(timeout=0.1)
                except Empty:
                    capture.tick(time.monotonic_ns())
                    continue
                if isinstance(item, OSError):
                    raise item
                if trace:
                    print(json.dumps(item), file=trace)
                capture.line(*item)
                if item[0] == "left" and any(mark in item[1] for mark in (
                    "VALIDATION_READY", "VALIDATION_DONE", "MODEL_READY", "MODEL_SUBMIT",
                    "MODEL_TEXT", "MODEL_AUDIO", "MODEL_DONE", "RIGHT_STOP session",
                )):
                    print(item[1], flush=True)
        except KeyboardInterrupt:
            print("Closing serial capture.", flush=True)
        finally:
            stopping.set()
            for thread in threads:
                thread.join()
            while not inbox.empty():
                item = inbox.get()
                if not isinstance(item, OSError):
                    if trace:
                        print(json.dumps(item), file=trace)
                    capture.line(*item)
            capture.tick(time.monotonic_ns(), closing=True)


def replay(args):
    capture = Capture(args.output)
    read_ns = 0
    with args.trace.open(encoding="utf-8") as trace:
        for captured in trace:
            hand, line, read_ns = json.loads(captured)
            capture.line(hand, line, read_ns)
    capture.tick(read_ns, closing=True)


def read_frames(stream, sid):
    fields = (*FRAME_FIELDS, *AXES)
    rows = {}
    duplicates = set()
    arrival = []
    reader = csv.DictReader(stream)
    if not {"session", "hand", "sequence", *fields}.issubset(reader.fieldnames or ()):
        raise ValueError("CSV columns do not match the raw IMU export")
    for row in reader:
        if row["session"] != sid or row["hand"] not in HANDS:
            raise ValueError("CSV row has an unexpected session or hand")
        key = row["hand"], int(row["sequence"])
        values = tuple(int(row[name]) for name in fields)
        if key in rows:
            duplicates.add(key)
        rows[key] = values
        if row.get("server_rx_us"):
            arrival.append(int(row["server_rx_us"]))
    return rows, sorted(duplicates), arrival


def read_gim1(path, sid):
    data = path.read_bytes()
    rows = {}
    duplicates = set()
    offset = 0
    while offset < len(data):
        if len(data) - offset < GIM1_HEADER.size:
            raise ValueError("Truncated GIM1 header")
        magic, version, hand, sid_len, device_len, count, reserved = GIM1_HEADER.unpack_from(data, offset)
        header_end = offset + GIM1_HEADER.size
        start = header_end + sid_len + device_len
        end = start + count * GIM1_FRAME.size
        if (magic != b"GIM1" or version != 1 or hand >= len(HANDS) or reserved or
                not 1 <= count <= 100 or not 1 <= device_len <= 80 or end > len(data) or
                data[header_end:header_end + sid_len] != sid.encode("ascii")):
            raise ValueError("Invalid GIM1 archive packet")
        for pos in range(start, end, GIM1_FRAME.size):
            seq, source, aligned, scheduled, synced, valid, mag, reserved, *axes = GIM1_FRAME.unpack_from(data, pos)
            if synced & ~1 or valid & ~0x7FF or mag & ~0x400 or reserved:
                raise ValueError("Invalid GIM1 archive frame flags")
            key = (HANDS[hand], seq)
            if key in rows:
                duplicates.add(key)
            rows[key] = (source, aligned, scheduled, synced, valid, mag, *axes)
        offset = end
    if not rows:
        raise ValueError("Empty GIM1 archive")
    return rows, sorted(duplicates), []


def server_request(url, sid, token):
    request = Request(f"{url}?{urlencode({'session': sid})}")
    request.add_unredirected_header("Authorization", f"Bearer {token}")
    return urlopen(request, timeout=10)


def compare(args):
    summary = json.loads((args.capture / "session.json").read_text(encoding="utf-8"))
    sid = summary["session"]
    if not SESSION_ID.fullmatch(sid):
        raise ValueError("Invalid session id in capture")
    with (args.capture / "local.csv").open(encoding="utf-8", newline="") as local_file:
        local, local_duplicates, _ = read_frames(local_file, sid)
    cloud_state = {}
    if args.server:
        token = os.environ.get("GLOVE_VALIDATION_TOKEN")
        if not token:
            raise ValueError("Set GLOVE_VALIDATION_TOKEN before requesting the server export")
        with server_request(SERVER_SESSION, sid, token) as response:
            cloud_state = json.load(response)
        with server_request(SERVER_EXPORT, sid, token) as response:
            cloud_csv = response.read()
        remote, remote_duplicates, arrival = read_frames(StringIO(cloud_csv.decode("utf-8")), sid)
        csv_pending = args.capture / "cloud.csv.tmp"
        csv_pending.write_bytes(cloud_csv)
        csv_pending.replace(args.capture / "cloud.csv")
        state_pending = args.capture / "cloud_session.json.tmp"
        state_pending.write_text(json.dumps(cloud_state, indent=2) + "\n", encoding="utf-8")
        state_pending.replace(args.capture / "cloud_session.json")
    elif args.gim1:
        remote, remote_duplicates, arrival = read_gim1(args.gim1, sid)
    else:
        with args.export.open(encoding="utf-8-sig", newline="") as export_file:
            remote, remote_duplicates, arrival = read_frames(export_file, sid)

    server_status = cloud_state.get("status") or summary["events"].get("SERVER_CAPTURE_ACK", {}).get("status")
    stop_rx = cloud_state.get("server_stop_rx_us") or summary["events"].get("SERVER_STOP_ACK", {}).get(
        "server_stop_rx_us"
    )
    finish_rx = cloud_state.get("server_finish_rx_us")
    server_timing = {}
    if arrival:
        server_timing["first_to_last_frame_rx_us"] = max(arrival) - min(arrival)
        if stop_rx:
            server_timing["first_frame_rx_minus_stop_rx_us"] = min(arrival) - int(stop_rx)
            server_timing["last_frame_rx_minus_stop_rx_us"] = max(arrival) - int(stop_rx)
    if stop_rx and finish_rx:
        server_timing["stop_rx_to_finish_rx_us"] = int(finish_rx) - int(stop_rx)

    fields = (*FRAME_FIELDS, *AXES)
    mismatched = []
    field_mismatches = Counter()
    for key in sorted(local.keys() & remote.keys()):
        if local[key] == remote[key]:
            continue
        diff = {name: {"local": first, "cloud": second}
                for name, first, second in zip(fields, local[key], remote[key]) if first != second}
        field_mismatches.update(diff.keys())
        mismatched.append({"hand": key[0], "sequence": key[1], "fields": diff})

    only_local = sorted(local.keys() - remote.keys())
    only_remote = sorted(remote.keys() - local.keys())
    match = (summary["local_status"] == "complete" and not mismatched and not only_local
             and not only_remote and not local_duplicates and not remote_duplicates)
    print(json.dumps({
        "session": sid, "local_status": summary["local_status"], "raw_frames_match": match,
        "local_by_hand": {hand: sum(key[0] == hand for key in local) for hand in HANDS},
        "cloud_by_hand": {hand: sum(key[0] == hand for key in remote) for hand in HANDS},
        "missing_in_cloud": only_local, "missing_locally": only_remote,
        "local_duplicates": local_duplicates, "cloud_duplicates": remote_duplicates,
        "mismatched_rows": len(mismatched), "field_mismatches": dict(field_mismatches),
        "first_mismatched_rows": mismatched[:10],
        "server_capture_status": server_status,
        "server_pairing": cloud_state.get("pairing"),
        "server_receipt_timing": server_timing,
        "stop_to_server_receipt_ack_us": summary.get("stop_to_server_receipt_ack_us"),
        "stop_to_final_server_ack_us": summary.get("stop_to_final_server_ack_us"),
    }, indent=2))
    return 0 if match and (not cloud_state or server_status == "complete") else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    capture = commands.add_parser("live", help="capture both serial ports")
    capture.add_argument("--left", default="COM24")
    capture.add_argument("--right", default="COM15")
    capture.add_argument("--baud", type=int, default=921600)
    capture.add_argument("--output", type=Path, default=Path("imu_captures"))
    capture.add_argument("--trace", type=Path, help="optionally save a replayable line trace")
    capture.set_defaults(run=live)
    run_replay = commands.add_parser("replay", help="process a saved line trace again")
    run_replay.add_argument("trace", type=Path)
    run_replay.add_argument("--output", type=Path, default=Path("imu_replay"))
    run_replay.set_defaults(run=replay)
    compare_export = commands.add_parser("compare", help="check each raw frame against the cloud")
    compare_export.add_argument("capture", type=Path, help="directory containing session.json and local.csv")
    source = compare_export.add_mutually_exclusive_group(required=True)
    source.add_argument("export", type=Path, nargs="?", help="downloaded validation CSV")
    source.add_argument("--gim1", type=Path, help="AutoDL transport.gim1 archive")
    source.add_argument("--server", action="store_true", help="download with GLOVE_VALIDATION_TOKEN")
    compare_export.set_defaults(run=compare)
    args = parser.parse_args()
    try:
        return args.run(args) or 0
    except (ImportError, OSError, ValueError) as exc:
        parser.exit(2, f"{exc}\n")


if __name__ == "__main__":
    sys.exit(main())
