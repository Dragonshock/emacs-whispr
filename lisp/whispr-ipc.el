;;; whispr-ipc.el --- emacs-whispr Helper 的进程拉起与 NDJSON 传输  -*- lexical-binding: t; -*-

;;; Commentary:

;; Emacs 不 fork/exec 核心二进制来采集音频：那样 TCC 会把权限责任进程记到
;; Emacs.app 头上，轻则静音、重则被系统杀掉。正确路径是让 launchd/open 在
;; 独立进程里拉起 `WhisperCore.app`（LSUIElement，Dock 无图标），Emacs 只连
;; `~/.whispr/core.sock` 说按行分隔的 JSON。
;;
;;   (whispr-ipc-connect)              ;; 需要时自动 open -g -a 拉起并等 socket 就绪
;;   (whispr-ipc-call "hello")         ;; => (:ev "hello" :proto 1 :version "0.1.0" ...)
;;   (whispr-ipc-call "list_devices")  ;; => (:ev "devices" :devices (...))
;;   (whispr-ipc-disconnect)
;;
;; `stdio` 传输模式（`whispr-ipc-transport` 设为 'stdio，或连接时显式传参）
;; 直接启动构建目录里的 whisper-core 可执行文件走管道，供 ERT 做端到端
;; 回归：不建 socket、不依赖 GUI 会话、不碰任何 TCC 状态。

;;; Code:

(require 'json)
(require 'subr-x)

(defgroup whispr nil
  "Emacs 实时语音转写（emacs-whispr）。"
  :group 'applications
  :prefix "whispr-")

(defgroup whispr-ipc nil
  "WhisperCore Helper 的拉起、连接与 NDJSON 协议。"
  :group 'whispr
  :prefix "whispr-ipc-")

(defconst whispr-ipc--lib-dir
  (file-name-directory (or load-file-name buffer-file-name))
  "本文件所在目录（用于定位仓库内的构建产物）。")

(defcustom whispr-helper-app-path
  (expand-file-name "~/Library/Application Support/emacs-whispr/WhisperCore.app")
  "WhisperCore.app 的安装路径。

由 `scripts/install-helper.sh` 安装。路径必须稳定 —— macOS TCC 的麦克风
授权绑定 bundle id 与签名，换路径等于换身份，用户要重新授权。"
  :type 'directory
  :group 'whispr-ipc)

(defcustom whispr-socket-path
  (expand-file-name "~/.whispr/core.sock")
  "Helper 监听的 Unix Domain Socket 路径。"
  :type 'file
  :group 'whispr-ipc)

(defcustom whispr-core-executable nil
  "`stdio` 传输模式使用的 whisper-core 可执行文件。

nil 表示自动探测：优先仓库内 `build/whisper-core`（开发时的最新构建），
其次 `.app` 里的 `Contents/MacOS/whisper-core`。"
  :type '(choice (const :tag "自动探测" nil) file)
  :group 'whispr-ipc)

(defcustom whispr-ipc-transport 'socket
  "默认传输方式。

`socket` 是正常使用路径；`stdio` 直接起子进程走管道，用于测试与排障。"
  :type '(choice (const :tag "Unix Socket" socket)
                 (const :tag "stdio 管道" stdio))
  :group 'whispr-ipc)

(defcustom whispr-helper-start-timeout 10.0
  "拉起 WhisperCore.app 后等待 socket 就绪的最长秒数。"
  :type 'number
  :group 'whispr-ipc)

(defcustom whispr-ipc-request-timeout 5.0
  "同步请求等待回复的最长秒数。"
  :type 'number
  :group 'whispr-ipc)

(defcustom whispr-ipc-max-line-length (* 256 1024)
  "单行 NDJSON 的字节上限，与 C 侧 WHISPR_IPC_MAX_LINE 保持一致。

超过上限的残行会被丢弃，避免对端不发换行时把内存吃掉。"
  :type 'integer
  :group 'whispr-ipc)

(defvar whispr-ipc-process nil
  "当前与 Helper 通信的进程（network process 或 stdio 子进程）。")

(defvar whispr-ipc--transport nil
  "当前连接使用的传输方式（`socket` / `stdio`）。")

(defvar whispr-ipc--pending-expected nil
  "同步请求正在等待的回复事件名（`any` 表示任意非流式事件）。")

(defvar whispr-ipc--pending-reply nil
  "同步请求已经收到的回复 plist。")

(defvar whispr-ipc--pending-proc nil
  "同步请求所在连接的 process 对象（sentinel 清空 `whispr-ipc-process` 后仍要认它）。")

(defvar whispr-ipc--pending-disconnected nil
  "等待回复期间对端断开时记下的原因字符串；可能还有最后一帧在缓冲里。")

(defvar whispr-ipc-events-functions nil
  "收到每条 NDJSON 事件时依次调用的函数，每个函数接收一个 plist。

用于 M1 起的流式事件（level / partial / final）；`whispr-ipc-call` 的
同步回复也从这里流过，所以异步监听不会漏掉任何一条。")

;; 命令 -> 期望的回复事件。没有列出的命令按“任意非流式事件”处理。
;;
;; 值是事件名（字符串）或 (事件名 状态名)：start / pause / resume / stop /
;; transcribe_file 的回复都是一条 status 事件，必须连 state 一起匹配，
;; 否则 loading_model / model_ready / transcribing 这些中途状态会被
;; 误当成最终回复。
(defconst whispr-ipc--reply-events
  '(("hello" . "hello")
    ("list_devices" . "devices")
    ("list_audio_processes" . "audio_processes")
    ("ping" . "pong")
    ("shutdown" . "bye")
    ("start" . ("status" "started"))
    ("pause" . ("status" "paused"))
    ("resume" . ("status" "resumed"))
    ("mute" . ("status" "muted"))
    ("stop" . ("status" "stopped"))
    ("transcribe_file" . ("status" "transcribe_done"))
    ("set_options" . ("status" "options_updated"))
    ("rename_speaker" . "speaker_renamed")
    ("enroll_speaker" . "speaker_enrolled")
    ("list_speakers" . "speakers"))
  "同步请求和回复事件的对应关系。")

(defconst whispr-ipc--stream-events
  '("level" "partial" "final" "status" "warning")
  "流式事件：不是任何请求的回复，同步等待时必须跳过。

`warning' 是 V4 的边沿硬件告警（合盖断麦 / 全零断流 / 语音突显），
固定字段：`code'（`clamshell_mic_cut' / `hardware_zero_stream' /
`voice_isolation_active' / `mic_stream_recovered'）、`active'（t/nil）、
`severity'（error/warn/info）、`msg'（可直接展示的中文），恢复事件额外带
`clears'（需要一并清掉的告警码列表）。它永远不是任何命令的回复，
所以同步 `whispr-ipc-call' 等待时必须跳过。")

(defun whispr-ipc--reply-p (expected event)
  "EVENT 是否就是 EXPECTED 描述的那条回复。

EXPECTED 为 `any' 时永远返回 nil：只有 error 能结束等待（由调用方判断）。"
  (let ((ev (plist-get event :ev)))
    (cond
     ((eq expected 'any) nil)
     ((consp expected)
      (and (equal ev (car expected))
           (equal (plist-get event :state) (cadr expected))))
     (t (equal ev expected)))))

(defun whispr-ipc--expand (path)
  "展开 PATH 里的 ~ 与环境变量（不做远程文件处理）。"
  (expand-file-name path))

(defun whispr-ipc--app-executable ()
  "`.app` 内的 whisper-core 路径。"
  (expand-file-name "Contents/MacOS/whisper-core" whispr-helper-app-path))

(defun whispr-ipc-executable ()
  "返回 `stdio` 模式要启动的可执行文件。"
  (or whispr-core-executable
      (let ((build (expand-file-name "../build/whisper-core" whispr-ipc--lib-dir))
            (app (whispr-ipc--app-executable)))
        (cond ((file-executable-p build) build)
              ((file-executable-p app) app)
              (t build)))))

(defun whispr-ipc-socket-available-p (&optional socket)
  "SOCKET（默认 `whispr-socket-path`）上是否有 Helper 在监听。"
  (let ((path (whispr-ipc--expand (or socket whispr-socket-path))))
    (and (file-exists-p path)
         (condition-case nil
             (let ((probe (make-network-process
                           :name "whispr-probe"
                           :family 'local
                           :service path
                           :coding 'no-conversion
                           :noquery t)))
               (delete-process probe)
               t)
           (error nil)))))

(defun whispr-ipc-helper-running-p ()
  "Helper 是否正在运行（以 socket 是否可连为准）？"
  (whispr-ipc-socket-available-p))

(defun whispr-ipc-connected-p ()
  "当前是否有可用的 IPC 进程？"
  (and (processp whispr-ipc-process)
       (process-live-p whispr-ipc-process)
       whispr-ipc-process))

(defun whispr-ipc-launch-helper ()
  "通过 `open -g -a` 拉起 WhisperCore.app（不激活、不进 Dock）。"
  (let ((app (whispr-ipc--expand whispr-helper-app-path)))
    (unless (file-directory-p app)
      (error "找不到 %s，请先在仓库里运行 scripts/install-helper.sh" app))
    (let ((status (call-process "open" nil nil nil "-g" "-a" app)))
      (unless (integerp status)
        (error "无法执行 open：%s" status))
      (unless (zerop status)
        (error "`open -g -a %s` 退出码 %d" app status)))
    app))

(defun whispr-ipc-ensure-helper (&optional timeout)
  "确保 Helper 在 `whispr-socket-path` 上监听，必要时拉起 `WhisperCore.app`。

已经能连上就直接返回 t；否则拉起 app 并轮询等待 socket 就绪。
超过 TIMEOUT 秒（默认 `whispr-helper-start-timeout`）仍不可连则报错。"
  (let ((limit (or timeout whispr-helper-start-timeout)))
    (cond
     ((whispr-ipc-helper-running-p) t)
     (t
      (whispr-ipc-launch-helper)
      (let ((deadline (+ (float-time) limit))
            (ready nil))
        (while (and (not ready) (< (float-time) deadline))
          ;; accept-process-output 让出控制权，等 open 启动的进程真正 bind
          (accept-process-output nil 0.1)
          (setq ready (whispr-ipc-helper-running-p)))
        (unless ready
          (error "等待 WhisperCore.app 监听 %s 超时（%.1f 秒）"
                 whispr-socket-path limit))
        t)))))

(defun whispr-ipc--sentinel (proc event)
  "PROC 状态变化的哨兵：断线时唤醒等待者并广播 disconnected 事件。"
  (when (memq (process-status proc) '(exit signal closed failed))
    (when (eq proc whispr-ipc-process)
      (setq whispr-ipc-process nil)
      ;; 只记下断线，不直接判死：对端很可能先写了最后一帧（shutdown 的
      ;; bye）再 close，那一帧此刻可能已经进了 filter 的残行缓冲。
      (when (and whispr-ipc--pending-expected
                 (null whispr-ipc--pending-reply))
        (setq whispr-ipc--pending-disconnected (string-trim event)))
      (run-hook-with-args 'whispr-ipc-events-functions
                          (list :ev "disconnected"
                                :reason (string-trim event))))))

(defun whispr-ipc--stdio-process ()
  "启动 `whisper-core --stdio` 子进程。"
  (let ((exe (whispr-ipc-executable)))
    (unless (file-executable-p exe)
      (error "找不到 whisper-core 可执行文件 %s（先 cmake --build build 或安装 Helper）"
             exe))
    (make-process
     :name "whispr-helper-stdio"
     :command (list exe "--stdio")
     :coding 'utf-8-unix
     :connection-type 'pipe
     :filter #'whispr-ipc--filter
     :sentinel #'whispr-ipc--sentinel
     :noquery t)))

(defun whispr-ipc--socket-process ()
  "连接 `whispr-socket-path` 上的 Helper（必要时先拉起）。"
  (whispr-ipc-ensure-helper)
  (make-network-process
   :name "whispr-helper"
   :family 'local
   :service (whispr-ipc--expand whispr-socket-path)
   :coding 'utf-8-unix
   :filter #'whispr-ipc--filter
   :sentinel #'whispr-ipc--sentinel
   :noquery t))

(defun whispr-ipc-connect (&optional transport)
  "连接 Helper，返回 process。

TRANSPORT 为 nil 时用 `whispr-ipc-transport`；`socket` 会在需要时自动
拉起 WhisperCore.app，`stdio` 直接启动构建产物走管道。"
  (whispr-ipc-disconnect)
  (let* ((mode (or transport whispr-ipc-transport))
         (proc (pcase mode
                 ('socket (whispr-ipc--socket-process))
                 ('stdio  (whispr-ipc--stdio-process))
                 (_ (error "未知的 whisper IPC 传输方式：%S" mode)))))
    (setq whispr-ipc-process proc
          whispr-ipc--transport mode)
    (process-put proc 'whispr-residual "")
    proc))

(defun whispr-ipc-disconnect ()
  "断开与 Helper 的连接。

socket 模式下 Helper 继续在后台运行（空闲超时由它自己管）；
stdio 模式下子进程会被结束。"
  (when (processp whispr-ipc-process)
    (ignore-errors (delete-process whispr-ipc-process)))
  (setq whispr-ipc-process nil
        whispr-ipc--transport nil
        whispr-ipc--pending-reply nil
        whispr-ipc--pending-proc nil
        whispr-ipc--pending-disconnected nil))

(defun whispr-ipc--take-lines (proc chunk)
  "把 CHUNK 接到 PROC 的残行缓冲后，返回补齐的完整行列表。

- 粘包：一次 CHUNK 里的多行全部返回；
- 半包：不足一行的尾巴留在 PROC 的残行缓冲里，等下一次 CHUNK；
- 行尾 CRLF 去掉，纯空白行丢弃；
- 残行超过 `whispr-ipc-max-line-length` 字节直接丢弃（并发出警告），
  不给对端机会用一条没有换行的巨行把 Emacs 内存吃干净。"
  (let* ((residual (or (process-get proc 'whispr-residual) ""))
         (data (if (string-empty-p residual) chunk (concat residual chunk)))
         (start 0)
         (lines nil)
         (limit whispr-ipc-max-line-length)
         pos)
    (while (setq pos (string-search "\n" data start))
      (let ((line (substring data start pos)))
        (setq start (1+ pos))
        (when (and (> (length line) 0) (eq (aref line (1- (length line))) ?\r))
          (setq line (substring line 0 -1)))
        (unless (string-empty-p (string-trim line))
          (push line lines))))
    (let ((rest (substring data start)))
      (if (> (string-bytes rest) limit)
          (progn
            (message "whispr-ipc: 丢弃超长 NDJSON 残行（%d 字节，上限 %d）"
                     (string-bytes rest) limit)
            (process-put proc 'whispr-residual ""))
        (process-put proc 'whispr-residual rest)))
    (nreverse lines)))

(defun whispr-ipc--filter (proc chunk)
  "PROC 的 process-filter：按 \\n 切分并按行分发 NDJSON 事件。"
  (dolist (line (whispr-ipc--take-lines proc chunk))
    (whispr-ipc--dispatch-line proc line)))

(defun whispr-ipc--dispatch-line (proc line)
  "解析单行 JSON 并分发；解析失败时生成一条 error 事件，不让连接崩掉。"
  (let ((event
         (condition-case err
             (json-parse-string line
                                :object-type 'plist
                                :array-type 'list
                                :null-object nil
                                :false-object nil)
           (error
            (list :ev "error"
                  :code "bad_json"
                  :message (format "无法解析 Helper 的 NDJSON 行：%s"
                                   (error-message-string err)))))))
    (when (and (or (eq proc whispr-ipc-process)
                   (eq proc whispr-ipc--pending-proc))
               whispr-ipc--pending-expected
               (or (whispr-ipc--reply-p whispr-ipc--pending-expected event)
                   (equal (plist-get event :ev) "error")))
      (setq whispr-ipc--pending-reply event))
    (with-demoted-errors "whispr-ipc 事件处理出错：%S"
      (run-hook-with-args 'whispr-ipc-events-functions event))))

(defun whispr-ipc-send (message)
  "把 MESSAGE（plist 或已序列化的 JSON 字符串）作为一行发给 Helper。

返回实际发出的 JSON 字符串（不含换行）。"
  (let ((proc (whispr-ipc-connected-p)))
    (unless proc
      (error "whispr-ipc：尚未连接 Helper"))
    (let ((json (if (stringp message)
                    message
                  (json-serialize message))))
      (process-send-string proc (concat json "\n"))
      json)))

(defun whispr-ipc-call (cmd &optional params timeout)
  "同步发送 CMD（可带 PARAMS plist）并等待回复，返回事件 plist。

超时或断线时返回带 :ev \"error\" 的 plist（:code 为 timeout / disconnected），
而不是抛异常 —— 诊断类调用方需要把失败原样显示出来。"
  (when whispr-ipc--pending-expected
    (error "whispr-ipc：同一时间只能有一个同步请求"))
  (let ((proc (or (whispr-ipc-connected-p) (whispr-ipc-connect))))
    (let* ((expected (or (cdr (assoc cmd whispr-ipc--reply-events)) 'any))
           (request (append (list :cmd cmd) params))
           (whispr-ipc--pending-expected expected)
           (whispr-ipc--pending-reply nil)
           (whispr-ipc--pending-proc proc)
           (whispr-ipc--pending-disconnected nil)
           (deadline (+ (float-time) (or timeout whispr-ipc-request-timeout)))
           (grace-used nil))
      (whispr-ipc-send request)
      (while (and (null whispr-ipc--pending-reply)
                  (< (float-time) deadline)
                  (cond ((whispr-ipc-connected-p) t)
                        ;; 对端断开后再给 filter 一拍，把已经在缓冲里的最后一帧
                        ;; （比如 shutdown 的 bye）处理掉。
                        (whispr-ipc--pending-disconnected (not grace-used))
                        (t nil)))
        (unless (whispr-ipc-connected-p)
          (setq grace-used t))
        (accept-process-output proc 0.05))
      (or whispr-ipc--pending-reply
          (if whispr-ipc--pending-disconnected
              (list :ev "error"
                    :code "disconnected"
                    :message whispr-ipc--pending-disconnected)
            (list :ev "error"
                  :code "timeout"
                  :message (format "等待 %s 的回复超时（%.1f 秒）"
                                   cmd (or timeout whispr-ipc-request-timeout))))))))

(defun whispr-ipc-ping ()
  "发一个 ping，返回是否收到 pong。"
  (equal (plist-get (whispr-ipc-call "ping") :ev) "pong"))

(defun whispr-ipc-set-options (&rest options)
  "同步发一条 `set_options' 并把 OPTIONS（plist）原样带上。

OPTIONS 与 `whispr-ipc-call' 的 PARAMS 一致，典型用法：

  (whispr-ipc-set-options :farfield_agc t)        ; 强制开
  (whispr-ipc-set-options :farfield_agc :false)   ; 强制关
  (whispr-ipc-set-options :farfield_agc \"auto\")   ; 回到自动推导

成功时回复是 `(:ev \"status\" :state \"options_updated\" :farfield_agc BOOL)'，
其中 `:farfield_agc' 是**核心实际生效**的值（auto 已被推导成 t/nil）。
未连接或超时时返回带 `:ev \"error\"' 的 plist，不抛异常（会中热切不该把
用户甩进 debugger）。V4 之前的核心不认识这条命令，会回 unknown_command，
调用方按 `:ev' 判断即可，不会影响任何旧流程。"
  (whispr-ipc-call "set_options" options whispr-ipc-request-timeout))

(defun whispr-ipc-shutdown ()
  "请求 Helper 优雅退出（清理 socket 文件）并断开连接。

Helper 回完 `bye` 就立刻关闭连接，Emacs 的 sentinel 常常先于 filter 看到
EOF（于是同步等待会得到 disconnected）。退出请求不需要确认：只要 `shutdown`
这一行确实写出去了，就当作成功。"
  (when (whispr-ipc-connected-p)
    (ignore-errors (whispr-ipc-send '(:cmd "shutdown"))))
  (whispr-ipc-disconnect))

(provide 'whispr-ipc)
;;; whispr-ipc.el ends here
