# Shellac / vinyl transfer aligner

Puts one transfer of a recording on the time base of another, to a fraction of a
sample. Two transfers of the same record share the music and not the noise, so
once they line up, what they agree on is music and the rest is not. That is how
Declick's stages are judged.

    xfer_align <target> <other transfer> [out.wav] [--match] [--also in out.wav] [--track t.csv] [-v]

- `out.wav`: the other transfer on the target's time base, mono 44.1 kHz float.
- `--match`: also brings its frequency and phase response to the target's
  (511-tap least squares, per second).
- `--also in out.wav`: a processed copy of the other transfer (Declick's output,
  say; same length) through the same steps.
- `--track t.csv`: the timing: target seconds, other seconds, speed %.

Reads whatever `ffmpeg` reads; `ffmpeg` must be on the PATH. A 78 takes about
12 s on a Zen 4.

## How

1. **Speed**: onset envelopes of 30 s pieces, ±10 %.
2. **Drift**: the turntable's speed changes along a side, so no straight line fits.
   The lag and the speed of 10 s windows are tracked together over the whole record,
   then the lag of 4 s windows; the speed may be up to 5 % off the one found, anywhere.
   (Di Sarli's *Don Juan*, 1955: one transfer's speed moves by 4.5 % against the other's.)
3. **Wow**: 60 ms windows every 10 ms at 0.2–2.7 kHz, ±40 ms, tracked; the speed may not jump. It goes by
   the size of the complex correlation, whatever the phase: one transfer of
   *Poema* is a quarter cycle off the other, and either polarity then fits as
   badly as the other (0.77, 0.76).
4. **Flutter**: the delay that explains the cross-spectrum's phase, every 6 ms,
   in five bands up to 9 kHz. The phase the two chains differ by is measured and
   taken out first; it may change over 3 s.

## Reading the output

The coherence is 1 where the two transfers agree and 0 where they share nothing.
*Poema* (Canaro, 1935), the old hissy transfer against three others:

| Hz | 100 | 500 | 1000 | 2000 | 3000 | 4500 | 6000 | 8000 |
|---|---|---|---|---|---|---|---|---|
| new shellac `.flac` | .94 | .94 | .89 | .85 | .77 | .24 | .03 | .02 |
| "fast clean" `.mp3` | .99 | .99 | .97 | .94 | .91 | .44 | .10 | .03 |
| `SortedTango` `.flac` | .99 | .98 | .95 | .92 | .86 | .33 | .06 | .03 |

It falls off at 5.5 kHz between any two of the four, the clean ones as well: above
it the transfers have next to nothing in common, so a reference says nothing there.
The limit is this recording's, not the aligner's.

## Build

    cmake -B build
    cmake --build build --config Release
    ctest --test-dir build -C Release

The test makes a recording and a second transfer of it, 4 % off speed with a 1.5 %
drift, wow, a quarter-cycle phase shift and noise, and checks the timing found; then
the same with a 5 % drift over 170 s. It takes about 40 s.
