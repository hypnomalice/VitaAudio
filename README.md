# VitaAudio

**Clean-room MIT-licensed low-latency ARM NEON audio mixer & console ADPCM library for PlayStation Vita (`SceAudioOut`).**

## Features
- **Zero external dependencies, pure C11 + ARM NEON, MIT-licensed** (`find_package(VitaAudio)` / `pkg-config vitaaudio`).
- **Low-latency `SceAudioOut` worker thread:** Default `256`-sample grain @ `48 kHz` (**5.3 ms** latency), double-buffered and pinned to ARM Core 2 (`0x40000`) so Core 0 stays free for game logic and rendering.
- **Up to 64 simultaneous voices:** Linear pitch/rate resampling, equal-power stereo panning, click-free per-grain volume ramping, seamless loop points, and gentle soft-limiting (or ARM NEON vectorized saturate-to-S16).
- **Lock-free SPSC Streaming Ring Buffers (`VaudStream`):** Push 32 kHz / 44.1 kHz / 48 kHz PCM straight from console decomps, emulators, or music decoders with automatic resampling to 48 kHz and zero mutex contention on the producer side.
- **Built-in Clean-Room Console Codecs:**
  - **WAV PCM** (8-bit / 16-bit, mono / stereo)
  - **GameCube / Wii DSP-ADPCM** (8-byte / 14-sample frames)
  - **PS1 / PS2 Sony VAG ADPCM** (16-byte / 28-sample blocks)

## Building
```bash
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

### Host Unit Tests
```bash
gcc -std=c11 -O2 -Wall -Wextra -Werror -DVITAAUDIO_HOST_ONLY -Iinclude tests/test_vitaaudio.c src/vaud_codecs.c src/vaud_mixer.c src/vaud_vita.c -lm -o /tmp/test_vitaaudio && /tmp/test_vitaaudio
```

## License
MIT — see [LICENSE](LICENSE).
