;;; test-whispr-v3.el --- V3-3 Emacs 层资源优化 ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; V3-3 的验收点：
;;   1. 停录后按 `whispr-idle-disconnect-seconds' 调度一次性 socket 断连定时器，
;;      有会话或离线转写时不断开；新会话/连接开始时取消待触发定时器。
;;   2. `whispr--start-params' 透传 `:streaming_preview'（t / :false）。
;;   3. mode-line 去重与节流（≤ 4 Hz）：字符串未变或未满间隔不重绘，
;;      状态切换强制立即刷新，静音时 0 Hz。
;;   4. `whispr-buffer-replace-segment-text' 从尾部按
;;      `previous-single-property-change' 定位 200 段大缓冲区的首/中/尾段，
;;      不移动光标、不污染 undo、属性完整。
;;   5. SQLite：无变更段跳过 UPDATE/FTS 重建；增量 final 落盘；
;;      `wal_checkpoint(TRUNCATE)' 正常执行且 busy 错误被吞掉。
;;   6. `whispr-refine'：curl argv 带 `--connect-timeout'/`--max-time' 且不泄密钥；
;;      并发上限排队、前序完成后自动冲刷；异常路径不卡死 inflight 计数。
;;
;; 运行：
;;   emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v3.el \
;;         -f ert-run-tests-batch-and-exit

;;; Code:

(require 'ert)
(require 'cl-lib)
(require 'json)
(require 'whispr)
(require 'whispr-buffer)
(require 'whispr-meeting)
(require 'whispr-storage)
(require 'whispr-refine)

(defmacro whispr-v3-test--with-clean-state (&rest body)
  "隔离 V3 全局状态与临时缓冲区，结束后恢复/取消。"
  (declare (indent 0) (debug t))
  `(let ((whispr--session nil)
         (whispr--idle-disconnect-timer nil)
         (whispr--offline-transcribing nil)
         (whispr-idle-disconnect-seconds 60)
         (whispr-streaming-preview t)
         (whispr-buffer--last-mode-line nil)
         (whispr-buffer--last-mode-line-time nil)
         (whispr-mode-line-refresh-interval 0.25)
         (whispr-refine--pending nil)
         (whispr-refine--idle-timer nil)
         (whispr-refine--inflight 0)
         (whispr-refine-request-function nil)
         (whispr-live-refine nil)
         (whispr-v3-test--existing (buffer-list)))
     (unwind-protect
         (progn
           ;; 排空极少数前序测试可能遗留的异步 curl sentinel，避免其回调
           ;; 在本次动态绑定的计数器上误递减。
           (dotimes (_ 2)
             (ignore-errors (accept-process-output nil 0.01)))
           ,@body)
       (when (timerp whispr--idle-disconnect-timer)
         (ignore-errors (cancel-timer whispr--idle-disconnect-timer)))
       (when (timerp whispr-refine--idle-timer)
         (ignore-errors (cancel-timer whispr-refine--idle-timer)))
       (setq whispr--idle-disconnect-timer nil
             whispr--offline-transcribing nil
             whispr--session nil
             whispr-refine--pending nil
             whispr-refine--idle-timer nil
             whispr-refine--inflight 0)
       (dolist (buffer (buffer-list))
         (unless (memq buffer whispr-v3-test--existing)
           (when (buffer-live-p buffer)
             (ignore-errors (kill-buffer buffer))))))))

