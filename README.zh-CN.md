# emacs-whispr

[English](README.md) | **简体中文**

> 当前版本 **0.5.0**（V5）：双实例有界记忆流式 GTCRN 降噪、无失真软膝点线性混音、包络保持型 Stage-B 增益与 15–45 Hz 低频高通防误伤检测、会议对话切句画像 + 句内停顿谷 `CAM++` 说话人换轮二次切分、可选 `TEN-VAD`、第 5 离线引擎 `qwen3`（`Qwen3-ASR-0.6B-INT8`）+ Apple `AnalysisContext` 热词与 Whisper 滚动上文、外放通话进程探测驱动的智能 `'auto` 会议场景，以及滑动上下文精修 2.0 与 `M-x whispr-refine-buffer` 一键全文重校。

在 macOS（Apple Silicon）的 GNU Emacs 里**实时**把说话变成文字：麦克风 + 电脑系统音频
双路采集，停顿自动定稿，中英混说，原声可回听，会议自动归档到本地 SQLite 并可用 AI
生成中文会议纪要。核心是纯 C/C++/ObjC（零 Python），界面与业务逻辑全部在 Emacs Lisp。

```
M-x whispr-meeting  →  一边开会一边出现 [00:12:34] [我] ……  →  C-c C-g 生成 AI 纪要
                    →  C-c C-e 导出 org/md/txt/srt  →  重启 Emacs 后 M-x whispr-search 找回
```

---

## 一、功能一览

| 模块 | 能力 |
| --- | --- |
| 实时听写 | `M-x whispr-dictate` 在当前缓冲区光标处开口说话，文字无缝插进正文 |
| 会议转写 | `M-x whispr-meeting` 独立 org 缓冲区，`[我]` / `[对方]` 区分，双电平条 |
| 多说话人 | CAM++ 声纹在线聚类（`[发言人 1]` / `[发言人 2]` …），`C-c C-r` / `M-x whispr-meeting-rename-speaker` 改名并可选注册声纹到 `~/.whispr/voiceprints/` |
| 原声回放 | 会议段落上 `RET` / `C-c C-o` 从该句秒数回听原声（ffplay 精准跳转） |
| 五引擎 | FireRedASR-2（主力推荐：480ms 流式预览 + 中英定稿 + 标点 + 声纹聚类）、Qwen3-ASR-0.6B-INT8（V5：`qwen3`，离线约快 1.5×、原生热词偏置）、SenseVoice（轻量兜底，`whispr-engine` 代码默认）、whisper.cpp（Metal GPU + V5 滚动尾上文）、apple（V4/V5：Apple SpeechAnalyzer 走 ANE，macOS 26+，0 MB 模型，`AnalysisContext` 热词驻留） |
| V5 精准度与智能场景 | 双实例有界记忆流式 GTCRN、软膝点线性混音、会议对话切句 + `CAM++` 停顿谷拆轮、可选 `TEN-VAD`、智能 `'auto` 场景自动探测外放通话进程（`whispr-meeting-auto-detect-call-audio`）、滑动上下文精修 2.0（前 8 条只读上下文 + `#+TITLE:`）与 `M-x whispr-refine-buffer` 串行全文重校 |
| V4 双场景与告警 | `M-x whispr-meeting` 零提问开录（场景取 `whispr-meeting-default-scene`，代码默认 `auto`）；`C-u M-x whispr-meeting` 翻转本次场景；`M-x whispr-meeting-offline` / `M-x whispr-meeting-online` 显式指定场景；会中 `C-c C-f` 经 `set_options` 热切远场增强（0 ms 生效、不重启设备、不截断 WAV），`C-c C-a` 切换场景；硬件告警在 mode-line 显示 `[REC ⚠️ 合盖断麦]` / `[REC ⚠️ 麦克风断流]` / `[REC ⚠️ 语音突显]`，带 help-echo 排障指引、去重、恢复即还原 |
| V2/V3 增强 | GTCRN 神经降噪（静音跳过推理）、统一热词表文件、实时微批 LLM 纠错（可选，默认关闭）、8 秒软断句 + 12 秒硬上限、停录 60 秒自动断连释放核心内存、`whispr-streaming-preview` 极省内存开关、`unload_models` 卸载模型 |
| 离线转写 | `M-x whispr-transcribe-file` 把 WAV/MP3/FLAC 转成带时间戳的文字 |
| 历史库 | Emacs 31 内置 `sqlite3`，WAL + FTS5，`M-x whispr-history` / `M-x whispr-search` |
| AI 纪要 | Elisp 原生异步 SSE 流式（Ollama / OpenAI / Anthropic），实时写入缓冲区 |
| 导出 | org / md / txt / srt 字幕，`M-x whispr-export` |

---

## 二、环境要求

- macOS 14.2+（系统音频内录用 Core Audio Process Tap，不需要 BlackHole）
- Apple Silicon（arm64）
- Xcode Command Line Tools（`clang`、`codesign`、`otool`）
- CMake ≥ 3.20 + Ninja（`brew install cmake ninja`）
- **GNU Emacs 31.1**，且编译时启用了内置 `sqlite3`
  （用 `M-x whispr-doctor` 或 `(sqlite-available-p)` 确认；macOS 官方构建默认开启）
