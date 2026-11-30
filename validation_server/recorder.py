import argparse
import csv
import io
import json
import logging
import os
import re
import secrets
import sqlite3
import struct
import time
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit


PREFIX = "/imu/validate"
HANDS = ("left", "right")
PACKET_HEADER = struct.Struct("<4sBBBBHH")
FRAME_META = struct.Struct("<IqqqHHHH")
RAW_AXES = struct.Struct("<69h")
FRAME_SIZE = FRAME_META.size + RAW_AXES.size
MAX_BATCH = 20
SAMPLE_PERIOD_US = 20_000
MAX_DEVICE_LENGTH = 64
BODY_LIMIT = 2 * (PACKET_HEADER.size + 16 + MAX_DEVICE_LENGTH + MAX_BATCH * FRAME_SIZE)
SESSION_ID = re.compile(r"[0-9a-f]{16}")
DEVICE_ID = re.compile(r"[0-9A-Za-z][0-9A-Za-z_.-]{0,63}")
CSV_FIELDS = (
    "session", "hand", "sequence", "source_us", "aligned_us", "scheduled_us",
    "sync_valid", "valid_mask", "mag_mask", "server_rx_us",
) + tuple(f"ch{channel}_{axis}" for channel in range(11) for axis in ("ax", "ay", "az", "gx", "gy", "gz")) + (
    "ch10_mx", "ch10_my", "ch10_mz",
)


class RequestError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status


def session_id(value):
    if not isinstance(value, str) or not SESSION_ID.fullmatch(value):
        raise RequestError(400, "session must be 16 lowercase hexadecimal characters")
    return value


def parse_packets(body):
    offset = 0
    session = None
    packets = {}
    while offset < len(body):
        if len(body) - offset < PACKET_HEADER.size:
            raise RequestError(400, "truncated GIM1 header")
        magic, version, hand, session_len, device_len, count, reserved = PACKET_HEADER.unpack_from(body, offset)
        if (magic != b"GIM1" or version != 1 or hand not in range(2) or hand in packets or
                session_len != 16 or not 1 <= device_len <= MAX_DEVICE_LENGTH or
                not 1 <= count <= MAX_BATCH or reserved):
            raise RequestError(400, "invalid GIM1 header")
        start = offset + PACKET_HEADER.size
        device_start = start + session_len
        frame_start = device_start + device_len
        packet_end = frame_start + count * FRAME_SIZE
        if packet_end > len(body):
            raise RequestError(400, "truncated GIM1 packet")
        try:
            packet_session = session_id(body[start:device_start].decode("ascii"))
            device = body[device_start:frame_start].decode("ascii")
        except UnicodeDecodeError as exc:
            raise RequestError(400, "invalid GIM1 session or device") from exc
        if (session is not None and packet_session != session) or not DEVICE_ID.fullmatch(device):
            raise RequestError(400, "GIM1 packets must share a session and have valid device IDs")
        session = packet_session
        frames = {}
        for pos in range(frame_start, packet_end, FRAME_SIZE):
            frame = body[pos:pos + FRAME_SIZE]
            sequence, _, _, _, sync_valid, valid_mask, mag_mask, frame_reserved = FRAME_META.unpack_from(frame)
            if (sequence == 0 or sequence in frames or sync_valid not in (0, 1) or
                    valid_mask > 0x7FF or mag_mask not in (0, 0x400) or frame_reserved):
                raise RequestError(400, "invalid or duplicate GIM1 frame")
            frames[sequence] = frame
        packets[hand] = (device, frames)
        offset = packet_end
    if not packets:
        raise RequestError(400, "no GIM1 packets")
    return session, packets


def parse_json(body):
    try:
        value = json.loads(body)
    except (UnicodeDecodeError, ValueError) as exc:
        raise RequestError(400, "invalid JSON") from exc
    if not isinstance(value, dict):
        raise RequestError(400, "expected a JSON object")
    return value


def stop_us(value):
    if isinstance(value, str) and re.fullmatch(r"[0-9]{1,19}", value):
        value = int(value)
    if type(value) is not int or not 0 <= value < 2**63:
        raise RequestError(400, "left_stop_us must be a nonnegative integer")
    return value


def sequence_bounds(payload):
    bounds = []
    for hand in HANDS:
        first, last = payload.get(f"{hand}_first_seq"), payload.get(f"{hand}_last_seq")
        if (type(first) is not int or type(last) is not int or
                not 0 <= first <= last < 2**32 or (first == 0 and last != 0)):
            raise RequestError(400, f"invalid {hand} sequence range")
        bounds.append((first, last))
    return bounds