(defmacro whispr-v3-test--with-db (&rest body)
  "在临时 SQLite 数据库里执行 BODY；没有内置 sqlite3 时跳过。"
  (declare (indent 0) (debug t))
  `(progn
     (skip-unless (whispr-storage-available-p))
     (let* ((dir (make-temp-file "whispr-v3-ert-" t))
            (whispr-db-path (expand-file-name "test.db" dir)))
       (whispr-storage-close)
       (unwind-protect
           (progn ,@body)
         (whispr-storage-close)
         (ignore-errors (delete-directory dir t))))))

;;;; ============================== 1. 停录自动断连 ==============================

(ert-deftest whispr-v3-test-idle-disconnect-schedule-and-cancel ()
  "socket 下停录调度定时器；活跃会话/离线转写不误断；新连接/会话取消定时器。"
  (whispr-v3-test--with-clean-state
    (let* ((orig-run (symbol-function 'run-with-timer))
           (scheduled nil)
           (fake-timers nil)
           (disconnects 0))
      (cl-letf (((symbol-function 'run-with-timer)
                 (lambda (secs repeat function &rest args)
                   (setq scheduled (list secs repeat function args))
                   (let ((timer (funcall orig-run 120 nil #'ignore)))
                     (push timer fake-timers)
                     timer)))
                ((symbol-function 'whispr-ipc-disconnect)
                 (lambda () (setq disconnects (1+ disconnects)))))
        (unwind-protect
            (let ((whispr-ipc--transport 'socket))
              ;; `whispr--end-session' 末尾调度一次性定时器（60 秒）
              (whispr--end-session)
              (should (timerp whispr--idle-disconnect-timer))
              (should (= (car scheduled) 60))
              (should-not (cadr scheduled))
              (should (eq (nth 2 scheduled) #'whispr--idle-disconnect-now))
              ;; `whispr-connect' 开始取消待触发定时器
              (cl-letf (((symbol-function 'whispr-ipc-connected-p)
                         (lambda () t)))
                (whispr-connect)
                (should-not whispr--idle-disconnect-timer))
              ;; 有会话时到期不断开
              (whispr--schedule-idle-disconnect)
              (let ((whispr--session (list :mode 'dictation)))
                (funcall (nth 2 scheduled)))
              (should (= disconnects 0))
              ;; 离线转写进行中到期不断开
              (whispr--schedule-idle-disconnect)
              (let ((whispr--offline-transcribing t))
                (funcall (nth 2 scheduled)))
              (should (= disconnects 0))
              ;; 无会话且无离线转写：到期断开
              (whispr--schedule-idle-disconnect)
              (funcall (nth 2 scheduled))
              (should (= disconnects 1))
              (should-not whispr--idle-disconnect-timer)
              ;; `whispr--begin-session' 开始时取消定时器
              (whispr--schedule-idle-disconnect)
              (should (timerp whispr--idle-disconnect-timer))
              (let ((buffer (generate-new-buffer " *whispr-v3-idle*")))
                (unwind-protect
                    (with-current-buffer buffer
                      (cl-letf (((symbol-function 'whispr-ipc-connected-p)
                                 (lambda () t))
                                ((symbol-function 'whispr-ipc-call)
                                 (lambda (&rest _) (list :ev "status"))))
                        (whispr--begin-session 'dictation buffer nil)
                        (should-not whispr--idle-disconnect-timer)))
                  (setq whispr--session nil)
                  (when (buffer-live-p buffer)
                    (with-current-buffer buffer
                      (ignore-errors (whispr-buffer-teardown buffer)))
                    (kill-buffer buffer))))
              ;; 非 socket / 关闭自动断开时不调度
              (let ((whispr-ipc--transport 'stdio))
                (whispr--schedule-idle-disconnect)
                (should-not whispr--idle-disconnect-timer))
              (let ((whispr-ipc--transport 'socket)
                    (whispr-idle-disconnect-seconds nil))
                (whispr--schedule-idle-disconnect)
                (should-not whispr--idle-disconnect-timer)))
          (dolist (timer fake-timers)
            (ignore-errors (cancel-timer timer)))
          (setq whispr--session nil
                whispr--idle-disconnect-timer nil)
          ;; 清理测试期间可能建出的 buffer 的活动状态
          (ignore-errors (whispr-buffer-reset-level)))))))

;;;; ============================== 2. streaming_preview ==============================

(ert-deftest whispr-v3-test-streaming-preview-param ()
  "whispr-streaming-preview 透传为 :streaming_preview t / :false。"
  (whispr-v3-test--with-clean-state
    (let ((whispr-hotwords nil)
          (whispr-hotwords-file "/nonexistent/whispr-v3-hotwords.txt"))
      (let ((whispr-streaming-preview t))
        (should (eq (plist-get (whispr--start-params nil 'dictation)
                               :streaming_preview)
                    t))
        (should (eq (plist-get (whispr--start-params "/tmp/v3.wav" 'meeting)
                               :streaming_preview)
                    t)))
      (let ((whispr-streaming-preview nil))
        (should (eq (plist-get (whispr--start-params nil 'dictation)
                               :streaming_preview)
                    :false))
        (should (eq (plist-get (whispr--start-params nil 'meeting)
                               :streaming_preview)
                    :false))))))

;;;; ============================== 3. mode-line 去重降频 ==============================

(ert-deftest whispr-v3-test-mode-line-dedupe-throttle ()
  "字符串未变/未满间隔不刷新；状态切换立即强制刷新；静音 0 Hz。"
  (whispr-v3-test--with-clean-state
    (let ((buffer (generate-new-buffer " *whispr-v3-mode-line*")))
      (unwind-protect
          (with-current-buffer buffer
            (let ((whispr-buffer--active-buffers (list buffer))
                  (whispr-buffer--last-mode-line nil)
                  (whispr-buffer--last-mode-line-time nil)
                  (whispr-level-bar-width 1)
                  (calls 0)
                  (now 100.0))
              (cl-letf (((symbol-function 'force-mode-line-update)
                         (lambda (&optional _all) (setq calls (1+ calls))))
                        ((symbol-function 'float-time)
                         (lambda (&optional _) now)))
                ;; reset-level 走 set-state 强制刷新
                (whispr-buffer-reset-level t nil nil)
                (should (= calls 1))
                (setq calls 0)
                ;; 字符串变化但未满间隔（< 0.25s）：不刷新
                (setq now 100.1)
                (whispr-buffer-note-level 0.4 0.2)
                (should (= calls 0))
                (setq now 100.2)
                (whispr-buffer-note-level (float 0.5) (float 0.25))
                (should (= calls 0))
                ;; 过了间隔且字符串变化：刷新一次
                (setq now 100.3)
                (whispr-buffer-note-level (float 0.6) (float 0.3))
                (should (= calls 1))
                ;; 字符串又没变：即使过了间隔也不刷新
                (setq calls 0
                      now 105.0)
                (whispr-buffer-note-level (float 0.6) (float 0.3))
                (should (= calls 0))
                ;; 状态切换（静音）立即强制刷新，不受间隔限制
                (setq now 105.01)
                (whispr-buffer-set-state t t nil)
                (should (= calls 1))
                (should (string-match-p "静音" whispr-buffer--last-mode-line))
                ;; 静音期间 level 事件 0 Hz 零重绘
                (setq calls 0
                      now 120.0)
                (dotimes (_ 10)
                  (whispr-buffer-note-level (float 0.9) (float 0.9)))
                (should (= calls 0))
                ;; 暂停切换同样立即强制刷新
                (setq now 120.01)
                (whispr-buffer-set-state t nil t)
                (should (= calls 1))
                (should (string-match-p "暂停" whispr-buffer--last-mode-line)))))
        (when (buffer-live-p buffer)
          (kill-buffer buffer))))))

;;;; ============================== 4. 尾向快速定位替换 ==============================

(ert-deftest whispr-v3-test-replace-segment-text-tail-search-200 ()
  "200 段大缓冲区里首/中/尾段精确替换，且不动光标、不污染 undo、属性保留。"
  (whispr-v3-test--with-clean-state
    (let ((buffer (whispr-meeting-create "firered" "/tmp/v3-big.wav" "zh")))
      (unwind-protect
          (with-current-buffer buffer
            (dotimes (i 200)
              (let ((seq (1+ i)))
                (whispr-buffer-append-final
                 buffer (list :text (format "旧%d。" seq)
                              :start (float i) :end (float (1+ i))
                              :speaker (if (cl-evenp i) "spk1" "spk2")
                              :id seq))))
            (dolist (target '(1 100 200))
              (goto-char (point-min))
              (search-forward (format "旧%d。" target) nil t)
              (goto-char (line-beginning-position))
              (let ((cursor (point))
                    (speaker (get-text-property (point) 'whispr-speaker)))
                (setq buffer-undo-list nil)
                (should (whispr-buffer-replace-segment-text
                         buffer target (format "新%d。" target)))
                (should (= (point) cursor))
                (should (null buffer-undo-list))
                (let ((text (buffer-string)))
                  (should (string-match-p (format "新%d。" target) text))
                  (should-not (string-match-p (format "旧%d。" target) text)))
                (goto-char (point-min))
                (search-forward (format "新%d。" target) nil t)
                (should (= (get-text-property (point) 'whispr-seq-id) target))
                (should (equal (get-text-property (point) 'whispr-speaker)
                               speaker))
                (should (equal (get-text-property (point) 'whispr-audio)
                               "/tmp/v3-big.wav"))
                (should (= (get-text-property (point) 'whispr-start)
                           (float (1- target))))))
            ;; 找不到的 seq-id 返回 nil、不改正文、不动光标、不污染 undo
            (goto-char (point-min))
            (forward-line 20)
            (let ((cursor (point))
                  (before (buffer-string)))
              (setq buffer-undo-list nil)
              (should-not (whispr-buffer-replace-segment-text
                           buffer 9999 "不该出现"))
              (should (= (point) cursor))
              (should (equal (buffer-string) before))
              (should (null buffer-undo-list))))
        (when (buffer-live-p buffer)
          (kill-buffer buffer))))))

;;;; ============================== 5. SQLite 跳过无变更段 + checkpoint ==============================

(ert-deftest whispr-v3-test-storage-skip-unchanged-and-checkpoint ()
  "重复同步跳过无变更段 UPDATE/FTS；变更段仍更新；sync/close 都 checkpoint。"
  (whispr-v3-test--with-db
    (whispr-v3-test--with-clean-state
      (let ((buffer (whispr-meeting-create "firered" "/tmp/v3-db.wav" "zh")))
        (unwind-protect
            (with-current-buffer buffer
              (whispr-buffer-append-final
               buffer (list :text "第一句。" :start 0.0 :end 2.0
                            :speaker "me" :id 1))
              (whispr-buffer-append-final
               buffer (list :text "第二句。" :start 2.0 :end 4.0
                            :speaker "system" :id 2))
              (whispr-buffer-append-final
               buffer (list :text "第三句。" :start 4.0 :end 6.0
                            :speaker "me" :id 3))
              (let* ((orig-execute (symbol-function 'sqlite-execute))
                     (log nil))
                (cl-letf (((symbol-function 'sqlite-execute)
                           (lambda (db sql &rest args)
                             (push sql log)
                             (apply orig-execute db sql args))))
                  (let ((id (whispr-storage-sync-buffer buffer)))
                    (should (integerp id))
                    (should (cl-some
                             (lambda (sql)
                               (string-match-p "wal_checkpoint(TRUNCATE)" sql))
                             log))
                    (should (= (length (plist-get
                                        (whispr-storage-get-session id)
                                        :segments))
                               3))
                    ;; 第二次无变更同步：不出现 UPDATE segments 与 FTS 重建
                    (setq log nil)
                    (whispr-storage-sync-buffer buffer)
                    (should-not
                     (cl-some (lambda (sql)
                                (string-match-p "UPDATE segments SET" sql))
                              log))
                    (should-not
                     (cl-some (lambda (sql)
                                (string-match-p "segments_fts" sql))
                              log))
                    ;; 修改一段后再次同步：确实 UPDATE 并同步 FTS 可检索
                    (whispr-buffer-replace-segment-text buffer 2 "改后的第二句。")
                    (setq log nil)
                    (whispr-storage-sync-buffer buffer)
                    (should (cl-some
                             (lambda (sql)
                               (string-match-p "UPDATE segments SET" sql))
                             log))
                    (should (= (length (whispr-storage-search "改后的第二句"))
                               1))
                    ;; close 关闭前也执行 checkpoint
                    (setq log nil)
                    (whispr-storage-close)
                    (should (cl-some
                             (lambda (sql)
                               (string-match-p "wal_checkpoint(TRUNCATE)" sql))
                             log))))))
          (when (buffer-live-p buffer)
            (kill-buffer buffer))))
      ;; busy / 异常时 helper 不抛错
      (should (null (cl-letf (((symbol-function 'sqlite-execute)
                               (lambda (&rest _) (error "database is locked"))))
                      (whispr-storage--checkpoint 'fake-db)))))))

(ert-deftest whispr-v3-test-storage-on-final-incremental-write ()
  "会议开始即建 session；每条 final 以同一 seq-id 立即增量落盘，不重复。"
  (whispr-v3-test--with-db
    (whispr-v3-test--with-clean-state
      (let ((buffer (whispr-meeting-create "firered" "/tmp/v3-inc.wav" "zh")))
        (unwind-protect
            (with-current-buffer buffer
              (let* ((whispr--session
                      (list :mode 'meeting :buffer buffer :state 'running))
                     (id (whispr-storage-ensure-session buffer)))
                (should (integerp id))
                (should (= (length (plist-get
                                    (whispr-storage-get-session id)
                                    :segments))
                           0))
                (whispr--handle-event
                 (list :ev "final" :id 0 :text "第0句。" :start 0.0 :end 1.0
                       :speaker "me"))
                (whispr--handle-event
                 (list :ev "final" :seq 1 :text "第1句。" :start 1.0 :end 2.0
                       :speaker "system"))
                ;; 尚未 sync 时数据库里已经有两段（中途闪退也不丢）
                (let ((segments (plist-get (whispr-storage-get-session id)
                                           :segments)))
                  (should (= (length segments) 2))
                  (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                         segments)
                                 '(0 1)))
                  (should (equal (mapcar (lambda (seg) (plist-get seg :text))
                                         segments)
                                 '("第0句。" "第1句。"))))
                ;; 停止时整体 sync 仍保持两段、无主键冲突/重复
                (whispr-storage-sync-buffer buffer)
                (let ((segments (plist-get (whispr-storage-get-session id)
                                           :segments)))
                  (should (= (length segments) 2))
                  (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                         segments)
                                 '(0 1))))))
          (when (buffer-live-p buffer)
            (kill-buffer buffer)))))))

;;;; ============================== 6. whispr-refine 超时与并发 ==============================

(ert-deftest whispr-v3-test-refine-curl-timeout-args ()
  "真实 curl 路径 argv 带 --connect-timeout/--max-time，密钥不经 argv。"
  (whispr-v3-test--with-clean-state
    (let* ((dir (make-temp-file "whispr-v3-curl-" t))
           (script (expand-file-name "fake-curl" dir))
           (argv-out (expand-file-name "argv.txt" dir))
           (secret "sk-v3-secret-123456")
           (buffer (whispr-meeting-create "firered" "/tmp/v3-refine.wav" "zh")))
      (unwind-protect
          (progn
            (with-temp-file script
              (insert "#!/bin/sh\n"
                      "for a in \"$@\"; do printf '%s\\n' \"$a\" >> \"$WHISPR_V3_ARGV\"; done\n"
                      "printf '%s' '{\"choices\":[{\"message\":{\"content\":\"[]\"}}]}'\n"))
            (set-file-modes script #o755)
            (with-current-buffer buffer
              (whispr-buffer-append-final
               buffer (list :text "第1段旧词。" :start 0.0 :end 1.0
                            :speaker "spk1" :id 1))
              (let ((whispr-refine-request-function nil)
                    (whispr-live-refine t)
                    (whispr-live-refine-batch-size 10)
                    (whispr-live-refine-idle-seconds 60.0)
                    (whispr-refine-connect-timeout 5)
                    (whispr-refine-max-time 25)
                    (whispr-refine-max-inflight 2)
                    (whispr-llm-curl-program script)
                    (whispr-llm-api-key secret)
                    (whispr-llm-api-format 'openai-chat)
                    (whispr-llm-model "group/deepseek-flash")
                    (whispr-llm-base-url "http://127.0.0.1:1/v1")
                    (whispr-llm-temperature 0.0)
                    (whispr-llm-max-tokens 1024)
                    (whispr-llm-anthropic-version "2023-06-01")
                    (process-environment
                     (append (list (concat "WHISPR_V3_ARGV=" argv-out))
                             process-environment))
                    (deadline (+ (float-time) 10.0)))
                (whispr-refine-enqueue
                 (list :id 1 :text "第1段旧词。" :speaker "spk1") buffer)
                (should (whispr-refine-flush))
                (while (and (> whispr-refine--inflight 0)
                            (< (float-time) deadline))
                  (accept-process-output nil 0.05))
                (should (= whispr-refine--inflight 0))
                (let* ((argv (with-temp-buffer
                               (insert-file-contents argv-out)
                               (buffer-string)))
                       (lines (split-string argv "\n" t))
                       (ct (member "--connect-timeout" lines))
                       (mt (member "--max-time" lines)))
                  (should ct)
                  (should (equal (cadr ct) "5"))
                  (should mt)
                  (should (equal (cadr mt) "25"))
                  (should (member "-K" lines))
                  (should-not (string-match-p (regexp-quote secret) argv))))))
        (ignore-errors (delete-directory dir t))))))

(ert-deftest whispr-v3-test-refine-concurrency-limit-auto-flush ()
  "并发上限 2：超出批次留在 pending，前序完成自动冲刷下一批。"
  (whispr-v3-test--with-clean-state
    (with-temp-buffer
      (let ((buffer (current-buffer))
            (callbacks nil))
        (let ((whispr-live-refine t)
              (whispr-live-refine-batch-size 1)
              (whispr-live-refine-idle-seconds 60.0)
              (whispr-refine-max-inflight 2)
              (whispr-refine--inflight 0)
              (whispr-refine--pending nil)
              (whispr-refine-request-function
               (lambda (_request callback)
                 (setq callbacks (append callbacks (list callback)))
                 nil)))
          (dotimes (i 4)
            (whispr-refine-enqueue
             (list :id (1+ i) :text (format "第%d段。" (1+ i))) buffer))
          ;; 前两批已发出，后两批留在 pending
          (should (= (length callbacks) 2))
          (should (= whispr-refine--inflight 2))
          (should (= (length whispr-refine--pending) 2))
          ;; 前序完成：计数递减并自动冲刷 pending
          (funcall (nth 0 callbacks) nil)
          (should (= (length callbacks) 3))
          (should (= whispr-refine--inflight 2))
          (should (null whispr-refine--pending))
          ;; 剩余在飞全部完成：计数归零
          (funcall (nth 1 callbacks) nil)
          (funcall (nth 2 callbacks) nil)
          (should (= whispr-refine--inflight 0))
          (should (null whispr-refine--pending)))))))

(ert-deftest whispr-v3-test-refine-failure-does-not-leak-inflight ()
  "注入函数同步/异步抛错路径都正确递减 inflight，不卡死后续请求。"
  (whispr-v3-test--with-clean-state
    (let ((buffer (whispr-meeting-create "firered" "/tmp/v3-fail.wav" "zh")))
      (unwind-protect
          (with-current-buffer buffer
            (whispr-buffer-append-final
             buffer (list :text "第1段旧词。" :start 0.0 :end 1.0
                          :speaker "spk1" :id 1))
        (let ((whispr-live-refine t)
              (whispr-live-refine-batch-size 10)
              (whispr-live-refine-idle-seconds 60.0)
              (whispr-refine-max-inflight 2)
              (whispr-refine--inflight 0)
              (whispr-refine--pending nil))
          ;; 1. 同步一参函数抛错
          (let ((whispr-refine-request-function
                 (lambda (_request) (error "network down"))))
            (whispr-refine-enqueue
             (list :id 1 :text "第1段旧词。" :speaker "spk1") buffer)
            (should (whispr-refine-flush))
            (should (= whispr-refine--inflight 0))
            (should (null whispr-refine--pending)))
          ;; 2. 异步两参函数抛错
          (let ((whispr-refine-request-function
                 (lambda (_request _callback) (error "async boom"))))
            (whispr-refine-enqueue
             (list :id 1 :text "第1段旧词。" :speaker "spk1") buffer)
            (should (whispr-refine-flush))
            (should (= whispr-refine--inflight 0))
            (should (null whispr-refine--pending)))
          ;; 3. 后续请求仍能正常发送并回写，证明没有死锁
          (let ((whispr-refine-request-function
                 (lambda (_request)
                   (json-serialize
                    (list
                     (cons 'choices
                           (vector
                            (list
                             (cons 'message
                                   (list
                                    (cons 'content
                                          "[{\"id\":1,\"text\":\"第1段纠错成功。\"}]")))))))))))
            (whispr-refine-enqueue
             (list :id 1 :text "第1段旧词。" :speaker "spk1") buffer)
            (should (whispr-refine-flush))
            (should (= whispr-refine--inflight 0))
            (should (string-match-p "第1段纠错成功。"
                                    (buffer-string))))))
        (when (buffer-live-p buffer)
          (kill-buffer buffer))))))

(provide 'test-whispr-v3)
;;; test-whispr-v3.el ends here
