#!/usr/bin/env python3
# /// script
# dependencies = ["matplotlib", "pyserial"]
# ///
#
# Copyright (c) 2026, RISE Research Institutes of Sweden AB
# All rights reserved.
#
# SPDX-License-Identifier: BSD-3-Clause

"""Logger and viewer for the radio range test.

  rt-view.py live PORT     log the node on PORT and plot it while it runs
  rt-view.py replay LOG    play a saved log back
  rt-view.py plot LOG      plot a whole log at once (-o FILE saves it)

The log is the node's serial output with a host timestamp in front of each
line. A plain dump of the serial port works as well; the node's own clock is
then used. Only the once-a-second report lines are plotted.

In live mode, a line typed in the terminal is saved in the log as a marker
("corner of building B"), and a line starting with '/' is sent to the node
as a shell command ("/rt rate 20"). The 'm' key in the plot window adds a
numbered marker.
"""

import argparse
import datetime
import re
import sys
import threading
import time

HOST_TS = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?) (.*)$")
REPORT = re.compile(r"\[(\d+)\.(\d)s (\d+)s\] (tx .*)$")
NODE_MARK = re.compile(r"(?:^|> )mark (\d+) ?(.*)$")
HOST_MARK = re.compile(r"^# mark (.*)$")
LINK_STATES = ("NONE", "ONEWAY", "BIDIR")
LINK_COLORS = {"NONE": "#d62728", "ONEWAY": "#ff7f0e", "BIDIR": "#2ca02c"}


def pct(s):
    return None if s == "-" else float(s.rstrip("%"))


def num(s):
    return None if s == "-" else int(s.rstrip("ms"))


def parse_report(rest):
    """Parse the fields of a report line, or return None."""
    r = {}
    try:
        for seg in rest.split(" | "):
            f = seg.split()
            if f[0] == "tx":
                r["tx"] = int(f[1])
            elif f[0] in ("down", "up"):
                rx, span = f[1].split("/")
                r[f[0] + "_rx"] = int(rx)
                r[f[0] + "_span"] = int(span)
                r[f[0]] = pct(f[2])
                if f[0] == "down":
                    if f[4] == "-":
                        r["rssi_min"] = r["rssi"] = r["rssi_max"] = None
                    else:
                        lo, avg, hi = (int(x) for x in f[4].split("/"))
                        r["rssi_min"], r["rssi"], r["rssi_max"] = lo, avg, hi
                    r["lqi"] = num(f[6])
                else:
                    r["peer_rssi"] = num(f[4])
            elif f[0] == "burst":
                r["burst"] = int(f[1])
            elif f[0] == "rtt":
                r["rtt"] = num(f[1])
            elif f[0] == "10s":
                r["down10"] = pct(f[2])
                r["up10"] = pct(f[4])
            elif f[0] in LINK_STATES:
                r["link"] = f[0]
    except (IndexError, ValueError):
        return None
    return r if "link" in r and "down" in r else None


class Log:
    """Report records and markers parsed from log lines."""

    def __init__(self):
        self.records = []
        self.markers = []
        self.lock = threading.Lock()
        self._t0 = None
        self._node_offset = 0.0
        self._node_last = None
        self._last_t = 0.0

    def _time(self, host, node):
        if host is not None:
            if self._t0 is None:
                self._t0 = host
            return host - self._t0
        if node is None:
            return self._last_t
        # A node clock that goes back means the node restarted.
        if self._node_last is not None and node < self._node_last:
            self._node_offset += self._node_last
        self._node_last = node
        if self._t0 is None:
            self._t0 = node + self._node_offset
        return node + self._node_offset - self._t0

    def add_line(self, line):
        line = line.rstrip("\r\n")
        host = None
        m = HOST_TS.match(line)
        if m:
            host = datetime.datetime.fromisoformat(m.group(1)).timestamp()
            line = m.group(2)
        m = REPORT.search(line)
        if m:
            r = parse_report(m.group(4))
            if r is None:
                return
            node = int(m.group(1)) + int(m.group(2)) / 10
            r["window"] = int(m.group(3))
            with self.lock:
                r["t"] = self._last_t = self._time(host, node)
                self.records.append(r)
            return
        m = HOST_MARK.match(line)
        if m:
            with self.lock:
                self.markers.append((self._time(host, None), m.group(1)))
            return
        m = NODE_MARK.search(line)
        if m:
            with self.lock:
                t = self._time(host, int(m.group(1)) / 1000)
                self.markers.append((t, m.group(2) or "mark"))

    def snapshot(self):
        with self.lock:
            return list(self.records), list(self.markers)


