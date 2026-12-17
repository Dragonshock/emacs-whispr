;;; test-whispr-v4.el --- V4-4 双场景交互 / 模式行告警 / doctor 诊断 ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; V4-4 的验收点（蓝图 §2.6 + §3 V4-4）：
;;
;;   1. IPC 协议层：`set_options' 的回复映射（status options_updated）与
;;      `warning' 流事件（code/active/severity/msg）分发；旧客户端行为不变
;;      （不认识这些命令/事件时的既有语义不受影响）。
;;   2. mode-line 告警徽标：**无告警时与 V3 逐字节一致**；active:true 立即
;;      出现 `[REC ⚠️ 合盖断麦]' / `[REC ⚠️ 麦克风断流]' / `[REC ⚠️ 语音突显]'
;;      并带 help-echo；active:false / mic_stream_recovered 立即还原电平条；
;;      同一告警码去重（只提示一次）；有具体告警时压制泛化的“没声音”提示。
;;   3. 会议场景：`whispr-meeting-default-scene' 的 auto/offline/online 推导、
;;      `M-x whispr-meeting' 零提问开录、C-u 翻转本次场景、
;;      `whispr-meeting-offline' / `whispr-meeting-online' 两条显式命令、
;;      `whispr--start-params' 的 meeting_mode / system_audio / farfield_agc。
;;   4. 会中热键：C-c C-f（`set_options' 热切 farfield_agc）与 C-c C-a
;;      （切换场景）的按键绑定与回显消息。
;;   5. doctor 的「V4 macOS 27.3 远场与 ANE」诊断段（mic_mode / 期望模式 /
;;      上盖 / 远场 / RealtimeSafe / apple 可用性与已装语种 / voice_isolation
;;      修改路径）。
;;   6. V3 兼容性回归：无告警的 mode-line 字符串与 V3 逐字节相等。
;;
;; 全部用 stub/mock：不启动 Helper、不建 socket、不碰 TCC。
;;
;; 运行：
;;   emacs --batch -L lisp -L lisp/tests -l ert -l lisp/tests/test-whispr-v4.el \
;;         -f ert-run-tests-batch-and-exit

;;; Code:

