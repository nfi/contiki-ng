# Radio range test

Two nodes exchange broadcast packets (NullNet, no routing) to test whether
they can communicate, in which directions, and how well.

Flash the same firmware on both nodes. Every node answers probes. Start the
test on the node connected to the computer with `rt start` (or press the
button). The other node can run on battery.

    make TARGET=nrf BOARD=nrf54l15/xiao radio-range-test.upload

## How it works

The initiator sends a probe every interval. The responder answers each probe
immediately. Every packet carries the sender's sequence number, the last
sequence number it received from the peer, how many of the peer's packets it
has received and missed, and the RSSI/LQI of the last one. Each node therefore
knows both how well it hears the peer and how well the peer hears it.

The link is **bidirectional** when, within the last 5 s (or 3 probe intervals
if longer), a node has received a packet that acknowledges one of its own
recent packets.

Statistics are kept per second. Once a second each node updates its LED from
the last second (the last two at probe rates below 1/s):

| LED                                  | Link                                   |
|--------------------------------------|----------------------------------------|
| off                                  | nothing heard                          |
| two short blinks                     | one-way: I hear the peer, it not me    |
| one short blink                      | bidirectional, under 50% delivered     |
| on for half the second               | bidirectional, 50 to 90% delivered     |
| on, with a short off-blink           | bidirectional, 90% or more delivered   |

Delivery here is the lower of the two directions.

If both nodes are started, the one with the lower link-layer address yields
and becomes the responder. The first node heard becomes the peer; packets
from other nodes are ignored until `rt reset`.

The default is one probe per second, which suits a fixed link. When moving
one node around to find the range, use `rt rate 20` (20 probes per second)
so each position gets enough packets.

## Output

Each node prints one report per second while a test runs and for 10 s after
it last heard the peer:

    [16.0s 1s] tx 21 | down 21/21 100% rssi -33/-33/-32 lqi 254 | up 21/22 95% rssi -63 | burst 0 | rtt 53ms | 10s down 99% up 98% | BIDIR

- `[16.0s 1s]`: node time and the window the report covers.
- `tx`: packets this node sent.
- `down`: packets received from the peer out of those it sent, with RSSI
  min/avg/max and average LQI.
- `up`: packets the peer reports it received from this node, and the RSSI
  the peer last measured for it.
- `burst`: longest run of lost packets. `rtt`: average time from probe to
  reply on the initiator; it includes the CSMA backoff on both nodes, so it
  is tens of milliseconds.
- `10s`: delivery over the last 10 s, then the link state.

`rt stop`, `rt stats` and the end of a test print a full summary of the
whole test. `rt verbose 2` adds a line per received packet, `rt verbose 3`
also per sent packet. `rt csv on` adds machine-readable `RS,...` lines per
report and `RT,...` lines per packet.

`rt mark <text>` prints a marker line, for example when you reach a
position.

## Logger and viewer

`rt-view.py` logs the serial output with host timestamps and plots delivery
and RSSI in both directions, with the link state as background colour. It
needs Python 3 with `pyserial` and `matplotlib` (or run it with `uv run`).

    ./rt-view.py live /dev/ttyACM0         # log and plot while testing
    ./rt-view.py replay radio-range-....log --speed 4
    ./rt-view.py plot radio-range-....log -o walk.png

In live mode, text typed in the terminal is saved as a marker (an empty line
adds a numbered one, as does the `m` key in the plot window), and a line
starting with `/` is sent to the node, for example `/rt rate 20`. `--no-plot`
only logs. A plain dump of the serial port, without host timestamps, can be
replayed and plotted as well; the node's clock is used instead.

## Shell commands

| Command                        | Description                                   |
|--------------------------------|-----------------------------------------------|
| `rt start [interval_ms [count]]` | start sending probes (default 1000 ms, unlimited) |
| `rt stop`                      | stop and print a summary                      |
| `rt stats`                     | print a summary                               |
| `rt reset`                     | clear statistics and forget the peer          |
| `rt status`                    | show settings                                 |
| `rt channel [11-26]`           | radio channel (default 26), local only        |
| `rt txpower [dBm\|max]`        | TX power (default max), local only            |
| `rt rate [1-100]`              | probes per second                             |
| `rt interval [ms]`             | probe interval                                |
| `rt len [bytes]`               | packet length, 28 to 100 (default 32)         |
| `rt id [0-255]`                | test id; nodes only talk to the same id       |
| `rt verbose [0-3]`             | 0 events, 1 reports, 2 per packet, 3 also tx  |
| `rt csv [on\|off]`             | CSV output                                    |
| `rt report [s]`                | report interval (default 1), 0 to disable     |
| `rt summary [s]`               | full summary interval (default 0, off)        |
| `rt mark [text]`               | print a marker line                           |

Channel and TX power changes apply only to the local node: set the same
channel on both nodes before separating them. On the XIAO nRF54L15,
`rf-sw external` selects the U.FL antenna connector.

`radio-range-test.csc` is a Cooja simulation of the test.