- `curl`（macOS 自带，用于 AI 纪要的流式请求）
- 可选：`ffmpeg`（提供 `ffplay`，用于从任意秒数精准回听原声；没有时退回 `afplay`）

---

## 三、构建与安装

### 1. 拉取第三方依赖（固定版本 + SHA-256 校验）

```bash
cd code-root/emacs-whispr
bash scripts/fetch-deps.sh        # 下载到 third_party/，不装进系统
```

包含 miniaudio、yyjson、sherpa-onnx C API、whisper.cpp 源码。

### 2. 下载模型

```bash
bash scripts/fetch-models.sh                 # Silero VAD + SenseVoice-Small INT8
bash scripts/fetch-models.sh --whisper       # 额外下载 whisper large-v3-turbo（约 834 MB）
bash scripts/fetch-models.sh --whisper-tiny  # 轻量 whisper（约 75 MB，CI / 试水用）
bash scripts/fetch-models.sh --v2            # 额外下载全部 V2 模型（降噪/流式预览/FireRedASR-2/标点/声纹）
# 也可以只下载 V2 中的某一项：
bash scripts/fetch-models.sh --denoiser      # GTCRN 降噪
bash scripts/fetch-models.sh --streaming     # 480ms 流式 Zipformer 中英预览
bash scripts/fetch-models.sh --firered       # FireRedASR-2 中英高精度定稿
bash scripts/fetch-models.sh --punct         # CT-Transformer 中英标点恢复
bash scripts/fetch-models.sh --speaker       # 3D-Speaker CAM++ 声纹识别
# V5 可选模型（固定 SHA-256 校验）：
bash scripts/fetch-models.sh --qwen3         # Qwen3-ASR-0.6B-INT8（第 5 离线引擎）
bash scripts/fetch-models.sh --ten-vad       # 可选 TEN-VAD（ten-vad.onnx）
```

默认落在 `~/.whispr/models/`，可用 `--models-dir` 或 `WHISPR_MODELS_DIR` 改路径；
国内网络可先 `export HF_ENDPOINT=https://hf-mirror.com`。模型目录布局：

| 路径 | 内容 |
| --- | --- |
| `~/.whispr/models/silero_vad.onnx` | Silero VAD（默认） |
| `~/.whispr/models/ten-vad.onnx` | 可选 TEN-VAD（`--ten-vad`，`vad_backend: "ten"`） |
| `~/.whispr/models/sense-voice/` | SenseVoice-Small INT8 |
| `~/.whispr/models/whisper/ggml-large-v3-turbo-q8_0.bin` / `ggml-tiny.bin` | whisper.cpp 模型（`--whisper` / `--whisper-tiny`） |
| `~/.whispr/models/denoiser/gtcrn_simple.onnx` | GTCRN 神经降噪（`--denoiser` / `--v2`） |
| `~/.whispr/models/streaming-zh-en/` | 480ms 流式 Zipformer 中英预览（`--streaming` / `--v2`） |
| `~/.whispr/models/firered-asr2/` | FireRedASR-2 中英定稿（`--firered` / `--v2`） |
| `~/.whispr/models/qwen3-asr-0.6b-int8/` | Qwen3-ASR-0.6B-INT8（`--qwen3`） |
| `~/.whispr/models/punct-zh-en/` | CT-Transformer 中英标点恢复（`--punct` / `--v2`） |
| `~/.whispr/models/speaker/campplus_zh_en.onnx` | CAM++ 声纹模型（`--speaker` / `--v2`） |
| `~/.whispr/voiceprints/*.vec` | 通过 `C-c C-r` 注册的说话人声纹（按人名保存） |

`--force` 可强制重新下载；下载缓存落在 `<models-dir>/.cache/`。V3 配置使用 FireRedASR-2，跑一次 `bash scripts/fetch-models.sh --v2` 即可备齐 V2/V3 模型；V1 的 `sense-voice/` 与 `whisper/` 只在显式选择对应引擎时才需要。

### 3. 编译

```bash
cmake -B build -G Ninja
cmake --build build
```

产物是 `build/whisper-core`。whisper.cpp 以静态库编入并内嵌 Metal 着色器，
所以最终 `.app` 不依赖构建目录，脱离源码树也能用 GPU。

> **`apple` 引擎需要 Ninja 生成器。** CMake 只对 Ninja 完整支持 Swift；换成
> 别的生成器（例如 Unix Makefiles）时会自动关闭 `apple` 引擎
> （`WHISPR_HAS_APPLE_SPEECH=0`）、打印一句可读的提示，其余功能照常可用。
> 想启用就加 `-G Ninja`。

### 4. 组装并签名 `WhisperCore.app`

```bash
bash scripts/install-helper.sh
```

安装到固定路径 `~/Library/Application Support/emacs-whispr/WhisperCore.app`
（路径必须稳定：macOS 的麦克风授权绑定 bundle id + 签名，换路径等于换身份，
会重新弹授权框）。脚本会修正 `install_name_tool`、ad-hoc 签名并原子替换。

### 5. 首次授权

