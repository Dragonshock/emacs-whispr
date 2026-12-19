;;; whispr.el --- emacs-whispr 入口：听写、会议、离线转写与诊断  -*- lexical-binding: t; -*-

;;; Commentary:

;; M1-B 的入口层，把「IPC 事件」翻译成「用户看得见的行为」：
;;
;;   M-x whispr-dictate          在当前缓冲区光标处开始/结束实时听写
;;   M-x whispr-meeting          新建 `*Whispr: MM-DD HH:MM*' 并开始会议转写
;;   M-x whispr-stop             结束当前会话（核心会先把最后一句定稿）
;;   M-x whispr-pause-or-resume  暂停/继续（暂停前同样先定稿）
;;   M-x whispr-toggle-mute      热静音/恢复麦克风（对方声音与主时钟继续）
;;   M-x whispr-toggle-system-audio-mute  热静音/恢复电脑系统音频
;;   M-x whispr-transcribe-file  离线转写本地 WAV/MP3/FLAC
;;   M-x whispr-history          列出历史会议（存储层在 `whispr-storage'）
;;   M-x whispr-search           历史全文检索（SQLite FTS5）
;;   M-x whispr-summary-generate  流式生成 AI 会议纪要（`whispr-summary'）
;;   M-x whispr-export           导出 org / md / txt / srt
;;   M-x whispr-doctor           实机诊断（Emacs 能力 / Helper / TCC / 设备）
;;
;; 事件全部来自 `whispr-ipc-events-functions'：level 驱动 mode-line 电平条，
;; partial 走灰字 overlay，final 落进正文并带上时间戳属性。本文件只管会话
;; 状态与命令；缓冲区排版在 `whispr-buffer'，会议模式在 `whispr-meeting'，
;; 历史库在 `whispr-storage'，AI 纪要在 `whispr-summary'。

;;; Code:

