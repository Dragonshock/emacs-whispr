;;; test-whispr-v2.el --- V2 Emacs 层（多人物 / 改名 / 热词 / 微批纠错）ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; V2-5 的验收点：
;;   1. 多人物标签渲染：me / system / spk1 / spk2 / 自定义人名；
;;      final 段落带上 whispr-seq-id 与原始 whispr-speaker。
;;   2. `whispr-buffer-rename-speaker'：原地批量改前缀与属性，不抢光标、
;;      不污染 undo 栈；`whispr-buffer-replace-segment-text' 按 seq-id
;;      原地替换正文并保留前缀/换行/全部属性。
;;   3. SQLite：`whispr-storage-rename-speaker' 刷新 updated_at；
;;      `whispr-storage-update-segment-text' 同步删除再插入 FTS 行，新词
;;      立即可检索。
;;   4. `#+LANGUAGE:' 落盘并进入 sessions.language。
;;   5. `~/.whispr/hotwords.txt' 解析（注释/空行/逗号/顿号/换行/含空格词）
;;      与 `whispr-hotwords' 合并去重，start 参数带 :hotwords /
;;      :hotwords_file。
;;   6. `whispr-refine'：按批大小攒包、Markdown 围栏剥离、无效 id/空文本
;;      过滤、原地回写 buffer + SQLite、失败静默保留原文、0600 临时 curl
;;      配置文件密钥不出现在 argv 且退出后（成功或失败）一律清理。
;;
;; 运行：
;;   emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-v2.el \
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

(defmacro whispr-v2-test--with-db (&rest body)
  "在临时 SQLite 数据库里执行 BODY；没有内置 sqlite3 时跳过。"
  (declare (indent 0) (debug t))
  `(progn
     (skip-unless (whispr-storage-available-p))
     (let* ((dir (make-temp-file "whispr-v2-ert-" t))
            (whispr-db-path (expand-file-name "test.db" dir)))
       (whispr-storage-close)
       (unwind-protect
           (progn ,@body)
         (whispr-storage-close)
         (ignore-errors (delete-directory dir t))))))

(defmacro whispr-v2-test--with-clean-state (&rest body)
  "隔离 refine 状态与新建缓冲区，结束后恢复/取消。"
  (declare (indent 0) (debug t))
  `(let ((whispr-refine--pending nil)
         (whispr-refine--idle-timer nil)
         (whispr-refine-request-function nil)
         (whispr-live-refine nil)
         (whispr-v2-test--existing (buffer-list)))
     (unwind-protect
         (progn ,@body)
       (when (timerp whispr-refine--idle-timer)
         (ignore-errors (cancel-timer whispr-refine--idle-timer)))
       (setq whispr-refine--pending nil
             whispr-refine--idle-timer nil)
       (dolist (buffer (buffer-list))
         (unless (memq buffer whispr-v2-test--existing)
           (when (buffer-live-p buffer)
             (kill-buffer buffer)))))))

