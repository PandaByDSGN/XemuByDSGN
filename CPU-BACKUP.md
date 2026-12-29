# xemu CPU Test · v2

This branch preserves the combined CPU experiment. It avoids copying the lookup key on a translation-block cache hit, specializes dispatch for the Xbox CPU and clears the eight MMX tag bytes in one store. Selected 128-bit XMM loads commit directly to the destination after the complete load succeeds. The revised four-lane multiply helper checks precision state early and uses the original scalar operations when the fast path is ineligible.

## Building on Linux

Start with a fresh checkout and install the standard xemu build dependencies for your distribution. See [the Linux workflow](.github/workflows/build-linux.yml) and [Debian package requirements](debian/control). These commands build the branch as it stands. The changes are already applied.

```sh
git clone --branch codex/cpu-optimized-v2 --single-branch https://github.com/PandaByDSGN/XemuByDSGN.git xemu-cpu-optimized-v2
cd xemu-cpu-optimized-v2
./build.sh -j2
```

The build script replaces `dist/` and puts the executable at `dist/xemu`. Keep your existing installations and profiles separate. Use your own firmware and an independent copy of your Xbox hard disk for testing.

The benchmark executables were built on x86-64 Linux with Clang 23.1.3, LLD, ThinLTO and an x86-64-v3 target. The standard script uses platform defaults, so a fresh build can differ in code generation. Both versions share the same pre-optimization source tree, `0b44d38c88e265474205461d007933326d867fca`. This includes opt-in frame and settings diagnostics. Leave recording disabled for timing.

## Offline comparison

A is the matched build before the CPU changes. B is this version. Each cell shows total xemu process CPU time in milliseconds, A → B, even when B ran first. The eight repeated guest phases used calls, returns, copies, matrix operations and counters derived from Jet Set Radio Future and Unreal Championship. Tracing ran separately.

| Workload | A first | B first | Process CPU saved | Emulation-thread user cycles saved |
|---|---:|---:|---:|---:|
| Eight phases | 1,038.893 → 873.466 | 1,039.162 → 867.403 | 16.23% | 16.21% |
| Excluding both copies | 899.055 → 789.769 | 903.602 → 789.766 | 12.38% | 12.25% |

Both selections finished sooner in both orders. Removing the two copies and the favorable matrix phase reduced the process saving to 9.32%. All 214 state files matched across 30 offline launches. Median timed peaks were 77°C for A and 78°C for B. The highest launch temperature was 80°C with no new throttling. The automated tests used an 89°C cutoff.

A separate reconstruction of an Unreal Championship firmware loop was inconclusive. Process time rose from 90.051 to 99.421 ms in the first order and fell from 96.065 to 87.340 ms in reverse. The two changes largely canceled out. This loop used inferred instructions and synthetic inputs. All 42 state files from those follow-up checks matched, including tests of consecutive multiplies, NaNs and precision flags.

## What to check in gameplay

Use separate copies of the same initial state. Match controller input, renderer, internal resolution, shader cache warmth and audio settings. Compare the same cutscene and a fixed gameplay route. Check guest progress, picture and sound before timing. For timing, disable tracing and capture, keep normal playback on and alternate which build runs first. Compare total process CPU time, frame intervals, elapsed time and throttling at equal guest progress.

The two versions use different benchmark mixes. Their percentages cannot be used to rank them against each other. The offline tests do not establish game-wide speed, cooling, frame accuracy or audio quality.
