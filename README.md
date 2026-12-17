# emacs-whispr

**English** | [简体中文](README.zh-CN.md)

> Current version **0.4.0** (V4): dual-scene meetings (offline round-table / online with system audio), two-stage far-field DSP (100 Hz high-pass + utterance-level Gaussian normalization), edge-triggered hardware alerts (clamshell mic cut / zero stream / voice isolation) shown as mode-line badges, the 4th ASR engine `apple` (Apple SpeechAnalyzer on the ANE, macOS 26+, zero MB of ONNX models), plus the V3 VAD side-chain denoiser, 480 ms streaming preview, FireRedASR-2 finalization and idle auto-disconnect.

Real-time speech-to-text and meeting transcription inside GNU Emacs on macOS (Apple Silicon): dual-stream capture (microphone + system audio via Core Audio Process Tap without BlackHole), automatic pause-based finalization, bilingual Chinese-English recognition, per-segment audio playback, local SQLite FTS5 archiving, and streaming AI meeting summaries. Built with a pure C/C++/ObjC core (**zero Python**) and an Emacs Lisp frontend.

```
M-x whispr-meeting  →  Live transcript [00:12:34] [Me] ...  →  C-c C-g AI summary
                    →  C-c C-e Export org/md/txt/srt       →  M-x whispr-search after restart
```

---

## 1. Features

| Module | Capabilities |
| --- | --- |
| **Live Dictation** | `M-x whispr-dictate` inserts live speech directly at point in any buffer |
| **Meeting Mode** | `M-x whispr-meeting` opens a dedicated `org-mode` buffer with `[Me]` / `[Other]` labels and dual level meters |
| **Speaker Diarization** | 3D-Speaker CAM++ online cosine clustering (`[发言人 1]` / `[发言人 2]` ...), `C-c C-r` / `M-x whispr-meeting-rename-speaker` to rename and optionally enroll voiceprints to `~/.whispr/voiceprints/` |
| **Audio Playback** | Press `RET` / `C-c C-o` on any transcript segment to play back from that exact timestamp (`ffplay` seeking, fallback `afplay`) |
| **Four ASR Engines** | `firered` (V3 recommended: 480 ms streaming preview + FireRedASR-2 zh_en INT8 + CT-Transformer punctuation + CAM++ diarization), `sensevoice` (lightweight fallback, code default for `whispr-engine`), `whisper` (whisper.cpp with Metal GPU), `apple` (V4: Apple SpeechAnalyzer / SpeechTranscriber on the ANE, macOS 26+, 0 MB models, exact `zh_CN` locale match) |
| **V4 Dual Scene & Alerts** | `M-x whispr-meeting` starts with zero questions (scene from `whispr-meeting-default-scene`, code default `auto` = follow `whispr-meeting-system-audio`), `C-u M-x whispr-meeting` flips offline ↔ online for this session, `M-x whispr-meeting-offline` / `M-x whispr-meeting-online` pick a scene explicitly; `C-c C-f` hot-toggles far-field AGC via `set_options` (0 ms, no device restart, no WAV truncation), `C-c C-a` switches scene; hardware alerts appear as mode-line badges `[REC ⚠️ Clamshell mic cut]` / `[REC ⚠️ Mic stream lost]` / `[REC ⚠️ Voice isolation]` with `help-echo` guidance and recover automatically |
| **V2/V3 Enhancements** | GTCRN neural denoiser VAD sidechain (with silence gating), unified `~/.whispr/hotwords.txt`, optional async micro-batch LLM refinement (`whispr-live-refine`), 8 s soft cutoff + 12 s hard cap, 60 s idle auto-disconnect & memory release, `whispr-streaming-preview` low-RAM toggle, `unload_models` IPC command |
| **File Transcription** | `M-x whispr-transcribe-file` transcribes local WAV/MP3/FLAC files with timestamps |
| **History & Search** | Emacs 31 built-in `sqlite3` (WAL + FTS5 trigram), `M-x whispr-history` / `M-x whispr-search` |
| **AI Summaries** | Native Elisp async SSE streaming (Ollama / OpenAI / Anthropic / compatible gateways) written into `* AI 会议纪要` |
| **Export** | Export to `org`, `md`, `txt`, or `srt` via `M-x whispr-export` |