第一次真正录音时，macOS 会弹出麦克风授权框，请勾选 **WhisperCore**。
之后在 `系统设置 > 隐私与安全性 > 麦克风` 里随时检查。系统音频内录同理。

---

## 四、Emacs 配置

```elisp
;; ~/.emacs.d/init.el
(use-package whispr
  :load-path "~/.emacs.d/site-lisp/emacs-whispr/lisp"  ; 换成你 clone 下来的仓库里的 lisp/ 目录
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
             whispr-refine-buffer
             whispr-meeting-rename-speaker)
  :custom
  ;; —— ASR 引擎：代码兜底默认 "sensevoice"，主力推荐 "firered" ——
  (whispr-engine "firered")            ; "sensevoice" / "firered" / "qwen3" / "whisper" / "apple"
  (whispr-meeting-engine "firered")    ; whispr-meeting-create 未显式传 engine 时的默认
  (whispr-language "zh")               ; "zh" / "en" / "auto"

  ;; —— V4/V5：智能 `auto` 场景（自动探测活跃外放通话）与远场增强 ——
  (whispr-meeting-default-scene 'auto) ; auto / offline / online
  (whispr-meeting-auto-detect-call-audio t) ; auto 时探测活跃通话/浏览器外放进程
  (whispr-farfield-agc 'auto)          ; auto / t / nil（会中 C-c C-f 热切）

  ;; —— V3 性能与资源控制 ——
  (whispr-streaming-preview t)         ; 设为 nil 关闭 480ms 流式预览，约省 540 MB 内存
  (whispr-idle-disconnect-seconds 60)  ; 停录 60 秒断开 socket，核心空闲 60 秒自动退出归零内存；nil 关闭

  ;; —— 热词表与实时纠错 ——
  (whispr-hotwords '("张三" "Kubernetes" "Emacs"))     ; 术语表，提升专名识别
  (whispr-hotwords-file (expand-file-name "~/.whispr/hotwords.txt"))
  (whispr-live-refine t)               ; 实时微批纠错（代码默认关闭）
  (whispr-live-refine-batch-size 4)    ; 每攒够 4 条定稿触发一批
  (whispr-live-refine-idle-seconds 6.0); 空闲 6 秒自动冲刷剩余段落

  ;; —— 会议：同时录对方（电脑系统音频），并写整场混音 WAV 供回听 ——
  (whispr-meeting-system-audio t)
  (whispr-meeting-save-audio t)

  ;; —— 历史库与导出目录（默认值，写出来只为看得见）——
  (whispr-db-path (expand-file-name "~/.whispr/whispr.db"))
  (whispr-export-directory (expand-file-name "~/.whispr/exports"))

  ;; —— AI 纪要：本机 Magpie 网关（OpenAI 兼容）——
  (whispr-llm-base-url "http://127.0.0.1:3425/v1")
  (whispr-llm-api-format 'openai-chat)
  (whispr-llm-model "group/deepseek-flash")
  (whispr-llm-api-key "magpie")

  :config
  ;; 可选全局快捷键；不绑定也能全部通过 M-x 调用
  (global-set-key (kbd "C-c d") #'whispr-dictate)
  (global-set-key (kbd "C-c m") #'whispr-meeting)
  (global-set-key (kbd "C-c h") #'whispr-history)
  (global-set-key (kbd "C-c s") #'whispr-search))
```

想换引擎只改 `whispr-engine` 一处（`"sensevoice"` ⇄ `"firered"` ⇄ `"whisper"`），
记得先下好对应模型：FireRedASR-2 / V2 模型用 `bash scripts/fetch-models.sh --v2`（或至少
`--firered --punct --streaming --speaker --denoiser`），whisper 用 `--whisper` / `--whisper-tiny`，
SenseVoice 用无参数 `bash scripts/fetch-models.sh`；三个引擎可以在不同次 `M-x whispr-meeting`
之间自由来回切。`whispr-meeting-engine` 是直接调用 `whispr-meeting-create` 且未传引擎参数时
的默认引擎；`M-x whispr-meeting` 本身使用 `whispr-engine`。

换成云端或自建网关，只需改 `whispr-llm-*` 那一组：

```elisp
;; Magpie 网关 / 任何 OpenAI 兼容网关（key 从环境变量或 auth-source 读，不写死在配置里）
(setq whispr-llm-base-url "https://your-gateway.example.com/v1"
      whispr-llm-api-format 'openai-chat
      whispr-llm-model "deepseek-chat"
      whispr-llm-api-key (lambda () (getenv "MAGPIE_API_KEY")))

;; OpenAI
(setq whispr-llm-base-url "https://api.openai.com/v1"
      whispr-llm-api-format 'openai-chat
      whispr-llm-model "gpt-4o-mini"
      whispr-llm-api-key 'auth-source)   ; 用 auth-source 查找，不把 key 写进配置

;; Anthropic
(setq whispr-llm-base-url "https://api.anthropic.com/v1"
      whispr-llm-api-format 'anthropic-messages
      whispr-llm-model "claude-sonnet-4-5"
      whispr-llm-api-key 'auth-source)
```

`whispr-llm-api-key` 支持：`nil`（本地 Ollama 不需要）、明文字符串、返回字符串的函数、
或符号 `auth-source`。仓库和文档里不要放真实 key。