(defun whispr-v2-test--segment-text (buffer seq-id)
  "读取 BUFFER 中 whispr-seq-id = SEQ-ID 的整行正文。"
  (with-current-buffer buffer
    (save-excursion
      (goto-char (point-min))
      (let (found)
        (while (and (not found) (not (eobp)))
          (if (equal (get-text-property (line-beginning-position)
                                        'whispr-seq-id)
                     seq-id)
              (setq found (buffer-substring-no-properties
                           (line-beginning-position) (line-end-position)))
            (forward-line 1)))
        found))))

;;;; ============================== 1. 多人物标签与属性 ==============================

(ert-deftest whispr-v2-test-speaker-labels-and-properties ()
  "spk1 / spk2 / 自定义人名渲染正确，final 记录 whispr-seq-id 与原始 speaker。"
  (should (equal (whispr-buffer-speaker-label "me") "我"))
  (should (equal (whispr-buffer-speaker-label "system") "对方"))
  (should (equal (whispr-buffer-speaker-label "other") "对方"))
  (should (equal (whispr-buffer-speaker-label "spk1") "发言人 1"))
  (should (equal (whispr-buffer-speaker-label "spk12") "发言人 12"))
  (should (equal (whispr-buffer-speaker-label "张总") "张总"))
  (should (equal (whispr-buffer-speaker-label "Alice") "Alice"))
  (should-not (whispr-buffer-speaker-label ""))
  (should-not (whispr-buffer-speaker-label nil))

  (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh")))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "第一句。" :start 1.0 :end 2.0
                        :speaker "spk1" :id 10))
          (whispr-buffer-append-final
           buffer (list :text "第二句。" :start 2.0 :end 3.0
                        :speaker "spk2" :seq 11))
          (whispr-buffer-append-final
           buffer (list :text "张总说的。" :start 3.0 :end 4.0
                        :speaker "张总" :id 12))
          (whispr-buffer-append-final
           buffer (list :text "Alice 说的。" :start 4.0 :end 5.0
                        :speaker "Alice" :id 13))
          (let ((text (buffer-string)))
            (should (string-match-p "\\[发言人 1\\] 第一句。" text))
            (should (string-match-p "\\[发言人 2\\] 第二句。" text))
            (should (string-match-p "\\[张总\\] 张总说的。" text))
            (should (string-match-p "\\[Alice\\] Alice 说的。" text)))
          (goto-char (point-min))
          (search-forward "第一句。" nil t)
          (goto-char (match-beginning 0))
          (should (equal (get-text-property (point) 'whispr-speaker) "spk1"))
          (should (= (get-text-property (point) 'whispr-seq-id) 10))
          (should (= (get-text-property (point) 'whispr-seg-id) 10))
          (goto-char (point-min))
          (search-forward "第二句。" nil t)
          (goto-char (match-beginning 0))
          ;; :seq 也能写进 whispr-seq-id
          (should (= (get-text-property (point) 'whispr-seq-id) 11)))
      (kill-buffer buffer))))

;;;; ============================== 2. 原地改名与正文替换 ==============================

(ert-deftest whispr-v2-test-buffer-rename-speaker-preserves-cursor-undo-props ()
  "批量改名 spk1→张总，光标不动、undo 不污染、其余属性保留。"
  (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh")))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "甲说。" :start 1.0 :end 2.0
                        :speaker "spk1" :id 1))
          (whispr-buffer-append-final
           buffer (list :text "乙说。" :start 2.0 :end 3.0
                        :speaker "spk2" :id 2))
          (whispr-buffer-append-final
           buffer (list :text "甲又说。" :start 3.0 :end 4.0
                        :speaker "spk1" :id 3))
          (goto-char (point-min))
          (search-forward "乙说" nil t)
          (let ((cursor (point)))
            (setq buffer-undo-list nil)
            (should (= (whispr-buffer-rename-speaker buffer "spk1" "张总") 2))
            (should (= (point) cursor))
            (should (null buffer-undo-list))
            (let ((text (buffer-string)))
              (should (string-match-p "\\[张总\\] 甲说。" text))
              (should (string-match-p "\\[发言人 2\\] 乙说。" text))
              (should (string-match-p "\\[张总\\] 甲又说。" text))
              (should-not (string-match-p "\\[发言人 1\\]" text)))
            (goto-char (point-min))
            (search-forward "甲说" nil t)
            (goto-char (match-beginning 0))
            (should (equal (get-text-property (point) 'whispr-speaker) "张总"))
            (should (= (get-text-property (point) 'whispr-start) 1.0))
            (should (= (get-text-property (point) 'whispr-end) 2.0))
            (should (= (get-text-property (point) 'whispr-seq-id) 1))
            (should (equal (get-text-property (point) 'whispr-audio)
                           "/tmp/v2.wav"))))
      (kill-buffer buffer))))

(ert-deftest whispr-v2-test-buffer-replace-segment-text ()
  "按 whispr-seq-id 原地替换正文，保留前缀、换行与全部文本属性。"
  (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh")))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "今天讨论笑账。" :start 5.0 :end 6.0
                        :speaker "spk1" :id 7))
          (whispr-buffer-append-final
           buffer (list :text "第二句不动。" :start 6.0 :end 7.0
                        :speaker "spk2" :id 8))
          (goto-char (point-min))
          (search-forward "第二句不动" nil t)
          (let ((cursor (point)))
            (setq buffer-undo-list nil)
            (should (whispr-buffer-replace-segment-text
                     buffer 7 "今天完成对公转账与销账。"))
            (should (= (point) cursor))
            (should (null buffer-undo-list)))
          (should (string-match-p
                   "- \\[00:00:05\\] \\[发言人 1\\] 今天完成对公转账与销账。\n"
                   (buffer-string)))
          (should (string-match-p
                   "- \\[00:00:06\\] \\[发言人 2\\] 第二句不动。\n"
                   (buffer-string)))
          (goto-char (point-min))
          (search-forward "今天完成" nil t)
          (goto-char (match-beginning 0))
          (should (equal (get-text-property (point) 'whispr-speaker) "spk1"))
          (should (= (get-text-property (point) 'whispr-seq-id) 7))
          (should (= (get-text-property (point) 'whispr-start) 5.0))
          (should (= (get-text-property (point) 'whispr-end) 6.0))
          (should (equal (get-text-property (point) 'whispr-audio)
                         "/tmp/v2.wav"))
          ;; 找不到的 seq-id 返回 nil 且不改正文
          (let ((before (buffer-string)))
            (should-not (whispr-buffer-replace-segment-text buffer 999 "不该出现"))
            (should (equal (buffer-string) before))))
      (kill-buffer buffer))))

;;;; ============================== 2b. 会议改名命令（C-c C-r） ==============================

(ert-deftest whispr-v2-test-meeting-rename-command-syncs-buffer-db-ipc ()
  "`whispr-meeting-rename-speaker' 同步缓冲区、SQLite 与 IPC（含可选声纹注册）。"
  (whispr-v2-test--with-db
    (whispr-v2-test--with-clean-state
      (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh"))
            (calls nil))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "第一句。" :start 0.0 :end 1.0
                        :speaker "spk1" :id 1))
          (whispr-buffer-append-final
           buffer (list :text "第二句。" :start 1.0 :end 2.0
                        :speaker "spk1" :id 2))
          (whispr-storage-sync-buffer buffer)
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-r"))
                      'whispr-meeting-rename-speaker))
          (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
                    ((symbol-function 'whispr-ipc-call)
                     (lambda (cmd params &optional _timeout)
                       (push (cons cmd params) calls)
                       (list :ev "speaker_renamed"))))
            (should (= (whispr-meeting-rename-speaker "spk1" "张总" t) 2)))
          (should (string-match-p "\\[张总\\] 第一句。" (buffer-string)))
          (should (equal (sort (mapcar (lambda (cmd) (car cmd)) calls) #'string<)
                         '("enroll_speaker" "rename_speaker")))
          (should (member '("rename_speaker" :from "spk1" :to "张总") calls))
          (should (member '("enroll_speaker" :speaker "张总" :name "张总") calls))
          (let* ((session-id (buffer-local-value 'whispr-storage--session-id buffer))
                 (session (whispr-storage-get-session session-id)))
            (should (equal (mapcar (lambda (seg) (plist-get seg :speaker))
                                   (plist-get session :segments))
                           '("张总" "张总")))))
        (kill-buffer buffer)))))

;;;; ============================== 3. SQLite 改名与 FTS 同步 ==============================

(ert-deftest whispr-v2-test-storage-rename-and-update-text-fts ()
  "数据库改名刷新 updated_at；改正文先删后插 FTS，新词立即可检索。"
  (whispr-v2-test--with-db
    (let* ((id (whispr-storage-create-session
                "会议 V2" :engine "firered" :language "zh"
                :audio-path "/tmp/v2.wav"))
           (db (whispr-storage--db)))
      (whispr-storage-append-segment
       id "今天讨论旧方案。" :seq-id 1 :start 0.0 :end 1.0 :speaker "spk1")
      (whispr-storage-append-segment
       id "明天继续开会。" :seq-id 2 :start 1.0 :end 2.0 :speaker "spk1")
      (whispr-storage-append-segment
       id "Alice 补充。" :seq-id 3 :start 2.0 :end 3.0 :speaker "spk2")
      ;; 固定旧时间戳，验证 rename 确实刷新 updated_at
      (sqlite-execute db "UPDATE sessions SET updated_at = ? WHERE id = ?"
                      (list "2000-01-01T00:00:00+0000" id))
      (should (= (whispr-storage-rename-speaker id "spk1" "张总") 2))
      (let ((session (whispr-storage-get-session id)))
        (should-not (equal (plist-get session :updated-at)
                           "2000-01-01T00:00:00+0000"))
        (should (equal (mapcar (lambda (seg) (plist-get seg :speaker))
                               (plist-get session :segments))
                       '("张总" "张总" "spk2")))
        ;; 不存在的说话人改名为 0 行
        (should (= (whispr-storage-rename-speaker id "spk9" "李总") 0)))
      ;; 按 (session-id, seq-id) 改正文并同步 FTS
      (should (whispr-storage-update-segment-text
               id 1 "今天完成对公转账与销账。"))
      (should-not (whispr-storage-update-segment-text id 999 "不存在"))
      (let ((hits (whispr-storage-search "对公转账")))
        (should (= (length hits) 1))
        (should (equal (plist-get (car hits) :text)
                       "今天完成对公转账与销账。")))
      ;; 旧词已从 FTS 与正文消失
      (should-not (whispr-storage-search "旧方案"))
      ;; 其他段落不受影响
      (let ((session (whispr-storage-get-session id)))
        (should (equal (plist-get (nth 1 (plist-get session :segments)) :text)
                       "明天继续开会。"))))))

;;;; ============================== 4. #+LANGUAGE: 写入与入库 ==============================

(ert-deftest whispr-v2-test-language-header-and-sqlite ()
  "`#+LANGUAGE:' 写入会议头，`sessions.language' 不再为 NULL。"
  (whispr-v2-test--with-db
    (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh")))
      (with-current-buffer buffer
        (should (string-match-p "^#\\+LANGUAGE: zh$" (buffer-string)))
        (let ((session (whispr-meeting-buffer-session buffer)))
          (should (equal (plist-get session :language) "zh")))
        (whispr-buffer-append-final
         buffer (list :text "正文。" :start 0.0 :end 1.0
                      :speaker "spk1" :id 1))
        (let ((id (whispr-storage-sync-buffer buffer)))
          (should (equal (plist-get (whispr-storage-get-session id) :language)
                         "zh"))))
    ;; 不显式传 language：取 whispr-language（nil 时回退 zh）
    (let ((whispr-language "en"))
      (let ((buffer (whispr-meeting-create "firered" nil)))
        (with-current-buffer buffer
          (should (string-match-p "^#\\+LANGUAGE: en$" (buffer-string)))
          (should (equal (plist-get (whispr-meeting-buffer-session buffer)
                                    :language)
                         "en")))))
    (let ((whispr-language nil))
      (let ((buffer (whispr-meeting-create "firered" nil)))
        (with-current-buffer buffer
          (should (string-match-p "^#\\+LANGUAGE: zh$" (buffer-string)))))))))

;;;; ============================== 5. 统一热词表 ==============================

(ert-deftest whispr-v2-test-hotwords-file-merge-and-start-params ()
  "热词文件解析注释/空行/分隔符/含空格词，并与变量合并去重。"
  (let* ((dir (make-temp-file "whispr-v2-hotwords-" t))
         (file (expand-file-name "hotwords.txt" dir)))
    (unwind-protect
        (progn
          (let ((coding-system-for-write 'utf-8-unix))
            (with-temp-file file
              (insert "# 注释行\n"
                      "\n"
                      "千问, GLM 5.4、DeepSeek  # 行内注释\n"
                      "FireRedASR\n"
                      "Emacs、Magpie\n"
                      "对公转账\n"
                      "销账\n"
                      "千问\n")))
          (let ((whispr-hotwords '("Emacs" "额外词"))
                (whispr-hotwords-file file))
            (should (equal (whispr-collect-hotwords)
                           '("Emacs" "额外词" "千问" "GLM 5.4" "DeepSeek"
                             "FireRedASR" "Magpie" "对公转账" "销账")))
            (let ((params (whispr--start-params "/tmp/v2.wav" 'meeting)))
              (should (equal (plist-get params :hotwords)
                             ["Emacs" "额外词" "千问" "GLM 5.4" "DeepSeek"
                              "FireRedASR" "Magpie" "对公转账" "销账"]))
              (should (equal (plist-get params :hotwords_file)
                             (expand-file-name file)))
              ;; start 请求必须能被原生 `json-serialize' 序列化。
              (let ((json (json-serialize (append '(:cmd "start") params))))
                (should (stringp json))
                (should (equal (plist-get (json-parse-string
                                           json :object-type 'plist)
                                          :hotwords)
                               (plist-get params :hotwords)))))))
      (ignore-errors (delete-directory dir t)))))

;;;; ============================== 6. 异步微批纠错 ==============================

(defun whispr-v2-test--refine-buffer (n &optional sync-db)
  "创建带 N 段正文的会议缓冲区；SYNC-DB 非 nil 时顺便入库。
返回缓冲区（buffer-local `whispr-storage--session-id' 已就绪）。"
  (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh")))
    (with-current-buffer buffer
      (dotimes (i n)
        (let ((seq (1+ i)))
          (whispr-buffer-append-final
           buffer (list :text (format "第%d段旧词。" seq)
                        :start (float i) :end (float (1+ i))
                        :speaker (if (cl-evenp i) "spk1" "spk2")
                        :id seq))))
      (when sync-db
        (whispr-storage-sync-buffer buffer)))
    buffer))

(ert-deftest whispr-v2-test-refine-batches-and-writes-back ()
  "攒够批大小自动冲刷，Markdown 围栏响应原地回写 buffer + SQLite。"
  (whispr-v2-test--with-db
    (whispr-v2-test--with-clean-state
      (let* ((buffer (whispr-v2-test--refine-buffer 3 t))
             (requests nil)
             (content
              (concat
               "```json\n"
               "[{\"id\":1,\"text\":\"第1段对公转账。\"},"
               "{\"id\":2,\"text\":\"第2段销账。\"},"
               "{\"id\":3,\"text\":\"\"}]\n"
               "```")))
        (with-current-buffer buffer
          (let ((whispr-live-refine t)
                (whispr-live-refine-batch-size 3)
                (whispr-live-refine-idle-seconds 60.0)
                (whispr-hotwords '("对公转账" "销账"))
                (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
                (whispr-refine-request-function
                 (lambda (request)
                   (push request requests)
                   (json-serialize
                    (list (cons 'choices
                                (vector
                                 (list (cons 'message
                                             (list (cons 'content content)))))))))))
            ;; 第 1、2 条只排队；第 3 条触发自动冲刷
            (should (whispr-refine-enqueue
                     (list :id 1 :text "第1段旧词。" :speaker "spk1") buffer))
            (should (= (length whispr-refine--pending) 1))
            (should (whispr-refine-enqueue
                     (list :id 2 :text "第2段旧词。" :speaker "spk2") buffer))
            (should (= (length whispr-refine--pending) 2))
            (should-not requests)
            (should (whispr-refine-enqueue
                     (list :id 3 :text "第3段旧词。" :speaker "spk1") buffer))
            (should (= (length requests) 1))
            (should (null whispr-refine--pending))
            ;; 请求 Prompt 中包含热词与严格 JSON 约束
            (let* ((request (car requests))
                   (body (json-parse-string (plist-get request :body)
                                            :object-type 'alist
                                            :array-type 'list))
                   (messages (alist-get 'messages body))
                   (user (alist-get 'content (cadr messages)))
                   (system (alist-get 'content (car messages))))
              (should (string-match-p "JSON 数组" system))
              (should (string-match-p "严禁删减" system))
              (should (string-match-p "对公转账" user))
              (should (string-match-p "第3段旧词" user)))
            ;; id 1、2 原地回写；id 3 返回空文本被过滤，保留原文
            (should (equal (whispr-v2-test--segment-text buffer 1)
                           "- [00:00:00] [发言人 1] 第1段对公转账。"))
            (should (equal (whispr-v2-test--segment-text buffer 2)
                           "- [00:00:01] [发言人 2] 第2段销账。"))
            (should (equal (whispr-v2-test--segment-text buffer 3)
                           "- [00:00:02] [发言人 1] 第3段旧词。"))
            ;; SQLite 同步更新（含 FTS 新词可检索）
            (let ((session-id (buffer-local-value 'whispr-storage--session-id
                                                  buffer)))
              (should (whispr-storage-search "对公转账"))
              (let ((session (whispr-storage-get-session session-id)))
                (should (equal (plist-get (nth 0 (plist-get session :segments)) :text)
                               "第1段对公转账。"))
                (should (equal (plist-get (nth 2 (plist-get session :segments)) :text)
                               "第3段旧词。"))))))))))

(ert-deftest whispr-v2-test-refine-json-tolerance-and-failure ()
  "剥离围栏、过滤不在批次的 id / 空文本；网络与 JSON 失败保留原文。"
  (whispr-v2-test--with-db
    (whispr-v2-test--with-clean-state
      (let ((buffer (whispr-v2-test--refine-buffer 3 t)))
        (with-current-buffer buffer
          (let ((whispr-live-refine t)
                (whispr-live-refine-batch-size 10)
                (whispr-live-refine-idle-seconds 60.0)
                (whispr-hotwords nil)
                (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt"))
            ;; 1. 错误 JSON / 顶层 error：静默保留原文且不抛错
            (let ((whispr-refine-request-function
                   (lambda (_request) "{not valid json")))
              (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
              (should (whispr-refine-flush))
              (should (equal (whispr-v2-test--segment-text buffer 1)
                             "- [00:00:00] [发言人 1] 第1段旧词。")))
            (let ((whispr-refine-request-function
                   (lambda (_request) "{\"error\":{\"message\":\"boom\"}}")))
              (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
              (whispr-refine-flush)
              (should (equal (whispr-v2-test--segment-text buffer 1)
                             "- [00:00:00] [发言人 1] 第1段旧词。")))
            ;; 2. 请求函数抛错也不能打断：保留原文
            (let ((whispr-refine-request-function
                   (lambda (_request) (error "network down"))))
              (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
              (whispr-refine-flush)
              (should (equal (whispr-v2-test--segment-text buffer 1)
                             "- [00:00:00] [发言人 1] 第1段旧词。")))
            ;; 3. 围栏 + 无效 id + 空文本 + 合法 id
            (let ((whispr-refine-request-function
                   (lambda (_request)
                     (concat
                      "```json\n"
                      "[{\"id\":999,\"text\":\"不该出现\"},"
                      " {\"id\":2,\"text\":\"   \"},"
                      " {\"id\":3,\"text\":\"第3段纠错成功。\"}]\n"
                      "```"))))
              (dotimes (i 3)
                (whispr-refine-enqueue
                 (list :id (1+ i) :text (format "第%d段旧词。" (1+ i)))
                 buffer))
              (should (whispr-refine-flush))
              (should (equal (whispr-v2-test--segment-text buffer 1)
                             "- [00:00:00] [发言人 1] 第1段旧词。"))
              (should (equal (whispr-v2-test--segment-text buffer 2)
                             "- [00:00:01] [发言人 2] 第2段旧词。"))
              (should (equal (whispr-v2-test--segment-text buffer 3)
                             "- [00:00:02] [发言人 1] 第3段纠错成功。")))
            ;; 4. Anthropic 响应协议也能提取正文
            (let ((whispr-refine-request-function
                   (lambda (_request)
                     (json-serialize
                      (list (cons 'content
                                  (vector
                                   (list (cons 'type "text")
                                         (cons 'text
                                               "[{\"id\":1,\"text\":\"第1段纠错成功。\"}]")))))))))
              (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
              (whispr-refine-flush)
              (should (equal (whispr-v2-test--segment-text buffer 1)
                             "- [00:00:00] [发言人 1] 第1段纠错成功。")))))))))

(ert-deftest whispr-v2-test-parse-segments-preserves-core-seq-ids ()
  "核心 0-based/跳号 final 与 SQLite seq_id 对齐，纠错回写不错位。"
  (whispr-v2-test--with-db
    (whispr-v2-test--with-clean-state
      (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh")))
        (unwind-protect
            (with-current-buffer buffer
              (whispr-buffer-append-final
               buffer (list :text "第0句旧词。" :start 0.0 :end 1.0
                            :speaker "spk1" :id 0))
              (whispr-buffer-append-final
               buffer (list :text "第2句旧词。" :start 1.0 :end 2.0
                            :speaker "spk2" :id 2))
              (whispr-buffer-append-final
               buffer (list :text "第3句旧词。" :start 2.0 :end 3.0
                            :speaker "spk1" :id 3))
              (let ((session (whispr-meeting-buffer-session buffer)))
                (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                       (plist-get session :segments))
                               '(0 2 3))))
              (let ((id (whispr-storage-sync-buffer buffer)))
                (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                       (plist-get (whispr-storage-get-session id)
                                                  :segments))
                               '(0 2 3)))
                (should (= (length (whispr-storage-search "第0句旧词")) 1))
                ;; 按缓冲区实际 seq-id 回写 SQLite：不丢首句也不覆写错行
                (should (whispr-storage-update-segment-text
                         id 0 "第0句纠错后。"))
                (should (whispr-storage-update-segment-text
                         id 3 "第3句纠错后。")))
              (let* ((id (buffer-local-value 'whispr-storage--session-id buffer))
                     (session (whispr-storage-get-session id)))
                (should (equal (mapcar (lambda (seg) (plist-get seg :text))
                                       (plist-get session :segments))
                               '("第0句纠错后。" "第2句旧词。" "第3句纠错后。")))
                (should (whispr-storage-search "第0句纠错"))
                (should-not (whispr-storage-search "第0句旧词"))))
          (kill-buffer buffer))))))

(ert-deftest whispr-v2-test-end-session-flush-sync-then-async-callback ()
  "停止会议先 flush 再 sync：异步纠错回调仍按 seq-id 精确回写 buffer 与 SQLite。"
  (whispr-v2-test--with-db
    (whispr-v2-test--with-clean-state
      (let ((buffer (whispr-meeting-create "firered" "/tmp/v2.wav" "zh"))
            (deferred-callback nil)
            (whispr--session nil))
        (unwind-protect
            (with-current-buffer buffer
              (let ((whispr--session (list :mode 'meeting :buffer buffer
                                           :state 'running))
                    (whispr-live-refine t)
                    (whispr-live-refine-batch-size 10)
                    (whispr-live-refine-idle-seconds 60.0)
                    (whispr-hotwords nil)
                    (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
                    (whispr-refine-request-function
                     (lambda (_request callback)
                       (setq deferred-callback callback)
                       nil)))
                (whispr-buffer-append-final
                 buffer (list :text "第0句旧词。" :start 0.0 :end 1.0
                              :speaker "spk1" :id 0))
                (whispr-buffer-append-final
                 buffer (list :text "第2句旧词。" :start 1.0 :end 2.0
                              :speaker "spk2" :id 2))
                (should (whispr-refine-enqueue
                         (list :id 0 :text "第0句旧词。" :speaker "spk1") buffer))
                (should (whispr-refine-enqueue
                         (list :id 2 :text "第2句旧词。" :speaker "spk2") buffer))
                ;; 停止会议：flush 只发出异步请求，紧接着 sync 把原文入库
                (whispr--end-session)
                (should (null whispr--session))
                (should (functionp deferred-callback))
                (let* ((id (buffer-local-value 'whispr-storage--session-id buffer))
                       (session (whispr-storage-get-session id)))
                  (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                         (plist-get session :segments))
                                 '(0 2)))
                  (should (equal (mapcar (lambda (seg) (plist-get seg :text))
                                         (plist-get session :segments))
                                 '("第0句旧词。" "第2句旧词。")))
                  ;; 请求此时才返回：按实际 seq-id 回写，首句不丢、不覆写错行
                  (let* ((content
                          "[{\"id\":0,\"text\":\"第0句纠错后。\"}, {\"id\":2,\"text\":\"第2句纠错后。\"}]")
                         (response
                          (json-serialize
                           (list
                            (cons 'choices
                                  (vector
                                   (list
                                    (cons 'message
                                          (list
                                           (cons 'content content))))))))))
                    (funcall deferred-callback response))
                  (should (equal (whispr-v2-test--segment-text buffer 0)
                                 "- [00:00:00] [发言人 1] 第0句纠错后。"))
                  (should (equal (whispr-v2-test--segment-text buffer 2)
                                 "- [00:00:01] [发言人 2] 第2句纠错后。"))
                  (let ((session (whispr-storage-get-session id)))
                    (should (equal (mapcar (lambda (seg) (plist-get seg :text))
                                           (plist-get session :segments))
                                   '("第0句纠错后。" "第2句纠错后。"))))
                  (should (whispr-storage-search "第0句纠错"))
                  (should (whispr-storage-search "第2句纠错"))
                  (should-not (whispr-storage-search "第0句旧词")))))
          (when (buffer-live-p buffer) (kill-buffer buffer)))))))

(ert-deftest whispr-v2-test-refine-curl-key-hidden-and-temp-cleanup ()
  "真实 curl 路径：0600 配置传密钥、argv 无密钥、成功/失败都清理临时文件。"
  (whispr-v2-test--with-db
    (whispr-v2-test--with-clean-state
      (let* ((dir (make-temp-file "whispr-v2-fake-curl-" t))
             (script (expand-file-name "fake-curl" dir))
             (argv-out (expand-file-name "argv.txt" dir))
             (config-out (expand-file-name "config.txt" dir))
             (config-path-out (expand-file-name "config-path.txt" dir))
             (mode-out (expand-file-name "mode.txt" dir))
             (secret "sk-v2-refine-secret-123456")
             (buffer (whispr-v2-test--refine-buffer 2 t)))
        (unwind-protect
            (progn
              (with-temp-file script
                (insert
                 "#!/bin/sh\n"
                 "cfg=\n"
                 "prev=\n"
                 "for a in \"$@\"; do\n"
                 "  printf '%s\\n' \"$a\" >> \"$WHISPR_REFINE_ARGV\"\n"
                 "  if [ \"$prev\" = \"-K\" ]; then\n"
                 "    cfg=\"$a\"\n"
                 "    cp \"$a\" \"$WHISPR_REFINE_CONFIG\"\n"
                 "    ls -l \"$a\" > \"$WHISPR_REFINE_MODE\"\n"
                 "  fi\n"
                 "  prev=\"$a\"\n"
                 "done\n"
                 "printf '%s\\n' \"$cfg\" > \"$WHISPR_REFINE_CONFIG_PATH\"\n"
                 "if [ \"$WHISPR_REFINE_FAIL\" = \"1\" ]; then\n"
                 "  exit 7\n"
                 "fi\n"
                 "printf '%s' '{\"choices\":[{\"message\":{\"content\":\"[{\\\"id\\\":1,\\\"text\\\":\\\"第1段卷帘纠错。\\\"}]\"}}]}'\n"))
              (set-file-modes script #o755)
              (with-current-buffer buffer
                (let* ((whispr-live-refine t)
                       (whispr-live-refine-batch-size 10)
                       (whispr-live-refine-idle-seconds 60.0)
                       (whispr-hotwords nil)
                       (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
                       (whispr-refine-request-function nil)
                       (whispr-llm-curl-program script)
                       (whispr-llm-api-key secret)
                       (whispr-llm-api-format 'openai-chat)
                       (whispr-llm-model "group/deepseek-flash")
                       (whispr-llm-base-url "http://127.0.0.1:3425/v1")
                       (whispr-llm-temperature 0.0)
                       (whispr-llm-max-tokens 1024)
                       (whispr-llm-anthropic-version "2023-06-01")
                       (process-environment
                        (append (list (concat "WHISPR_REFINE_ARGV=" argv-out)
                                      (concat "WHISPR_REFINE_CONFIG=" config-out)
                                      (concat "WHISPR_REFINE_CONFIG_PATH=" config-path-out)
                                      (concat "WHISPR_REFINE_MODE=" mode-out))
                                process-environment))
                       (deadline (+ (float-time) 10.0)))
                  ;; 成功路径
                  (whispr-refine-enqueue
                   (list :id 1 :text "第1段旧词。" :speaker "spk1") buffer)
                  (should (whispr-refine-flush))
                  (while (and (not (string-match-p "卷帘纠错" (buffer-string)))
                              (< (float-time) deadline))
                    (accept-process-output nil 0.05))
                  (should (equal (whispr-v2-test--segment-text buffer 1)
                                 "- [00:00:00] [发言人 1] 第1段卷帘纠错。"))
                  (let ((argv (with-temp-buffer
                                (insert-file-contents argv-out)
                                (buffer-string)))
                        (config (with-temp-buffer
                                  (insert-file-contents config-out)
                                  (buffer-string)))
                        (mode (with-temp-buffer
                                (insert-file-contents mode-out)
                                (buffer-string)))
                        (config-path (string-trim
                                      (with-temp-buffer
                                        (insert-file-contents config-path-out)
                                        (buffer-string)))))
                    ;; argv 只有 -K 配置文件路径，绝无密钥
                    (should (string-match-p "-K" argv))
                    (should (string-match-p "-sS" argv))
                    (should-not (string-match-p (regexp-quote secret) argv))
                    (should-not (string-match-p "Authorization" argv))
                    ;; 必须是 0600
                    (should (string-match-p "^-rw-------" mode))
                    ;; 配置里带完整认证头与 data-binary @临时请求体
                    (should (string-match-p
                             (regexp-quote (concat "Authorization: Bearer " secret))
                             config))
                    (should (string-match-p "data-binary = \"@" config))
                    ;; 进程退出后配置文件与请求体都被清理
                    (should-not (file-exists-p config-path))
                    (when (string-match "data-binary = \"@\\([^\"]+\\)\"" config)
                      (should-not (file-exists-p (match-string 1 config)))))
                  ;; 失败路径：非零退出，原文保留且临时文件同样清理
                  (let ((process-environment
                         (append (list "WHISPR_REFINE_FAIL=1")
                                 process-environment)))
                    (whispr-refine-enqueue
                     (list :id 2 :text "第2段旧词。" :speaker "spk2") buffer)
                    (should (whispr-refine-flush))
                    (let ((fail-deadline (+ (float-time) 10.0))
                          (config-path nil))
                      (while (and (not (and (file-exists-p config-path-out)
                                            (setq config-path
                                                  (string-trim
                                                   (with-temp-buffer
                                                     (insert-file-contents
                                                      config-path-out)
                                                     (buffer-string))))
                                            (not (file-exists-p config-path))))
                                  (< (float-time) fail-deadline))
                        (accept-process-output nil 0.05))
                      (should config-path)
                      (should-not (file-exists-p config-path))))
                  (should (equal (whispr-v2-test--segment-text buffer 2)
                                 "- [00:00:01] [发言人 2] 第2段旧词。")))))
          (ignore-errors (delete-directory dir t)))))))

(provide 'test-whispr-v2)
;;; test-whispr-v2.el ends here
