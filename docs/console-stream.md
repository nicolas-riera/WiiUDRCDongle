# How a real Wii U streams to the GamePad (measured)

Source: decrypted captures of a PAL Wii U (WUP-101) streaming to its GamePad
on 2026-11-22: about 4 minutes of menus and a reboot, then 3.5 minutes of a
game. The tools are in `tools/`:
- `drcctl wiiu-pair` pairs the dongle as a fake GamePad and prints the
  console's PSK;
- `drcctl sniff 44 N --pcap` captures in monitor mode;
- `drc_decrypt.py` decrypts the capture;
- `drc_analyze.py`, `drc_timing.py` and `drc_mbstats.py` analyze it.

The captures stay in `ref/captures/`, which is not in the repository.

## Video (vstrm, UDP 50120)

- **H.264** is decoded by ffmpeg with Vanilla's SPS/PPS/slice headers.
  Profile High, 854x480 (864 wide, cropped), CABAC, 1 reference frame, one
  slice per frame, split into **5 chunks of 6 macroblock rows**.
- **Rate**: 59.94 fps. Each frame's ts is exactly 16683 or 16684 µs after the
  previous one.
- **Bit rate**: menus 2.6 Mbit/s, game 2.5 Mbit/s. Frames: median 2.7 to 4.2
  KB, p90 about 15 KB, p99 about 20 KB, **max 53.6 KB** (IDR). The GamePad
  takes 53 KB frames without trouble.
- **IDR frames are rare**: 3 in 3.5 minutes of game, 9 in 4 minutes of menus.
  Each one **answers an IDR request** of the pad (`01 00 00 00`, UDP 50110 to
  50010) and comes about 35 ms (2 frames) after it. The pad repeats its
  request until an IDR is decoded: the 212 requests seen during the game were
  3 such runs. There is **no intra refresh sweep**. The console sets the
  "init" flag (byte 2, bit 7) on its IDR frames.
- **Motion vectors point in every direction**, up to 70 px to the left and
  55 px up (`tools/drc_mvstats.py`, ctypes over the ffmpeg DLLs).
- **Quantization is per macroblock and varies a lot inside a frame.** QPs fall
  on steps of 6 (1, 12, 18, 24, 30, 36, plus +1 or +2 variants). Skipped
  macroblocks are about 50 to 57 %, P about 40 %, intra about 3 to 8 %.
  - IDR frames: mostly QP 12, some 18 and 24.
  - **Progressive refinement**: a region that changes is coded at QP 18 to 32,
    then the following frames re-code it as P macroblocks at QP 12, and then
    at **QP 1** (near lossless). It converges within about 30 frames (half a
    second). That is why no compression is visible.
  - On a static screen only the animated parts are re-coded, at QP 1; the
    rest is skipped.
- **Packets**: payload up to **1694 bytes**; we used 1400. Header flags as in
  libdrc. The extended header is `82 00 83 85 06 00 00 00`, and IDR frames get
  `80 82 00 83 85 06 00 00`: the IDR flag comes first, then frame rate,
  force-decode, 6 rows per chunk.
- **Pacing**: a frame's packets are spread over **about 11 to 13 ms**,
  chunk by chunk as the hardware encoder produces them. Chunk i starts about
  i x 2.78 ms after chunk 0 (medians 0, 2.8, 5.7, 8.6, 11.0 ms), even for tiny
  frames; within a chunk, packets are about 0.7 to 0.75 ms apart, tighter in
  big chunks. The gap between
  packets is about 0.7 ms for a 31 KB frame and about 1.4 ms for a 15 KB
  frame, so the instantaneous rate is about 10 to 25 Mbit/s. **Never a burst.**
- **Timestamp**: the frame's ts is its capture time. It is about **6 ms in the
  past** (console TSF) when the first packet arrives.

## Video format packet (astrm type 1, UDP 50121)

One per frame, 32 bytes, always with **seq 0**:
`04 00 00 00 00 00 08 00 | ts (LE) | 80 3e 00 00 80 3e 00 00 08 52 00 00 08 52 00 00 | 00 x 4`.
The size field is 0 and the header word is 0x00080000. Its ts is the **next**
frame's ts, and it is sent about 0.9 ms after that time, before that frame's
vstrm packets (about 11.5 ms after the previous frame's first packet).

## Audio (astrm type 0, UDP 50121)

- Format 1 (PCM 48 kHz), stereo, no vibration.
- **416 samples (1664 bytes) per packet, one packet every 8.667 ms.**
- The ts advances exactly with the samples (8666, 8667 or 8668 µs) and is
  **about 9.8 ms in the past** on arrival: it is the capture time of the first
  sample.
- The seq increments by 1 per audio packet. Video format packets have their
  own seq, which stays 0.

## Other traffic

- **cmd (UDP 50023 to 50123)**: the console sends the UVC/UAC command every
  second, for example
  `01 00 00 00 00 00 00 16 80 08 00 00 80 3e 00 00 00 01 00 02 9e 00 ...`.
  Its byte 0 is 1, whereas libdrc puts mic-enable at byte 4. The pad streams
  its microphone back (UDP 50121 to 50021, about 5 packets per second).
- **UDP 50025 to 50125**: 96 bytes about once a second (`00 00 00 00 58 00 <seq> 00 5a a5 58 00 00 03 ...`).
  Not identified yet.
- **Input**: pad to console, 128 bytes at about 180 Hz.

## What the encryption shows

- The pairwise key (PTK) uses the Nintendo rotation (3 bytes) and the
  Nintendo RSN selectors.
- Group traffic (DHCP) uses a GTK that changes at each association.
- The boot "wake" frame (see `console-wake-frame.md`) is repeated about 380
  times in 90 ms with PN 1. Neither the previous session's PTK (TK, KEK or
  KCK) nor its GTK decrypts it. Its key is still unknown.

## How we replicate it

- `src/video/h264_encoder.cpp`: per-macroblock QP through two callbacks added
  to drc-x264 (`x264_drc_mb_qp_cb`, `x264_drc_mb_bits_cb`). Changed
  macroblocks enter at QP 18 to 40 (finest that fits a 15 KB target), still
  ones are refined to QP 12 then QP 1 within a 4 KB-per-chunk allowance, done
  ones are skipped; an all-skip frame is reused without encoding. IDR at QP
  12 (coarser above 60 KB), only on the first frame and on request.
- `src/video/streamer.cpp`: stamps each tick with the TSF (16683.33 us steps),
  queues the video format packet at +0.9 ms and the chunks from +6 ms.
- `src/drc/session.cpp`: the pacer thread sends chunk i at +2.78 ms * i,
  packets spread over the slot (at least 250 us apart), extended header in
  the console's order; audio stamped 9.8 ms in the past. Packet sizes differ:
  the AIC firmware wedges on IP packets of 1572 bytes and more, so video
  payloads are 1400 bytes and audio packets 288 frames (6 ms).