### V5 管线精准度全面升级（0.5.0）

- **双实例有界记忆流式 GTCRN 与无失真软膝点混音**：彻底淘汰逐块无状态离线降噪导致的边界断裂，改用 Ping-Pong 双实例 `OnlineSpeechDenoiser`（96–192 ms 有界记忆，20 ms 实时块与 300 ms 离线块逐比特一致）；混音器在 `|x| ≤ 0.90` 内严格线性无谐波失真、上限平滑收束至 `0.995`；Stage-B 远场均衡改为包络保持型（≤ 6 s 整句恒定增益、> 6 s 按 2.0 s 宏观窗平滑），并检测 15–45 Hz 低频轰鸣，干净桌面录音自动跳过 100 Hz 高通，避免损伤低音男声。
- **会议对话切句画像与停顿谷 `CAM++` 声纹拆轮**：会议模式采用舒展的对话切句参数（阈值 `0.38`、句末静音 `750 ms`、硬上限 `20 s` / 软切 `12 s` / `320 ms`），配合零堆分配句内停顿谷跟踪（≥ 240 ms）与只读线程安全 `CAM++` 余弦比对（`< 0.38` 即拆轮），单人连讲不被切碎、多人抢话自动拆段。
- **可选 `TEN-VAD` 与第 5 离线引擎 `Qwen3-ASR-0.6B-INT8`**：经 `scripts/fetch-models.sh --ten-vad` / `--qwen3` 拉取；`qwen3` 原生支持 UTF-8 安全热词偏置；Apple 引擎通过 `AnalysisContext.contextualStrings[.general]` 注入热词并启用 `.lingering` 模型驻留；Whisper 引擎通过 `FINAL` 后置回调维护 ≤ 120 字节滚动尾上文，不被流式 partial 污染。
- **智能 `'auto` 会议场景**：核心实时枚举活跃外放音频进程（`hello` / `list_devices` 上报 `active_call_audio`），`whispr-meeting-default-scene` 为 `'auto` 且开启 `whispr-meeting-auto-detect-call-audio`（默认 `t`）时，检测到活跃通话/浏览器外放自动进线上会议，否则自动进线下圆桌远场单麦（探测不到时透明回退 V4 语义）。
- **滑动上下文精修 2.0 与一键全文重校**：实时微批与全文精修自动携带前 8 条已定稿/已精修文本作为只读上下文及 `#+TITLE:` 会议主题；采用原生 `json-parse-buffer` JSON 语法级思考块剥离；新增 `M-x whispr-refine-buffer` 对整篇会议或历史记录串行滑窗重校并原地同步 SQLite + FTS5。

### V4 双场景、远场 DSP 与硬件告警（0.4.0）

- **会议双场景**：`M-x whispr-meeting` 零提问直接开录，场景取 `whispr-meeting-default-scene`
  （代码默认 `auto`，跟随 `whispr-meeting-system-audio`，与 V3 行为 100% 一致）。`C-u M-x
  whispr-meeting` 一键翻转本次线下/线上场景（仍零提问、不改用户配置）；`M-x
  whispr-meeting-offline`（线下圆桌远场：单麦直录、硬短路系统内录、无菜单栏紫点）与
  `M-x whispr-meeting-online`（线上会议：按配置请求系统内录）直接指定场景。
- **会中热开关**：`C-c C-f`（`M-x whispr-toggle-farfield`）经 `set_options` 热切远场增强，
  0 ms 生效、不重启音频设备、不截断正在录的 WAV，回显核心实际生效值；`C-c C-a`
  （`M-x whispr-meeting-switch-scene`）切换线下/线上场景（系统内录通道无法录音中途无损
  加入/移出，下一次开录生效，提示里会明确说明）。
- **两级远场 DSP**：Stage-A 100 Hz 二阶 Butterworth 高通 + 慢速底噪跟踪的 VAD 侧链预增益
  （只在远场开关打开时作用于 VAD 侧链，ASR/声纹永远拿原始音频）；Stage-B 150 ms × 11 抽头
  对称高斯句级均衡 + 软限幅（绝不削波，静音段增益保持 1.0×）。
- **硬件边沿告警徽标**：核心 500 ms 硬件监控推送 `{"ev":"warning","code":...}` 边沿事件
  （`clamshell_mic_cut` / `hardware_zero_stream` / `voice_isolation_active` /
  `mic_stream_recovered`）。`whispr-buffer` 在 mode-line 显示 `[REC ⚠️ 合盖断麦]` 等徽标并附
  help-echo 排障指引，同码去重只提示一次，收到恢复事件立即还原电平条，有具体硬件告警时
  压制泛化的「连续 N 秒没声音」看门狗提示。**无活跃告警时 mode-line 与 V3 逐字节一致。**
- **Apple SpeechAnalyzer（ANE）引擎**：`whispr-engine` 新增 `"apple"`（macOS 26+，不加载任何
  ONNX 模型）。语种归一化成 `zh_CN` / `en_US` / `yue_CN` 后与 `installedLocales` **精确**比对
  （绝不用前缀模糊匹配，简中不会被台湾繁体顶掉）；离线资产缺失时只在后台拉起系统下载并
  立即返回可读中文原因，绝不阻塞 IPC 循环；`transcribe_file` 60 s 文件端到端 < 3 s（RTF < 0.05）。
