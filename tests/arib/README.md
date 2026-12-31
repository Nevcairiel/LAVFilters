# ARIB caption regression

LAV Splitter exposes MPEG-TS ARIB caption packets as DirectShow `MEDIATYPE_Subtitle`,
subtype `{7524A2C6-EBA4-45E0-8A5D-350BE431187C}` and `FORMAT_SubtitleInfo`.
Rendering requires a downstream filter or player that understands STD-B24.
The regular subtitle selection rules apply. The fixture has no default or forced
disposition, so it stays off unless selected manually or by a language preference.

## Running the tests

Build LAV Splitter in Release and use the matching Visual Studio Native Tools
prompt from the repository root. The script builds both tests and runs the
standalone parser checks. Generating the test TS requires Python 3 and an FFmpeg
CLI with lavfi and the MPEG-2 video encoder in PATH. Choose a new output filename
for each generated file. The graph loads the specified filter directly, without
registering it or modifying player settings.

~~~bat
tests\arib\build.cmd
python tests\arib\fixture.py bin_build\arib\fixture.ts
bin_build\arib\x64\graph-regression.exe bin_x64\LAVSplitter.ax bin_build\arib\fixture.ts
~~~

For Win32, use the x86 prompt and substitute `x86` and `bin_Win32`. To exercise
deep searches, generate another file with `--deep` and run the same graph test
on it. This adds about 316 MiB of null packets around the 136.3-second cue.

The synthetic stream contains black video and a single Profile A caption PID.
It omits the ISO 639 descriptor so that only a valid management group can
supply the Japanese language. The test checks the following behavior.

- Enumerate the native subtype, Japanese LCID, language and track name.
- Preserve default, empty, forced-only, disabled, advanced and explicit language selections.
- Restore an active cue and exclude expired text after a seek.
- Preserve original bytes during normal playback. At 26:30 and 27:41, the timed
  replay copy should have 72.7 and 1.7 seconds left, respectively, with a valid CRC.
- Deliver early PES packets once at their original timestamps. A subtitle at or
  beyond the segment stop must leave video delivery intact.
- Toggle subtitles at the rendered video position and retry an identical seek.
- Reject either QueryAccept or ReceiveConnection, restore the previous selection
  and connection, then retry. An ARIB-only sink can remain connected when off.
- Interrupt a delegated media type change with a seek or stop during delivery.

## Recovery scope

A separate file-only FFmpeg reader probes absolute, seekable local MPEG-TS
paths. Network, live and unrelated custom inputs use normal delivery. Missing
language detection is limited to 32 MiB and 250 ms per probe. Seek recovery is
limited to 544 MiB of reads and a one-second deadline, with up to two additional
500 ms allowances when extending a search across matching management groups.
Early packets are limited to five seconds of lead, 256 samples and 1 MiB.

Recovery handles complete single groups for the first announced language of a PID.
Only a replay copy with a terminal relative TIME sequence and clear-screen command
can be shortened, at 100 ms resolution. Untimed cues retain their original bytes.
Linked groups, incremental screens and external glyph history may require additional
packets. The graph verifies sample delivery, timing and CRCs. Check actual rendering
separately with a compatible player.
