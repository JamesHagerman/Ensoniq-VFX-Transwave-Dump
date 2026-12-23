# Ensoniq VFX Transwave dumper

Extracts the transwaves and samples from the Ensoniq VFX directly from its ROM
dumps. No
emulator or audio recording is involved: the OS ROM says where each wave is and
how it is played, and the wave ROMs hold the samples.

## OS ROMs

The tool also needs the VFX OS v2.10 ROMs, which are not included here. Dump
them from your own VFX and save them as:

| File | Size | SHA-1 |
|------|------|-------|
| `vfx-v210b/vfx210b-h.bin` (high bytes) | 65536 | `8e07f69d53f80885d15f624e0b912aeaf3212ee4` |
| `vfx-v210b/vfx210b-l.bin` (low bytes) | 65536 | `2a125b92ffa02ae9d7fb88118d525491d785e87e` |

The table addresses are specific to this OS version, so others will not work.

## Usage

    gcc -O2 -Wall -o transwaves transwaves.c -lm
    ./transwaves                    # writes out/native/, out/2048/ and out/samples/
    ./transwaves -s 256 -n 64       # 64 frames of 256 samples
    ./transwaves -z                 # every key zone, not just the lowest
    ./transwaves -l                 # list all 109 waves and their key zones

- `out/native/NAME_256.wav` (or `_512`): the exact 12 bit ROM samples, left
  justified in 16 bits, one cycle after another. Indexed transwaves only.
- `out/2048/NAME.wav`: every transwave, resampled to 2048 samples per frame by
  band-limited (Fourier) interpolation. The level is only reduced, for the whole
  table at once, if a peak would otherwise clip. The files carry a `clm ` chunk
  giving the frame size.

- `out/samples/NAME.sfz`: each of the other 92 waves as an SFZ instrument, with
  one WAV per key zone holding the exact ROM samples. Key zones, start points,
  loops and tuning are the ones the OS uses. The WAVs also carry the root note
  and loop in a `smpl` chunk.

A few loops have a fractional length, which SFZ cannot express. There the loop is
rounded to the nearest sample, which can put a short loop a few cents out. The
`smpl` chunk keeps the fraction. ALL-WAVES is the whole wave memory as one loop.

`main.c` is the original experiment and is not used.

## How the VFX plays transwaves (OS v2.10)

Wave `n` (0-108) has a 9 character name at `C123D4 + 9n`. The word at
`C14A4A + 2n`, added to `C12CEC`, gives its first key zone record:

| Offset | Size | Meaning |
|--------|------|---------|
| 0  | word | tuning, signed, 1/256 semitone |
| 2  | long | start address; low byte = highest key of the zone (127 = last zone) |
| 6  | long | loop start or cycle length; low byte = flags |
| 10 | long | end address |

Addresses are `sample address << 9`. If flag bit 7 is set the wave is a
transwave, and the routine at `C07B8A` sets the loop for position 0-127:

- **Indexed** (flags `80 + count`): SPECTRL-X, DIGITAL-X, VOCAL-X, DOCTOR-X,
  INHARM-X, SYNCHRO-X, OMEGA-X, ESQBELL-X. Single cycles stored back to back:
  `frame = position * count >> 7`. Cycles are 256 samples, or 512 if bit 31 of
  the length is set (DOCTOR-X).
- **Swept** (flags exactly `80`): FORMANT-X, PLANET-X, ELECTRO-X, PULSE.1-X,
  PULSE.2-X, RESONANT1-4. There are no stored frames. The loop end is fixed and
  the loop length is scaled by `2^(shift / 3072)`, where `shift` is
  `(position << 8) * range >> 16` and `range` is the top word of the start
  field. The same shift is added to the pitch, so the harmonics move while the
  fundamental does not.

## How the VFX plays the other waves

The same records are used, without flag bit 7. The first zone whose highest key is
at or above the note is chosen (`C0AEDA`). The flags index the table at `C12CC4`,
which gives the OTIS control byte (`C0B1C8`):

| Flags | Control | Playback |
|-------|---------|----------|
| 0 | `03` | one-shot |
| 1, 2 | `0B` | forward loop |
| 3 | `1B` | ping-pong loop |

A sample plays at its original rate, 29762 Hz, when `note * 256 + tuning` is 0
(`C07CE0`).

Not exported: the start offset, reverse and MULTI-WAVE options, which are program
parameters and not part of a wave.

## Sample format

Samples are 12 bit: 8 bits from U14 (addresses `00000-7FFFF`) or U15
(`80000-FFFFF`) and 4 low bits from U16.

- U14 sample at `A`: `u14[A]`, **high** nibble of `u16[A]`
- U15 sample at `A`: `u15[A + 1]`, **low** nibble of `u16[A]`

MAME (`init_denib`) uses the nibbles the other way round and has no offset. The
evidence for this mapping:

- `tests/check_nibbles.py`: in smooth passages it lowers the noise to the level
  expected of true 12 bit data. The MAME mapping is noisier than leaving the
  nibbles out.
- Loops are followed by a copy of their first samples. In `u15.bin` those copies
  are one byte later than in `u14.bin`.

Whether the U15 offset is in the real chip or only in this dump is not known.
The schematic would confirm the nibble wiring.

## Tests

- `python3 tests/check_nibbles.py`: the nibble mapping. Standard library only.
- `python3 tests/verify_against_os.py`: runs the real OS code in a 68000 emulator.
  Compares the loop registers for every transwave, key zone and position, and the
  key zone and registers for every other wave and key. Needs `pip install unicorn`.

# Original notes

These predate the work above. In particular the samples are 12 bit, not 8.

This is (the start of) an attempt to write a tool to dump the Transwaves (and all other samples) from the Ensoniq VFX.

These transwaves are somewhat unique (in my opinion) and being able to export then and use them on other wavetable synths is tempting.


## How the Ensoniq VFX samples are stored and accessed by the hardware

The Ensoniq VFX has 16 bit samples (says Wikipedia)

So, the VFX ROM's are 0x80000 bytes long. (524288 bytes)
That means 524,288x 8-bit samples each.
or 262,144x 16-bit samples each.

There are two sample ROMs and one "NYB"/nibble ROM.... but that ROM does not appear to be on the
same bus for some reason. But then why does the VFX have 3 ROM chips?
Third ROM apparently holds "nibbles" to extend the other two ROMs and provide additional sample bits.

So either the VFX ES5505 is loading 16+4 bit samples
Or 8+4 bit samples

VFX's ES5505 chip reads 16 bit samples from a 20-bit wide address space called "sound memory".

Based on the schematic, the ROM's only have 8 data lines. And that both ROMs share those same 8 data lines.
And we know that there are different samples on the second ROM.

And we know from the labels on the data bits of the third ROM (split between HDA** and LDA**) that it's for nibbles that "pad" the first and second ROMssample bit depth

And that is supported by the MAME source code for the es5505/es5506 driver.

Buuuut the third ROM is NOT wired up to the data bus for the "sound memory", while the other two ROMs are!

Which suggests that the Ensoniq VFX totally has 8-bit samples stored in a 20-bit long address space.

## Loading those into audacity

Importing the raw data from both as 8-bit or 16-bit samples works as expected. But using 16-bit,
the samples play back twice as fast.

Loading them as "unsigned 8-bit pcm" NOTICABLY clips the waveform

 


 nibble is 4 bits
 byte is 8 bits
 word is 2 bytes, 16 bits