- **`whispr-doctor` V4 诊断段**：展示系统/期望麦克风模式、上盖状态、远场增强、`AVAudioSinkNode`
  RealtimeSafe 支持、Apple SpeechAnalyzer 可用性与已装离线语种（`zh_CN` / `en_US` / `yue_CN` …）；
  麦克风处于「语音突显」时直接打印修改路径。

### V3 性能与资源控制（0.3.0）

- **停录自动断连释放内存**：`whispr-idle-disconnect-seconds` 默认 `60`，会话收尾后若无离线
  转写，60 秒自动断开 Unix socket；核心在无客户端连接持续 60 秒后优雅退出，把约 2.2 GB 的
  已加载模型内存全部归还系统。下次执行任何命令会自动重连并按需重新加载模型；设为 `nil`
  可关闭（仅 socket 传输生效，`stdio` 调试模式不参与）。
- **极省内存开关**：`whispr-streaming-preview` 默认 `t`。设为 `nil` 时 `start` 传
  `:streaming_preview false`，核心不加载 480 ms 流式 Zipformer 预览器，约省 540 MB 内存；
  代价是没有灰字临时预览，只有定稿段落。
- **软断句与低 CPU 热路径**：句子讲满 8 秒后把句末静音阈值从 500 ms 收紧到 200 ms 软断句，
  不再等到 12 秒硬上限才强制截断；降噪开启静音能量门控（近静音直接透传、跳过 ONNX 推理）
  并复用推理缓冲与左上下文；流式预览固定 `greedy_search`，不因热词表增加逐帧开销。
  Emacs 侧电平推送默认 10 Hz（`whispr-buffer-level-rate`），mode-line 刷新由
  `whispr-mode-line-refresh-interval`（默认 0.25 秒，至多 4 Hz）节流，只在显示内容实际变化时重绘。
- **`unload_models` 命令**：核心 IPC 提供 `unload_models`，非采集状态下立即卸载已加载的
  ASR / 流式预览 / 声纹 / 降噪 / VAD 模型并释放全部模型内存（回复 `status: models_unloaded`）；
  采集中调用会返回 `busy`，需先 `stop`。Elisp 侧可用 `(whispr-ipc-call "unload_models")`
  触发；日常无需手动调用，空闲自动断连 + 核心自动退出已覆盖等价的资源回收路径。
- **数据库 WAL 收缩**：会话归档同步与关闭数据库连接时执行
  `PRAGMA wal_checkpoint(TRUNCATE)`（busy 时静默忽略），避免 `whispr.db-wal` 常驻膨胀。

---

## 五、数据自动保存（正文 + 纪要 + 原声）

**不需要手动保存**。会议转写正文和 AI 纪要都在「生成 / 结束」的那一刻自动写进
本机 SQLite 数据库 `~/.whispr/whispr.db`，重启 Emacs 后可全文检索、可原样还原。

| 内容 | 何时写盘 | 写到哪里 |
| --- | --- | --- |
| 转写正文（元信息 + 逐句时间戳/说话人） | 点「停止」（`C-c C-s` / `M-x whispr-stop`）收尾时整场归档 | `~/.whispr/whispr.db` 的 `sessions` 表（会话行）+ `segments` 表（每句一行） |
| AI 会议纪要 | `C-c C-g` 流式生成结束（或 `C-c C-k` 中断，保留已生成部分）时 | 同库 `sessions` 表按模板分列：`summary_meeting`（会议纪要）/ `summary_brief`（要点速览）/ `summary_polish`（口语润色） |
| 原始混音录音（麦克风 + 系统音频） | 会议开始即开写，默认开启（`whispr-meeting-save-audio` = t） | `~/.whispr/audio/YYYYMMDD_HHMMSS.wav`（16 kHz 单声道，路径同时记进 `sessions.audio_path`） |
| 说话人声纹 | 在会议缓冲区按 `C-c C-r` 改名并确认保存声纹时 | `~/.whispr/voiceprints/<人名>.vec`（下次会议自动比对识别；已有关联会话时改名同步写库） |

要点：

- 数据库路径由 `whispr-db-path` 控制（默认 `~/.whispr/whispr.db`），WAL 模式 + FTS5 全文索引；
  同步归档和关闭连接时会做 `wal_checkpoint(TRUNCATE)` 截断 WAL；`M-x whispr-doctor` 会显示它是否可用。
- 三种纪要各占一列，同一场会议可以分别生成、互不覆盖；重新生成同一类型是整篇覆盖。
- 原声目录由 `whispr-meeting-audio-directory` 控制（默认 `~/.whispr/audio`），
  文件名格式 `YYYYMMDD_HHMMSS.wav`；也可以用 `whispr-meeting-audio` 强制指定文件。
  关掉保存就设 `(setq whispr-meeting-save-audio nil)`，代价是无法再按 `RET` 回听原声。
- 归档失败只会 `message` 提示，不影响退出转写；磁盘上已有数据不会被清掉。
- 所有文件都在 `~/.whispr/` 下，不写系统目录。

