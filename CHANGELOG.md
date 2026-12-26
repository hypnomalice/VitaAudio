# Changelog

## v1.0.0 — 2026-12-26
- Initial clean-room MIT release of **VitaAudio**.
- Dedicated Core-2 `SceAudioOut` worker thread with configurable grain (256 samples @ 48 kHz = 5.3 ms default).
- 64-voice stereo mixer with ARM NEON fast S16 conversion, soft limiter, equal-power panning, smooth volume ramping, and pitch resampling.
- Lock-free SPSC resampled audio streams (`VaudStream`) for zero-glitch 32 kHz / 44.1 kHz / 48 kHz streaming.
- Clean-room WAV PCM, GameCube/Wii DSP-ADPCM, and PS1/PS2 Sony VAG ADPCM decoders.
