# openpen-aid — OpenPenOS Clean-Room AI Service (OCR & Speech)

`openpen-aid` is a standalone, framework-agnostic system daemon providing hardware pen-tip scan stitching, printed & handwritten bilingual OCR, PDM microphone speech capture, offline ASR, and live runtime model hot-swapping over a local Unix domain socket (`/run/openpen/ai.sock`).

Any application on OpenPenOS—including **OpenFalcon** MiniApps, Python scripts, Qt/GTK/Wayland native apps, C/C++/Rust binaries, or shell scripts—can consume its HTTP + NDJSON event stream API directly without linking inference libraries.

## Architecture

- **Zero-Drop 120fps Pen-Tip Scan Stitcher (`src/scan_stitcher.cpp`)**:
  - Reads factory ROI calibration from Rockchip `vendor_storage` ID `0x0d`, drives `/sys/class/leds/scan-white/brightness` with a hard 12s hardware watchdog, and runs closed-loop `p96` highlight anti-saturation exposure control on `SC031GS`.
  - Aligns frames via **OpenCV 4.6** pyramidal Lucas-Kanade optical flow (with forward-backward consistency check + RANSAC), radix-2 FFT phase correlation fallback, keyframe-anchored drift elimination, **Manifold Pushbroom narrow-slit mosaicing**, and **Efros–Freeman dynamic-programming minimum-error seam** composition, automatically oriented for `right` (`0°`) vs `left` (`180°`) pen grip.
- **OCR Engine (`src/ocr_engine.cpp`)**:
  - Pluggable `IOcrBackend` interface (`backend: "onnx"`). Default v1 model: **`ppocrv5-mobile`** (`det.onnx` + `cls.onnx` `0°/180°` + `rec.onnx` CTC, supporting Chinese + English printed & handwritten text).
- **ASR Engine & PDM Capture (`src/asr_engine.cpp`)**:
  - Pluggable `IAsrBackend` interface backed by `sherpa-onnx` C API (`sense_voice`, `paraformer`, `transducer`, `whisper`, `zipformer_ctc`, `dolphin`, `fire_red_asr`, online/offline).
  - Default v1 model: **`sense-voice-zh-en-ja-ko-yue`** INT8 (`zh`/`en` code-switching + punctuation/ITN).
  - Routes RK3566/RK3562 `PDM Receive PATH0 Source Select` to physical `SDI1` dual MEMS microphones and extracts the primary channel directly without stereo phase cancellation.
- **Runtime Model Hot-Swapping (`src/model_manager.cpp`)**:
  - Discovers `/userdata/models/{ocr,asr}/<model-id>/model.json` manifests at runtime, unloading previous weights before loading the new model to stay well within 1 GB RAM budgets.

## CLI Usage (`openpen-ai`)

```bash
openpen-ai status
openpen-ai models
openpen-ai model set ocr <model-id>
openpen-ai model set asr <model-id>
openpen-ai ocr /path/to/image.png [--line]
openpen-ai asr start [source]
openpen-ai asr stop
openpen-ai asr toggle [source]
openpen-ai asr file /path/to/audio.wav
openpen-ai watch   # Stream live NDJSON scan/ASR/model events
```

## Unix Socket HTTP + NDJSON API (`/run/openpen/ai.sock`)

| Method & Path | Request JSON | Description |
|---|---|---|
| `GET /status` | — | Daemon status, `grip_hand`, active models, calibration |
| `GET /models` | — | Discovered OCR & ASR model manifests |
| `POST /models/select` | `{"task":"ocr"\|"asr","id":"..."}` | Atomic runtime model hot-swap (persists to `sys_config.conf`) |
| `POST /ocr/file` | `{"path":"...","single_line":false}` | Recognize PNG/JPEG/Netpbm image |
| `POST /scan/start` / `POST /scan/stop` | `{}` | Software scan start/stop (in addition to `KEY_F13`/`KEY_F14`) |
| `POST /asr/start` / `POST /asr/stop` / `POST /asr/toggle` | `{"source":"...","wait":true}` | Start/stop/toggle microphone speech recognition |
| `POST /asr/cancel` | `{}` | Abort active recording without transcribing |
| `POST /asr/file` | `{"path":"...","lang":"auto"}` | Transcribe 16-bit mono WAV file |
| `GET /events` | — | Persistent `application/x-ndjson` stream (`scan_start`, `scan_result`, `asr_start`, `asr_level`, `asr_stop`, `asr_result`, `model_changed`) |

## License

MIT License.