---

## 六、全部命令

| 命令 | 作用 |
| --- | --- |
| `M-x whispr-dictate` | 在当前缓冲区光标处开始/结束听写 |
| `M-x whispr-meeting` | 新建 `*Whispr: MM-DD HH:MM*` 并开始会议转写（零提问；`C-u` 翻转场景） |
| `M-x whispr-meeting-offline` | 直接开线下圆桌会议（远场单麦，硬短路系统内录） |
| `M-x whispr-meeting-online` | 直接开线上会议（按 `whispr-meeting-system-audio` 请求系统内录） |
| `M-x whispr-toggle-farfield` | 会中热切远场增强（同 `C-c C-f`） |
| `M-x whispr-meeting-switch-scene` | 切换线下 / 线上会议场景（同 `C-c C-a`） |
| `M-x whispr-stop` | 结束当前转写；会议会先把缓冲区归档进 SQLite |
| `M-x whispr-pause-or-resume` | 暂停/继续（暂停前先定稿当前句） |
| `M-x whispr-toggle-mute` | 热静音/恢复麦克风（对方声音与时钟继续） |
| `M-x whispr-toggle-system-audio-mute` | 热静音/恢复电脑系统音频 |
| `M-x whispr-transcribe-file` | 离线转写本地音频文件，逐句带时间戳写入缓冲区 |
| `M-x whispr-meeting-rename-speaker` | 给当前会议中的说话人改名，可选同时注册声纹到 `~/.whispr/voiceprints/` |
| `M-x whispr-meeting-play-at-point` | 回放光标所在转写段落的原声（`RET` / `C-c C-o`，再按停止） |
| `M-x whispr-meeting-stop-playback` | 停止正在播放的原声 |
| `M-x whispr-summary-generate` | 流式生成 AI 纪要（会议纪要 / 要点速览 / 口语润色） |
| `M-x whispr-summary-abort` | 中断正在进行的流式生成（保留已生成部分） |
| `M-x whispr-refine-flush` | 立即发送当前积压的实时微批 LLM 纠错（需开启 `whispr-live-refine`） |
| `M-x whispr-refine-buffer` | 对当前或历史会议缓冲区执行串行滑动上下文全文精修并同步 SQLite + FTS5 |
| `M-x whispr-export` | 导出当前会议或历史会话为 org / md / txt / srt |
| `M-x whispr-history` | 列出历史会议 |
| `M-x whispr-search` | 全库全文检索，`RET` 跳回命中那一句 |
| `M-x whispr-doctor` | 环境诊断：Emacs 能力、Helper、TCC 权限、设备、AI 配置 |

核心 IPC 另有 `unload_models` 命令（经 `(whispr-ipc-call "unload_models")` 调用）用于空闲时
强制卸载已加载模型并释放全部模型内存；采集中会返回 `busy`。

### 会议缓冲区（`whispr-meeting-mode`）快捷键

| 按键 | 作用 |
| --- | --- |
| `C-c C-s` | 停止转写 |
| `C-c C-p` | 暂停 / 继续 |
| `C-c C-m` | 麦克风静音 / 恢复 |
| `C-c C-y` | 电脑系统音频静音 / 恢复 |
| `C-c C-g` | 生成 AI 会议纪要（交互选类型） |
| `C-c C-k` | 中断流式生成 |
| `C-c C-e` | 导出 |
| `C-c C-h` | 打开历史库 |
| `RET` / `C-c C-o` | 回放光标所在句的原声（再按一次停止） |
| `C-c C-r` | 给光标处说话人改名，可选同时保存声纹到 `~/.whispr/voiceprints/` |
| `C-c C-f` | 会中热切远场增强（`set_options`，0 ms 生效） |
| `C-c C-a` | 切换线下圆桌 / 线上会议场景 |

### 历史列表 / 搜索结果

| 按键 | 历史列表 | 搜索结果 |
| --- | --- | --- |
| `RET` / `o` | 打开还原成会议缓冲区 | 跳到命中的那一句 |
| `e` | 导出当前行会话 | — |
| `d` | 删除当前行会话（需确认） | — |
| `s` | 全文检索 | — |
| `g` | 刷新 | 重新检索 |
| `q` | 关闭 | 关闭 |

打开历史会话后，缓冲区仍是 `whispr-meeting-mode`，每句都保留了时间戳与
`whispr-audio` 属性——按 `RET` 一样能从那一秒回听原声。

---

## 七、典型工作流

1. `M-x whispr-meeting` 开始会议；`mode-line` 出现 `[REC 🎤▅▃▂▁ 🔊▂▁▁▁]` 电平条。
2. 说话时先出现灰字（临时结果），停顿后定稿成
   `- [00:12:34] [我] 我们今天讨论重构方案。`。
3. `C-c C-s` 停止：当前句收尾，整场会议（元信息 + 全部段落）自动归档进 SQLite。
4. `C-c C-g` 选「会议纪要」：内容实时流式写进 `* AI 会议纪要`，完成后自动入库。
5. `C-c C-e` 选格式、选路径完成导出（默认目录 `~/.whispr/exports`）。
6. 重启 Emacs 后 `M-x whispr-search` 输入关键词，`RET` 回到那一句，`RET` 回听原声。