def host_stamp():
    return datetime.datetime.now().isoformat(timespec="milliseconds")


# --------------------------------------------------------------------------
# Plotting

class Plot:
    def __init__(self, title, span):
        import matplotlib.pyplot as plt
        self.plt = plt
        self.span = span
        self.fig, (self.ax_pdr, self.ax_rssi) = plt.subplots(
            2, 1, sharex=True, figsize=(11, 7),
            gridspec_kw={"height_ratios": [3, 2]})
        self.fig.canvas.manager.set_window_title(title)
        self.on_mark = None
        self.fig.canvas.mpl_connect("key_press_event", self._key)

    def _key(self, event):
        if event.key == "m" and self.on_mark:
            self.on_mark()

    def draw(self, records, markers, now=None):
        ax1, ax2 = self.ax_pdr, self.ax_rssi
        ax1.clear()
        ax2.clear()
        if now is not None:
            records = [r for r in records if r["t"] <= now]
            markers = [m for m in markers if m[0] <= now]
        if self.span and records:
            start = (now if now is not None else records[-1]["t"]) - self.span
            records = [r for r in records if r["t"] >= start]
            markers = [m for m in markers if m[0] >= start]

        if records:
            t = [r["t"] for r in records]
            self._link_bands(ax1, records)
            ax1.plot(t, [r["down"] for r in records], color="#1f77b4",
                     label="I hear the peer")
            ax1.plot(t, [r["up"] for r in records], color="#9467bd",
                     label="the peer hears me")
            ax1.plot(t, [r["down10"] for r in records], color="#1f77b4",
                     lw=0.8, ls="--", label="I hear the peer, 10 s")
            ax1.plot(t, [r["up10"] for r in records], color="#9467bd",
                     lw=0.8, ls="--", label="the peer hears me, 10 s")
            lo = [r["rssi_min"] for r in records]
            hi = [r["rssi_max"] for r in records]
            tt = [x for x, a in zip(t, lo) if a is not None]
            if tt:
                ax2.fill_between(tt, [a for a in lo if a is not None],
                                 [b for b in hi if b is not None],
                                 color="#1f77b4", alpha=0.2, lw=0)
            ax2.plot(t, [r["rssi"] for r in records], color="#1f77b4",
                     label="I hear the peer (min/avg/max)")
            ax2.plot(t, [r["peer_rssi"] for r in records], color="#9467bd",
                     label="the peer hears me")
            self.fig.suptitle(self._status(records[-1]), fontsize=15,
                              color=LINK_COLORS[records[-1]["link"]])
        for mt, text in markers:
            for ax in (ax1, ax2):
                ax.axvline(mt, color="black", lw=0.8, ls=":")
            ax1.annotate(text, (mt, 1.0), xycoords=("data", "axes fraction"),
                         rotation=90, va="top", ha="right", fontsize=8)

        ax1.set_ylim(-5, 105)
        ax1.set_ylabel("delivery %")
        ax2.set_ylabel("RSSI dBm")
        ax2.set_xlabel("time s")
        ax1.grid(alpha=0.3)
        ax2.grid(alpha=0.3)
        if records:
            ax1.legend(loc="lower left", fontsize=8, ncol=2)
            ax2.legend(loc="lower left", fontsize=8)

    @staticmethod
    def _status(r):
        def p(v):
            return "-" if v is None else f"{v:.0f}%"

        def d(v):
            return "-" if v is None else f"{v} dBm"
        return (f"{r['link']}   down {p(r['down'])}  up {p(r['up'])}   "
                f"rssi {d(r['rssi'])} / {d(r['peer_rssi'])}")

    @staticmethod
    def _link_bands(ax, records):
        start = records[0]
        prev = start
        for r in records[1:] + [None]:
            if r is None or r["link"] != start["link"]:
                end = r["t"] if r else prev["t"]
                ax.axvspan(start["t"], end, color=LINK_COLORS[start["link"]],
                           alpha=0.12, lw=0)
                start = r
            prev = r or prev


