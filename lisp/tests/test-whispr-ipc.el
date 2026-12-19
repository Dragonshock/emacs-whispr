;;; test-whispr-ipc.el --- whispr-ipc 的 ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; 覆盖 M0-B 里最容易出问题的地方：
;;   1. NDJSON 粘包：一次 chunk 里有多行
;;   2. NDJSON 半包：一行被任意切开（甚至逐字节）
;;   3. UTF-8 拆包：一个汉字的 3 个字节被拆到两次 write
;;   4. 超长残行：没有换行的巨行必须被丢弃，不能无界增长
;;   5. `--stdio` 端到端：hello 握手 + list_devices 拿到真实 CoreAudio 设备
;;   6. M2-A：list_audio_processes 的进程枚举与 system_audio 能力块
;;
;; 运行：
;;   emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-ipc.el \
;;         -f ert-run-tests-batch-and-exit

;;; Code:

(require 'ert)
(require 'seq)
(require 'whispr-ipc)

;;; ============================== 小工具 ==============================

(defun whispr-ipc-test--dummy-process ()
  "创建一个只用来挂残行缓冲的 pipe process（不跑子进程、不读数据）。"
  (make-pipe-process :name "whispr-test-pipe" :noquery t))

(defun whispr-ipc-test--wait (proc predicate &optional timeout)
  "在 PROC 上等待直到 PREDICATE 返回非 nil 或超时，返回 PREDICATE 的结果。"
  (let ((deadline (+ (float-time) (or timeout 5.0))))
    (while (and (not (funcall predicate)) (< (float-time) deadline))
      (accept-process-output proc 0.05))
    (funcall predicate)))

(defmacro whispr-ipc-test--with-stdio (&rest body)
  "在 `--stdio` 连接上执行 BODY；没有构建产物时跳过测试。"
  (declare (indent 0))
  `(progn
     (skip-unless (file-executable-p (whispr-ipc-executable)))
     (unwind-protect
         (progn (whispr-ipc-connect 'stdio)
                ,@body)
       (whispr-ipc-disconnect))))

;;; ============================== 1. 粘包 ==============================

(ert-deftest whispr-ipc-test-take-lines-sticky ()
  "一次 chunk 里的多行必须全部按顺序切出来。"
  (let ((proc (whispr-ipc-test--dummy-process)))
    (unwind-protect
        (let ((lines (whispr-ipc--take-lines
                      proc "{\"cmd\":\"hello\"}\n{\"cmd\":\"ping\"}\n{\"cmd\":\"list_devices\"}\n")))
          (should (equal lines
                         '("{\"cmd\":\"hello\"}"
                           "{\"cmd\":\"ping\"}"
                           "{\"cmd\":\"list_devices\"}"))))
      (delete-process proc))))

(ert-deftest whispr-ipc-test-take-lines-skips-blank-and-crlf ()
  "空行、纯空白行与 CRLF 行尾都不能变成事件。"
  (let ((proc (whispr-ipc-test--dummy-process)))
    (unwind-protect
        (let ((lines (whispr-ipc--take-lines
                      proc "\n \r\n\t\n{\"cmd\":\"ping\"}\r\n")))
          (should (equal lines '("{\"cmd\":\"ping\"}"))))
      (delete-process proc))))

;;; ============================== 2. 半包 ==============================

(ert-deftest whispr-ipc-test-take-lines-partial ()
  "同一行分多次到达时必须攒够换行才返回。"
  (let ((proc (whispr-ipc-test--dummy-process)))
    (unwind-protect
        (progn
          (should (null (whispr-ipc--take-lines proc "{\"cmd\":\"hel")))
          (should (null (whispr-ipc--take-lines proc "lo\",\"pro")))
          (should (equal (whispr-ipc--take-lines proc "to\":1}\n")
                         '("{\"cmd\":\"hello\",\"proto\":1}")))
          ;; 之后还能继续复用同一个缓冲
          (should (equal (whispr-ipc--take-lines proc "{\"cmd\":\"ping\"}\n")
                         '("{\"cmd\":\"ping\"}"))))
      (delete-process proc))))

(ert-deftest whispr-ipc-test-take-lines-byte-by-byte ()
  "逐字节喂入（最极端的半包）也不能丢字符或提前派发。"
  (let ((proc (whispr-ipc-test--dummy-process))
        (line "{\"cmd\":\"ping\"}\n")
        (lines nil))
    (unwind-protect
        (progn
          (dotimes (i (length line))
            (setq lines (append lines
                                (whispr-ipc--take-lines
                                 proc (substring line i (1+ i))))))
          (should (equal lines '("{\"cmd\":\"ping\"}"))))
      (delete-process proc))))

;;; ============================== 3. UTF-8 拆包 ==============================

(ert-deftest whispr-ipc-test-utf8-split-decode ()
  "一个汉字的 UTF-8 字节被拆到两次 write，filter 仍要正确解码整行。

这条链路上有两个可能的拆包点：Emacs 的 utf-8 增量解码器，以及我们自己的
残行缓冲。两者都必须把半行接回去，`json-parse-string` 才能看到完整的 我。"
  (let* ((dir (make-temp-file "whispr-utf8-" t))
         (part1 (expand-file-name "part1" dir))
         (part2 (expand-file-name "part2" dir))
         (prefix "{\"ev\":\"final\",\"text\":\"")
         (suffix "\"}\n")
         (line (concat prefix "我" suffix))
         (bytes (encode-coding-string line 'utf-8))
         (cut (1+ (string-bytes prefix)))     ; 切在“我”的第一个字节之后
         (events nil))
    (unwind-protect
        (progn
          (should (> (length bytes) cut))
          (let ((coding-system-for-write 'no-conversion))
            (write-region (substring bytes 0 cut) nil part1 nil 'silent)
            (write-region (substring bytes cut) nil part2 nil 'silent))
          (let* ((whispr-ipc-events-functions
                  (list (lambda (event) (push event events))))
                 (proc (make-process
                        :name "whispr-test-utf8"
                        :command (list "sh" "-c"
                                       (format "cat '%s'; sleep 0.3; cat '%s'"
                                               part1 part2))
                        :coding 'utf-8-unix
                        :connection-type 'pipe
                        :filter #'whispr-ipc--filter
                        :noquery t)))
            (should (whispr-ipc-test--wait
                     proc (lambda () (not (process-live-p proc))) 5.0))
            (should (= (length events) 1))
            (should (equal (plist-get (car events) :ev) "final"))
            (should (equal (plist-get (car events) :text) "我"))))
      (delete-directory dir t))))

;;; ============================== 4. 超长残行 ==============================

(ert-deftest whispr-ipc-test-residual-line-limit ()
  "没有换行的巨行必须被丢弃，残行缓冲不能无界增长。"
  (let ((proc (whispr-ipc-test--dummy-process))
        (huge (make-string (* 400 1024) ?x)))
    (unwind-protect
        (progn
          (should (null (whispr-ipc--take-lines proc huge)))
          (should (equal (process-get proc 'whispr-residual) ""))
          ;; 丢弃之后还能正常处理下一行
          (should (equal (whispr-ipc--take-lines proc "{\"cmd\":\"ping\"}\n")
                         '("{\"cmd\":\"ping\"}"))))
      (delete-process proc))))

;;; ============================== 5. --stdio 端到端 ==============================

(ert-deftest whispr-ipc-test-stdio-hello-handshake ()
  "端到端握手：hello 返回 proto=1、version、engines 与 permissions。"
  (whispr-ipc-test--with-stdio
    (let ((reply (whispr-ipc-call "hello")))
      (should (equal (plist-get reply :ev) "hello"))
      (should (equal (plist-get reply :proto) 1))
      (should (stringp (plist-get reply :version)))
      (should (not (string-empty-p (plist-get reply :version))))
      ;; V4 起 hello 的 engines 在基线三引擎之后可能追加运行期可用的 "apple"
      ;; （macOS 26+ 且 SpeechTranscriber 可用）；V5 起固定追加第 5 引擎
      ;; "qwen3"。因此这里校验：
      ;;   1) 长度只能在 3..5；2) 基线顺序不变；3) 没有重复项；
      ;;   4) "qwen3" 必须在场，"whisper"/"apple" 保留条件判断。
      (let* ((engines (plist-get reply :engines))
             (unique (delete-dups (copy-sequence engines)))
             ;; 用新鲜列表（list ...）而不是 quoted literal：同进程重复跑 ERT 时
             ;; push 绝不能去改常量 cons 单元。
             (expected (list "firered" "sensevoice" "qwen3")))
        (should (listp engines))
        (should (<= 3 (length engines) 5))
        (should (= (length engines) (length unique)))
        (should (equal (seq-take engines 2) '("firered" "sensevoice")))
        (dolist (name engines)
          (should (member name '("firered" "sensevoice" "whisper"
                              "apple" "qwen3"))))
        ;; qwen3 无条件在场（模型是否就绪由 qwen3_ready 单独报告）
        (should (member "qwen3" engines))
        (when (member "whisper" engines)
          (push "whisper" expected))
        (when (member "apple" engines)
          (push "apple" expected))
        (should (equal (sort (copy-sequence unique) #'string<)
                       (sort (copy-sequence expected) #'string<))))
      ;; V5 增量字段：qwen3_ready 必须是布尔（模型四件套是否落盘的就绪探测）
      (should (memq (plist-get reply :qwen3_ready) '(t nil)))
      ;; apple 增量字段：hello 必须带可用标志与资产对象（键存在且类型正确）
      ;; json-parse-string 的 :false-object nil 让 JSON 布尔落到 t / nil。
      (should (memq (plist-get reply :apple_speech_ready) '(t nil)))
      (let ((speech (plist-get reply :apple_speech)))
        (should (listp speech))
        (should (memq (plist-get speech :available) '(t nil)))
        (should (equal (and (plist-get speech :available) t)
                       (and (plist-get reply :apple_speech_ready) t))))
      (let ((permissions (plist-get reply :permissions)))
        (should (listp permissions))
        (should (member (plist-get permissions :mic)
                        '("unknown" "not_determined" "authorized"
                          "denied" "restricted")))
        (should (member (plist-get permissions :system)
                        '("unknown" "not_determined" "authorized"
                          "denied" "restricted"))))
      ;; M2-A：hello 里必须带系统内录能力（Process Tap / 权限状态）
      (let ((caps (plist-get reply :system_audio)))
        (should (listp caps))
        (should (member (plist-get caps :supported) '(t nil)))
        (should (member (plist-get caps :api) '("process_tap" "none")))
        (should (member (plist-get caps :min_macos) '("14.2")))))))

(ert-deftest whispr-ipc-test-stdio-list-devices ()
  "端到端设备枚举：返回真实 CoreAudio 输入设备（UID/名称/通道/采样率）。"
  (whispr-ipc-test--with-stdio
    (let ((reply (whispr-ipc-call "list_devices")))
      (should (equal (plist-get reply :ev) "devices"))
      (let ((devices (plist-get reply :devices)))
        (should (listp devices))
        (dolist (dev devices)
          (should (equal (plist-get dev :kind) "input"))
          (should (stringp (plist-get dev :uid)))
          (should (not (string-empty-p (plist-get dev :uid))))
          (should (stringp (plist-get dev :name)))
          (should (not (string-empty-p (plist-get dev :name))))
          (should (integerp (plist-get dev :channels)))
          (should (> (plist-get dev :channels) 0))
          (should (integerp (plist-get dev :sample_rate)))
          (should (member (plist-get dev :is_virtual) '(t nil)))
          (should (member (plist-get dev :transport)
                          '("unknown" "built-in" "usb" "bluetooth"
                            "aggregate" "virtual"))))
        ;; default_uid 必须与标了 is_default 的设备一致（没有默认设备时为 nil）
        (let ((default (seq-find (lambda (dev) (plist-get dev :is_default)) devices)))
          (should (equal (plist-get reply :default_uid)
                         (and default (plist-get default :uid)))))))))

(ert-deftest whispr-ipc-test-stdio-list-audio-processes ()
  "端到端：list_audio_processes 返回 CoreAudio 进程对象（M2-A）。

macOS 14.2 以下不支持该能力时 Helper 会回 error，这里按可控失败处理。"
  (whispr-ipc-test--with-stdio
    (let ((reply (whispr-ipc-call "list_audio_processes")))
      (cond
       ((equal (plist-get reply :ev) "error")
        ;; 旧系统 / 无 Process 类：必须是结构化错误，不能崩也不能静默
        (should (stringp (plist-get reply :message))))
       (t
        (should (equal (plist-get reply :ev) "audio_processes"))
        (should (integerp (plist-get reply :count)))
        (should (listp (plist-get reply :processes)))
        (dolist (proc (plist-get reply :processes))
          (should (integerp (plist-get proc :pid)))
          (should (> (plist-get proc :pid) 0))
          (should (stringp (plist-get proc :name)))
          (should (not (string-empty-p (plist-get proc :name))))
          (should (member (plist-get proc :is_running_output) '(t nil))))
        ;; system_audio 能力块随每次回复一起下发（M2-A 的 doctor 依赖它）
        (let ((caps (plist-get reply :system_audio)))
          (should (listp caps))
          (should (member (plist-get caps :supported) '(t nil)))
          (should (member (plist-get caps :api) '("process_tap" "none")))))))))

(ert-deftest whispr-ipc-test-stdio-sticky-requests ()
  "一次写入两条命令（粘包），两条回复都必须回来。"
  (whispr-ipc-test--with-stdio
    (let ((events nil)
          (proc whispr-ipc-process))
      (let ((whispr-ipc-events-functions
             (list (lambda (event) (push event events)))))
        (process-send-string proc "{\"cmd\":\"hello\",\"proto\":1}\n{\"cmd\":\"ping\"}\n")
        (should (whispr-ipc-test--wait proc (lambda () (>= (length events) 2)) 5.0))
        (should (equal (nreverse (mapcar (lambda (e) (plist-get e :ev)) events))
                       '("hello" "pong")))))))

(ert-deftest whispr-ipc-test-stdio-partial-request ()
  "把一条请求拆成两半写入（半包），必须在补上换行后才收到回复。"
  (whispr-ipc-test--with-stdio
    (let ((events nil)
          (proc whispr-ipc-process))
      (let ((whispr-ipc-events-functions
             (list (lambda (event) (push event events)))))
        (process-send-string proc "{\"cmd\":\"pi")
        (accept-process-output proc 0.2)
        (should (null events))          ; 半包不能触发任何事件
        (process-send-string proc "ng\"}\n")
        (should (whispr-ipc-test--wait proc (lambda () events) 5.0))
        (should (equal (plist-get (car events) :ev) "pong"))))))

(ert-deftest whispr-ipc-test-stdio-unknown-command ()
  "未知命令回 error 事件，连接保持可用。"
  (whispr-ipc-test--with-stdio
    (let ((reply (whispr-ipc-call "definitely_not_a_command")))
      (should (equal (plist-get reply :ev) "error"))
      (should (equal (plist-get reply :code) "unknown_command")))
    (should (whispr-ipc-ping))))

(ert-deftest whispr-ipc-test-stdio-protocol-mismatch ()
  "声明显式的不兼容 proto 时 hello 必须拒绝，而不是假装成功。"
  (whispr-ipc-test--with-stdio
    (let ((reply (whispr-ipc-call "hello" '(:proto 99))))
      (should (equal (plist-get reply :ev) "error"))
      (should (equal (plist-get reply :code) "protocol_version")))))

(ert-deftest whispr-ipc-test-stdio-shutdown-reply ()
  "shutdown 的 bye 是关闭前的最后一帧：同步调用必须拿到 bye 而不是 disconnected。"
  (whispr-ipc-test--with-stdio
    (let ((reply (whispr-ipc-call "shutdown")))
      (should (equal (plist-get reply :ev) "bye"))
      (should (equal (plist-get reply :reason) "shutdown")))))

(provide 'test-whispr-ipc)
;;; test-whispr-ipc.el ends here