数据都在你的用户目录：`~/.whispr/`（模型、原声、数据库、导出），不写系统目录。

---

## 八、自测

```bash
cd code-root/emacs-whispr

# Elisp：NDJSON / 渲染 / 历史库 / SSE / 导出
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-ipc.el \
      -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-buffer.el \
      -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-storage-summary.el \
      -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v2.el \
      -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v3.el \
      -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v4.el \
      -f ert-run-tests-batch-and-exit
emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v5.el \
      -f ert-run-tests-batch-and-exit

# 字节编译门禁（零警告）
emacs --batch -L lisp --eval '(setq byte-compile-error-on-warn t)' \
      -f batch-byte-compile lisp/*.el
rm -f lisp/*.elc

# C 内核离线单测
ctest --test-dir build --output-on-failure

# ASan + UBSan 构建与 CTest
cmake -B build-asan -G Ninja -DWHISPR_ENABLE_ASAN=ON
cmake --build build-asan
ctest --test-dir build-asan --output-on-failure

# V4 远场召回门禁（蓝图 §4.1）：可复现脚本，统计口径唯一
bash scripts/gate-v4-farfield.sh --runs 2
```

---

**远场门禁统计口径（唯一口径，`scripts/gate-v4-farfield.sh` 就用这一套）**：

- 一次 *final* = 核心 NDJSON 流里一条 `{"ev":"final"}` 事件；
- 一条 **有效 final** = 文本长度 ≥ 4 个字符，且去掉首尾空白后**不恰好等于**
  `嗯 / 嗯嗯 / 好的 / 好 / 对 / 啊 / 哦 / 嗯，好的 / 嗯，好的。 / 嗯好的 / 嗯好的。 / 嗯，好吧 / 那个 / 呃` 之一；
- 一条 **抽吸伪影** = 文本里含子串「嗯，好的」或「嗯好的」（门禁要求为 0）；
- 每条用例跑两次，上报**最差一次**。

**0.5.0 验收结果（2026-12-19，MacBook Pro M2 Pro / macOS 27.3）**：

- CTest **15/15**（默认与 ASan/UBSan 构建均全绿、零泄漏/UB）、ERT **170/170**（7 个测试文件，`test-whispr-v5.el` 40/40）、GNU Emacs 31.1 `byte-compile-error-on-warn t` 严格字节编译零警告；
- 未改动版 V4 远场门禁（`scripts/gate-v4-farfield.sh --runs 2`）：**PASS** —— 65 s `true` **7 valid / 0 伪影**、60 s `true` **7/0**、三种 30 s 静音/底噪全部 **0**、`20261215_102114.wav` **58 finals（56 valid）**（高于 55/53 基线）、`20261215_223505.wav` **26/26**；
- 79.9 分钟真实线下圆桌会议完整离线重转写（`4794.7 s`，`firered + silero + meeting_mode: "offline" + farfield_agc: true`）：耗时 `602.4 s`（**RTF 0.1256**），有效语音覆盖 **1394.9 s → 2128.7 s（+52.6%）**，识别字数 **5,712 → 7,426（+30.0%）**，`< 2.5 s` 碎片占比 **46.0% → 25.6%（-20.4 pp）**，中位句长 **2.69 s → 3.76 s**；随后运行 `M-x whispr-refine-buffer` 2.0（8 条滑动上下文）处理全部 403 段：**51/51 批全部成功、0 失败、60.4 s 修正 40 段**（`HTML5`、`CSS`、`JavaScript`、`IE6`、`GPT`、`Claude`、`Emacs`、`DOM`、`GitHub`、`Gmail`、`TCP/UDP`、`Final Cut`、`LM Studio`、`跨境电商`），SQLite 与 FTS5 原地同步生效；
- `WhisperCore.app` 0.5.0：`codesign --verify --deep --strict` 通过、`otool -L` / `LC_RPATH` 零构建目录残留、`CFBundleIdentifier` 保持 `com.emacs-whispr.whispercore`（TCC 授权不丢失），`hello` 上报 `version: "0.5.0"`、`qwen3_ready: true`、`ten_vad_ready: true`。

**0.4.0 验收结果（2026-12-17，MacBook Pro M2 Pro / macOS 27.3）**：

- CTest **14/14**（默认与 ASan/UBSan）、ERT **130/130**、GNU Emacs 31.1
  `byte-compile-error-on-warn t` 严格字节编译零警告；
- 远场门禁：65 s `true` **9 valid / 0 伪影**（同切片 `false` 10/1）、60 s `true`
  **8/0**（`false` 9/1）、三种 30 s 静音/底噪全部 **0**、`20261215_102114.wav`
  55 finals（53 valid）、`20261215_223505.wav` 26/26；
- `engine="apple"`：60 s 文件端到端 **2.70–2.79 s**（RTF ≈ 0.045），240 s 压测
  RTF 0.037，30 s 静音 0 finals；
- `WhisperCore.app` 0.4.0：`codesign --verify --deep --strict` 通过、`otool -L`
  无任何构建目录/Toolchain 路径、`CFBundleIdentifier` 保持
  `com.emacs-whispr.whispercore`（不重新弹 TCC）。

