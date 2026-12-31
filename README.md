# TsEditSender

Cuts, joins and retimestamps MPEG transport streams and sends them over RTP or UDP, any number
of files at the same time. For Windows and Linux, in C++20 with Qt 6.

![The editor](docs/editor.png)

- **`tscore`** - everything about transport streams as a library, without Qt or any other
  dependency.
- **`TsEditSender`** - the desktop program.
- **`tstool`** - the same functions on the command line, for scripts.

Nothing is encoded again: pictures and sound stay as they are, only the multiplex is new.

## Editor

Add files on the left, choose a part with **I** and **O**, add it with **Enter**. Clips in one
row are joined. Each further row becomes another program, so files can also be merged side by
side into one stream.

| | |
|---|---|
| Start of a clip | The key frame at or before the position; decoding cannot start anywhere else. Pictures that refer to the part cut off (open GOP) are left out, and the DTS stays even across the join. |
| End of a clip | Before a key frame, or with **End with any picture** at any picture. Up to a few pictures more can stay then, because others need them. |
| Sound | Cut to single frames, so that a join is exact to half a frame (about 10 ms) and does not add up over many joins. For AAC, MPEG audio, AC-3 and E-AC-3; other codecs are cut at PES packets, see [Codecs](#codecs). |
| Different codecs | Get a PID of their own when they change. Not every receiver follows that; the program says so. |
| Tables | PAT, PMT and SDT are written anew, and the CAT for encrypted programs. EIT, NIT and TDT are left out. Where the PMT changes within a recording, it changes in the output too. |
| Encrypted programs | Can be cut and merged, but not joined or repeated: their time stamps cannot be read or changed. CAT, ECM and EMM come along. |
| SCTE-35 | `pts_adjustment` is corrected with the time stamps. |

Keys: Left/Right one picture, Page Up/Page Down one key frame, S split, Delete remove,
Ctrl+wheel zoom in the timeline. Edges and clips can be dragged with the mouse.

Besides PCR, PTS and DTS, the rarer times move along: ESCR, TREF, `DTS_next_AU` and SCTE-35.

**New time stamps, CBR or VBR...** in the menu of a file keeps all packets and tables and only writes PCR,
PTS and DTS anew, from a start value of your choice.

## Packet formats

The standard has packets of 188 bytes; broadcast systems and discs add something around them. The
format of a file is found automatically, and all of them can be edited and sent.

| Bytes | From | Read | Written |
|---|---|---|---|
| 188 | H.222.0 / ISO/IEC 13818-1 | yes | yes |
| 192 | M2TS, Blu-ray: time of arrival before each packet | yes | yes, with the time in the output |
| 204 | DVB, ISDB: 16 bytes behind it | yes; if they are Reed-Solomon parity, up to 8 wrong bytes in a packet are repaired | yes, with parity |
| 208 | ATSC: 20 bytes behind it | yes; up to 10 wrong bytes are repaired | yes, with parity |
| 188 or 204, raw DVB | recorded before the receiver has undone it: inverted sync bytes, energy dispersal | yes | no |

For a file the type in the save dialog decides, or `--packets 204` on the command line. RTP and UDP
always carry packets of 188 bytes, as RFC 2250 asks for.

## Codecs

All stream types of H.222.0 / ISO/IEC 13818-1 (up to 0x36, and 0x7F) are recognised, and the usual ones
from outside it. Timed text, TEMI, IPMP and MPEG-4 systems data are passed on with their time stamps.
Nothing is decoded for editing and sending; only the headers are read.

| Video | Key frames, picture size | Picture in the editor |
|---|---|---|
| MPEG-1, MPEG-2, H.264, H.265, H.266, EVC, AV1, VC-1, AVS, AVS2, JPEG 2000, JPEG XS | from the stream | if FFmpeg has a decoder for it; H.266 needs FFmpeg 7 |
| AVS3, MPEG-4 part 2 | key frames only (MPEG-4: from the flags of the transport stream) | as above |
| Extra layers and views: LCEVC, SVC, MVC, MVCD, 3D views, temporal layers, enhancement layers and tiles of H.265 and H.266, auxiliary video | cut at the same pictures as the video they belong to | the video without the layer |

| Audio | Cut |
|---|---|
| MPEG audio, AAC (ADTS, LATM), AC-3, E-AC-3 | to single frames |
| MPEG-H 3D Audio, AC-4, Dolby TrueHD, DTS, Opus, LPCM, SMPTE 302M, AVS audio, MPEG-4 audio without ADTS or LATM | at PES packets |

Many FFmpeg builds have no decoder for EVC, JPEG XS, AVS2 and AVS3 (they need libxevd, libsvtjpegxs,
libdavs2 and libuavs3d), and none for most AVS+ streams. The editor then says that the picture
cannot be decoded; cutting and sending work all the same.

AV1 has to be registered as `AV01` in the PMT, as the AOM specification says. FFmpeg (up to 9.1 at
least) leaves that out, so AV1 from FFmpeg shows as "Private data". That and any other unknown
stream is passed on with its PTS and DTS, but without key frames to cut at.

## Sender

![The sender](docs/sender.png)

Each channel sends one or more files, or the timeline of the editor directly.

| Mode | Packets | PCR, PTS, DTS | When a file ends or repeats |
|---|---|---|---|
| Rebuild the multiplex | new | new | no gap at all |
| Keep packets, continuous stamps | all stay, also EIT and other tables; a PCR or PTS is added where the standard wants one | go on; an encrypted program keeps its own, and the jump is announced | a gap of some milliseconds where sound and picture have different lengths |
| Keep every bit | exactly the file | as in the file | the stamps jump |

RTP follows RFC 2250: payload type 33, seven TS packets in a datagram (fewer in a pause of a VBR
stream), a 90 kHz time stamp from the clock of the stream. Multicast, TTL, DSCP and the network interface can be chosen, IPv4 or
IPv6. Windows ignores DSCP unless a QoS policy allows it.

Datagrams leave at the time that the recovered clock gives them. **Delay in µs** shows how
exactly that works on the computer at hand.

## CBR and VBR

**Bitrate** can be chosen for the timeline in the editor, for each channel, and in **New time
stamps, CBR or VBR...** for a new file.

| Bitrate | What is sent or written |
|---|---|
| As in the file | Every packet at its time in the file. Only with **Keep packets**; **Keep every bit** always does it. If PCRs are more than 100 ms or PTS more than 700 ms apart, the missing ones are added, at a constant rate in place of null packets. |
| CBR, automatic | Constant: the rate of the file if it is constant, else the lowest one at which every picture arrives in time and some room is left. Null packets fill the rest. |
| CBR, fixed rate | Constant at a rate of your choice |
| VBR | Variable: no null packets, each packet leaves when it is due |
| VBR, limited peak | Variable, but never faster than the given rate |

The PCRs get the values for the new places of their packets, so they are exact. With **Keep
packets** all other packets stay in their order, and PCRs are added where they would be more than
40 ms apart. A rate that is too low is refused, with the lowest one that works. A timeline or
**Rebuild** only warns about it, unless it is repeated endlessly at less than its average rate, or
tables and clocks alone need more.

The media list, the channels and the analysis show what a file or an output is.

## The standard

The output follows H.222.0 / ISO/IEC 13818-1 where the source does:

- a PCR at least every 100 ms (40 ms when the multiplex is new), a PTS at least every 700 ms and at
  the start of each clip
- a new PMT version for each change, before the first packet that needs it
- the receiver model: tables and sound are sent no faster than its 512-byte buffers run empty, and sound
  and pictures do not wait longer than there is room for them. Pictures in time come first if a rate
  is too low for both.
- gaps in the counters that a source announces stay announced; `splice_countdown` stays only where it
  still leads to the splicing point

With **Keep packets** the order of the packets stays, and with it what the source does to the buffers of
a receiver; at a rate that is only just enough, data waits longer there. Program streams (`.mpg`, `.vob`)
are not supported. The tests check these rules with a checker of their own; that is no certificate, and
the program has not been checked with a professional analyser.

## Clock recovery

![The analysis](docs/analysis.png)

Every packet gets a time from the recovered clock. Cutting, joining, stamping and sending all
work with these times.

- **PCR**: jumps are closed and single wrong values left out. With a constant rate, a line
  through all PCRs takes out the jitter. With a variable rate every PCR counts.
- **No PCR**, or one that has nothing to do with the stamps: the clock comes from DTS and PTS and
  the positions of the frames.
- **PTS and DTS** that are wrong, run backwards or have jumped away from the clock are replaced.
  Missing ones are computed from the picture order (H.264, H.265, MPEG-2) and the frame rate, or
  from the number of audio frames.
- **Output**: each PCR is the exact time of its packet at the output rate. Before writing, the
  multiplexer is played through to find the lowest rate at which no picture is late or has to be sent
  earlier than in the file for that.

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) has the details and shows how to use `tscore` in
another program.