---

## 2. Requirements

- **macOS 14.2+** (system audio capture uses Core Audio Process Tap; no BlackHole required)
- **Apple Silicon (arm64)**
- Xcode Command Line Tools (`clang`, `codesign`, `otool`)
- CMake ≥ 3.20 + Ninja (`brew install cmake ninja`)
- **GNU Emacs 31.1** built with `--with-sqlite3` (verify via `M-x whispr-doctor` or `(sqlite-available-p)`)
- `curl` (built into macOS, used for streaming AI summaries and live refinement)
- Optional: `ffmpeg` (provides `ffplay` for accurate timestamp seeking during audio playback; falls back to `afplay`)

---

## 3. Build & Install

### 1. Fetch Third-Party Dependencies (Pinned + SHA-256 Verified)

```bash
cd emacs-whispr
bash scripts/fetch-deps.sh        # Downloads into third_party/, no system-wide install
```

Includes `miniaudio`, `yyjson`, `sherpa-onnx` C API, and `whisper.cpp`.

### 2. Download Models

```bash
bash scripts/fetch-models.sh                 # Silero VAD + SenseVoice-Small INT8
bash scripts/fetch-models.sh --whisper       # Optional: whisper large-v3-turbo (~834 MB)
bash scripts/fetch-models.sh --whisper-tiny  # Optional: lightweight whisper (~75 MB)
bash scripts/fetch-models.sh --v2            # Download all V2/V3 models (denoiser/streaming/firered/punct/speaker)
# Or fetch individual V2/V3 components:
bash scripts/fetch-models.sh --denoiser      # GTCRN neural denoiser
bash scripts/fetch-models.sh --streaming     # 480 ms streaming Zipformer zh-en preview
bash scripts/fetch-models.sh --firered       # FireRedASR-2 zh_en INT8 finalization
bash scripts/fetch-models.sh --punct         # CT-Transformer zh-en punctuation
bash scripts/fetch-models.sh --speaker       # 3D-Speaker CAM++ speaker embeddings
```

Models are stored under `~/.whispr/models/` (override with `--models-dir` or `WHISPR_MODELS_DIR`; set `HF_ENDPOINT=https://hf-mirror.com` if needed). Model layout:

| Path | Purpose |
| --- | --- |
| `~/.whispr/models/silero_vad.onnx` | Silero VAD |
| `~/.whispr/models/sense-voice/` | SenseVoice-Small INT8 |
| `~/.whispr/models/whisper/ggml-large-v3-turbo-q8_0.bin` / `ggml-tiny.bin` | `whisper.cpp` models (`--whisper` / `--whisper-tiny`) |
| `~/.whispr/models/denoiser/gtcrn_simple.onnx` | GTCRN neural denoiser (`--denoiser` / `--v2`) |
| `~/.whispr/models/streaming-zh-en/` | 480 ms streaming Zipformer preview (`--streaming` / `--v2`) |
| `~/.whispr/models/firered-asr2/` | FireRedASR-2 zh_en INT8 (`--firered` / `--v2`) |
| `~/.whispr/models/punct-zh-en/` | CT-Transformer punctuation (`--punct` / `--v2`) |
| `~/.whispr/models/speaker/campplus_zh_en.onnx` | CAM++ speaker embedding model (`--speaker` / `--v2`) |
| `~/.whispr/voiceprints/*.vec` | Enrolled speaker voiceprints saved via `C-c C-r` |

### 3. Build

```bash
cmake -B build -G Ninja
cmake --build build
```

Produces `build/whisper-core`. `whisper.cpp` is statically linked with embedded Metal shaders, so the installed `.app` has no dependency on the build directory.

> **Ninja is required for the `apple` engine.** CMake only implements Swift fully for the Ninja generator; with another generator (e.g. Unix Makefiles) the build automatically disables the `apple` engine (`WHISPR_HAS_APPLE_SPEECH=0`), prints a readable warning and keeps everything else working. Use `-G Ninja` to enable it.

### 4. Package & Sign `WhisperCore.app`

```bash
bash scripts/install-helper.sh
```