## 九、目录结构

```
code-root/emacs-whispr/
├── CMakeLists.txt
├── scripts/            fetch-deps.sh / fetch-models.sh / install-helper.sh /
│                       gate-v4-farfield.sh（远场召回门禁）/ gate-v4-farfield.py
├── core/               纯 C/C++/ObjC 核心（音频、VAD、ASR、IPC、混音）
├── lisp/
│   ├── whispr.el           入口与命令
│   ├── whispr-ipc.el       Helper 拉起与 NDJSON
│   ├── whispr-buffer.el    实时渲染与电平条
│   ├── whispr-meeting.el   会议缓冲区、原声回放、多格式导出渲染
│   ├── whispr-storage.el   SQLite + FTS5 历史库
│   ├── whispr-summary.el   Async SSE 流式 AI 纪要
│   ├── whispr-refine.el    实时微批 LLM 纠错（可选）
│   └── tests/              ERT 回归（含 test-whispr-v2.el、test-whispr-v3.el、test-whispr-v4.el）
└── third_party/        脚本拉取的固定版本依赖（不入 git）
```

---

## 十、常见问题

- **`M-x whispr-doctor` 里 `sqlite3` 显示不可用**：Emacs 编译时没有 `--with-sqlite3`，
  换成带 sqlite 的构建（macOS 官方 Emacs 29+ 默认带）。
- **麦克风没电平**：先确认 TCC 已授权给 WhisperCore（不是 Emacs），再查设备 UID
  （`M-x whispr-doctor` 会列出全部输入设备）。
- **AI 纪要报连接失败**：`whispr-llm-base-url` 是否可达？本地 Ollama 需先
  `ollama serve` 并 `ollama pull qwen2.5:7b`。
- **回听原声提示需要 ffplay**：`brew install ffmpeg`；没有 ffplay 时 `afplay`
  只能从开头播，且会明确提示。
- **内存占用偏高**：关闭 `whispr-streaming-preview`（设为 `nil`）可省约 540 MB；
  确认 `whispr-idle-disconnect-seconds` 未被设为 `nil`，停录 60 秒后核心会自动退出归零。
  也可在空闲时通过核心 IPC 命令 `unload_models` 手动卸载模型。

---

## 十一、已知取舍（0.4.0 / 0.5.0）

V5（`0.5.0`）基于真实远场会议切片对比的实测取舍：

- **`firered` vs `qwen3`（`Qwen3-ASR-0.6B-INT8`）**：`qwen3` 离线速度快约 1.5×（RTF `0.10–0.13` vs `firered` `0.12–0.19`）且英文术语/标点更锐利、支持原生热词偏置，但小参数自回归解码器在远场噪声尾音处偶发域外幻觉。正式会议主力仍推荐 **`firered` + `whispr-refine` 2.0**；需要更快离线速转或热词强偏置听写时可选 `qwen3`。
- **`silero` vs `ten-vad`**：`ten-vad`（`vad_backend: "ten"`）对轻声更灵敏，在多人密集圆桌对话里更容易连续触发 20 s 硬切并将多位发言人合并进同一段；多人会议建议保持默认的 **`silero`**。

V4（`0.4.0`）远场门禁相关取舍（`bash scripts/gate-v4-farfield.sh --runs 2` 持续守护）：

1. **100 Hz 高通会削掉部分低音男声**：Stage-A 是蓝图钉死的 100 Hz 二阶 Butterworth
   （对 50 Hz 衰减 ≥ 12 dB）。85–110 Hz 的男声基频正好落在过渡带——
   `20261217_084431.wav` 的 `[0..60s]` 切片上 `farfield=true` 会漏掉 4–28 s 那一段
   （`false` 能出字）。这是设计口径的固有代价而非 bug；需要该段完整时，可对同一个
   WAV 关掉远场再转一次。
2. **高底噪房间里远场增强会「什么都不做」**：底噪高于约 -41 dBFS（即 `0.009`）时
   侧链唤醒增益不启用，Stage-B 也只在帧级 SNR 足够时均衡；效果与关闭远场等价，
   **绝不会比关闭更差**。安静会议室收益最大。
3. **65 s 门禁用例没有余量**：`[380..445s]` 历史最差正好 7 条有效（门禁线就是 7）。
   任何 DSP / VAD / ASR 改动都必须先跑 `bash scripts/gate-v4-farfield.sh --runs 2`，
   脚本会取两次里最差的一次，历史录音低于写死基线会直接 FAIL。

另外两条使用提示：

- `apple` 引擎走 ANE、0 MB 模型，60 s 文件端到端 < 3 s（RTF ≈ 0.045）；但长句标点与
  中英混说弱于 `firered`。会议主力仍建议 `firered`，`apple` 适合快速离线转写、粤语
  （`yue_CN`）与多语种。
- 会中 `C-c C-f` 远场热切**立即生效、不需要重开录音**；`C-c C-a` 的场景切换只把采集
  通道（内置麦 vs 系统内录）留到下一次 `M-x whispr-meeting`，远场部分当场生效。
  会中重启录音会截断正在写的 WAV，所以命令回显会明确提示这一点。