## Build

### Windows

Visual Studio 2022 or 2026 with **Desktop development with C++**, and Qt 6.8.3 for MSVC in
`C:\Qt\6.8.3\msvc2022_64`. For the pictures in the editor also a shared build of FFmpeg 6.1 or
later in `deps\ffmpeg`; without it everything else works.

1. Open `TsEditSender_vs2022.sln` or `TsEditSender_vs2026.sln`.
2. Choose **Release** and **x64**, then **Build > Build Solution**.
3. Start `out\vs2022\Release\TsEditSender.exe` or `out\vs2026\Release\TsEditSender.exe`. All DLLs
   are next to it.

`scripts\build.bat 2022` or `scripts\build.bat 2026` builds and tests on the command line.

**[docs/BUILD_WINDOWS.md](docs/BUILD_WINDOWS.md)** has every step from an empty computer: what to
install, other folders for Qt and FFmpeg, CMake, tests, passing the program on, and what to do
about errors.

From Linux, `scripts/build_windows.sh` does the same on a Windows computer over ssh, with both
versions side by side. The computer to use goes into `scripts/windows.local`, see the start of the
script.

### Linux

```bash
sudo apt install build-essential cmake ninja-build pkg-config qt6-base-dev libavcodec-dev libswscale-dev
cmake -G Ninja -S . -B build
cmake --build build
ctest --test-dir build -j 14
build/bin/TsEditSender
```

## Command line

```bash
tstool info in.ts
tstool cut in.ts out.ts --in 1:30 --out 5:00
tstool join out.ts first.ts second.ts
tstool merge out.ts first.ts second.ts          # as two programs
tstool restamp in.ts out.ts --start 10:00:00
tstool restamp vbr.ts cbr.ts --cbr --bitrate 8000000
tstool restamp cbr.ts vbr.ts --vbr
tstool restamp in.ts out.ts --original --packets 204  # the same packets, with parity
tstool send rtp://239.1.1.1:1234 a.ts b.ts --loop
tstool send rtp://239.1.1.1:1234 a.ts --cbr     # automatic rate
```

`tstool` without arguments lists all options.