(require 'subr-x)
(require 'whispr-ipc)
(require 'whispr-buffer)
(require 'whispr-meeting)
(require 'whispr-storage)
(require 'whispr-summary)
(require 'whispr-refine)

;;;; ============================== 用户可调项 ==============================

(defcustom whispr-engine "sensevoice"
  "start 时使用的 ASR 引擎。"
  :type '(choice (const :tag "SenseVoice（默认，中英混说）" "sensevoice")
                 (const :tag "Whisper（M3 起可用）" "whisper")
                 (const :tag "FireRedASR-2 + 480ms 流式预览（V2 推荐）" "firered")
                 (const :tag "Apple SpeechAnalyzer（ANE，macOS 26+，零模型）" "apple")
                 (const :tag "Qwen3-ASR-0.6B-INT8（V5 第 5 引擎）" "qwen3"))
  :group 'whispr)

(defcustom whispr-meeting-auto-detect-call-audio t
  "`whispr-meeting-default-scene' 为 `auto' 时是否自动探测活跃外放通话。

开启时（默认）`M-x whispr-meeting' 会先问核心 `active_call_audio'：
检测到活跃的通话 / 浏览器外放音频就进 `online' 双轨混音，没有就进
`offline' 线下圆桌远场单麦 —— 不再默认误进线上模式而关掉远场增强。

关闭时完全回到 V4 行为：只看 `whispr-meeting-system-audio'。探测不到
（未连通核心、batch / 离线 ERT、或旧版核心没有该字段）时同样回退 V4
语义，所以纯离线单元测试与旧核心的行为一个字都不变。"
  :type 'boolean
  :group 'whispr)

(defcustom whispr-farfield-agc 'auto
  "会议远场增强（两级 DSP）的缺省开关，V4 起会中可用 C-c C-f 热切换。

`auto' 表示交给核心推导（目前等价于「线下圆桌会议时开启」）；
t 强制开启；nil 强制关闭。会中热切换用 `set_options' 实现，0 ms 生效、
不重启音频设备、不截断正在录制的 WAV。"
  :type '(choice (const :tag "自动（线下会议时开启）" auto)
                 (const :tag "强制开启" t)
                 (const :tag "强制关闭" nil))
  :group 'whispr)

(defcustom whispr-language "auto"
  "识别语言：`zh'、`en' 或 `auto'。"
  :type '(choice (const :tag "自动" "auto")
                 (const :tag "中文" "zh")
                 (const :tag "英文" "en"))
  :group 'whispr)

(defcustom whispr-mic-uid nil
  "要使用的麦克风设备 UID；nil 表示用系统默认输入设备。"
  :type '(choice (const :tag "系统默认" nil) string)
  :group 'whispr)

(defcustom whispr-hotwords nil
  "热词 / 术语表，start 时透传给核心（M3）。

Whisper 引擎会把它拼成一句自然语言放进 `initial_prompt'（例如
「以下是人名与技术术语：张三、Kubernetes、Emacs。」），对专有名词识别很有用。
可以是字符串（逗号/顿号分隔），也可以是字符串列表。"
  :type '(choice (const :tag "不用热词" nil)
                 (string :tag "逗号分隔的字符串")
                 (repeat :tag "词表" string))
  :group 'whispr)

(defcustom whispr-hotwords-file (expand-file-name "~/.whispr/hotwords.txt")
  "统一热词表文件路径（默认 `~/.whispr/hotwords.txt'）。

文件按 UTF-8 读取：忽略 `#` 注释与空行，支持逗号、顿号、换行分隔，
自动与 `whispr-hotwords' 合并去重；启动时既作为合并后的 `:hotwords'
下发给所有引擎，也把文件路径透传为核心真流式预览的 `:hotwords_file'。"
  :type 'file
  :group 'whispr)

(defun whispr--split-hotwords (value)
  "把 VALUE（字符串或字符串列表）按逗号/顿号/换行拆成去空白的词列表。"
  (cond
   ((null value) nil)
   ((stringp value)
    (delq nil
          (mapcar (lambda (part)
                    (let ((part (string-trim part)))
                      (unless (string-empty-p part) part)))
                  (split-string value "[,，、\r\n]+" t))))
   ((listp value)
    (apply #'append (mapcar #'whispr--split-hotwords value)))
   (t nil)))

(defun whispr--read-hotwords-file (file)
  "读取 FILE 里的热词；忽略 `#` 注释与空行，支持逗号/顿号/换行分隔。"
  (when (and (stringp file) (not (string-empty-p file)))
    (let ((path (expand-file-name file)))
      (when (and (file-readable-p path) (not (file-directory-p path)))
        (condition-case nil
            (with-temp-buffer
              (let ((coding-system-for-read 'utf-8))
                (insert-file-contents path))
              (let ((content (replace-regexp-in-string "#[^\n\r]*" ""
                                                       (buffer-string))))
                (whispr--split-hotwords content)))
          (error nil))))))

(defun whispr-collect-hotwords ()
  "合并 `whispr-hotwords' 与 `whispr-hotwords-file' 并去重，返回词列表。

保留首次出现的顺序；文件里的 `#` 注释与空行被忽略，支持逗号、顿号、
换行分隔（不会按空格拆，因此「GLM 5.4」这类含空格术语保持完整）。"
  (let ((seen (make-hash-table :test 'equal))
        (result nil))
    (dolist (word (append (whispr--split-hotwords whispr-hotwords)
                          (whispr--read-hotwords-file whispr-hotwords-file)))
      (unless (gethash word seen)
        (puthash word t seen)
        (setq result (cons word result))))
    (nreverse result)))

(defcustom whispr-start-timeout 30.0
  "等待 `start' 回复（含首次加载模型）的最长秒数。"
  :type 'number
  :group 'whispr)

(defcustom whispr-command-timeout 10.0
  "等待 pause / resume / stop 等控制命令回复的最长秒数。"
  :type 'number
  :group 'whispr)

(defcustom whispr-transcribe-timeout 600.0
  "离线转写一个文件的最长等待秒数。"
  :type 'number
  :group 'whispr)

(defcustom whispr-idle-disconnect-seconds 60
  "停录后多少秒自动断开 socket 连接（nil 表示不自动断开）。

断开连接后 `whisper-core' 在持续 60 秒无客户端时优雅退出，把加载过的
模型内存（约 2.2 GB）完全归还系统；下次执行任何命令时会自动重连并
按需重新加载模型。仅在 socket 传输下生效。"
  :type '(choice (const :tag "不自动断开" nil) number)
  :group 'whispr)

(defcustom whispr-streaming-preview t
  "是否在 start 时开启核心的流式预览（`:streaming_preview'）。

开启时核心会推送未定稿的 partial 灰字；关闭可进一步节省流式预览器占用的
内存与 CPU。"
  :type 'boolean
  :group 'whispr)

(defcustom whispr-recordings-directory (expand-file-name "~/.whispr/recordings")
  "听写模式原声 WAV 的保存目录。

会议模式有自己的 `whispr-meeting-audio-directory'（默认 `~/.whispr/audio'，
文件名 `YYYYMMDD_HHMMSS.wav'），两者互不影响。"
  :type 'directory
  :group 'whispr)

(defcustom whispr-meeting-save-audio t
  "会议模式是否把最终混音的 16 kHz 单声道原声写成 WAV。

保留原声才能在会议缓冲区里按 RET / C-c C-o 回放核对。路径默认由
`whispr-meeting-next-audio-path' 分配（`~/.whispr/audio/YYYYMMDD_HHMMSS.wav'）。"
  :type 'boolean
  :group 'whispr)

(defcustom whispr-meeting-system-audio t
  "会议模式是否同时录制电脑系统音频（对方的声音）并与麦克风混音。

对应 start 的 `system_audio: true'。核心用 macOS 14.2+ 的 Core Audio
Process Tap 采集，不需要 BlackHole；失败时会在 minibuffer 提示并自动
降级为只录麦克风，不会让整场会议起不来。"
  :type 'boolean
  :group 'whispr)

(defcustom whispr-dictation-save-audio nil
  "听写模式是否也保存原声。默认不保存：随手记录不该悄悄落盘。"
  :type 'boolean
  :group 'whispr)

(defcustom whispr-export-directory (expand-file-name "~/.whispr/exports")
  "`whispr-export' 的默认输出目录（交互导出时用它做默认路径）。"
  :type 'directory
  :group 'whispr)

(defconst whispr--fatal-error-codes
  '("permission_microphone" "permission_system_audio"
    "model_load" "audio_device" "audio_open" "engine"
    "out_of_memory" "internal")
  "出现这些错误时整个会话已经不可用，必须收尾。")

;;;; ============================== 会话状态 ==============================

(defvar whispr-devices-changed-hook nil
  "CoreAudio 设备列表变更时依次调用的函数（无参数）。

由核心的 `{\"ev\":\"devices_changed\"}` 事件触发。触发时正在进行的
音频流并没有被打断，hook 里应该只刷新 UI（例如重新调 `list_devices'），
不要停流重开。")

(defvar whispr--session nil
  "当前会话的 plist；nil 表示没有会话。

键：:mode（dictation / meeting）、:buffer、:state（starting / running）、
:paused（用户暂停）、:core-paused（核心实际采集状态）、
:mic-muted / :sys-muted（两路热静音）、:engine、:audio、:started、
:last-error。")

(defvar whispr--idle-disconnect-timer nil
  "停录后等待自动断开 socket 的一次性定时器；nil 表示没有。")

(defvar whispr--offline-transcribing nil
  "是否正在执行 `whispr-transcribe-file' 离线转写。

离线转写期间即使没有实时会话，空闲断连定时器也不能断开正在使用的
连接。")

(defun whispr--sget (key)
  "读当前会话的 KEY。"
  (plist-get whispr--session key))

(defun whispr--sput (key value)
  "把当前会话的 KEY 设为 VALUE。"
  (setq whispr--session (plist-put whispr--session key value)))

(defun whispr--session-active-p ()
  "是否有正在进行的转写会话。"
  (and whispr--session t))

(defun whispr--session-buffer ()
  "当前会话的缓冲区；缓冲区已死则返回 nil。"
  (let ((buffer (whispr--sget :buffer)))
    (and (buffer-live-p buffer) buffer)))

(defun whispr--cancel-idle-disconnect ()
  "取消待触发的空闲断连定时器（如果有）。"
  (when (timerp whispr--idle-disconnect-timer)
    (ignore-errors (cancel-timer whispr--idle-disconnect-timer)))
  (setq whispr--idle-disconnect-timer nil))

(defun whispr--idle-disconnect-now ()
  "空闲定时器到期：无会话且无离线转写时断开 socket。"
  (setq whispr--idle-disconnect-timer nil)
  (when (and (not whispr--session)
             (not whispr--offline-transcribing))
    (whispr-ipc-disconnect)))

(defun whispr--schedule-idle-disconnect ()
  "安排停录后的自动断连：仅当配置为正数且当前使用 socket 传输。"
  (whispr--cancel-idle-disconnect)
  (when (and (numberp whispr-idle-disconnect-seconds)
             (> whispr-idle-disconnect-seconds 0)
             (eq whispr-ipc--transport 'socket))
    (setq whispr--idle-disconnect-timer
          (run-with-timer whispr-idle-disconnect-seconds nil
                          #'whispr--idle-disconnect-now))))

(defun whispr-connect (&optional transport)
  "确保与 Helper 的连接并返回 process。

TRANSPORT 为 nil 时用 `whispr-ipc-transport'；不过非交互（`emacs
--batch'）且没有 Helper 在监听时会自动退回 `stdio'：批量测试与脚本化
验收不该被 TCC / GUI 会话卡住。"
  (whispr--cancel-idle-disconnect)
  (or (whispr-ipc-connected-p)
      (whispr-ipc-connect
       (or transport
           (if (and noninteractive (not (whispr-ipc-helper-running-p)))
               'stdio
             whispr-ipc-transport)))))

(defun whispr-ipc-hello-info ()
  "现场向核心要一次 `hello' 并返回回复；未连接 / 失败时返回 nil。

用于旧版核心（`list_devices' 没带 `:active_call_audio' 字段时）的回退
探测：每次都重新问，不用缓存 —— 外放通话进程会随时来去，陈旧回复
比多一次往返代价高。任何失败都只返回 nil，绝不抛错 —— 调用方是启动
路径上的场景探测。"
  (when (whispr-ipc-connected-p)
    (let ((reply (condition-case nil
                     (whispr-ipc-call "hello" nil 2.0)
                   (error nil))))
      (and (listp reply) (equal (plist-get reply :ev) "hello") reply))))

(defun whispr--probe-active-call-audio ()
  "探测核心当前是否有活跃的外放通话音频。

返回三态：`active'（有） / `inactive'（无） / `unknown'（未探测到）。
`unknown' 包括：`whispr-meeting-auto-detect-call-audio' 关闭、未连通
核心、旧版核心没有 `:active_call_audio' 字段 —— 调用方一律回退到 V4
的 `whispr-meeting-system-audio' 语义。

优先读 `list_devices' 的实时回复（进程起来 / 退出后它就是最新的），
失败或不含该字段时现场再问一次 `hello'。任何 IPC 失败都不抛错。"
  (cond
   ((not whispr-meeting-auto-detect-call-audio) 'unknown)
   ((not (whispr-ipc-connected-p)) 'unknown)
   (t
    (let* ((reply (condition-case nil
                      (whispr-ipc-call "list_devices" nil 2.0)
                    (error nil)))
           (source (if (and (listp reply)
                            (plist-member reply :active_call_audio))
                       reply
                     (whispr-ipc-hello-info))))
      (cond
       ((not (and (listp source)
                  (plist-member source :active_call_audio)))
        'unknown)
       ((let ((value (plist-get source :active_call_audio)))
          (and value (not (eq value :false))))
        'active)
       (t 'inactive))))))

(defun whispr--hotword-params ()
  "构造热词相关参数：合并后的 `:hotwords' 向量与可读的 `:hotwords_file'。"
  (let* ((hotwords (whispr-collect-hotwords))
         (hotwords-file (and (stringp whispr-hotwords-file)
                             (not (string-empty-p whispr-hotwords-file))
                             (expand-file-name whispr-hotwords-file)))
         (hotwords-file (and hotwords-file
                             (file-readable-p hotwords-file)
                             (not (file-directory-p hotwords-file))
                             hotwords-file)))
    (append (when hotwords
              ;; `json-serialize' 只把 vector 序列化为 JSON 数组，
              ;; Lisp 列表会被当成 alist/plist 而报错。
              (list :hotwords (vconcat hotwords)))
            (when hotwords-file
              (list :hotwords_file hotwords-file)))))

(defun whispr--start-params (audio &optional mode scene)
  "构造 start 命令的参数；AUDIO 为 nil 时不带 `save_audio_path'。

MODE 为 `meeting' 时会议相关字段才会下发。

SCENE（`offline' / `online' / `auto' / nil）是 V4 的会议场景：
  * `offline' —— 显式发 `meeting_mode: \"offline\"' 且 system_audio 恒为假
    （核心另有硬短路，这里只是不白白请求一次）；
  * `online'  —— 发 `meeting_mode: \"online\"'，system_audio 按
    `whispr-meeting-system-audio' 决定；
  * `auto' / nil —— **与 V3 逐字段一致**：不发 meeting_mode，system_audio
    直接跟随 `whispr-meeting-system-audio'（核心据此推导 online/dictation）。
    `auto' 在调用这里之前就该用 `whispr-meeting--resolve-scene' 解析掉，
    保留这条分支只是为了不破坏既有调用方（测试里只传两个参数）。"
  (let* ((online (pcase scene
                   ;; 线上会议是否真的内录仍由用户配置决定（offline 恒不内录）
                   ('online (and whispr-meeting-system-audio t))
                   ('offline nil)
                   (_ (and whispr-meeting-system-audio t)))))
    (append (list :engine whispr-engine :lang whispr-language
                  :system_audio (if (and (eq mode 'meeting) online) t :false)
                  :streaming_preview (if whispr-streaming-preview t :false))
            (when (and (eq mode 'meeting) (memq scene '(offline online)))
              (list :meeting_mode (symbol-name scene)))
            ;; 远场增强：auto 交给核心推导（线下会议自动开启），其余显式下发
            (when (and (eq mode 'meeting) (not (eq whispr-farfield-agc 'auto)))
              (list :farfield_agc (if whispr-farfield-agc t :false)))
            (whispr--hotword-params)
            (when (and whispr-mic-uid (not (string-empty-p whispr-mic-uid)))
              (list :mic_uid whispr-mic-uid))
            (when audio
              (list :save_audio_path audio)))))

(defun whispr--next-audio-path (mode)
  "按 MODE 决定这次会话的原声路径；不保存原声时返回 nil。

会议：`~/.whispr/audio/YYYYMMDD_HHMMSS.wav'（可用 `whispr-meeting-audio'
强制指定）；听写：`whispr-recordings-directory' 下带 `-dictation' 后缀。"
  (cond
   ((eq mode 'meeting)
    (when whispr-meeting-save-audio
      (or whispr-meeting-audio (whispr-meeting-next-audio-path))))
   (whispr-dictation-save-audio
    (let ((dir (expand-file-name whispr-recordings-directory)))
      (make-directory dir t)
      (expand-file-name (format "%s-dictation.wav"
                                (format-time-string "%Y-%m-%d-%H%M%S"))
                        dir)))
   (t nil)))

;;;; ============================== 事件处理 ==============================

(defun whispr--sync-buffer-state ()
  "把会话状态同步给电平条与静音看门狗。"
  (whispr-buffer-set-state
   (and whispr--session t)
   (whispr--sget :mic-muted)
   (or (whispr--sget :core-paused) (whispr--sget :paused))))

(defun whispr--on-partial (text)
  "把临时识别结果 TEXT 显示为灰字。"
  (when-let* ((buffer (whispr--session-buffer)))
    (whispr-buffer-update-partial buffer (or text ""))))

(defun whispr--on-final (event)
  "把定稿事件 EVENT 写进会话缓冲区；会议模式按需加入微批纠错队列。

会议模式若已经建立 SQLite session，则在缓冲区落字之后立即增量写入该段，
避免录音期间意外退出丢失记录。"
  (when-let* ((buffer (whispr--session-buffer)))
    (whispr-buffer-append-final buffer event)
    (when (eq (whispr--sget :mode) 'meeting)
      (let ((session-id (buffer-local-value 'whispr-storage--session-id buffer)))
        (when session-id
          (condition-case nil
              (whispr-storage-append-segment
               session-id
               (or (plist-get event :text) "")
               :seq-id (or (plist-get event :id)
                           (plist-get event :seq))
               :start (plist-get event :start)
               :end (plist-get event :end)
               :speaker (plist-get event :speaker))
            (error nil)))
        (when whispr-live-refine
          (whispr-refine-enqueue event buffer))))))

(defun whispr--handle-status (event)
  "处理核心的 status 事件 EVENT。"
  (pcase (plist-get event :state)
    ("started"
     (whispr--sput :state 'running)
     (whispr--sput :core-paused nil)
     (whispr--sync-buffer-state))
    ("paused"
     (whispr--sput :core-paused t)
     (whispr--sync-buffer-state))
    ("resumed"
     (whispr--sput :core-paused nil)
     (whispr--sync-buffer-state))
    ("muted"
     ;; 热静音状态以核心回复为准（用 `mute' 命令直接设置，不经过 pause）
     (whispr--sput :mic-muted (and (plist-get event :mic) t))
     (whispr--sput :sys-muted (and (plist-get event :sys) t))
     (whispr--sync-buffer-state))
    ("system_audio_unavailable"
     ;; 非致命：会议降级为只录麦克风，但要让用户知道对方的声音没录进去
     (message "whispr：系统音频不可用（%s），本次只录麦克风"
              (or (plist-get event :message)
                  (plist-get event :code)
                  "未知原因")))
    ("stopped"
     (whispr--end-session))
    (_ nil)))

(defun whispr--handle-error (event)
  "处理核心的 error 事件 EVENT。

启动阶段的错误由 `whispr--begin-session' 统一报出，这里只记下来，
避免同一条错误在 minibuffer 里说两遍。"
  (let ((text (or (plist-get event :message)
                  (plist-get event :code)
                  "未知错误"))
        (code (plist-get event :code))
        (state (whispr--sget :state)))
    (when state
      (whispr--sput :last-error text))
    (unless (eq state 'starting)
      (message "whispr：%s" text)
      (when (member code whispr--fatal-error-codes)
        (whispr--end-session)))))

(defun whispr--handle-event (event)
  "把一条 NDJSON 事件 EVENT 分派给渲染层与会话状态机。"
  (pcase (plist-get event :ev)
    ("level"
     (whispr-buffer-note-level
      (or (plist-get event :mic) 0.0)
      (or (plist-get event :sys) 0.0)))
    ("partial" (whispr--on-partial (plist-get event :text)))
    ("final" (whispr--on-final event))
    ("status" (when whispr--session (whispr--handle-status event)))
    ;; V4：硬件边沿告警（合盖断麦 / 全零断流 / 语音突显）→ mode-line 徽标
    ("warning" (when whispr--session (whispr-buffer-note-warning event)))
    ("error" (when whispr--session (whispr--handle-error event)))
    ;; M2-A：CoreAudio 设备列表变更。核心用非阻塞方式广播，**不打断**正在
    ;; 进行的音频流；这里只转给可选 hook，默认什么也不做。
    ("devices_changed" (run-hooks 'whispr-devices-changed-hook))
    ("disconnected"
     (when whispr--session
       (whispr--end-session "与 WhisperCore 的连接断开，转写已停止")))
    (_ nil)))

(defun whispr--end-session (&optional note)
  "收尾当前会话：清掉未定稿的文字、拆掉 overlay 与电平条。

会议会话在收尾前会把缓冲区（正文 + AI 纪要）整体归档进 SQLite，
重启 Emacs 也能全文找回。归档失败不影响退出转写，只在 minibuffer 提示。
NOTE 非空时在 minibuffer 里额外说一句。可以重复调用。"
  (let ((buffer (whispr--session-buffer))
        (mode (whispr--sget :mode)))
    (when (fboundp 'whispr-refine-flush)
      (whispr-refine-flush))
    (when buffer
      (whispr-buffer-clear-partial buffer)
      (whispr-buffer-teardown buffer))
    (when (and (eq mode 'meeting) buffer (buffer-live-p buffer))
      (condition-case err
          (whispr-storage-sync-buffer buffer)
        (error (message "whispr：历史归档失败：%s" (error-message-string err)))))
    (whispr-buffer-reset-level)
    (setq whispr--session nil)
    (when (and note (not (string-empty-p note)))
      (message "%s" note))
    (whispr--schedule-idle-disconnect)))

;;;; ============================== 启动与命令 ==============================

(defun whispr--begin-session (mode buffer audio &optional scene)
  "在 BUFFER 里开始 MODE 会话，原声写进 AUDIO（可为 nil）。

SCENE 是 V4 的会议场景（`offline' / `online' / nil），直接决定 start 请求
里的 `meeting_mode' 与 system_audio；听写恒为 nil。

听写的写入点永远是「当前光标处」（蓝图 4.2 / `whispr-dictate' 的承诺）：
即使光标在文档中间，语音文字也从那里插入，而不是追到文件末尾。会议模式
沿用 `whispr-meeting-create' 已经放在正文标题下的锚点。

成功返回 t，失败时报错（并且已经把会话收尾干净）。"
  (whispr--cancel-idle-disconnect)
  (when whispr--session
    (user-error "whispr：已有转写在进行中，先 M-x whispr-stop"))
  (whispr-connect)
  (with-current-buffer buffer
    (setq whispr--audio-path audio
          whispr--final-format (if (eq mode 'meeting) 'meeting 'dictation))
    (if (eq mode 'meeting)
        ;; 会议缓冲区的锚点由 `whispr-meeting-create' 设置在正文标题下；
        ;; 它已经有效就不要动，否则（极罕见的）重新定位到末尾。
        (unless (whispr-buffer--position-valid-p)
          (whispr-buffer-setup (point-max)))
      ;; 听写：每次开始都重新锚在光标处，不复用上一次的位置。
      (whispr-buffer-setup (point))))
  (setq whispr--session
        (list :mode mode :buffer buffer :state 'starting
              :paused nil :mic-muted nil :sys-muted nil :core-paused nil
              :engine whispr-engine :audio audio
              ;; V4：本场会议场景（会中 C-c C-a 会翻转它）
              :scene (and (eq mode 'meeting) (or scene 'online))
              :started (float-time)))
  (whispr-buffer-reset-level t nil nil)
  (let ((reply (whispr-ipc-call "start" (whispr--start-params audio mode scene)
                                whispr-start-timeout)))
    (if (equal (plist-get reply :ev) "status")
        (progn
          (whispr--sput :state 'running)
          ;; V4：用核心 started 回复里**实际生效**的值播种热开关状态。
          ;; 不播种的话 C-c C-f 第一次按下会拿 nil 去翻转（nil -> t），
          ;; 在线下会议里就是一次 no-op：用户以为切换了，其实什么都没变。
          (when (plist-member reply :farfield_agc)
            (whispr--sput :farfield (and (plist-get reply :farfield_agc) t)))
          (when (plist-member reply :meeting_mode)
            (let ((mode (plist-get reply :meeting_mode)))
              (when (member mode '("offline" "online"))
                (whispr--sput :scene (intern mode)))))
          (whispr--sync-buffer-state)
          (when (and (eq mode 'meeting)
                     (whispr-storage-available-p))
            (condition-case nil
                (whispr-storage-ensure-session buffer)
              (error nil)))
          t)
      (let ((why (or (whispr--sget :last-error)
                     (plist-get reply :message)
                     (plist-get reply :code)
                     "未知原因")))
        (whispr--end-session)
        (user-error "whispr：启动失败（%s）" why)))))

(defun whispr--apply-capture-state ()
  "让核心的采集状态与「暂停」标志一致。

热静音（麦克风/系统音频）是 mixer 内部的独立开关，**不**通过 pause /
resume 实现：静音麦克风时对方的声音与主时钟都要继续。"
  (let ((desired (and (whispr--sget :paused) t))
        (current (and (whispr--sget :core-paused) t)))
    (when (not (eq desired current))
      (let ((reply (whispr-ipc-call (if desired "pause" "resume")
                                    nil whispr-command-timeout)))
        (when (equal (plist-get reply :ev) "status")
          (whispr--sput :core-paused desired))))
    (whispr--sync-buffer-state)))

;;;###autoload
(defun whispr-dictate ()
  "在当前缓冲区的光标处开始实时听写；再执行一次结束听写。

听写模式把定稿文字无缝插进光标处的正文（光标在文档中间就插在中间），
不带时间戳，适合随手记想法、写文档和写代码注释。开会请用
`whispr-meeting'。"
  (interactive)
  (cond
   ((whispr--session-active-p)
    (if (eq (whispr--sget :mode) 'dictation)
        (whispr-stop)
      (user-error "whispr：会议转写正在进行中，先 M-x whispr-stop")))
   ((minibufferp) (user-error "whispr：不能在 minibuffer 里听写"))
   (buffer-read-only
    (user-error "whispr：当前缓冲区是只读的，无法听写"))
   (t
    (whispr--begin-session 'dictation (current-buffer)
                           (whispr--next-audio-path 'dictation))
    (message "whispr：开始听写 —— 停顿会自动定稿；再执行一次或 M-x whispr-stop 结束"))))

(defvar whispr--meeting-auto-intent nil
  "`whispr-meeting' 留给 `whispr--meeting-start' 的自动探测意图。

`auto' = 握手后按核心回报的 `active_call_audio' 推导场景；`flip' =
同样推导但翻转一次（`C-u M-x whispr-meeting'）；nil = 不需要探测。
用动态变量而不是函数参数，是为了让 `whispr--meeting-start' 保持
`(SCENE)' 单参数签名（V4 既有单测的 stub 契约）。")

(defvar whispr--meeting-auto-state nil
  "本次启动时自动探测命中的状态（`active' / `inactive' / nil 未命中）。

只用于启动提示写清「凭什么判定场景」，不参与任何会话参数。")

(defun whispr--meeting-auto-effective-p ()
  "当前配置下 `auto' 场景是否真的会走外放通话自动探测。

三个前提缺一不可，且必须与 `whispr-meeting--resolve-scene' 的 auto 语义
逐个对齐（`whispr-doctor' 也复用这一份计算）：
  1. 默认场景不是硬定的 `offline' / `online'（nil / 任何未知值都是 auto）；
  2. 用户要系统内录（`whispr-meeting-system-audio'）；
  3. 自动探测开关开着（`whispr-meeting-auto-detect-call-audio'）。"
  (and (not (memq whispr-meeting-default-scene '(offline online)))
       whispr-meeting-system-audio
       whispr-meeting-auto-detect-call-audio))

;;;###autoload
(defun whispr-meeting (&optional flip)
  "新建会议缓冲区并开始实时转写（**零提问**，按下即开录）。

缺省场景取 `whispr-meeting-default-scene'：
  * `auto'（代码默认）—— V5 起先问核心 `active_call_audio'：有活跃外放
    通话 / 浏览器音频则进 `online'，没有则自动进 `offline' 线下圆桌远场
    单麦；探测不到时回退到旧的 `whispr-meeting-system-audio' 语义（与
    V4 / V3 完全一致）；
  * `offline' 线下圆桌远场（单麦直录、硬短路系统内录）；
  * `online' 线上会议（可选系统内录 + 双轨混音）。

自动探测可用 `whispr-meeting-auto-detect-call-audio' 关掉（关闭后行为
与 V4 一字不差）。已连通核心时立刻探测；冷启动（刚启动 Emacs、还没
连接 Helper）则把意图记进 `whispr--meeting-auto-intent'，由
`whispr--meeting-start' 在握手后重新判定。

FLIP 非 nil（`C-u M-x whispr-meeting'）时**翻转本次场景**：
`offline' ↔ `online'，仍然零提问、不改用户配置。两条显式命令
`whispr-meeting-offline' / `whispr-meeting-online' 等价于直接指定场景，
不做自动探测。

缓冲区自带 `#+TITLE:' / `#+ENGINE:' / `#+AUDIO:' 元信息头、
`* 转写正文' 与 `* AI 会议纪要'；原声默认写到
`~/.whispr/audio/YYYYMMDD_HHMMSS.wav'。定稿文字按
`- [HH:MM:SS] [我/对方] 文本' 落进正文区。快捷键：C-c C-p 暂停/继续、
C-c C-m 麦克风静音、C-c C-y 电脑系统音频静音、C-c C-s 停止、
C-c C-f 远场增强热开关、C-c C-a 切换场景、RET / C-c C-o 回放该句原声、
C-c C-g 生成 AI 纪要、C-c C-e 导出、C-c C-h 打开历史库。"
  (interactive "P")
  (let* ((auto-effective (whispr--meeting-auto-effective-p))
         ;; 智能 `auto'：已连通核心时立刻看外放通话；没连通就留给
         ;; `whispr--meeting-start' 在握手后判。系统内录关着 / 默认场景
         ;; 硬定 / 探测开关关闭时探测结果都不影响场景，所以连探测都不发。
         (detected (and auto-effective
                        (whispr--probe-active-call-audio)))
         (known (and (memq detected '(active inactive)) detected))
         (base (whispr-meeting--resolve-scene whispr-meeting-default-scene
                                             known))
         (scene (if flip
                    (if (eq base 'online) 'offline 'online)
                  base))
         ;; 动态变量而不是多传一个参数：`whispr--meeting-start' 必须保持
         ;; 单参数签名（V4 既有单测的 stub 契约）。
         (whispr--meeting-auto-state known)
         (whispr--meeting-auto-intent
          (and auto-effective
               (not known)
               (if flip 'flip 'auto))))
    (whispr--meeting-start scene)))

(defun whispr--meeting-scene-name (scene &optional auto-state)
  "启动提示里的场景名；SCENE 由 AUTO-STATE 自动探测命中时带上依据。"
  (if (eq scene 'offline)
      (if (eq auto-state 'inactive)
          "线下圆桌（远场单麦，自动探测无活跃通话）"
        "线下圆桌（远场单麦）")
    (if (eq auto-state 'active)
        "线上会议（自动探测到活跃通话音频）"
      "线上会议")))

(defun whispr--meeting-start (&optional scene)
  "以 SCENE（`offline' / `online'）开始一场会议；SCENE 为 nil 时按缺省值。

`whispr--meeting-auto-intent' 非空（冷启动：`whispr-meeting' 时还没
连上核心）且 `whispr-meeting-auto-detect-call-audio' 为真时，先握手再
按核心回报的 `active_call_audio' 重新推导场景（`flip' 时翻转）。

batch（ERT / 脚本）不走这条自动握手：调试无界面会话里静默拉起
`WhisperCore` 既无用又会把离线测试变成联网测试；连接仍由
`whispr--begin-session' 照旧负责。"
  (when (whispr--session-active-p)
    (user-error "whispr：已有转写在进行中，先 M-x whispr-stop"))
  (let* ((auto-state whispr--meeting-auto-state)
         (flip (eq whispr--meeting-auto-intent 'flip))
         (scene (or scene
                    (whispr-meeting--resolve-scene whispr-meeting-default-scene))))
    (when (and whispr--meeting-auto-intent
               whispr-meeting-auto-detect-call-audio
               (not noninteractive))
      (condition-case nil (whispr-connect) (error nil))
      (let ((state (whispr--probe-active-call-audio)))
        (when (memq state '(active inactive))
          (setq auto-state state)
          (let ((resolved (whispr-meeting--resolve-scene
                           whispr-meeting-default-scene state)))
            (setq scene (if flip
                            (if (eq resolved 'online) 'offline 'online)
                          resolved))))))
    (let* ((audio (whispr--next-audio-path 'meeting))
           (buffer (whispr-meeting-create whispr-engine audio whispr-language)))
      (pop-to-buffer buffer)
      (whispr--begin-session 'meeting buffer audio scene)
      (message "whispr：%s转写已开始（C-c C-f 远场 / C-c C-a 场景 / C-c C-p 暂停 / C-c C-s 停止）"
               (whispr--meeting-scene-name scene auto-state)))))

;;;###autoload
(defun whispr-toggle-farfield (&optional state)
  "会中热开关远场增强（经 `set_options'，0 ms 生效、不重启音频设备）。

STATE 为 nil 时翻转**当前会话实际生效的**值（由 start 回复播种，见
`whispr--begin-session'）；也可传 t / :false / \"auto\"。

有会话时只改会话状态、**绝不动全局 `whispr-farfield-agc'**（一次临时热切
不该改写用户的持久配置）；没有会话时才把 `whispr-farfield-agc' 记为下次
开录的缺省值。

返回核心回报的实际生效值 t / nil；未连接或失败返回 `failed'。"
  (interactive)
  (let* ((target (cond ((eq state t) t)
                       ((memq state '(:false off)) nil)
                       ((equal state "auto") 'auto)
                       (t (not (whispr--sget :farfield)))))
         (value (if (eq target 'auto) "auto" (if target t :false))))
    (cond
     ((not (whispr-ipc-connected-p))
      ;; 连不上核心：只有“完全没有会话”时才能把配置记成下次开录的缺省值。
      ;; 会话还在（IPC 已断但 plist 未清）时改全局配置就是错的：用户以为切的
      ;; 是本次会议，实际改掉的是所有后续会话的持久配置，而本次什么都没发生。
      (if (whispr--session-active-p)
          (message "whispr：与 Helper 的连接已断开，远场增强未切换（配置保持不变）")
        (setq whispr-farfield-agc (if (eq target 'auto) 'auto target))
        (message "whispr：尚未连接 Helper，远场增强已记为 %s（下一次开录生效）"
                 (if target "开启" "关闭")))
      'failed)
     (t
      (let ((reply (whispr-ipc-set-options :farfield_agc value)))
        (if (equal (plist-get reply :ev) "status")
            (let ((actual (and (plist-get reply :farfield_agc) t)))
              (if (whispr--session-active-p)
                  ;; 会中：只写会话，不改 defcustom
                  (whispr--sput :farfield actual)
                ;; 没有会话：core 的 set_options 只是“当前生效值”，把它记为
                ;; 下次开录的缺省值才符合用户预期
                (setq whispr-farfield-agc (if (eq target 'auto) 'auto target)))
              (message "whispr：远场增强 %s（核心回值；0 ms 生效，录音与 WAV 不受影响）"
                       (if actual "已开启" "已关闭"))
              actual)
          (message "whispr：切换远场失败（%s）"
                   (or (plist-get reply :message)
                       (plist-get reply :code)
                       "未知原因"))
          'failed))))))

;;;###autoload
(defun whispr-meeting-switch-scene (&optional scene)
  "切换会议场景（`offline' 线下圆桌 ↔ `online' 线上会议）。

SCENE 为 nil 时翻转当前场景。没有会话时直接以该场景开一场会议。

**会中调用不会重启采集**：系统内录通道无法在录音中途无损加入或移出
（重启会截断正在写的 WAV、清空 streaming 时间轴），所以这里只把场景记为
目标值、并用 `set_options' 把远场增强热切到该场景该有的值；采集通道的
切换从下一次开录生效 —— 提示里会明确说明这一点，不假装已经换好。

远场方向**显式下发 t / :false 而不是 \"auto\"**：核心的 set_options 不改
meeting_mode，`auto' 会按 start 时固化的场景推导，在线下→线上→线下这种
来回切里会推成错的值，消息也就成了谎报。"
  (interactive)
  (let* ((current (whispr--sget :scene))
         (target (or scene
                     (if (eq current 'online) 'offline 'online)))
         (name (if (eq target 'offline) "线下圆桌（远场单麦）" "线上会议")))
    (cond
     ((not (whispr--session-active-p))
      (whispr--meeting-start target))
     (t
      (whispr--sput :scene target)
      (let ((applied (whispr-toggle-farfield (if (eq target 'offline) t :false))))
        (if (eq applied 'failed)
            (message "whispr：场景已记为%s，但远场热切换失败 —— 下次开录会按该场景下发"
                     name)
          (message "whispr：场景已切到%s —— 远场增强 %s（核心回值）；系统内录通道要到下一次 M-x whispr-meeting 才切换（会中重启会截断正在录的 WAV）"
                   name (if applied "已开启" "已关闭"))))))))

;;;###autoload
(defun whispr-stop ()
  "结束当前转写会话。核心会先把当前句收尾成 final 再停设备。"
  (interactive)
  (cond
   ((null whispr--session)
    (message "whispr：当前没有进行中的转写"))
   (t
    (let* ((mode (whispr--sget :mode))
           (reply (and (whispr-ipc-connected-p)
                       (whispr-ipc-call "stop" nil whispr-command-timeout))))
      (when (fboundp 'whispr-refine-flush)
        (whispr-refine-flush))
      (unless (and reply (equal (plist-get reply :ev) "status"))
        (whispr--end-session)
        (message "whispr：停止请求未确认（%s），已在本地收尾"
                 (or (and reply (plist-get reply :message)) "连接已断开")))
      (message "whispr：%s已停止"
               (if (eq mode 'meeting) "会议转写" "听写"))))))

;;;###autoload
(defun whispr-pause-or-resume ()
  "暂停或继续当前转写。暂停前会先把当前句定稿。"
  (interactive)
  (unless whispr--session
    (user-error "whispr：当前没有进行中的转写"))
  (let ((paused (not (whispr--sget :paused))))
    (whispr--sput :paused paused)
    (whispr--apply-capture-state)
    (when (and paused (fboundp 'whispr-refine-flush))
      (whispr-refine-flush))
    (message "whispr：%s" (if paused "已暂停（当前句已定稿）" "已继续"))))

;;;###autoload
(defun whispr-toggle-mute ()
  "热静音 / 取消静音麦克风（C-c C-m）。

通过核心的 `mute' 命令实现：麦克风静音时它在本方的混音输出里变成零
样本，但主时钟继续跑、对方（系统音频）照常出声，也照常定稿。"
  (interactive)
  (whispr--toggle-mute-target 'mic))

;;;###autoload
(defun whispr-toggle-system-audio-mute ()
  "热静音 / 取消静音电脑系统音频（C-c C-y）。

静音后转写只剩麦克风（[我]），但系统音频仍被持续消费，取消静音不会
冒出积压的旧声音。未开系统内录时只更新本地状态。"
  (interactive)
  (whispr--toggle-mute-target 'sys))

(defun whispr--toggle-mute-target (target)
  "把 TARGET（`mic' / `sys'）的静音状态翻转并同步给核心。

回复没确认时回滚本地状态，避免 UI 和实际采集状态分叉。"
  (unless whispr--session
    (user-error "whispr：当前没有进行中的转写"))
  (let* ((key (if (eq target 'sys) :sys-muted :mic-muted))
         (new (not (whispr--sget key)))
         (field (if (eq target 'sys) :sys :mic)))
    (whispr--sput key new)
    (let* ((reply (if (whispr-ipc-connected-p)
                      (whispr-ipc-call "mute" (list field new)
                                       whispr-command-timeout)
                    (list :ev "error" :code "disconnected")))
           (ok (equal (plist-get reply :ev) "status")))
      (unless ok
        (whispr--sput key (not new))
        (message "whispr：静音请求未确认（%s）"
                 (or (plist-get reply :message)
                     (plist-get reply :code)
                     "未知原因"))))
    (whispr--sync-buffer-state)
    (if (eq target 'sys)
        (message "whispr：%s"
                 (if (whispr--sget :sys-muted)
                     "电脑系统音频已静音（只录我）"
                   "电脑系统音频已恢复"))
      (message "whispr：%s"
               (if (whispr--sget :mic-muted)
                   "麦克风已静音（只录对方）"
                 "麦克风已恢复")))))

;;;; ============================== 离线转写 ==============================

;;;###autoload
(defun whispr-transcribe-file (file &optional buffer)
  "离线转写音频 FILE，把每一段结果写进 BUFFER（默认新建一个）并返回 BUFFER。

走的是和实时采集完全相同的 VAD + ASR 管线（遵循 `whispr-engine'、
`whispr-language' 与热词配置），只是音频来自文件而不是麦克风。
结果按 `- [HH:MM:SS] [我/对方] 文本' 逐句写入，并带上 `whispr-start'、
`whispr-end'、`whispr-speaker'、`whispr-seg-id'、`whispr-audio' 属性。

BUFFER 非 nil 时只往它末尾追加，不改变它的主模式与已有内容。"
  (interactive "f要转写的音频文件: ")
  (whispr--cancel-idle-disconnect)
  (when whispr--session
    (user-error "whispr：先 M-x whispr-stop 结束正在进行的转写"))
  (let* ((file (expand-file-name file))
         (own-buffer (or (null buffer) (not (buffer-live-p buffer))))
         (buffer (if own-buffer
                     (get-buffer-create
                      (format "*Whispr 转写：%s*" (file-name-nondirectory file)))
                   buffer))
         (was-connected (whispr-ipc-connected-p))
         (whispr--offline-transcribing t)
         (finals 0)
         (reply nil))
    (unless (file-readable-p file)
      (user-error "whispr：读不到音频文件 %s" file))
    (with-current-buffer buffer
      ;; 只有自己新建的缓冲区才清空并设主模式；调用方传进来的缓冲区
      ;; 只追加，不破坏它原来的内容与主模式。
      (when own-buffer
        (let ((inhibit-read-only t)
              (buffer-undo-list t))
          (erase-buffer))
        (text-mode))
      (setq-local whispr--final-format 'meeting
                  whispr--audio-path file)
      (whispr-buffer-setup (point-max)))
    (unwind-protect
        (let ((whispr-ipc-events-functions
               (cons (lambda (event)
                       (when (equal (plist-get event :ev) "final")
                         (setq finals (1+ finals))
                         (whispr-buffer-append-final buffer event)))
                     whispr-ipc-events-functions)))
          (unless (whispr-ipc-connected-p)
            (whispr-connect))
          (setq reply (whispr-ipc-call
                       "transcribe_file"
                       (append (list :path file
                                     :engine whispr-engine
                                     :lang whispr-language)
                               (whispr--hotword-params))
                       whispr-transcribe-timeout))
          (unless (equal (plist-get reply :ev) "status")
            (error "whispr：转写失败（%s）"
                   (or (plist-get reply :message)
                       (plist-get reply :code)
                       "未知原因"))))
      (whispr-buffer-teardown buffer)
      (unless was-connected
        (whispr-ipc-disconnect)))
    (message "whispr：%s 转写完成（%d 段）"
             (file-name-nondirectory file) finals)
    buffer))

;;;; ============================== 导出 ==============================

(defun whispr--safe-filename (name)
  "把会议标题 NAME 变成安全的文件名主体（不含扩展名）。

保留中英文数字，其余字符（斜杠、冒号、空格、标点）压成连字符。"
  (let* ((clean (replace-regexp-in-string "[^-[:alnum:]_一-龥]+" "-" (or name "")))
         (trimmed (string-trim clean "[- ]+" "[- ]+")))
    (if (string-empty-p trimmed)
        "meeting"
      (substring trimmed 0 (min 60 (length trimmed))))))

(defun whispr--read-export-format ()
  "交互选择导出格式，返回符号。"
  (intern (completing-read "导出格式: "
                           (mapcar #'symbol-name whispr-meeting-export-formats)
                           nil t nil nil "org")))

(defun whispr--read-session-id ()
  "从历史库里选一场会话，返回会话 id。"
  (let* ((sessions (whispr-storage-list-sessions))
         (choices (mapcar (lambda (session)
                            (cons (format "%s（%s，%d 段）"
                                          (or (plist-get session :title) "未命名")
                                          (whispr-storage--display-time
                                           (plist-get session :created-at))
                                          (or (plist-get session :segment-count) 0))
                                  (plist-get session :id)))
                          sessions)))
    (unless choices
      (user-error "whispr：历史库里还没有会议（先 M-x whispr-meeting 录一场）"))
    (cdr (assoc (completing-read "导出哪个会话: " choices nil t) choices))))

(defun whispr--export-session (&optional session)
  "确定要导出的会话 plist。

优先级：显式传入的 SESSION > 当前会议缓冲区 > 当前缓冲区的历史会话 >
交互选择历史库中的一场。"
  (or session
      (cond
       ((derived-mode-p 'whispr-meeting-mode)
        (whispr-meeting-buffer-session))
       ((and (boundp 'whispr-storage--session-id)
             whispr-storage--session-id)
        (whispr-storage-get-session whispr-storage--session-id))
       (t (whispr-storage-get-session (whispr--read-session-id))))))

(defun whispr--export-read-file (session format)
  "交互选择导出路径，默认落在 `whispr-export-directory'。"
  (let* ((dir (expand-file-name whispr-export-directory))
         (name (format "%s-%s.%s"
                       (whispr--safe-filename (plist-get session :title))
                       (format-time-string "%Y%m%d_%H%M%S")
                       (symbol-name format))))
    (make-directory dir t)
    (read-file-name "导出到: " (file-name-as-directory dir) name)))

;; 非交互用法：(whispr-export 'srt "/tmp/meeting.srt")，第一个参数也可以是
;; "md" 这种字符串，第二个参数是输出路径。
;;;###autoload
(defun whispr-export (format &optional output session)
  "导出会议为 FORMAT（`org' / `md' / `txt' / `srt'），返回写出的文件路径。

FORMAT 为 nil 时交互选择；OUTPUT 为 nil 时交互选择路径（默认目录
`whispr-export-directory'）。SESSION 是规范会话 plist，nil 时取当前
会议缓冲区或提示你从历史库里选一场。

会议缓冲区里绑 C-c C-e；历史列表里按 e 导出当前行。"
  (interactive (list nil nil nil))
  (let* ((format (or (whispr-meeting-normalize-format format)
                     (whispr--read-export-format)))
         (format (or (whispr-meeting-normalize-format format)
                     (user-error "whispr：不支持的导出格式 %S（可选 org / md / txt / srt）"
                                 format)))
         (session (whispr--export-session session))
         (file (expand-file-name (or output
                                    (whispr--export-read-file session format))))
         (text (whispr-meeting-render session format)))
    (make-directory (file-name-directory file) t)
    (let ((coding-system-for-write 'utf-8-unix))
      (with-temp-file file
        (insert text)))
    (message "whispr：已导出 %s" file)
    file))

;;;; ============================== 全局事件接线 ==============================

;; 一次装好，会话结束时只把 `whispr--session' 置空；这样 status stopped
;; 这类「在 hook 里结束会话」的路径不会一边遍历 hook 一边改写 hook 列表。
(add-hook 'whispr-ipc-events-functions #'whispr--handle-event)

;;;; ============================== 环境探测 ==============================

(defun whispr-doctor--json-capable-p ()
  "Emacs 内置 JSON 解析（Emacs 27+ 的 json-parse-string）是否可用。"
  (and (fboundp 'json-parse-string)
       (condition-case nil
           (progn (json-parse-string "{\"probe\":1}") t)
         (error nil))))

(defun whispr-doctor--sqlite-capable-p ()
  "内置 sqlite3 模块（M3 的历史库用）是否可用。"
  (and (fboundp 'sqlite-available-p)
       (ignore-errors (sqlite-available-p))))

(defun whispr-doctor--unix-socket-capable-p ()
  "`make-network-process :family \\='local` 是否真的能建 Unix Socket。

不靠 featurep 猜：在临时目录里实际 bind 一个 listener 再删掉。"
  (let ((path (make-temp-name (expand-file-name "whispr-probe-"
                                                temporary-file-directory))))
    (unwind-protect
        (condition-case nil
            (let ((proc (make-network-process :name "whispr-socket-probe"
                                              :family 'local
                                              :service path
                                              :server t
                                              :noquery t)))
              (delete-process proc)
              t)
          (error nil))
      (ignore-errors (delete-file path)))))

;;; ============================== Helper 会话 ==============================

(defun whispr-doctor--helper-status ()
  "尝试连接 Helper，成功返回 (MODE . HELLO-PLIST)，失败返回 (nil . 原因)。

优先 socket（正常使用路径）；没有安装/没有 GUI 会话时退回 `--stdio`
子进程，让 `emacs --batch` 也能把设备列出来。"
  (let ((errors nil)
        (result nil))
    (catch 'done
      (dolist (mode '(socket stdio))
        (if (and (eq mode 'socket)
                 noninteractive
                 (not (whispr-ipc-helper-running-p)))
            ;; batch 里没有 GUI 会话，open 拉起的 app 也没有地方
            ;; 弹 TCC 权限框：直接退回 stdio，别让用户干等超时。
            (push "socket: batch 模式下不自动拉起 Helper（当前未监听）"
                  errors)
          (condition-case err
              (progn
                (whispr-ipc-connect mode)
                (setq result (cons mode (whispr-ipc-call "hello")))
                (throw 'done result))
            (error
             (push (format "%s: %s" mode (error-message-string err))
                   errors)
             (ignore-errors (whispr-ipc-disconnect)))))))
    (or result
        (cons nil (mapconcat #'identity (nreverse errors) "；")))))

(defun whispr-doctor--device-section (devices)
  "把 `list_devices` 返回的设备列表渲染成只读报告片段。"
  (if (null devices)
      "麦克风输入设备（0 个）\n  没有发现任何 CoreAudio 输入设备。\n"
    (concat
     (format "麦克风输入设备（%d 个，* = 系统默认）\n" (length devices))
     (mapconcat
      (lambda (dev)
        (let* ((default (plist-get dev :is_default))
               (virtual (plist-get dev :is_virtual))
               (alive (plist-get dev :is_alive))
               (tags (delq nil
                           (list (and default "默认")
                                 (if virtual "虚拟" "物理")
                                 (unless alive "离线")))))
          (format "  %s %s%s\n       UID      : %s\n       传输     : %s\n       原生格式 : %d Hz / %d 声道\n"
                  (if default "*" "-")
                  (or (plist-get dev :name) "(未命名)")
                  (if tags (format "  [%s]" (string-join tags " / ")) "")
                  (or (plist-get dev :uid) "")
                  (or (plist-get dev :transport) "unknown")
                  (or (plist-get dev :sample_rate) 0)
                  (or (plist-get dev :channels) 0))))
      devices ""))))

(defun whispr-doctor--engine-list (plist)
  "把 `engines_loaded' / `engines_failed' 这类布尔 plist 渲染成引擎名列表。

PLIST 形如 (:sensevoice t :whisper nil)；没有任何为真的条目时返回「无」。"
  (let ((names (delq nil (list (when (plist-get plist :sensevoice) "sensevoice")
                              (when (plist-get plist :whisper) "whisper")
                              (when (plist-get plist :firered) "firered")
                              (when (plist-get plist :apple) "apple")
                              (when (plist-get plist :qwen3) "qwen3")))))
    (if names (string-join names ", ") "无")))

(defun whispr-doctor--system-audio-line (status)
  "把 hello / list_devices 里的 `system_audio' 对象渲染成一行摘要。

STATUS 为 nil（旧版 Helper 未上报）时明确写出“未知”，不要默默省略 ——
用户看到缺行会以为内录功能坏了。"
  (let* ((supported (plist-get status :supported))
         (api (plist-get status :api))
         (permission (or (plist-get status :permission) "unknown")))
    (cond
     ((null status)
      "未知（Helper 未上报 system_audio）")
     (supported
      (format "支持（%s，macOS %s+）/ 权限 %s"
              (if (equal api "process_tap") "Process Tap" (or api "?"))
              (or (plist-get status :min_macos) "14.2")
              permission))
     (t
      (format "不支持（需要 macOS 14.2+，当前无 Process Tap）/ 权限 %s"
              permission)))))

(defun whispr-doctor--audio-process-section (procs)
  "把“当前发声 App”列表渲染成只读报告片段。

PROCS 来自 `list_devices` 的 `audio_processes'（Helper 只下发正在发声的进程），
全量 CoreAudio 客户端列表用 `list_audio_processes' 命令拿。"
  (let ((running (or procs nil)))
    (concat
     (format "当前发声 App（%d 个）\n" (length running))
     (if (null running)
         "  目前没有 App 在向输出设备送音频。\n"
       (mapconcat
        (lambda (p)
          (format "  - %s (pid %s)%s\n"
                  (or (plist-get p :name) "(未命名)")
                  (or (plist-get p :pid) "?")
                  (let ((bid (plist-get p :bundle_id)))
                    (if (and (stringp bid) (not (string-empty-p bid)))
                        (format "  %s" bid)
                      ""))))
        running "")))))

;;; ============================== 报告 ==============================

;;;; ============================== V4 诊断段 ==============================

(defconst whispr-doctor--mic-mode-names
  '(("standard" . "标准")
    ("voice_isolation" . "语音突显")
    ("wide_spectrum" . "宽谱")
    ("raw" . "原始（无处理）")
    ("unknown" . "未知"))
  "系统麦克风模式的显示名。")

(defun whispr-doctor--mic-mode-name (mode)
  "把核心上报的 MODE 字符串翻成可读中文。"
  (or (cdr (assoc mode whispr-doctor--mic-mode-names))
      (or mode "未知")))

(defun whispr-doctor--v4-section (&optional hello)
  "返回「V4 macOS 27.3 远场与 ANE 诊断」段。

HELLO 是核心的 hello 回复（nil 表示没连上）：字段全部来自核心的增量上报
（mic_mode / preferred_mic_mode / clamshell_closed / farfield_agc /
realtime_safe_sink_node / apple_speech_ready / apple_speech）。"
  (let* ((mic-mode (plist-get hello :mic_mode))
         (preferred (plist-get hello :preferred_mic_mode))
         (clamshell (plist-get hello :clamshell_closed))
         (has-clamshell (plist-get hello :has_clamshell))
         (farfield (plist-get hello :farfield_agc))
         (rt-safe (plist-get hello :realtime_safe_sink_node))
         (apple-ready (plist-get hello :apple_speech_ready))
         (speech (plist-get hello :apple_speech))
         (installed (plist-get speech :installed_locales))
         (requested (plist-get speech :requested_locale))
         (apple-available (plist-get speech :available)))
    (with-temp-buffer
      (insert "V4 macOS 27.3 远场与 ANE\n")
      (insert (format "  %-24s: %s\n" "麦克风模式（系统）"
                      (if hello (whispr-doctor--mic-mode-name mic-mode) "未连接")))
      (insert (format "  %-24s: %s\n" "期望模式"
                      (if hello (whispr-doctor--mic-mode-name preferred) "未连接")))
      (insert (format "  %-24s: %s\n" "上盖状态"
                      (cond
                       ((null hello) "未连接")
                       ((not has-clamshell) "无合盖传感器（台式机/外接）")
                       (clamshell "已合盖 —— 内置麦克风被遮挡")
                       (t "已打开（内置麦克风可用）"))))
      (insert (format "  %-24s: %s\n" "远场增强 (farfield_agc)"
                      (if (null hello) "未连接"
                        (if farfield "已生效（100 Hz 高通 + 句级均衡）" "未生效"))))
      (insert (format "  %-24s: %s\n" "AVAudioSinkNode 实时安全"
                      (cond ((null hello) "未连接")
                            (rt-safe "支持（RealtimeSafe 接收器）")
                            (t "不支持（退回普通接收器）"))))
      (insert (format "  %-24s: %s\n" "Apple SpeechAnalyzer (ANE)"
                      (cond ((null hello) "未连接")
                            (apple-ready "可用 —— engine \"apple\" 已注册")
                            (t "不可用（需 macOS 26+ 且系统语音模型可用）"))))
      (insert (format "  %-24s: %s\n" "已装离线语种"
                      (if (and installed (listp installed))
                          (string-join installed ", ")
                        (if hello "（无）" "未连接"))))
      (dolist (pair '(("zh_cn_status" . "zh_CN")
                      ("en_us_status" . "en_US")
                      ("yue_cn_status" . "yue_CN")))
        (insert (format "  %-24s: %s\n"
                        (format "%s 状态" (cdr pair))
                        (or (plist-get speech (intern (concat ":" (car pair))))
                            (if hello "unknown" "未连接")))))
      (when (or requested apple-available)
        (insert (format "  %-24s: %s（requested_locale %s）\n"
                        "语种资产可用性"
                        (if apple-available "可用" "不可用")
                        (or requested "zh_CN"))))
      (when (and hello (equal mic-mode "voice_isolation"))
        (insert "\n  提示：系统麦克风当前是「语音突显」，开会时会连环境噪声一起录入。\n")
        (insert "        改成「标准」：系统设置 > 声音 > 输入 > 麦克风模式\n")
        (insert "        （或菜单栏控制中心 > 麦克风 > 取消「语音突显」）。\n"))
      (buffer-string))))

(defun whispr-doctor--active-call-audio-text (&optional hello)
  "渲染「活跃通话音频」诊断行（探测值 + 实际落点 + 未触发原因）。

HELLO 为 nil 表示未连接；缺 `:active_call_audio' 字段表示旧版核心。
自动探测的前提与实际调度共用 `whispr--meeting-auto-effective-p' 与
`whispr-meeting--resolve-scene'，绝不出现「自动探测进线上 / 自动场景关」
这类自相矛盾的提示。"
  (let* ((has (and hello (plist-member hello :active_call_audio)))
         (value (and has (plist-get hello :active_call_audio)))
         (active (and has value (not (eq value :false))))
         (auto-effective (whispr--meeting-auto-effective-p))
         (scene (whispr-meeting--resolve-scene
                 whispr-meeting-default-scene
                 (and auto-effective (if active 'active 'inactive))))
         (scene-name (if (eq scene 'online)
                         "线上会议"
                       "线下圆桌（远场单麦）"))
         (fixed-name (pcase whispr-meeting-default-scene
                       ('offline "线下圆桌（远场单麦）")
                       ('online "线上会议")
                       (_ nil))))
    (cond
     ((null hello) "未连接")
     ((not has) "未知（旧版核心未上报）")
     (t
      (format "%s（%s）"
              (if active "有" "无")
              (cond
               (auto-effective
                (format "自动探测进%s；自动场景 开" scene-name))
               ;; 默认场景被硬定为 offline / online：不走自动探测
               (fixed-name
                (format "默认场景固定为%s，不走自动探测；实际进%s"
                        fixed-name scene-name))
               ;; auto 语义下唯一剩下的未触发原因是系统内录关
               ((not whispr-meeting-system-audio)
                (format "系统内录关，实际进%s" scene-name))
               (t
                (format "自动场景 关，实际按默认策略进%s" scene-name))))))))

(defun whispr-doctor--v5-section (&optional hello)
  "返回「V5 滑动上下文精修与 VAD」诊断段。

HELLO 是核心 hello 回复（nil 表示没连上）：`qwen3_ready' /
`ten_vad_ready' 是 V5 核心的增量上报，`active_call_audio' 是智能
`auto' 场景的依据；精修统计来自 `whispr-refine-stats'（请求 / 成功 /
修正 / 失败 / 最近错误）。"
  (let* ((qwen3 (and hello (plist-get hello :qwen3_ready)))
         (ten-vad (and hello (plist-get hello :ten_vad_ready)))
         (stats (whispr-refine-stats))
         (last-error (plist-get stats :last-error)))
    (with-temp-buffer
      (insert "V5 滑动上下文精修与 VAD\n")
      (insert (format "  %-24s: %s\n"
                      "Qwen3-ASR-0.6B-INT8"
                      (cond
                       ((null hello) "未连接")
                       (qwen3 "就绪 —— engine \"qwen3\" 已注册")
                       (t "未就绪（跑 scripts/fetch-models.sh --qwen3）"))))
      (insert (format "  %-24s: %s\n"
                      "TEN-VAD 语音端点"
                      (cond
                       ((null hello) "未连接")
                       (ten-vad "就绪（ten-vad.onnx 可选后端已就绪）")
                       (t "未启用（可选：scripts/fetch-models.sh --ten-vad）"))))
      ;; V5-4b：智能 `auto' 场景的探测依据（外放通话进程）与实际落点。
      ;; 文本由 `whispr-doctor--active-call-audio-text' 统一计算，与真实
      ;; 调度逻辑（开关 / 默认场景 / 系统内录 / resolve-scene）严格一致。
      (insert (format "  %-24s: %s\n"
                      "活跃通话音频"
                      (whispr-doctor--active-call-audio-text hello)))
      (insert (format "  %-24s: 请求 %d / 成功 %d / 修正 %d / 失败 %d%s\n"
                      "精修统计"
                      (or (plist-get stats :requests) 0)
                      (or (plist-get stats :succeeded) 0)
                      (or (plist-get stats :changed) 0)
                      (or (plist-get stats :failed) 0)
                      (if (and (stringp last-error)
                               (not (string-empty-p last-error)))
                          (format " / 最近错误：%s" last-error)
                        "")))
      (insert (format "  %-24s: 前文 %d 条 / 每批 %d 条\n"
                      "全文精修参数"
                      (or whispr-refine-context-segments 0)
                      (or whispr-refine-buffer-batch-size 8)))
      (buffer-string))))

(defun whispr-doctor--report ()
  "采集并返回完整的诊断报告字符串（不打印）。"
  (let* ((app-path (whispr-ipc--expand whispr-helper-app-path))
         (app-exe (whispr-ipc--app-executable))
         (session (whispr-doctor--helper-status))
         (transport (car session))
         (raw-hello (cdr session))
         ;; 只有真正的 hello 回复才算握手成功：否则（error / 超时 plist）
         ;; 下游一律显示「未连接」，而不是把 error plist 当成字段源显示一堆
         ;; 「未知」。
         (hello (and raw-hello
                     (equal (plist-get raw-hello :ev) "hello")
                     raw-hello))
         (devices nil)
         (audio-processes nil)
         (device-error nil))
    (when (and transport (equal (plist-get hello :ev) "hello"))
      (let ((reply (whispr-ipc-call "list_devices")))
        (if (equal (plist-get reply :ev) "devices")
            (setq devices (plist-get reply :devices)
                  audio-processes (plist-get reply :audio_processes))
          (setq device-error (or (plist-get reply :message)
                                 (plist-get reply :code))))))

    (with-temp-buffer
      (insert (format "emacs-whispr doctor\n%s\n\n" (make-string 64 ?=)))

      (insert "Emacs 能力\n")
      (insert (format "  %-18s: %s\n" "版本" emacs-version))
      (insert (format "  %-18s: %s (%s)\n" "平台"
                      system-configuration system-type))
      (insert (format "  %-18s: %s\n" "运行方式"
                      (cond (noninteractive "batch（非交互）")
                            ((daemonp) "daemon")
                            ((display-graphic-p) "GUI")
                            (t "终端"))))
      (insert (format "  %-18s: %s\n" "json-parse-string"
                      (if (whispr-doctor--json-capable-p) "可用" "不可用")))
      (insert (format "  %-18s: %s\n" "sqlite3"
                      (if (whispr-doctor--sqlite-capable-p) "可用" "不可用")))
      (insert (format "  %-18s: %s\n" "Unix Socket"
                      (if (whispr-doctor--unix-socket-capable-p) "可用" "不可用")))
      (insert "\n")

      (insert "Helper\n")
      (insert (format "  %-18s: %s%s\n" "app bundle" app-path
                      (if (file-directory-p app-path) "" "（缺失）")))
      (insert (format "  %-18s: %s%s\n" "可执行文件" app-exe
                      (if (file-executable-p app-exe) "" "（缺失）")))
      (insert (format "  %-18s: %s（%s）\n" "socket"
                      (whispr-ipc--expand whispr-socket-path)
                      (cond ((whispr-ipc-helper-running-p) "监听中")
                            ((file-exists-p (whispr-ipc--expand whispr-socket-path))
                             "文件存在但连不上")
                            (t "未创建"))))
      (insert (format "  %-18s: %s\n" "连接方式"
                      (if transport
                          (if (eq transport 'socket) "socket" "stdio（回退）")
                        "未连接")))
      (if (null transport)
          (insert (format "  %-18s: %s\n" "错误" raw-hello))
        (insert (format "  %-18s: %s / proto %s\n" "version"
                        (or (plist-get hello :version) "?")
                        (or (plist-get hello :proto) "?")))
        (unless hello
          (insert (format "  %-18s: %s\n" "握手"
                          "失败（hello 未成功返回，以下诊断均按未连接处理）")))
        (insert (format "  %-18s: %s\n" "engines"
                        (string-join (or (plist-get hello :engines) nil) ", ")))
        ;; 引擎模型懒加载状态（M3）：已经加载了哪些、哪些上次加载失败
        (let ((loaded (plist-get hello :engines_loaded))
              (failed (plist-get hello :engines_failed)))
          (when loaded
            (insert (format "  %-18s: %s\n" "已加载模型"
                            (whispr-doctor--engine-list loaded))))
          (when (or (plist-get failed :sensevoice) (plist-get failed :whisper)
                    (plist-get failed :firered) (plist-get failed :qwen3))
            (insert (format "  %-18s: %s（跑 scripts/fetch-models.sh）\n"
                            "加载失败"
                            (whispr-doctor--engine-list failed)))))
        (let ((permissions (plist-get hello :permissions)))
          (insert (format "  %-18s: %s\n" "麦克风权限"
                          (or (plist-get permissions :mic) "unknown")))
          (insert (format "  %-18s: %s\n" "系统音频权限"
                          (or (plist-get permissions :system) "unknown"))))
        ;; 内录能力（M2-A：Core Audio Process Tap，免 BlackHole）
        (insert (format "  %-18s: %s\n" "系统内录"
                        (whispr-doctor--system-audio-line
                         (plist-get hello :system_audio)))))
      (insert "\n")

      (if device-error
          (insert (format "麦克风输入设备\n  查询失败：%s\n\n" device-error))
        (insert (whispr-doctor--device-section devices))
        (insert "\n"))

      (when transport
        (insert (whispr-doctor--audio-process-section audio-processes))
        (insert "\n"))

      ;; M4：历史库与 AI 纪要的配置一眼可见
      (insert "历史库与 AI 纪要\n")
      (insert (format "  %-18s: %s\n" "数据库" (expand-file-name whispr-db-path)))
      (insert (format "  %-18s: %s\n" "内置 sqlite3"
                      (if (whispr-storage-available-p) "可用" "不可用")))
      (insert (format "  %-18s: %s\n" "LLM 接口" whispr-llm-base-url))
      (insert (format "  %-18s: %s（%s）\n" "模型"
                      (or whispr-llm-model
                          (whispr-summary--default-model whispr-llm-api-format))
                      whispr-llm-api-format))
      (insert (format "  %-18s: %s\n" "curl"
                      (or (executable-find whispr-llm-curl-program)
                          "缺失（AI 纪要不可用）")))
      (insert "\n")

      ;; V2：FireRedASR-2 + 流式预览 + 降噪 + 声纹 + 热词表 + 实时纠错
      (let* ((firered-dir (expand-file-name "~/.whispr/models/firered-asr2"))
             (streaming-dir (expand-file-name "~/.whispr/models/streaming-zh-en"))
             (denoiser (expand-file-name
                        "~/.whispr/models/denoiser/gtcrn_simple.onnx"))
             (speaker-model (expand-file-name
                             "~/.whispr/models/speaker/campplus_zh_en.onnx"))
             (voiceprint-dir (expand-file-name "~/.whispr/voiceprints"))
             (voiceprints (if (file-directory-p voiceprint-dir)
                              (length (directory-files voiceprint-dir nil
                                                       "\\.vec\\'"))
                            0))
             (hotword-file (and (stringp whispr-hotwords-file)
                                (expand-file-name whispr-hotwords-file)))
             (hotwords (whispr-collect-hotwords)))
        (insert "V2 流水线\n")
        (insert (format "  %-18s: %s（会议 %s）\n"
                        "默认引擎" whispr-engine whispr-meeting-engine))
        (insert (format "  %-18s: %s（%s）\n" "FireRedASR-2"
                        (if (file-directory-p firered-dir) "就绪" "缺失")
                        firered-dir))
        (insert (format "  %-18s: %s（%s）\n" "480ms 流式预览"
                        (if (file-directory-p streaming-dir) "就绪" "缺失")
                        streaming-dir))
        (insert (format "  %-18s: %s（%s）\n" "GTCRN 降噪"
                        (if (file-readable-p denoiser) "就绪" "缺失")
                        denoiser))
        (insert (format "  %-18s: %s（模型 %s，已注册声纹 %d 个）\n"
                        "CAM++ 声纹"
                        (if (file-readable-p speaker-model) "就绪" "缺失")
                        speaker-model voiceprints))
        (insert (format "  %-18s: %s（%d 个词）\n"
                        "热词表"
                        (if (and hotword-file (file-readable-p hotword-file))
                            hotword-file
                          (format "%s（未创建/不可读）"
                                  (or hotword-file "未配置")))
                        (length hotwords)))
        (insert (format "  %-24s: %s\n"
                        "实时微批纠错 (whispr-live-refine)"
                        (if whispr-live-refine
                            (format "开启（每 %d 段 / 空闲 %.1f 秒，模型 %s）"
                                    whispr-live-refine-batch-size
                                    whispr-live-refine-idle-seconds
                                    (or whispr-llm-model
                                        (whispr-summary--default-model
                                         whispr-llm-api-format)))
                          "关闭（设 whispr-live-refine 为 t 开启）")))
        (insert "\n"))

      ;; V3：Emacs 层内存控制（流式预览开关 / 停录自动断连）
      (insert "V3 内存控制\n")
      (insert (format "  %-24s: %s\n"
                      "流式预览 (whispr-streaming-preview)"
                      (if whispr-streaming-preview
                          "开启（关闭可省内存，partial 不再显示）"
                        "关闭")))
      (insert (format "  %-24s: %s\n"
                      "停录自动断连 (whispr-idle-disconnect-seconds)"
                      (if (and (numberp whispr-idle-disconnect-seconds)
                               (> whispr-idle-disconnect-seconds 0))
                          (format "%.0f 秒后断开 socket（核心空闲自动退出释放内存）"
                                  whispr-idle-disconnect-seconds)
                        "关闭")))
      (insert "\n")

      ;; V4：macOS 27.3 远场 / 合盖 / 语音突显 / ANE 诊断
      (insert (whispr-doctor--v4-section (and transport hello)))
      (insert "\n")

      ;; V5：第 5 引擎 Qwen3-ASR / TEN-VAD / 滑动上下文精修统计
      (insert (whispr-doctor--v5-section (and transport hello)))
      (insert "\n")

      ;; 只在真的需要用户动手时才给提示
      (let ((permissions (and transport (plist-get hello :permissions))))
        (when (or (null transport)
                  (not (equal (plist-get permissions :mic) "authorized")))
          (insert "提示\n")
          (unless transport
            (insert "  Helper 未连上：先运行 scripts/install-helper.sh，")
            (insert "再在 GUI 会话里执行本命令。\n"))
          (when (and transport
                     (not (equal (plist-get permissions :mic) "authorized")))
            (insert "  麦克风未授权：到「系统设置 > 隐私与安全性 > 麦克风」")
            (insert "勾选 WhisperCore。\n"))
          (when (and noninteractive transport
                     (eq transport 'stdio))
            (insert "  当前为 --stdio 回退：TCC 权限属于终端进程，")
            (insert "真实授权状态请用 GUI Emacs 连 socket 查看。\n"))))

      (buffer-string))))

;;;###autoload
(defun whispr-doctor ()
  "诊断 emacs-whispr 运行环境。

展示 Emacs 能力、Helper 状态、麦克风/系统音频权限，以及全部 CoreAudio
输入设备的 UID、名称、传输类型与原生格式。

交互调用打开只读缓冲 `*whispr-doctor*`；`emacs --batch` 下直接输出到
stdout，方便脚本化验收。"
  (interactive)
  (let ((report (unwind-protect
                    (whispr-doctor--report)
                  (when (whispr-ipc-connected-p)
                    (whispr-ipc-disconnect)))))
    (if noninteractive
        (princ report)
      (let ((buffer (get-buffer-create "*whispr-doctor*")))
        (with-current-buffer buffer
          (let ((inhibit-read-only t))
            (erase-buffer)
            (insert report)
            (goto-char (point-min))
            (special-mode)))
        (pop-to-buffer buffer)
        (message "whispr-doctor：按 q 关闭")))))

(provide 'whispr)
;;; whispr.el ends here
