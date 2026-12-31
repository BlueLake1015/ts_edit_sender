# How it works

```
             scanFile()                planTimeline()             openTimeline()
file ----> FileIndex (clock, ----> TimelinePlan (what is ----> PacketSource ---> writeFile()
           frames, stamps)         kept, PIDs, rate)          ^           \--> Sender
                   \_________________ openFiles() ____________/
```

`tscore` has no dependency. All times in it are ticks of 27 MHz (`tse::Ticks`).

## Index and clock

`scanFile()` reads a file once and keeps every PCR and every PES packet: position, stamps,
picture type, picture order. That is 64 bytes per picture or audio packet. `recoverClocks()`
does the recovery again with other settings, without reading the file.

`TsReader` hands out plain packets of 188 bytes, whatever is around them in the file, so nothing
behind it knows about packet formats. `PacketFormat` has the parity of DVB and ATSC and the energy
dispersal of DVB. `writeFile()` puts the bytes around the packets again.

`ClockMap` turns the number of a packet into continuous time, starting at 0. PCR jumps split the
file into segments; each has its own distance between time and PCR, so that nothing after this
stage has to care about jumps or about the counter wrapping after 26.5 hours.

- *Constant rate*: 99 % of the PCRs are within 5 ms of a line. Then the line is the clock.
- *Variable rate*: straight between neighbouring PCRs.
- *From the stamps*: a line through (position, DTS) if no frame has to wait more than 1.5 s that
  way, else a rate averaged over half a second. It is set back until every frame is complete
  50 ms before its DTS.

A PTS or DTS becomes a time through its distance to the PCR at its packet. If that is more than
12 s ahead or 1 s behind, the neighbouring segment is tried, then the stamp counts as wrong. Wrong
stamps are replaced by the time of the frame before plus its duration, and by the picture order
for the PTS.

## Codecs

`codecFromPmt()` gives the codec from stream type and descriptors. `VideoParser` reads just enough of
each picture to know whether decoding can start there: `EsParser.cpp` has MPEG-2, H.264 and H.265,
`VideoHeaders.cpp` all others. Without a parser the random access flag of the transport stream counts.
`decoderData()` takes out what only transport streams have, before a decoder gets the picture.

## Cutting and multiplexing

A clip keeps each packet's time relative to its first picture. Joining puts these times one after
the other. At a join the sound of the first clip and the pictures of the second one overlap in the
multiplex, since video is sent earlier than audio; both clips are therefore read at the same time.
On one PID a clip only starts when the one before is complete.

Pictures shown before the key frame of a clip stay if none of them needs the group before
(`firstShown()`); else they are left out, and the key frame gets the last of their times for decoding
(`StreamPlan::decoding`). Without that its DTS would be before the end of the clip in front of it.

A layer (`codecIsLayer()`: LCEVC, SVC, more views, temporal layers...) is never the stream that
decides about cuts. It gets the units whose DTS are those of its video. Streams of unknown types are
treated as data: PTS and DTS keep their distance, whatever is inside.

For every packet slot of the output the multiplexer takes, in this order: tables that are due, a
PCR that is due, the packet whose frame has to be decoded first among those that may be sent
already, a null packet. A packet is never sent earlier than in its source, so that the buffer of
the receiver does not overflow, and the PCR is the time of the slot.

`planTimeline()` plays this through with whole frames to find a rate at which no frame is more
than 0.2 s late, and adds that lateness to all stamps (`TimelinePlan::delay`). A file with a
constant rate keeps its rate if that suffices.

`openFiles()` is the other way: it passes all packets on in their order and only changes the
stamps, counters and table versions in place.

## CBR and VBR without a new multiplex

With `RateMode::Constant` or `Variable`, `openFiles()` takes the null packets out and sends the
other ones through a queue: at a constant rate each slot gets the next packet that is due or a null
packet, at a variable rate a packet leaves at its time, or later when the peak is limited. Each PCR
is moved by the time that its packet has waited, so it stays exact. Waiting packets also move the
PCRs apart; then PCRs without payload are put in between (`kPcrLimit`, 40 ms).

`planFileRate()` plays all packets through that queue before. The index knows for each packet
whether it is a null packet (`FileIndex::nullMap`, one bit), so that the file is not read again. A
frame may wait until 50 ms before its DTS. What goes beyond that is set between clock and stamps,
up to 0.5 s; if that is not enough, or if the rate is below the average, the rate is refused.

## Sending

`Sender` has two threads for each channel. One reads ahead up to 4096 datagrams, the other one
sleeps until the exact time of the next datagram: with `clock_nanosleep` on Linux and a
high-resolution waitable timer on Windows. If it is more than 0.5 s behind, it goes on from there
instead of sending everything at once.

A datagram collects seven packets. With a variable rate it ends after 10 ms at the latest, since
packets after a pause would leave too early with it, and their PCR would be wrong by that time.

## Using tscore

```cpp
#include "tscore/Sender.h"
#include "tscore/Timeline.h"

std::string error;
auto file = tse::scanFile("in.ts", {}, error);

tse::Clip clip;
clip.file = file;
clip.in = tse::fromSeconds(90);
clip.out = tse::fromSeconds(300);

tse::Timeline timeline;
timeline.tracks.resize(1);
timeline.tracks[0].clips = {clip, clip};

auto plan = tse::planTimeline(timeline, false, error);
tse::writeFile(*tse::openTimeline(plan), "out.ts");

tse::Destination to;
to.host = "239.1.1.1";
to.port = 1234;
tse::Sender sender;
sender.start(tse::openTimeline(plan, 0), to, error); // 0: endless
```

## Tests

`tests/TestStream` makes streams whose frames carry numbers and has a demultiplexer of its own, so
that the tests can say which frame is where without trusting the code they test. `ui_tests` works
with the real windows; with a folder and files as arguments it saves pictures of the pages.

## Other times in a stream

`PesTools.h` moves ESCR and TREF in the PES header and `DTS_next_AU` in the adaptation field as far as
PTS and DTS move. TREF follows the DTS, because a layer names the access unit of its video with it. OPCR
is taken out, and the legal time window is marked as not valid when the multiplex changes.

## Limits

- Only whole programs with video or audio can be edited. Encrypted streams can be sent, but their
  PTS and DTS are not readable.
- The start of a clip is always a key frame; nothing is encoded to make another start possible.
- Receivers with exactly the buffer of the standard can have trouble at a join when both clips
  were encoded with a very different buffer fill.
