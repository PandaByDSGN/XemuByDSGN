# xemu Optimized · v1

This branch preserves the first playable CPU experiment. The translator clears all eight MMX tag bytes together. On supported x86-64 hosts, the packed multiply helper tries four single-precision products at once. It falls back to the original per-lane operations when the inputs, results or floating-point state require them.

## Building on Linux

Start with a fresh checkout and install the standard xemu build dependencies for your distribution. See [the Linux workflow](.github/workflows/build-linux.yml) and [Debian package requirements](debian/control). These commands build the branch as it stands. The changes are already applied.

```sh
git clone --branch codex/optimized-v1 --single-branch https://github.com/PandaByDSGN/XemuByDSGN.git xemu-optimized-v1
cd xemu-optimized-v1
./build.sh -j2
```

The build script replaces `dist/` and puts the executable at `dist/xemu`. Keep your existing installations and profiles separate. Use your own firmware and an independent copy of your Xbox hard disk for testing.

The benchmark executables were built on x86-64 Linux with Clang 23.1.3, LLD, ThinLTO and an x86-64-v3 target. The standard script uses platform defaults, so a fresh build can differ in code generation. Both versions share the same pre-optimization source tree, `0b44d38c88e265474205461d007933326d867fca`. This includes opt-in frame and settings diagnostics. Leave recording disabled for timing.

## Offline comparison

A is the matched build before the CPU changes. B is this version. Each cell shows total xemu process CPU time in milliseconds, A → B, even when B ran first. Timing used seven repeated guest loops derived from Jet Set Radio Future and Unreal Championship, including a deliberate cache-conflict test. Tracing ran separately.

| Workload | A first | B first | Process CPU saved | Emulation-thread user cycles saved |
|---|---:|---:|---:|---:|
| Seven phases | 350.125 → 299.035 | 351.618 → 300.925 | 14.50% | 15.30% |
| Excluding the copy | 286.060 → 273.364 | 283.672 → 270.928 | 4.47% | 4.91% |
| Forced scalar fallback, seven phases | 418.478 → 371.694 | 421.847 → 365.867 | 12.23% | 12.44% |

The copy loop accounted for 75% of the process time saved in the original test. With that loop excluded, the elapsed-time difference was inconclusive. The return and forced-conflict controls each took more process CPU in both orders of the original test. This did not repeat consistently on the fallback workload.

All 340 saved state files matched across 12 offline launches. Execution peaked at 84°C with no new throttling during those runs. The automated tests used an 89°C cutoff.

## What to check in gameplay

Use separate copies of the same initial state. Match controller input, renderer, internal resolution, shader cache warmth and audio settings. Compare the same cutscene and a fixed gameplay route. Check guest progress, picture and sound before timing. For timing, disable tracing and capture, keep normal playback on and alternate which build runs first. Compare total process CPU time, frame intervals, elapsed time and throttling at equal guest progress.

The two versions use different benchmark mixes. Their percentages cannot be used to rank them against each other. The offline tests do not establish game-wide speed, cooling, frame accuracy or audio quality.
