#!/usr/bin/env python3
"""Decode a gateway bus capture (ATSCAP01, from Beheer -> Busopname).

  python3 tools/ats_capture_dump.py ats_bus_capture.bin          # text
  python3 tools/ats_capture_dump.py ats_bus_capture.bin --csv    # CSV

Columns: time in seconds since the first record, gap to the previous record
in ms, direction (RX/TX/EV), event name or byte count, payload in hex.
"""
import argparse
import csv
import struct
import sys

EVENTS = {1: "fifo_overflow", 2: "buffer_full", 3: "frame_error",
          4: "parity_error", 5: "break", 6: "capture_started",
          7: "tx_failed"}
TYPES = {1: "RX", 2: "TX", 3: "EV"}


def records(data):
    if len(data) < 16 or data[:8] != b"ATSCAP01":
        raise SystemExit("not an ATSCAP01 capture")
    offset = 16
    while offset + 12 <= len(data):
        t_us, kind, code, length = struct.unpack_from("<QBBH", data, offset)
        offset += 12
        payload = data[offset:offset + length]
        if len(payload) != length:
            print("warning: truncated last record", file=sys.stderr)
            return
        offset += length
        yield t_us, kind, code, payload


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("file")
    parser.add_argument("--csv", action="store_true")
    args = parser.parse_args()
    with open(args.file, "rb") as handle:
        data = handle.read()

    writer = csv.writer(sys.stdout) if args.csv else None
    if writer:
        writer.writerow(["t_s", "gap_ms", "dir", "info", "hex"])
    first = previous = None
    for t_us, kind, code, payload in records(data):
        first = t_us if first is None else first
        gap = 0.0 if previous is None else (t_us - previous) / 1000.0
        previous = t_us
        direction = TYPES.get(kind, "?%d" % kind)
        info = EVENTS.get(code, str(code)) if kind == 3 else "%dB" % len(payload)
        row = ["%.6f" % ((t_us - first) / 1e6), "%.1f" % gap, direction, info,
               payload.hex(" ")]
        if writer:
            writer.writerow(row)
        else:
            print("%12s %9s  %-2s %-15s %s" % tuple(row))


if __name__ == "__main__":
    main()