Installs to the fixed path `~/Library/Application Support/emacs-whispr/WhisperCore.app` (a stable path + bundle ID + signature is required so macOS TCC permissions persist across launches).

### 5. First-Time Permissions

On the first recording, `WhisperCore` requests microphone access via `AVCaptureDevice`. Allow **WhisperCore** in the prompt (or check `System Settings > Privacy & Security > Microphone`). System audio capture permission is requested under `Screen & System Audio Recording`.

---

## 4. Emacs Configuration

```elisp
;; ~/.emacs.d/init.el
(use-package whispr
  :load-path "~/.emacs.d/site-lisp/emacs-whispr/lisp"  ; path to the cloned lisp/ directory
  :commands (whispr-dictate
             whispr-meeting
             whispr-meeting-offline
             whispr-meeting-online
             whispr-stop
             whispr-pause-or-resume
             whispr-transcribe-file
             whispr-history
             whispr-search
             whispr-export
             whispr-doctor
             whispr-meeting-rename-speaker)
  :custom
  ;; ASR engine: code fallback is "sensevoice"; V3 recommends "firered"
  (whispr-engine "firered")            ; "sensevoice" / "firered" / "whisper" / "apple"
  (whispr-meeting-engine "firered")

  ;; V4: meeting scenes and far-field AGC (both code defaults are `auto`)
  (whispr-meeting-default-scene 'auto) ; auto / offline / online
  (whispr-farfield-agc 'auto)          ; auto / t / nil
  (whispr-language "zh")               ; "zh" / "en" / "auto"

  ;; V3 performance & memory control
  (whispr-streaming-preview t)         ; set nil to disable 480ms preview and save ~540 MB RAM
  (whispr-idle-disconnect-seconds 60)  ; disconnect socket 60s after stop so core exits & frees RAM

  ;; Hotwords & optional async micro-batch LLM refinement
  (whispr-hotwords '("Kubernetes" "Emacs"))
  (whispr-hotwords-file (expand-file-name "~/.whispr/hotwords.txt"))
  (whispr-live-refine nil)             ; set t to enable async micro-batch refinement
  (whispr-live-refine-batch-size 4)
  (whispr-live-refine-idle-seconds 6.0)

  ;; Meeting audio & storage
  (whispr-meeting-system-audio t)
  (whispr-meeting-save-audio t)
  (whispr-db-path (expand-file-name "~/.whispr/whispr.db"))
  (whispr-export-directory (expand-file-name "~/.whispr/exports"))

  ;; LLM endpoint for summaries & live refinement (e.g., local Ollama / OpenAI / Anthropic)
  (whispr-llm-base-url "http://127.0.0.1:11434/v1")
  (whispr-llm-api-format 'openai-chat)
  (whispr-llm-model "qwen2.5:7b")
  (whispr-llm-api-key nil)             ; string, function, 'auth-source, or nil

  :config
  (global-set-key (kbd "C-c d") #'whispr-dictate)
  (global-set-key (kbd "C-c m") #'whispr-meeting)
  (global-set-key (kbd "C-c h") #'whispr-history)
  (global-set-key (kbd "C-c s") #'whispr-search))
```

### V4 Dual Scene, Far-Field DSP & Hardware Alerts (`0.4.0`)