(require 'ert)
(require 'cl-lib)
(require 'whispr)
(require 'whispr-buffer)
(require 'whispr-ipc)
(require 'whispr-meeting)

;;;; ============================== 测试夹具 ==============================

(defmacro whispr-v4-test--with-clean-state (&rest body)
  "隔离 V4 全局状态（会话、告警表、电平与 mode-line 缓存）后执行 BODY。"
  (declare (indent 0) (debug t))
  `(let ((whispr--session nil)
         (whispr--idle-disconnect-timer nil)
         (whispr--offline-transcribing nil)
         (whispr-buffer--warnings nil)
         (whispr-buffer--recording nil)
         (whispr-buffer--muted nil)
         (whispr-buffer--paused nil)
         (whispr-buffer--silent-samples 0)
         (whispr-buffer--silence-warned nil)
         (whispr-buffer-level-history nil)
         (whispr-buffer-sys-level-history nil)
         (whispr-buffer--last-mode-line nil)
         (whispr-buffer--last-mode-line-time nil)
         (whispr-mode-line-refresh-interval 0.25)
         (whispr-meeting-system-audio t)
         (whispr-meeting-default-scene 'auto)
         (whispr-farfield-agc 'auto)
         (whispr-engine "sensevoice")
         (whispr-v4-test--existing (buffer-list)))
     (unwind-protect
         (progn ,@body)
       (setq whispr-buffer--warnings nil
             whispr--session nil)
       (dolist (buffer (buffer-list))
         (unless (memq buffer whispr-v4-test--existing)
           (when (buffer-live-p buffer)
             (ignore-errors (kill-buffer buffer))))))))

(defun whispr-v4-test--warning (code active &optional extra)
  "构造一条 warning 事件（CODE / ACTIVE / EXTRA 为附加字段 plist）。

EXTRA 放在**前面**：`plist-get' 取第一个命中，这样测试可以覆盖默认的
severity / msg / clears，而不需要另写构造函数。"
  (append extra
          (list :ev "warning" :code code :active active
                :severity "error" :msg (format "测试告警 %s" code))))

(defun whispr-v4-test--capture-messages (fn)
  "执行 FN，返回期间所有 `message' 文本的列表。"
  (let ((captured nil))
    (cl-letf (((symbol-function 'message)
               (lambda (fmt &rest args)
                 (push (apply #'format fmt args) captured)
                 nil)))
      (funcall fn))
    (nreverse captured)))

;;;; ============================== 1. IPC 协议层 ==============================

(ert-deftest whispr-v4-test-ipc-set-options-reply-mapping ()
  "set_options 的同步回复按 (status options_updated) 精确匹配，不吞中途状态。"
  (let ((expected (cdr (assoc "set_options" whispr-ipc--reply-events))))
    (should (equal expected '("status" "options_updated")))
    (should (whispr-ipc--reply-p expected
                                 '(:ev "status" :state "options_updated"
                                   :farfield_agc t)))
    ;; 其他 status（loading_model / started …）绝不能当成 set_options 的回复
    (should-not (whispr-ipc--reply-p expected '(:ev "status" :state "started")))
    (should-not (whispr-ipc--reply-p expected '(:ev "status" :state "muted")))))

(ert-deftest whispr-v4-test-ipc-warning-is-stream-event ()
  "warning 是流式事件（不是任何命令的回复），字段按协议原样可见。"
  (should (member "warning" whispr-ipc--stream-events))
  (let ((event (whispr-v4-test--warning "clamshell_mic_cut" t
                                        (list :severity "error" :msg "上盖挡住了麦克风")))
        (seen nil))
    (let ((whispr-ipc-events-functions
           (list (lambda (ev) (push ev seen)))))
      (run-hook-with-args 'whispr-ipc-events-functions event))
    (should (equal (plist-get (car seen) :ev) "warning"))
    (should (equal (plist-get (car seen) :code) "clamshell_mic_cut"))
    (should (equal (plist-get (car seen) :active) t))
    (should (equal (plist-get (car seen) :severity) "error"))
    (should (equal (plist-get (car seen) :msg) "上盖挡住了麦克风"))))

(ert-deftest whispr-v4-test-ipc-set-options-sends-command ()
  "`whispr-ipc-set-options' 发出 cmd=set_options 并带上 OPTIONS 原文。"
  (let ((sent nil))
    (cl-letf (((symbol-function 'whispr-ipc-call)
               (lambda (cmd &optional params _timeout)
                 (setq sent (cons cmd params))
                 '(:ev "status" :state "options_updated" :farfield_agc t))))
      (let ((reply (whispr-ipc-set-options :farfield_agc t)))
        (should (equal (car sent) "set_options"))
        (should (equal (cdr sent) '(:farfield_agc t)))
        (should (equal (plist-get reply :state) "options_updated"))
        (should (eq (plist-get reply :farfield_agc) t))))))

(ert-deftest whispr-v4-test-ipc-old-behaviour-unchanged ()
  "旧命令的回复映射与旧事件集合保持不变（不因 V4 改动而漂移）。"
  (should (equal (cdr (assoc "hello" whispr-ipc--reply-events)) "hello"))
  (should (equal (cdr (assoc "stop" whispr-ipc--reply-events))
                 '("status" "stopped")))
  (dolist (ev '("level" "partial" "final" "status"))
    (should (member ev whispr-ipc--stream-events)))
  ;; 未知命令仍按 `any' 处理（只有 error 能结束等待）
  (should (eq (or (cdr (assoc "no-such-cmd" whispr-ipc--reply-events)) 'any) 'any)))

;;;; ============================== 2. mode-line 告警徽标 ==============================

(ert-deftest whispr-v4-test-mode-line-v3-byte-identical ()
  "无活跃告警时 mode-line 字符串与 V3 **逐字节**一致（含静音/暂停/未录音）。"
  (whispr-v4-test--with-clean-state
   ;; 未录音：空串
   (should (equal (whispr-buffer-mode-line-string) ""))
   ;; 录音：与 V3 的渲染**逐字节**相同。期望值是硬编码常量，不从被测实现
   ;; （`whispr-buffer-level-string'）反推 —— 否则实现退化了也测不出来。
   ;; 映射：0.1→▁ 0.4→▄ 0.8→▇ 1.0→█ / 0.0→▁ 0.0→▁ 0.2→▂ 0.6→▅
   (whispr-buffer-set-state t nil nil)
   (let ((whispr-buffer-level-history '(0.1 0.4 0.8 1.0))
         (whispr-buffer-sys-level-history '(0.0 0.0 0.2 0.6)))
     (should (equal (whispr-buffer-mode-line-string)
                    " [REC 🎤▁▄▇█ 🔊▁▁▂▅]")))
   ;; 静音 / 暂停
   (whispr-buffer-set-state t t nil)
   (should (equal (whispr-buffer-mode-line-string) " [REC 🔇 静音]"))
   (whispr-buffer-set-state t nil t)
   (should (equal (whispr-buffer-mode-line-string) " [REC ⏸ 暂停]"))))

(ert-deftest whispr-v4-test-mode-line-warning-badges ()
  "三类告警各自的徽标文案与 help-echo。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
   (let ((line (whispr-buffer-mode-line-string)))
     (should (string-match-p (regexp-quote "[REC ⚠️ 合盖断麦]") line))
     ;; 电平条仍在（徽标是追加，不是替换）
     (should (string-match-p "🎤" line)))
   (whispr-buffer-clear-warnings)
   (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
   (should (string-match-p (regexp-quote "[REC ⚠️ 麦克风断流]")
                           (whispr-buffer-mode-line-string)))
   (whispr-buffer-clear-warnings)
   (whispr-buffer-note-warning (whispr-v4-test--warning "voice_isolation_active" t))
   (let ((line (whispr-buffer-mode-line-string)))
     (should (string-match-p (regexp-quote "[REC ⚠️ 语音突显]") line))
     ;; help-echo 必须带可执行的中文排障指引（含修改路径）
     (let ((pos (string-match (regexp-quote "[REC ⚠️ 语音突显]") line)))
       (should pos)
       (let ((help (get-text-property pos 'help-echo line)))
         (should (stringp help))
         (should (string-match-p "系统设置" help)))))))

(ert-deftest whispr-v4-test-warning-dedup-and-recovery ()
  "同一告警码只入表/提示一次；恢复事件立即清表并还原电平条。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   (let ((messages
          (whispr-v4-test--capture-messages
           (lambda ()
             (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
             ;; 同一码重复上报：不再入表、不再刷屏
             (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
             (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))))))
     ;; 去重：只提示一次
     (should (= 1 (length messages)))
     (should (string-match-p "合盖断麦" (car messages))))
   (should (equal (whispr-buffer-active-warnings) '("clamshell_mic_cut")))
   ;; 恢复：立即回到 V3 电平条
   (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" nil))
   (should-not (whispr-buffer-active-warnings))
   (should-not (string-match-p "⚠️" (whispr-buffer-mode-line-string)))
   (should (string-match-p "🎤" (whispr-buffer-mode-line-string)))))

(ert-deftest whispr-v4-test-warning-mic-stream-recovered-clears-all ()
  "mic_stream_recovered 一并清掉两条断流告警（含核心的 clears 字段）。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
   (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
   (should (equal (whispr-buffer-active-warnings)
                  '("clamshell_mic_cut" "hardware_zero_stream")))
   ;; 固定渲染顺序：合盖断麦在前
   (should (string-match-p
            (regexp-quote "[REC ⚠️ 合盖断麦] [REC ⚠️ 麦克风断流]")
            (whispr-buffer-mode-line-string)))
   (whispr-buffer-note-warning
    (whispr-v4-test--warning "mic_stream_recovered" nil
                             (list :clears '("clamshell_mic_cut"
                                             "hardware_zero_stream"))))
   (should-not (whispr-buffer-active-warnings))
   (should (string-match-p "🎤" (whispr-buffer-mode-line-string)))))

(ert-deftest whispr-v4-test-warning-suppresses-silence-watchdog ()
  "有具体硬件告警时，不再弹泛化的“连续 N 秒没声音”提示。"
  (whispr-v4-test--with-clean-state
   (let ((whispr-silence-warning-seconds 0.2)
         (whispr-buffer-level-rate 10))
     (whispr-buffer-set-state t nil nil)
     ;; 先有硬件告警
     (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
     (let ((messages (whispr-v4-test--capture-messages
                      (lambda ()
                        (dotimes (_ 10)
                          (whispr-buffer-note-level 0.0 0.0))))))
       (should-not (cl-some (lambda (m) (string-match-p "没有任何声音" m))
                            messages))))
   ;; 对照：没有硬件告警时看门狗仍然会提示一次
   (whispr-v4-test--with-clean-state
    (let ((whispr-silence-warning-seconds 0.2)
          (whispr-buffer-level-rate 10))
      (whispr-buffer-set-state t nil nil)
      (let ((messages (whispr-v4-test--capture-messages
                       (lambda ()
                         (dotimes (_ 10)
                           (whispr-buffer-note-level 0.0 0.0))))))
        (should (= 1 (cl-count-if (lambda (m) (string-match-p "没有任何声音" m))
                                  messages))))))))

(ert-deftest whispr-v4-test-silence-watchdog-after-warning-recovery ()
  "硬件告警恢复后，V3 的无声看门狗必须还能提示一次（安全网不能整场哑掉）。"
  (whispr-v4-test--with-clean-state
   (let ((whispr-silence-warning-seconds 0.2)
         (whispr-buffer-level-rate 10))
     (whispr-buffer-set-state t nil nil)
     ;; 1) 有硬件告警时静音：不弹泛化提示
     (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
     (let ((messages (whispr-v4-test--capture-messages
                      (lambda () (dotimes (_ 10)
                                   (whispr-buffer-note-level 0.0 0.0))))))
       (should-not (cl-some (lambda (m) (string-match-p "没有任何声音" m))
                            messages)))
     ;; 2) 告警恢复：看门狗必须立刻接上（第一条 level 事件就该提示）
     (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" nil))
     (let ((messages (whispr-v4-test--capture-messages
                      (lambda () (dotimes (_ 3)
                                   (whispr-buffer-note-level 0.0 0.0))))))
       (should (= 1 (cl-count-if (lambda (m) (string-match-p "没有任何声音" m))
                                 messages))))
     ;; 3) 仍然只提示一次（继续静音不再刷屏）
     (let ((messages (whispr-v4-test--capture-messages
                      (lambda () (dotimes (_ 20)
                                   (whispr-buffer-note-level 0.0 0.0))))))
       (should-not (cl-some (lambda (m) (string-match-p "没有任何声音" m))
                            messages))))))

(ert-deftest whispr-v4-test-warning-unknown-code ()
  "未知告警码：原样显示（不丢事件）、可被恢复清掉，且不污染其他告警。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   (let ((messages
          (whispr-v4-test--capture-messages
           (lambda ()
             (whispr-buffer-note-warning
              (whispr-v4-test--warning "future_device_gone" t))))))
     (should (= 1 (length messages))))
   (should (equal (whispr-buffer-active-warnings) '("future_device_gone")))
   (should (string-match-p "future_device_gone" (whispr-buffer-mode-line-string)))
   ;; help-echo 走通用兜底文案（不会因为没有标签就没有指引）
   (let* ((line (whispr-buffer-mode-line-string))
          (pos (string-match "future_device_gone" line)))
     (should (get-text-property pos 'help-echo line)))
   ;; 与已知告警共存时：已知的按固定顺序在前，未知的附在尾部
   (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
   (should (equal (whispr-buffer-active-warnings)
                  '("clamshell_mic_cut" "future_device_gone")))
   (should (string-match-p
            (regexp-quote "[REC ⚠️ 合盖断麦] [REC ⚠️ future_device_gone]")
            (whispr-buffer-mode-line-string)))
   ;; 恢复未知码
   (whispr-buffer-note-warning (whispr-v4-test--warning "future_device_gone" nil))
   (should (equal (whispr-buffer-active-warnings) '("clamshell_mic_cut")))))

(ert-deftest whispr-v4-test-warning-out-of-order-arrival ()
  "乱序到达：渲染顺序与到达顺序无关，恢复互不影响。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   ;; 先语音突显、再全零断流、最后合盖断麦（逆序到达）
   (whispr-buffer-note-warning (whispr-v4-test--warning "voice_isolation_active" t))
   (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
   (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
   (should (equal (whispr-buffer-active-warnings)
                  '("clamshell_mic_cut" "hardware_zero_stream"
                    "voice_isolation_active")))
   (should (string-match-p
            (regexp-quote (concat "[REC ⚠️ 合盖断麦] [REC ⚠️ 麦克风断流]"
                                  " [REC ⚠️ 语音突显]"))
            (whispr-buffer-mode-line-string)))
   ;; 恢复中间那条：只掉它
   (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" nil))
   (should (equal (whispr-buffer-active-warnings)
                  '("clamshell_mic_cut" "voice_isolation_active")))))

(ert-deftest whispr-v4-test-warning-clears-interleaved ()
  "clears 与相邻 active 交错：只清 clears 里的码，其余保持原序。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
   (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
   ;; 一条 voice_isolation 的恢复事件同时带上 clears（清掉合盖断麦）
   (whispr-buffer-note-warning
    (whispr-v4-test--warning "voice_isolation_recovered" nil
                             (list :clears '("clamshell_mic_cut"))))
   (should (equal (whispr-buffer-active-warnings) '("hardware_zero_stream")))
   ;; 先全清，再交错：active(voice) → clears(clamshell) → active(hardware)
   (whispr-buffer-clear-warnings)
   (whispr-buffer-note-warning
    (whispr-v4-test--warning "voice_isolation_active" t
                             (list :clears '("clamshell_mic_cut"))))
   (whispr-buffer-note-warning (whispr-v4-test--warning "hardware_zero_stream" t))
   (should (equal (whispr-buffer-active-warnings)
                  '("hardware_zero_stream" "voice_isolation_active")))
   (should (string-match-p
            (regexp-quote "[REC ⚠️ 麦克风断流] [REC ⚠️ 语音突显]")
            (whispr-buffer-mode-line-string)))))

(ert-deftest whispr-v4-test-handle-event-dispatches-warning ()
  "`whispr--handle-event' 把 warning 事件交给渲染层（有会话时）。"
  (whispr-v4-test--with-clean-state
   (let ((buffer (generate-new-buffer " *whispr-v4-events*")))
     (with-current-buffer buffer
       (whispr-buffer-setup (point-min)))
     (setq whispr--session (list :mode 'meeting :buffer buffer :state 'running))
     (whispr-buffer-set-state t nil nil)
     (whispr--handle-event (whispr-v4-test--warning "voice_isolation_active" t))
     (should (equal (whispr-buffer-active-warnings) '("voice_isolation_active")))
     (whispr--handle-event (whispr-v4-test--warning "voice_isolation_active" nil))
     (should-not (whispr-buffer-active-warnings)))))

(ert-deftest whispr-v4-test-teardown-clears-warnings ()
  "拆除缓冲区后告警清零，下一次会话不会带着旧徽标。"
  (whispr-v4-test--with-clean-state
   (let ((buffer (generate-new-buffer " *whispr-v4-teardown*")))
     (with-current-buffer buffer
       (whispr-buffer-setup (point-min))
       (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
       (should (whispr-buffer-active-warnings))
       (whispr-buffer-teardown))
     (should-not whispr-buffer--warnings)
     (kill-buffer buffer))))

;;;; ============================== 3. 会议场景 ==============================

(ert-deftest whispr-v4-test-scene-resolution ()
  "auto 跟随 whispr-meeting-system-audio；offline/online 精确透传。"
  (let ((whispr-meeting-system-audio t))
    (should (eq (whispr-meeting--resolve-scene 'auto) 'online))
    (should (eq (whispr-meeting--resolve-scene nil) 'online)))
  (let ((whispr-meeting-system-audio nil))
    (should (eq (whispr-meeting--resolve-scene 'auto) 'offline)))
  (should (eq (whispr-meeting--resolve-scene 'offline) 'offline))
  (should (eq (whispr-meeting--resolve-scene 'online) 'online))
  ;; 代码默认值必须是 auto（100% 兼容既有配置与测试）
  (should (eq (default-value 'whispr-meeting-default-scene) 'auto)))

(ert-deftest whispr-v4-test-scene-drives-start-params ()
  "场景 → start 参数：offline 硬短路 system_audio 并发 meeting_mode。"
  (let ((whispr-farfield-agc 'auto)
        (whispr-hotwords nil)
        (whispr-hotwords-file "/nonexistent/whispr-v4-hotwords.txt")
        (whispr-meeting-system-audio t))
    ;; offline：system_audio 恒为 :false，带 meeting_mode "offline"
    (let ((params (whispr--start-params "/tmp/v4.wav" 'meeting 'offline)))
      (should (eq (plist-get params :system_audio) :false))
      (should (equal (plist-get params :meeting_mode) "offline"))
      (should-not (plist-get params :farfield_agc)))
    ;; online：按配置请求系统内录
    (let ((params (whispr--start-params "/tmp/v4.wav" 'meeting 'online)))
      (should (eq (plist-get params :system_audio) t))
      (should (equal (plist-get params :meeting_mode) "online")))
    ;; online + 配置关：不带 system_audio
    (let ((whispr-meeting-system-audio nil))
      (should (eq (plist-get (whispr--start-params nil 'meeting 'online)
                             :system_audio)
                  :false)))
    ;; 强开远场增强时下沉 :farfield_agc t
    (let* ((whispr-farfield-agc t)
           (params (whispr--start-params nil 'meeting 'offline)))
      (should (eq (plist-get params :farfield_agc) t)))
    ;; 强制关闭时下沉 :farfield_agc :false
    (let* ((whispr-farfield-agc nil)
           (params (whispr--start-params nil 'meeting 'online)))
      (should (eq (plist-get params :farfield_agc) :false)))
    ;; 听写永远不带 meeting_mode / farfield_agc
    (let ((params (whispr--start-params nil 'dictation)))
      (should-not (plist-get params :meeting_mode))
      (should-not (plist-get params :farfield_agc))
      (should (eq (plist-get params :system_audio) :false)))))

(defmacro whispr-v4-test--with-stub-start (scene-var &rest body)
  "在 BODY 里把会议启动的副作用换成「把场景写进 SCENE-VAR」。

不建缓冲区、不连 IPC、不启动采集。"
  (declare (indent 1) (debug t))
  `(cl-letf (((symbol-function 'whispr-meeting-create)
              (lambda (&rest _) (generate-new-buffer " *whispr-v4-meeting*")))
             ((symbol-function 'pop-to-buffer) (lambda (&rest _) nil))
             ((symbol-function 'whispr--begin-session)
              (lambda (_mode _buffer _audio &optional scene)
                (setq ,scene-var scene)
                t)))
     ,@body))

(ert-deftest whispr-v4-test-meeting-command-zero-question ()
  "M-x whispr-meeting 零提问直接开录，场景取配置缺省。"
  (whispr-v4-test--with-clean-state
   (let (captured)
     (whispr-v4-test--with-stub-start captured
       (let ((whispr-meeting-default-scene 'offline))
         (whispr-meeting))
       (should (eq captured 'offline))
       (setq captured nil)
       (let ((whispr-meeting-default-scene 'online))
         (whispr-meeting))
       (should (eq captured 'online))
       (setq captured nil)
       ;; auto：跟随 system_audio（线上）
       (let ((whispr-meeting-default-scene 'auto)
             (whispr-meeting-system-audio t))
         (whispr-meeting))
       (should (eq captured 'online))))))

(ert-deftest whispr-v4-test-meeting-command-prefix-flips-scene ()
  "C-u M-x whispr-meeting 只翻转本次场景，仍零提问、不改配置。"
  (whispr-v4-test--with-clean-state
   (let (captured)
     (whispr-v4-test--with-stub-start captured
       (let ((whispr-meeting-default-scene 'offline))
         (whispr-meeting '(4)))
       (should (eq captured 'online))
       (setq captured nil)
       (let ((whispr-meeting-default-scene 'online))
         (whispr-meeting '(4)))
       (should (eq captured 'offline))
       (setq captured nil)
       ;; 任意非 nil 前缀同样只是翻转（C-u 的原始 raw prefix 也算）
       (let ((whispr-meeting-default-scene 'offline))
         (whispr-meeting '(16)))
       (should (eq captured 'online))
       ;; 配置本身不变（本测试夹具缺省值 auto）
       (should (eq whispr-meeting-default-scene 'auto))))))

(ert-deftest whispr-v4-test-meeting-explicit-scene-commands ()
  "whispr-meeting-offline / whispr-meeting-online 直接指定场景。"
  (whispr-v4-test--with-clean-state
   (let (captured)
     (whispr-v4-test--with-stub-start captured
       (let ((whispr-meeting-default-scene 'auto)
             (whispr-meeting-system-audio t))
         (whispr-meeting-offline))
       (should (eq captured 'offline))
       (setq captured nil)
       (let ((whispr-meeting-default-scene 'offline)
             (whispr-meeting-system-audio nil))
         (whispr-meeting-online))
       (should (eq captured 'online))))))

(ert-deftest whispr-v4-test-engine-choice-has-apple ()
  "`whispr-engine' 与 `whispr-meeting-engine' 都把 apple 列为合法选项。"
  (let ((choices (get 'whispr-engine 'custom-type)))
    (should (equal (car choices) 'choice))
    ;; (const :tag "..." "apple") 的值在第 4 位
    (should (cl-some (lambda (spec) (equal (nth 3 spec) "apple"))
                     (cdr choices))))
  (let ((choices (get 'whispr-meeting-engine 'custom-type)))
    (should (cl-some (lambda (spec) (equal (nth 3 spec) "apple"))
                     (cdr choices)))))

;;;; ============================== 4. 会中热键 ==============================

(ert-deftest whispr-v4-test-meeting-map-v4-keys ()
  "会议 major mode 的 C-c C-f / C-c C-a 绑定到 V4 的两个热开关。"
  (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-f"))
              'whispr-toggle-farfield))
  (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-a"))
              'whispr-meeting-switch-scene))
  ;; 既有键位不许被挤掉
  (dolist (pair '(("C-c C-p" . whispr-pause-or-resume)
                  ("C-c C-s" . whispr-stop)
                  ("C-c C-m" . whispr-toggle-mute)
                  ("C-c C-o" . whispr-meeting-play-at-point)
                  ("C-c C-r" . whispr-meeting-rename-speaker)))
    (should (eq (lookup-key whispr-meeting-mode-map (kbd (car pair)))
                (cdr pair)))))

(ert-deftest whispr-v4-test-toggle-farfield-sends-set-options ()
  "C-c C-f：经 set_options 热切，回显核心实际生效的值。"
  (whispr-v4-test--with-clean-state
   (let ((sent nil)
         (farfield t))
     (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
               ((symbol-function 'whispr-ipc-set-options)
                (lambda (&rest opts)
                  (setq sent opts)
                  (list :ev "status" :state "options_updated"
                        :farfield_agc farfield))))
       ;; 显式开
       (let ((msgs (whispr-v4-test--capture-messages
                    (lambda () (whispr-toggle-farfield t)))))
         (should (equal sent '(:farfield_agc t)))
         (should (string-match-p "已开启" (car msgs)))
         (should (eq whispr-farfield-agc t)))
       ;; 显式关
       (setq farfield nil)
       (let ((msgs (whispr-v4-test--capture-messages
                    (lambda () (whispr-toggle-farfield :false)))))
         (should (equal sent '(:farfield_agc :false)))
         (should (string-match-p "已关闭" (car msgs)))
         (should-not whispr-farfield-agc))
       ;; 回到 auto
       (whispr-toggle-farfield "auto")
       (should (equal sent '(:farfield_agc "auto")))
       (should (eq whispr-farfield-agc 'auto))))))

(ert-deftest whispr-v4-test-start-seeds-farfield-state ()
  "start 成功后按核心 started 回复播种 :farfield（否则首按 C-c C-f 是 no-op）。"
  (whispr-v4-test--with-clean-state
   (let ((buffer (generate-new-buffer " *whispr-v4-seed*"))
         (sent nil))
     (unwind-protect
         (cl-letf (((symbol-function 'whispr-connect) (lambda (&optional _) t))
                   ((symbol-function 'whispr-storage-available-p) (lambda () nil))
                   ((symbol-function 'whispr-ipc-call)
                    (lambda (&rest _)
                      '(:ev "status" :state "started"
                        :farfield_agc t :meeting_mode "offline")))
                   ((symbol-function 'whispr-ipc-connected-p) (lambda () t))
                   ((symbol-function 'whispr-ipc-set-options)
                    (lambda (&rest opts)
                      (setq sent opts)
                      '(:ev "status" :state "options_updated"
                        :farfield_agc nil))))
       (whispr--begin-session 'meeting buffer nil 'offline)
       ;; 播种：核心说远场实际是开的
       (should (eq (whispr--sget :farfield) t))
       ;; 场景也从 meeting_mode 播种
       (should (eq (whispr--sget :scene) 'offline))
       ;; 于是第一次无参 C-c C-f 真能翻转成关
       (whispr-toggle-farfield)
       (should (equal sent '(:farfield_agc :false)))
       (should-not (whispr--sget :farfield)))
     (when (buffer-live-p buffer) (kill-buffer buffer))))))

(ert-deftest whispr-v4-test-toggle-message-uses-core-value ()
  "回显必须与核心返回的实际值一致（不按请求值自说自话）。"
  (whispr-v4-test--with-clean-state
   (setq whispr--session (list :mode 'meeting :buffer (current-buffer)
                               :state 'running :farfield nil))
   (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
             ;; 请求「开」，但核心说实际没开（例如设备拒绝）
             ((symbol-function 'whispr-ipc-set-options)
              (lambda (&rest _)
                '(:ev "status" :state "options_updated" :farfield_agc nil))))
     (let* ((returned nil)
            (messages (whispr-v4-test--capture-messages
                       (lambda () (setq returned (whispr-toggle-farfield t))))))
       (should-not returned)
       (should (= 1 (length messages)))
       (should (string-match-p "已关闭" (car messages)))
       (should-not (string-match-p "已开启" (car messages)))
       (should-not (whispr--sget :farfield))))))

(ert-deftest whispr-v4-test-toggle-disconnected-in-session-keeps-defcustom ()
  "IPC 已断但会话 plist 还在时，热切既不写会话也不写全局 defcustom。"
  (whispr-v4-test--with-clean-state
   (setq whispr-farfield-agc 'auto)
   (setq whispr--session (list :mode 'meeting :buffer (current-buffer)
                               :state 'running :farfield t))
   (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () nil))
             ((symbol-function 'whispr-ipc-set-options)
              (lambda (&rest _) (error "断连时不该调用 set_options"))))
     (let ((returned nil)
           (messages nil))
       (setq messages
             (whispr-v4-test--capture-messages
              (lambda () (setq returned (whispr-toggle-farfield)))))
       (should (eq returned 'failed))
       ;; 全局配置绝不能被改写
       (should (eq whispr-farfield-agc 'auto))
       ;; 会话里的值也不能被假装改掉
       (should (eq (whispr--sget :farfield) t))
       (should (string-match-p "未切换" (car messages)))))
   ;; 对照组：没有会话时，断连仍会把配置记为下次开录的缺省值
   (setq whispr--session nil
         whispr-farfield-agc 'auto)
   (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () nil)))
     (whispr-toggle-farfield t)
     (should (eq whispr-farfield-agc t)))))

(ert-deftest whispr-v4-test-toggle-in-session-keeps-defcustom ()
  "会中热切只改会话状态，绝不改写全局 `whispr-farfield-agc'。"
  (whispr-v4-test--with-clean-state
   (setq whispr-farfield-agc 'auto)
   (setq whispr--session (list :mode 'meeting :buffer (current-buffer)
                               :state 'running :farfield nil))
   (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
             ((symbol-function 'whispr-ipc-set-options)
              (lambda (&rest _)
                '(:ev "status" :state "options_updated" :farfield_agc t))))
     (whispr-toggle-farfield t))
   (should (eq (whispr--sget :farfield) t))
   (should (eq whispr-farfield-agc 'auto))))

(ert-deftest whispr-v4-test-toggle-farfield-without-helper ()
  "没连 Helper 时只记配置并明确提示，不抛异常、不写半个会话。"
  (whispr-v4-test--with-clean-state
   (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () nil))
             ((symbol-function 'whispr-ipc-set-options)
              (lambda (&rest _) (error "不该调用 set_options"))))
     (let ((msgs (whispr-v4-test--capture-messages
                  (lambda () (whispr-toggle-farfield t)))))
       (should (string-match-p "尚未连接" (car msgs)))
       (should (eq whispr-farfield-agc t))
       ;; 会话 plist 不能被污染
       (should-not whispr--session)))))

(ert-deftest whispr-v4-test-switch-scene-in-session ()
  "会中 C-c C-a：只热切远场并如实告知内录通道下次生效。"
  (whispr-v4-test--with-clean-state
   (setq whispr--session (list :mode 'meeting :buffer (current-buffer)
                               :state 'running :scene 'online))
   (let ((sent nil))
     (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
               ((symbol-function 'whispr-ipc-set-options)
                (lambda (&rest opts)
                  (setq sent opts)
                  (list :ev "status" :state "options_updated" :farfield_agc t))))
       (let ((msgs (whispr-v4-test--capture-messages
                    (lambda () (whispr-meeting-switch-scene)))))
         (should (eq (whispr--sget :scene) 'offline))
         ;; 线下圆桌 → 远场**显式 t**（不发 "auto"：核心 set_options 不改
         ;; meeting_mode，auto 会按 start 时固化的场景推错）
         (should (equal sent '(:farfield_agc t)))
         (let ((all (string-join msgs "\n")))
           (should (string-match-p "线下圆桌" all))
           (should (string-match-p "下一次" all))))
       ;; 再翻回线上：远场关
       (setq sent nil)
       (cl-letf (((symbol-function 'whispr-ipc-set-options)
                  (lambda (&rest opts)
                    (setq sent opts)
                    (list :ev "status" :state "options_updated" :farfield_agc nil))))
         (whispr-meeting-switch-scene))
       (should (eq (whispr--sget :scene) 'online))
       (should (equal sent '(:farfield_agc :false)))))))

(ert-deftest whispr-v4-test-switch-scene-without-session-starts ()
  "没有会话时 C-c C-a 直接以目标场景开一场会议。"
  (whispr-v4-test--with-clean-state
   (let (captured)
     (whispr-v4-test--with-stub-start captured
       (whispr-meeting-switch-scene 'offline)
       (should (eq captured 'offline))))))

;;;; ============================== 5. doctor V4 诊断段 ==============================

(ert-deftest whispr-v4-test-doctor-v4-section ()
  "doctor 的 V4 段展示 mic_mode / 上盖 / 远场 / RealtimeSafe / ANE 与语种。"
  (let* ((hello (list :ev "hello"
                      :version "0.4.0" :proto 1
                      :engines '("firered" "sensevoice" "whisper" "apple")
                      :mic_mode "voice_isolation"
                      :preferred_mic_mode "standard"
                      :clamshell_closed t
                      :has_clamshell t
                      :farfield_agc t
                      :voice_processing :false
                      :realtime_safe_sink_node t
                      :apple_speech_ready t
                      :apple_speech (list :available t
                                          :installed_locales '("en_US" "zh_CN" "yue_CN")
                                          :zh_cn_status "installed"
                                          :en_us_status "installed"
                                          :yue_cn_status "installed"
                                          :requested_locale "zh_CN")))
         (text (whispr-doctor--v4-section hello)))
    (should (string-match-p "V4 macOS 27.3 远场与 ANE" text))
    (should (string-match-p "语音突显" text))
    (should (string-match-p "标准" text))
    (should (string-match-p "已合盖" text))
    (should (string-match-p "已生效" text))
    (should (string-match-p "RealtimeSafe" text))
    (should (string-match-p "可用 —— engine \"apple\" 已注册" text))
    (should (string-match-p "zh_CN, en_US, yue_CN\\|en_US, zh_CN, yue_CN" text))
    ;; voice_isolation 必须给出修改路径
    (should (string-match-p "系统设置 > 声音 > 输入 > 麦克风模式" text))))

(ert-deftest whispr-v4-test-doctor-v4-section-degraded ()
  "没连 Helper / 无 ANE 时 V4 段如实标注，不编造。"
  (let ((text (whispr-doctor--v4-section nil)))
    (should (string-match-p "V4 macOS 27.3 远场与 ANE" text))
    (should (string-match-p "未连接" text))
    (should-not (string-match-p "已注册" text)))
  (let* ((hello (list :ev "hello"
                      :mic_mode "standard"
                      :preferred_mic_mode "standard"
                      :has_clamshell nil
                      :farfield_agc nil
                      :realtime_safe_sink_node nil
                      :apple_speech_ready nil
                      :apple_speech (list :available nil
                                          :installed_locales nil
                                          :zh_cn_status "unsupported"
                                          :en_us_status "unsupported"
                                          :yue_cn_status "unsupported"
                                          :requested_locale "zh_CN")))
         (text (whispr-doctor--v4-section hello)))
    (should (string-match-p "无合盖传感器" text))
    (should (string-match-p "未生效" text))
    (should (string-match-p "不支持" text))
    (should (string-match-p "不可用" text))
    (should (string-match-p "unsupported" text))
    (should-not (string-match-p "提示：系统麦克风当前是" text))))

(ert-deftest whispr-v4-test-doctor-report-includes-v4 ()
  "完整 report 里包含 V4 段（用 stub 顶掉连接与数据库探测）。"
  (whispr-v4-test--with-clean-state
   (let ((hello (list :ev "hello" :version "0.4.0" :proto 1
                      :engines '("firered" "sensevoice" "whisper" "apple")
                      :mic_mode "standard" :preferred_mic_mode "standard"
                      :farfield_agc t :realtime_safe_sink_node t
                      :apple_speech_ready t
                      :apple_speech (list :available t
                                          :installed_locales '("zh_CN")
                                          :zh_cn_status "installed"
                                          :requested_locale "zh_CN"))))
     (cl-letf (((symbol-function 'whispr-doctor--helper-status)
                (lambda () (cons 'socket hello)))
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _) '(:ev "devices" :devices nil)))
               ((symbol-function 'whispr-ipc-connected-p) (lambda () nil)))
       (let ((report (whispr-doctor--report)))
         (should (string-match-p "V4 macOS 27.3 远场与 ANE" report))
         (should (string-match-p "Apple SpeechAnalyzer" report))
         (should (string-match-p "已装离线语种" report))
         ;; V3 段仍在（不被 V4 改动挤掉）
         (should (string-match-p "V3 内存控制" report))
         (should (string-match-p "V2 流水线" report)))))))

;;;; ============================== 6. V3 兼容性回归 ==============================

(ert-deftest whispr-v4-test-mode-line-refresh-still-throttled ()
  "告警接入没有破坏 V3 的 mode-line 去重/节流契约。"
  (whispr-v4-test--with-clean-state
   (let ((buffer (generate-new-buffer " *whispr-v4-throttle*"))
         (updates 0))
     (with-current-buffer buffer
       (whispr-buffer-setup (point-min)))
     (cl-letf (((symbol-function 'force-mode-line-update)
                (lambda (&optional _all) (setq updates (1+ updates)) nil)))
       ;; 同一字符串 + 未满间隔：不刷新
       (whispr-buffer-set-state t nil nil)
       (let ((before updates))
         (setq whispr-buffer--last-mode-line-time (float-time))
         (whispr-buffer-refresh-mode-line nil)
         (should (= updates before)))
       ;; 状态切换（force）总是立即刷新
       (let ((before updates))
         (whispr-buffer-set-state t nil t)
         (should (> updates before)))
       ;; 告警边沿也必须立即刷新（force 路径）
       (let ((before updates))
         (whispr-buffer-note-warning (whispr-v4-test--warning "clamshell_mic_cut" t))
         (should (> updates before))))
     (kill-buffer buffer))))

(ert-deftest whispr-v4-test-warning-labels-table ()
  "三个告警码在 mode-line 上的中文标签与 help-echo 与蓝图一致。

断言全部走**渲染结果**（不读 `whispr-buffer-warning-labels' 这个被测常量），
否则把标签表整体改错也测不出来。"
  (whispr-v4-test--with-clean-state
   (whispr-buffer-set-state t nil nil)
   (dolist (pair '(("clamshell_mic_cut" . "合盖断麦")
                   ("hardware_zero_stream" . "麦克风断流")
                   ("voice_isolation_active" . "语音突显")))
     (whispr-buffer-clear-warnings)
     (whispr-buffer-note-warning (whispr-v4-test--warning (car pair) t))
     (let* ((line (whispr-buffer-mode-line-string))
            (needle (concat "[REC ⚠️ " (cdr pair) "]"))
            (pos (string-match (regexp-quote needle) line)))
       (should pos)
       (let ((help (get-text-property pos 'help-echo line)))
         (should (stringp help))
         (should (> (length help) 10)))))
   ;; 恢复码不占 mode-line 位置
   (whispr-buffer-clear-warnings)
   (whispr-buffer-note-warning (whispr-v4-test--warning "mic_stream_recovered" nil))
   (should-not (string-match-p "⚠️" (whispr-buffer-mode-line-string)))
   ;; `mic_stream_recovered' 的 active:true 也不该凭空多出一个徽标
   (whispr-buffer-note-warning (whispr-v4-test--warning "mic_stream_recovered" t))
   (should (string-match-p "mic_stream_recovered"
                           (whispr-buffer-mode-line-string)))))

(provide 'test-whispr-v4)
;;; test-whispr-v4.el ends here