def sequence_coverage(sequences, first, last):
    expected = (last - first + 1) if first else 0
    cursor = first
    missing = []
    unexpected = 0
    for sequence in sequences:
        if not first <= sequence <= last:
            unexpected += 1
            continue
        if sequence > cursor:
            missing.append([cursor, sequence - 1])
        cursor = sequence + 1
    if expected and cursor <= last:
        missing.append([cursor, last])
    return {
        "count": len(sequences),
        "first_seq": sequences[0] if sequences else None,
        "last_seq": sequences[-1] if sequences else None,
        "expected_first_seq": first,
        "expected_last_seq": last,
        "expected_count": expected,
        "missing_count": sum(end - start + 1 for start, end in missing),
        "missing_ranges": missing,
        "unexpected_count": unexpected,
    }


class Recorder:
    def __init__(self, path):
        self.path = path
        with closing(self.connect()) as db:
            db.execute("PRAGMA journal_mode=WAL")
            db.executescript("""
                CREATE TABLE IF NOT EXISTS sessions (
                    session TEXT PRIMARY KEY,
                    left_stop_us INTEGER,
                    server_stop_rx_us INTEGER,
                    finish_request TEXT,
                    finish_result TEXT
                );
                CREATE TABLE IF NOT EXISTS frames (
                    session TEXT NOT NULL REFERENCES sessions(session),
                    hand INTEGER NOT NULL,
                    sequence INTEGER NOT NULL,
                    device TEXT NOT NULL,
                    received_us INTEGER NOT NULL,
                    raw BLOB NOT NULL,
                    PRIMARY KEY (session, hand, sequence)
                ) WITHOUT ROWID;
            """)

    def connect(self):
        db = sqlite3.connect(self.path, timeout=5)
        db.row_factory = sqlite3.Row
        db.execute("PRAGMA foreign_keys=ON")
        db.execute("PRAGMA synchronous=FULL")
        return db

    def health(self):
        with closing(self.connect()) as db:
            db.execute("SELECT 1 FROM sessions LIMIT 1").fetchone()
        return {"ok": True}

    @staticmethod
    def ensure_session(db, session):
        db.execute("INSERT OR IGNORE INTO sessions (session) VALUES (?)", (session,))
        return db.execute("SELECT * FROM sessions WHERE session = ?", (session,)).fetchone()

    @staticmethod
    def frame_counts(db, session):
        counts = [0, 0]
        for hand, count in db.execute("SELECT hand, COUNT(*) FROM frames WHERE session = ? GROUP BY hand", (session,)):
            counts[hand] = count
        return counts

    def store_frames(self, body, received_us):
        session, packets = parse_packets(body)
        request_counts = [0, 0]
        with closing(self.connect()) as db, db:
            db.execute("BEGIN IMMEDIATE")
            state = self.ensure_session(db, session)
            for hand, (device, frames) in packets.items():
                existing_device = db.execute(
                    "SELECT device FROM frames WHERE session = ? AND hand = ? LIMIT 1", (session, hand)
                ).fetchone()
                if existing_device is not None and existing_device["device"] != device:
                    raise RequestError(409, f"different {HANDS[hand]} device already recorded for session")
                for sequence, frame in frames.items():
                    existing = db.execute(
                        "SELECT raw FROM frames WHERE session = ? AND hand = ? AND sequence = ?",
                        (session, hand, sequence),
                    ).fetchone()
                    if existing is not None:
                        if existing["raw"] != frame:
                            raise RequestError(409, f"conflicting {HANDS[hand]} frame {sequence}")
                        continue
                    if state["finish_result"] is not None:
                        raise RequestError(409, "session already finished")
                    db.execute("INSERT INTO frames VALUES (?, ?, ?, ?, ?, ?)",
                               (session, hand, sequence, device, received_us, frame))
                request_counts[hand] = len(frames)
            totals = self.frame_counts(db, session)
        return {"session": session, "left_count": request_counts[0], "right_count": request_counts[1],
                "left_total": totals[0], "right_total": totals[1]}

    def record_stop(self, body, received_us):
        payload = parse_json(body)
        session = session_id(payload.get("session"))
        left_us = stop_us(payload.get("left_stop_us"))
        with closing(self.connect()) as db, db:
            db.execute("BEGIN IMMEDIATE")
            state = self.ensure_session(db, session)
            if state["server_stop_rx_us"] is not None:
                if state["left_stop_us"] != left_us:
                    raise RequestError(409, "conflicting left_stop_us")
                received_us = state["server_stop_rx_us"]
            elif state["finish_result"] is not None:
                raise RequestError(409, "session already finished")
            else:
                db.execute("UPDATE sessions SET left_stop_us = ?, server_stop_rx_us = ? WHERE session = ?",
                           (left_us, received_us, session))
        return {"session": session, "server_stop_rx_us": str(received_us)}

    def finish(self, body, received_us):
        payload = parse_json(body)
        session = session_id(payload.get("session"))
        bounds = sequence_bounds(payload)
        capture_error = payload.get("capture_error", "")
        if not isinstance(capture_error, str) or len(capture_error) > 256:
            raise RequestError(400, "capture_error must be a string of up to 256 characters")
        request = json.dumps([bounds, capture_error])
        with closing(self.connect()) as db, db:
            db.execute("BEGIN IMMEDIATE")
            state = self.ensure_session(db, session)
            if state["finish_result"] is not None:
                if state["finish_request"] != request:
                    raise RequestError(409, "conflicting finish request")
                return json.loads(state["finish_result"])
            sequences = [[], []]
            slots = [set(), set()]
            unsynced_count = [0, 0]
            duplicate_slot_count = [0, 0]
            for hand, sequence, raw in db.execute(
                "SELECT hand, sequence, raw FROM frames WHERE session = ? ORDER BY hand, sequence", (session,)
            ):
                sequences[hand].append(sequence)
                _, _, _, scheduled_us, synced, _, _, _ = FRAME_META.unpack_from(raw)
                if synced and scheduled_us > 0:
                    if scheduled_us in slots[hand]:
                        duplicate_slot_count[hand] += 1
                    slots[hand].add(scheduled_us)
                else:
                    unsynced_count[hand] += 1
            reports = [sequence_coverage(sequences[hand], *bounds[hand]) for hand in range(2)]
            pairing = {"paired_slots": len(slots[0] & slots[1])}
            for hand, name in enumerate(HANDS):
                pairing[f"{name}_only_slots"] = len(slots[hand] - slots[1 - hand])
                pairing[f"{name}_unsynced_frames"] = unsynced_count[hand]
                pairing[f"{name}_duplicate_slot_frames"] = duplicate_slot_count[hand]
                ordered = sorted(slots[hand])
                pairing[f"{name}_off_grid_slots"] = sum(slot % SAMPLE_PERIOD_US != 0 for slot in ordered)
                pairing[f"{name}_irregular_intervals"] = sum(
                    later - earlier != SAMPLE_PERIOD_US for earlier, later in zip(ordered, ordered[1:])
                )
            pairing["valid"] = bool(pairing["paired_slots"]) and all(
                not pairing[f"{name}_{issue}"]
                for name in HANDS
                for issue in ("unsynced_frames", "duplicate_slot_frames", "off_grid_slots", "irregular_intervals")
            )
            stopped = state["server_stop_rx_us"] is not None
            complete = stopped and not capture_error and pairing["valid"] and all(
                r["expected_count"] and not r["missing_count"] and not r["unexpected_count"] for r in reports
            )
            result = {
                "session": session,
                "status": "complete" if complete else "incomplete",
                "capture_error": capture_error,
                "left_stop_us": str(state["left_stop_us"]) if stopped else None,
                "server_stop_rx_us": str(state["server_stop_rx_us"]) if stopped else None,
                "server_finish_rx_us": str(received_us),
                "left_total": reports[0]["count"],
                "right_total": reports[1]["count"],
                "left": reports[0],
                "right": reports[1],
                "pairing": pairing,
            }
            db.execute("UPDATE sessions SET finish_request = ?, finish_result = ? WHERE session = ?",
                       (request, json.dumps(result), session))
        return result

    def session(self, session):
        with closing(self.connect()) as db:
            state = db.execute("SELECT * FROM sessions WHERE session = ?", (session,)).fetchone()
            if state is None:
                raise RequestError(404, "unknown session")
            if state["finish_result"] is not None:
                return json.loads(state["finish_result"])
            left, right = self.frame_counts(db, session)
        stopped = state["server_stop_rx_us"] is not None
        return {"session": session, "status": "stopped" if stopped else "recording",
                "left_total": left, "right_total": right,
                "left_stop_us": str(state["left_stop_us"]) if stopped else None,
                "server_stop_rx_us": str(state["server_stop_rx_us"]) if stopped else None}

    def export(self, session):
        output = io.StringIO(newline="")
        writer = csv.writer(output)
        writer.writerow(CSV_FIELDS)
        with closing(self.connect()) as db:
            if db.execute("SELECT 1 FROM sessions WHERE session = ?", (session,)).fetchone() is None:
                raise RequestError(404, "unknown session")
            for hand, raw, received_us in db.execute(
                "SELECT hand, raw, received_us FROM frames WHERE session = ? ORDER BY hand, sequence", (session,)
            ):
                meta = FRAME_META.unpack_from(raw)[:-1]
                writer.writerow((session, HANDS[hand], *meta, received_us, *RAW_AXES.unpack_from(raw, FRAME_META.size)))
        return output.getvalue().encode("utf-8")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "GloveValidation/1"
    timeout = 15

    def respond(self, status, body, content_type="application/json", filename=None):
        if isinstance(body, dict):
            body = json.dumps(body, ensure_ascii=True, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        if filename is not None:
            self.send_header("Content-Disposition", f'attachment; filename="{filename}"')
        if self.close_connection:
            self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def route(self):
        authorization = self.headers.get_all("Authorization", [])
        if len(authorization) != 1 or not secrets.compare_digest(
            authorization[0].encode("latin-1"), self.server.authorization
        ):
            raise RequestError(401, "valid bearer token required")
        try:
            return urlsplit(self.path)
        except ValueError as exc:
            raise RequestError(400, "invalid request URL") from exc

    def read_body(self, expected_type):
        lengths = self.headers.get_all("Content-Length", [])
        if len(lengths) != 1 or not re.fullmatch(r"[0-9]{1,10}", lengths[0]):
            raise RequestError(411, "one Content-Length header is required")
        if "Transfer-Encoding" in self.headers:
            raise RequestError(400, "Transfer-Encoding is unsupported")
        length = int(lengths[0])
        if length > BODY_LIMIT:
            raise RequestError(413, "request body is too large")
        if self.headers.get_content_type() != expected_type:
            raise RequestError(415, f"expected {expected_type}")
        body = self.rfile.read(length)
        if len(body) != length:
            raise RequestError(400, "incomplete request body")
        return body

    def respond_error(self, status, message):
        self.close_connection = True
        self.respond(status, {"error": message})

    def do_POST(self):
        received_us = time.time_ns() // 1000
        try:
            route = self.route()
            recorder = self.server.recorder
            if route.path == PREFIX + "/frames" and not route.query:
                result = recorder.store_frames(self.read_body("application/octet-stream"), received_us)
            elif route.path == PREFIX + "/stop" and not route.query:
                result = recorder.record_stop(self.read_body("application/json"), received_us)
            elif route.path == PREFIX + "/finish" and not route.query:
                result = recorder.finish(self.read_body("application/json"), received_us)
            else:
                raise RequestError(404, "unknown validation endpoint")
            self.respond(200, result)
        except RequestError as exc:
            self.respond_error(exc.status, str(exc))
        except sqlite3.Error:
            logging.exception("recorder database request failed")
            self.respond_error(503, "database unavailable")
        except TimeoutError:
            self.close_connection = True

    def do_GET(self):
        try:
            route = self.route()
            recorder = self.server.recorder
            if route.path == PREFIX + "/health" and not route.query:
                self.respond(200, recorder.health())
                return
            if route.path not in (PREFIX + "/session", PREFIX + "/export.csv"):
                raise RequestError(404, "unknown validation endpoint")
            sessions = parse_qs(route.query).get("session", [])
            session = session_id(sessions[0] if len(sessions) == 1 else None)
            if route.path == PREFIX + "/session":
                self.respond(200, recorder.session(session))
            else:
                self.respond(200, recorder.export(session), "text/csv; charset=utf-8", f"{session}.csv")
        except RequestError as exc:
            self.respond_error(exc.status, str(exc))
        except sqlite3.Error:
            logging.exception("recorder database request failed")
            self.respond_error(503, "database unavailable")


def main():
    parser = argparse.ArgumentParser(description="GIM1 IMU validation recorder")
    parser.add_argument("--db", type=Path, required=True)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    token = os.environ.get("GLOVE_VALIDATION_TOKEN", "")
    if not token or not re.fullmatch(r"[!-~]+", token):
        parser.error("GLOVE_VALIDATION_TOKEN must contain a nonempty ASCII bearer token")
    args.db.parent.mkdir(parents=True, exist_ok=True)
    with ThreadingHTTPServer((args.host, args.port), Handler) as server:
        server.recorder = Recorder(args.db)
        server.authorization = f"Bearer {token}".encode("ascii")
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