- **Two Meeting Scenes**: `M-x whispr-meeting` starts recording with zero prompts; the scene comes from `whispr-meeting-default-scene` whose code default is `auto` (follows `whispr-meeting-system-audio`, 100% V3-compatible). `C-u M-x whispr-meeting` flips the scene for this session only, and `M-x whispr-meeting-offline` / `M-x whispr-meeting-online` start a specific scene explicitly. `offline` is a round-table far-field scene (single-mic, hard short-circuit of system audio capture, no menu-bar purple dot); `online` requests system audio per `whispr-meeting-system-audio`.
- **Hot Far-Field Toggle**: `C-c C-f` (or `M-x whispr-toggle-farfield`) sends `set_options` to toggle far-field AGC in-flight: 0 ms effect, no device restart, no WAV truncation. `C-c C-a` (or `M-x whispr-meeting-switch-scene`) switches the scene; the system-audio channel change takes effect on the next start (it cannot be added/removed mid-recording).
- **Two-Stage Far-Field DSP**: Stage-A 100 Hz 2nd-order Butterworth high-pass + slow noise-floor-tracking VAD side-chain pre-gain (weak far-field speech is lifted only above `set_options`-toggled `farfield_agc`), plus Stage-B utterance-level 150 ms × 11-tap symmetric Gaussian normalization with soft clipping (never clips, silence stays at 1.0×).
- **Edge-Triggered Hardware Alerts**: the core's 500 ms hardware monitor emits `{"ev":"warning","code":...}` edges (`clamshell_mic_cut`, `hardware_zero_stream`, `voice_isolation_active`, `mic_stream_recovered`). `whispr-buffer` renders them as mode-line badges with `help-echo` remediation hints, deduplicates repeats, restores the level meter on recovery, and suppresses the generic silence watchdog while a concrete alert is active. With no active alert the mode-line string is byte-identical to V3.
- **Apple SpeechAnalyzer (ANE) Engine**: `whispr-engine` accepts `"apple"` (macOS 26+, zero ONNX models). Locales are normalized and matched **exactly** against `SpeechTranscriber.installedLocales` (never prefix-matching `zh` onto `zh_TW`). Asset downloads run in the background and never block the IPC loop. Offline `transcribe_file` with `"apple"` transcribes a 60 s file end-to-end in under 3 s on macOS 27.3 (ANE).
- **`whispr-doctor` V4 Section**: prints system/preferred mic mode, clamshell state, far-field status, `AVAudioSinkNode` RealtimeSafe support, Apple SpeechAnalyzer availability with installed offline locales (`zh_CN` / `en_US` / `yue_CN` ...), and the remediation path when the mic mode is `voice_isolation`.

### V3 Performance & Resource Control (`0.3.0`)

- **Auto-Disconnect & Memory Release**: `whispr-idle-disconnect-seconds` (default `60`) disconnects the Unix socket 60 s after a session ends (when no offline transcription is active). The core daemon exits after 60 s with no connected clients, returning all ~2.2 GB of model RAM to macOS. The next command reconnects and relaunches `WhisperCore.app` automatically.
- **Low-RAM Mode**: Setting `whispr-streaming-preview` to `nil` skips loading the 480 ms streaming Zipformer model, saving ~540 MB of RAM while keeping FireRedASR-2 finalization.
- **Soft Segmentation & Low-CPU Hot Paths**: After 8 s of continuous speech, the silence threshold tightens from 500 ms to 200 ms (with a 12 s hard cap) to avoid 15 s forced chops and concatenated words; GTCRN skips inference on near-silent frames; streaming preview uses `greedy_search` and skips redundant result polling; Emacs mode-line updates are deduplicated and throttled to ≤ 4 Hz (`whispr-mode-line-refresh-interval`).
- **`unload_models` IPC Command**: `(whispr-ipc-call "unload_models")` immediately unloads cached models when idle (`busy` if currently recording).
- **SQLite WAL Truncation**: `PRAGMA wal_checkpoint(TRUNCATE)` runs on session sync and DB close to prevent `whispr.db-wal` bloat.

---

## 5. Data Storage

All user data lives under `~/.whispr/`:

- **Database (`~/.whispr/whispr.db`)**: SQLite in WAL mode with FTS5 trigram indexing (`sessions` and `segments` tables). Sessions are created on meeting start, segments are appended incrementally, and full buffers/summaries are synced on stop.
- **Audio (`~/.whispr/audio/YYYYMMDD_HHMMSS.wav`)**: 16 kHz mono float32 mixed recording when `whispr-meeting-save-audio` is `t`.
- **Voiceprints (`~/.whispr/voiceprints/<name>.vec`)**: Saved when enrolling a speaker via `C-c C-r`.
- **Exports (`~/.whispr/exports/`)**: Default output directory for `M-x whispr-export`.

---

## 6. Commands & Keybindings

### Interactive Commands