# --------------------------------------------------------------------------
# Commands

def read_log(path):
    log = Log()
    with open(path, errors="replace") as f:
        for line in f:
            log.add_line(line)
    return log


def cmd_plot(args):
    log = read_log(args.log)
    records, markers = log.snapshot()
    if not records:
        sys.exit(f"{args.log}: no report lines found")
    if args.output:
        import matplotlib
        matplotlib.use("Agg")
    plot = Plot(args.log, 0)
    plot.draw(records, markers)
    if args.output:
        plot.fig.savefig(args.output, dpi=110)
    else:
        plot.plt.show()


def cmd_replay(args):
    from matplotlib.animation import FuncAnimation
    log = read_log(args.log)
    records, markers = log.snapshot()
    if not records:
        sys.exit(f"{args.log}: no report lines found")
    plot = Plot(args.log, args.span)
    start = time.monotonic()

    def update(_):
        now = records[0]["t"] + (time.monotonic() - start) * args.speed
        plot.draw(records, markers, now)

    anim = FuncAnimation(plot.fig, update, interval=200,
                         cache_frame_data=False)
    plot.plt.show()
    return anim


def cmd_live(args):
    import serial
    port = serial.Serial(args.port, 115200, timeout=0.2)
    path = args.log or datetime.datetime.now().strftime(
        "radio-range-%Y%m%d-%H%M%S.log")
    logf = open(path, "a", buffering=1)
    log = Log()
    lock = threading.Lock()
    marks = [0]
    print(f"logging {args.port} to {path}. Type text + Enter for a marker, "
          "'/' + command for the node, Ctrl-C to quit.", file=sys.stderr)

    def write(line):
        stamped = f"{host_stamp()} {line}"
        with lock:
            logf.write(stamped + "\n")
        log.add_line(stamped)

    def add_mark(text):
        write(f"# mark {text}")
        print(f"marker: {text}", file=sys.stderr)

    def numbered_mark():
        marks[0] += 1
        add_mark(f"M{marks[0]}")

    def reader():
        buf = b""
        while True:
            buf += port.read(256)
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode(errors="replace").rstrip("\r")
                write(line)
                if not args.quiet:
                    print(line, flush=True)

    def keyboard():
        for line in sys.stdin:
            line = line.strip()
            if line.startswith("/"):
                port.write(line[1:].encode() + b"\n")
                write(f"# sent {line[1:]}")
            elif line:
                add_mark(line)
            else:
                numbered_mark()

    threading.Thread(target=reader, daemon=True).start()
    threading.Thread(target=keyboard, daemon=True).start()

    try:
        if args.no_plot:
            while True:
                time.sleep(1)
        from matplotlib.animation import FuncAnimation
        plot = Plot(f"{args.port} -> {path}", args.span)
        plot.on_mark = numbered_mark

        def update(_):
            plot.draw(*log.snapshot())

        anim = FuncAnimation(plot.fig, update, interval=500,
                             cache_frame_data=False)
        plot.plt.show()
        del anim
    except KeyboardInterrupt:
        pass
    finally:
        logf.close()
        print(f"log saved to {path}", file=sys.stderr)


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("live", help="log and plot a node")
    p.add_argument("port", help="serial port, e.g. /dev/ttyACM0")
    p.add_argument("--log", help="log file (default radio-range-DATE.log)")
    p.add_argument("--span", type=float, default=120,
                   help="seconds shown, 0 for all (default 120)")
    p.add_argument("--no-plot", action="store_true", help="only log")
    p.add_argument("-q", "--quiet", action="store_true",
                   help="do not echo the node's output")
    p.set_defaults(func=cmd_live)

    p = sub.add_parser("replay", help="play a log back")
    p.add_argument("log")
    p.add_argument("--speed", type=float, default=1, help="playback speed")
    p.add_argument("--span", type=float, default=120,
                   help="seconds shown, 0 for all (default 120)")
    p.set_defaults(func=cmd_replay)

    p = sub.add_parser("plot", help="plot a whole log")
    p.add_argument("log")
    p.add_argument("-o", "--output", help="save to an image file")
    p.set_defaults(func=cmd_plot)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
