# FeedHandler

A miniature market data feed handler in C. A publisher broadcasts sequenced packets
over UDP multicast and deliberately drops some; a receiver detects exactly which ones
went missing and repairs the holes by requesting retransmission on a separate channel.

Built to learn how real exchange feeds cope with packet loss. The data is synthetic and
everything runs on loopback — this is not a real market feed.

## Build

Requires a POSIX system and a C compiler. No external dependencies.

```sh
make
```

## Run

Start the receiver first, then the publisher:

```sh
./sub &
./pub -n 200 -i 5 -d 12      # 200 packets, 5ms apart, ~12% withheld

kill -INT %1                 # or Ctrl-C — prints the summary
```

| | options |
| --- | --- |
| `pub` | `-n` count · `-i` interval ms · `-d` drop percent · `-I` interface |
| `sub` | `-R` repair port · `-I` interface |

The multicast group and ports are fixed in `mdpacket.h`. Both default to loopback, so
the demo stays on your machine.

## Example output

```
SYNC first seq=1                     # where the feed was when we joined
GAP expected=3 got=4 missing=1       # packet 3 never arrived
RESYNC ok recovered=3..3             # asked for it, got it, hole closed
GAP expected=29 got=30 missing=1
RESYNC ok recovered=29..29
...
summary: received=200 applied=200 gaps=20 lost=0 behind=0 resyncs=20 failed=0
```

`applied=200` with `lost=0`: every packet the publisher generated reached the book in
order, even though 12% of them never made it onto the wire.

| counter | meaning |
| --- | --- |
| `received` | packets seen, including retransmissions |
| `applied` | packets delivered in sequence order |
| `gaps` | times the feed broke |
| `lost` | messages never obtained, even after repair |
| `behind` | duplicates and late arrivals |
| `resyncs` / `failed` | repairs that succeeded / gave up |

`gaps` and `lost` are separate because one gap of 500 messages and 500 gaps of one
message are very different problems.

## How it works

Two channels, mirroring how real feeds are structured — bulk data one-to-many, repairs
point-to-point:

```
pub ──── UDP multicast 239.1.1.1:30001 ───► sub     data
pub ◄─── UDP unicast   127.0.0.1:30002 ────  sub     repair requests
    ───────────────────────────────────────►        retransmitted packets
```

The receiver compares each packet's sequence number against the one it expected:

| | `seq == expected` | `seq > expected` | `seq < expected` |
| --- | --- | --- | --- |
| **SYNCING** | record position → LIVE | same | same |
| **LIVE** | apply, advance | request repair → RECOVERING | count, discard |
| **RECOVERING** | *inside the hole → fill it* | hold aside | count, discard |

While a hole is open, nothing is applied. Retransmissions land in one buffer (indexed by
position in the hole, so they sort themselves) and continuing live data in another. When
the hole fills, the recovered packets are applied in order, then the held-aside ones,
then normal service resumes. If the repair times out, the loss is written off and
reported. Either way the receiver returns to LIVE — it can't get stuck.

All of that exists to protect one property:

> `apply()` is called exactly once per sequence number, in ascending order.

`apply()` is where a real handler would update the order book. Here it just counts.

## Testing failure

Point the repair channel at a port nobody is listening on. Every gap then fails cleanly
and `lost` becomes non-zero, while the receiver keeps running:

```sh
./sub -R 39999 &
./pub -n 100 -i 5 -d 12
```

Because the publisher logs every packet it withholds, recovery is verifiable rather than
a matter of trust — expand the `RESYNC ok` ranges from the receiver, diff them against
the publisher's `DROP` lines, and the two sets match exactly.

## Limitations

- **No order book.** `apply()` is a no-op, so ordering bugs would have no visible effect.
- **Skipping an unrepaired hole would be wrong with a real book.** On failure the receiver
  jumps forward and continues. A real one would invalidate the book and re-snapshot, since
  the missed updates may have deleted price levels that nothing will ever remove again.
- **No A/B line arbitration.** Real feeds publish everything twice over separate networks
  and take whichever copy arrives first, which eliminates most loss before repair is needed.
- **No snapshot service.** A real late joiner fetches a snapshot and buffers incrementals
  until it's in sync. This one starts from wherever it happens to land.
- **Repairs run over UDP.** Real gap-fill channels use TCP, because a recovery channel that
  can itself lose packets is a poor recovery channel.
- **No heartbeats.** If the publisher stops entirely, the receiver reports nothing wrong —
  a dead feed and a quiet feed look identical.
- **Sequence numbers are compared with `<` and `>`,** which is wrong on a wrapping `uint32_t`
  counter: past 4,294,967,295 a real gap would be misread as a duplicate. The fix is RFC 1982
  serial arithmetic. Left alone deliberately — the wrap is decades away at any plausible rate.

## Layout

```
sub.c         receiver: state machine, gap detection, recovery
pub.c         publisher: sends, drops on purpose, serves retransmissions
mdpacket.h    wire format, shared so both ends agree byte for byte
```

The wire format is shaped like a real binary exchange protocol: fixed 20-byte records so
every field sits at a known offset, big-endian because that is network byte order, and
prices as scaled integers (`1013764` means `101.3764`) because money should never be a
float. A `_Static_assert` fails the build if struct padding ever changes the size.

## On AI assistance

I used Claude Code to set up the project skeleton and review my code, but the core logic is my own. What mattered to me was not whether I used the tool, but whether I could use it to actually understand this area — and explain my own code in the end.