| Command | Description |
| --- | --- |
| `M-x whispr-dictate` | Start/stop dictation at point in the current buffer |
| `M-x whispr-meeting` | Open `*Whispr: MM-DD HH:MM*` and start meeting transcription (zero prompts; `C-u` flips scene) |
| `M-x whispr-meeting-offline` | Start an offline round-table meeting (far-field single mic, system audio short-circuited) |
| `M-x whispr-meeting-online` | Start an online meeting (system audio per `whispr-meeting-system-audio`) |
| `M-x whispr-toggle-farfield` | Hot-toggle far-field AGC via `set_options` (same as `C-c C-f`) |
| `M-x whispr-meeting-switch-scene` | Switch meeting scene offline ↔ online (same as `C-c C-a`) |
| `M-x whispr-stop` | Stop transcription and finalize/archive the session |
| `M-x whispr-pause-or-resume` | Pause or resume capture (finalizes current utterance first) |
| `M-x whispr-toggle-mute` | Hot-mute/unmute microphone |
| `M-x whispr-toggle-system-audio-mute` | Hot-mute/unmute system audio |
| `M-x whispr-transcribe-file` | Offline transcribe a local WAV/MP3/FLAC file |
| `M-x whispr-meeting-rename-speaker` | Rename a speaker and optionally enroll their voiceprint |
| `M-x whispr-meeting-play-at-point` | Play/stop original audio from the segment at point |
| `M-x whispr-meeting-stop-playback` | Stop audio playback |
| `M-x whispr-summary-generate` | Stream AI summary (`meeting` / `brief` / `polish`) |
| `M-x whispr-summary-abort` | Abort active AI summary stream |
| `M-x whispr-refine-flush` | Flush queued segments for async LLM refinement |
| `M-x whispr-export` | Export current or historical session (`org` / `md` / `txt` / `srt`) |
| `M-x whispr-history` | Browse past sessions |
| `M-x whispr-search` | Full-text search across all saved sessions |
| `M-x whispr-doctor` | Run diagnostics (Emacs capabilities, Helper, TCC permissions, devices, models, LLM) |

### Meeting Buffer Keybindings (`whispr-meeting-mode`)

| Key | Action |
| --- | --- |
| `C-c C-s` | Stop transcription |
| `C-c C-p` | Pause / Resume |
| `C-c C-m` | Mute / Unmute microphone |
| `C-c C-y` | Mute / Unmute system audio |
| `C-c C-g` | Generate AI summary |
| `C-c C-k` | Abort AI summary |
| `C-c C-e` | Export |
| `C-c C-h` | Open history |
| `RET` / `C-c C-o` | Play/stop segment audio |
| `C-c C-r` | Rename speaker at point (and optionally enroll voiceprint) |
| `C-c C-f` | Hot-toggle far-field AGC (`set_options`, 0 ms) |
| `C-c C-a` | Switch meeting scene offline ↔ online |

---

## 7. Testing

```bash
cd emacs-whispr

# Elisp ERT suites
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-ipc.el -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-buffer.el -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-storage-summary.el -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v2.el -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v3.el -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v4.el -f ert-run-tests-batch-and-exit

# Strict byte-compilation (0 warnings)
emacs --batch -L lisp --eval '(setq byte-compile-error-on-warn t)' -f batch-byte-compile lisp/*.el
rm -f lisp/*.elc

# C core unit & integration tests
ctest --test-dir build --output-on-failure

# ASan + UBSan build & tests
cmake -B build-asan -G Ninja -DWHISPR_ENABLE_ASAN=ON
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure

# V4 far-field recall gate (blueprint §4.1): reproducible script with the
# single canonical statistic
bash scripts/gate-v4-farfield.sh --runs 2
```

**Far-field gate statistic (single definition, used by `scripts/gate-v4-farfield.sh`)**:

- one *final* = one `{"ev":"final"}` event in the core's NDJSON stream;
- one **valid final** = text length ≥ 4 characters **and** (after trimming) the text is not exactly one of `嗯 / 嗯嗯 / 好的 / 好 / 对 / 啊 / 哦 / 嗯，好的 / 嗯，好的。 / 嗯好的 / 嗯好的。 / 嗯，好吧 / 那个 / 呃`;
- one **pumping artifact** = text containing the substring `嗯，好的` or `嗯好的` (must be 0);
- every case runs twice and the **worst run** is reported.

**0.4.0 acceptance results (2026-12-17, MacBook Pro M2 Pro / macOS 27.3)**:

- CTest **14/14** (default and ASan/UBSan), ERT **130/130**, strict byte-compilation
  with GNU Emacs 31.1 and `byte-compile-error-on-warn t` produces zero warnings;
- Far-field gate: 65 s `true` **9 valid / 0 artifacts** (same slice `false` 10/1),
  60 s `true` **8/0** (`false` 9/1), all three 30 s silence/noise slices **0**,
  `20261215_102114.wav` 55 finals (53 valid), `20261215_223505.wav` 26/26;
- `engine="apple"`: a 60 s file transcribes end-to-end in **2.70–2.79 s**
  (RTF ≈ 0.045), a 240 s stress run is RTF 0.037, 30 s silence yields 0 finals;
- `WhisperCore.app` 0.4.0: `codesign --verify --deep --strict` passes, `otool -L`
  shows no build/Toolchain paths, and `CFBundleIdentifier` remains
  `com.emacs-whispr.whispercore` (no new TCC prompt).

---

## 8. Repository Layout

```
emacs-whispr/
├── CMakeLists.txt
├── scripts/            fetch-deps.sh / fetch-models.sh / install-helper.sh /
│                       gate-v4-farfield.sh + .py (far-field recall gate)
├── core/               Pure C/C++/ObjC core (audio, VAD, ASR, diarizer, IPC, mixer)
├── lisp/
│   ├── whispr.el           Entry point & interactive commands
│   ├── whispr-ipc.el       Helper launcher & NDJSON IPC client
│   ├── whispr-buffer.el    Live partial/final rendering & level meters
│   ├── whispr-meeting.el   Meeting buffer, scene commands, audio playback, export
│   ├── whispr-storage.el   SQLite + FTS5 persistence
│   ├── whispr-summary.el   Async SSE streaming AI summaries
│   ├── whispr-refine.el    Optional async micro-batch LLM refinement
│   └── tests/              ERT test suites
└── third_party/        Fetched dependencies (gitignored)
```

---

## 9. V4 Known Trade-offs (0.4.0)

The far-field recall gate and all engineering red lines pass in this release
(reproduce with `bash scripts/gate-v4-farfield.sh --runs 2`), but a few measured
trade-offs are worth knowing before use:

1. **The 100 Hz high-pass trims some low male voices.** Stage-A is the 100 Hz
   second-order Butterworth fixed by the blueprint (≥ 12 dB attenuation at 50 Hz).
   A male fundamental of 85–110 Hz sits in the transition band: on the `[0..60s]`
   slice of `20261217_084431.wav`, `farfield=true` misses the 4–28 s segment
   (while `false` transcribes it). This is an inherent cost of the specified
   design, not a bug; if that segment matters, transcribe the same WAV once more
   with far-field disabled.
2. **In loud rooms far-field enhancement degrades to a no-op.** Above roughly
   -41 dBFS of noise floor (`0.009`) the side-chain wake-up gain stays off and
   Stage-B only normalizes frames with sufficient SNR; the result is equivalent
   to far-field off, never worse. Quiet meeting rooms benefit the most.
3. **The 65 s gate case has zero headroom.** `[380..445s]` historically bottoms
   out at exactly 7 valid finals (the gate line). Any DSP / VAD / ASR change
   must re-run `bash scripts/gate-v4-farfield.sh --runs 2` first; the script
   reports the worse of two runs and FAILs if a historical recording drops
   below its hard-coded baseline.

Two usage notes:

- The `apple` engine runs on the ANE with 0 MB of models and transcribes a 60 s
  file end-to-end in < 3 s (RTF ≈ 0.045), but its long-sentence punctuation and
  code-switched Chinese/English are weaker than `firered`. Keep `firered` as the
  meeting default; use `apple` for fast offline passes, Cantonese (`yue_CN`) and
  other installed locales.
- `C-c C-f` hot-toggles far-field AGC with **immediate effect and no need to
  restart recording**; `C-c C-a` switches scene and only defers the capture
  channel change (built-in mic vs system audio) to the next `M-x whispr-meeting`,
  while the far-field part applies immediately. Restarting mid-meeting would
  truncate the WAV being written, so the command echo says so explicitly.

