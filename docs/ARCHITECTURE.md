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

## Tables that change

`ProgramInfo::streams` has every stream that the PMT names anywhere in the file, `ProgramInfo::pmts` each
PMT with other content than the one before and the packet from which it counts. `StreamInfo::parts` says
where a stream really is and on which PID:

- Broadcasters send a new PMT up to a second before the change. The old stream goes on until the first
  PES packet of the new one on its PID, or for two seconds.
- A video that only moves to another PID stays the same stream, so that it can be edited in one piece.
  Another codec on the same PID is another stream.
- The program number makes a program; its PMT can move to another PID.

A PES packet without PTS in which no picture begins belongs to the picture before (`PesUnit` is a picture
then, not a PES packet).

## Encrypted programs

PES headers are encrypted as well, so stamps can be neither read nor changed. `PesUnit::sealed()` units
have the time of their arrival instead. A clip with them keeps the clock of the file
(`TrackPlan::clockOffset`), its packets go on as they are, and the PIDs with ECMs (`ProgramInfo::keys`)
and EMMs (`FileIndex::entitlements`) are taken along. `openFiles()` announces the jump of the clock
with `discontinuity_indicator` where such a file repeats.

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
already, a null packet. The PCR is the time of the slot.

`ReceiverModel.h` has the buffers of a receiver (H.222.0, 2.4.2). A packet waits while the transport
buffer of its PID, or the one for tables, has no room; a stream waits until the PMT that names it has been
sent. When a delay is added to the stamps, packets are sent earlier than in the file, compared to their
stamps, and fill the buffers for coded data. `findLeads()` works out how long each frame can wait for room
without making others late: it plays the multiplexer through and lets frames wait less where that fails,
pictures first.

`planTimeline()` plays this through with whole frames to find a rate at which no frame is late. A file
with a constant rate keeps its rate if no frame is more than 0.2 s late with it. What is late is added
to all stamps (`TimelinePlan::delay`).

`openFiles()` is the other way: it passes all packets on in their order and only changes the
stamps, counters and table versions in place.

## CBR and VBR without a new multiplex

With `RateMode::Constant` or `Variable`, `openFiles()` takes the null packets out and sends the
other ones through a queue: at a constant rate each slot gets the next packet that is due or a null
packet, at a variable rate a packet leaves at its time, or later when the peak is limited. Each PCR
is moved by the time that its packet has waited, so it stays exact. Waiting packets also move the
PCRs apart; then PCRs without payload are put in between (`kPcrLimit`, 40 ms).

The rate of the file is left as it is, unless a PCR or PTS is missing (`FileSource::incomplete()`). Then
the same queue makes room for it: at the constant rate of the file if there are null packets, else between
the other packets.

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

`tests/Standard` checks a stream against H.222.0: syntax, counters, tables, clocks, distances of PCR and
PTS, `splice_countdown`, keys of encrypted streams, and the receiver model with its buffers. It shares no code
with `tscore`. The groups `standard`, `tables`, `encrypted`, `intervals`, `parts`, `slow`, `gaps` and
`splicepoint` check their sources with it as well as every output.

## Other times in a stream

`PesTools.h` moves ESCR and TREF in the PES header and `DTS_next_AU` in the adaptation field as far as
PTS and DTS move. TREF follows the DTS, because a layer names the access unit of its video with it. OPCR
is taken out, and the legal time window is marked as not valid when the multiplex changes.

## Limits

- Only whole programs with video or audio can be edited. Encrypted ones can be cut and merged, but not joined
  or repeated; sound and picture can end up to a second apart there.
- If the video changes its codec within a file, only the part before can be edited.
- `openFiles()` keeps the order of the packets, so it cannot repair a source that overfills the buffers of a
  receiver.
- The start of a clip is always a key frame; nothing is encoded to make another start possible.
- The size of the picture buffer is taken from the timing of the file, not from the parameters of the codec.
  The rate of its transport buffer is only known for MPEG-2, H.264 and H.265.
