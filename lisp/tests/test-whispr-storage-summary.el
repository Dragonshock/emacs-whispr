;;; test-whispr-storage-summary.el --- M4 历史库 / 流式纪要 / 导出的 ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; M4 的验收点，覆盖「重启 Emacs 之后用户真的会用到」的整条链路：
;;
;;   1. SQLite：WAL + foreign_keys + FTS5 建库，会话创建、段落追加、
;;      文本修改后索引同步、短查询（LIKE 兜底）与长查询（FTS5）都能命中、
;;      还原成 `whispr-meeting-mode' 缓冲区后时间戳属性完好、删除级联。
;;   2. 缓冲区同步：实时会议写入后整体入库，重复同步不产生重复段落。
;;   3. SSE 解析：OpenAI / Anthropic 两种协议，含跨 chunk 拆 JSON、
;;      逐字节拆 UTF-8 汉字、错误事件、`[DONE]' / `message_stop' 终止。
;;   4. 流式写入：只往 `* AI 会议纪要' 里写，不动 `* 转写正文'，
;;      不抢光标、不污染撤销栈；完成后自动入库；C-c C-k 中断保留部分。
;;   5. 导出：org / md / txt / srt 四种格式逐字符断言（SRT 时间戳精确到毫秒）。
;;   6. 交互入口：`whispr-history' / `whispr-search' 列出、检索、跳回命中句。
;;
;; 运行：
;;   emacs --batch -L lisp -l ert \
;;         -l lisp/tests/test-whispr-storage-summary.el \
;;         -f ert-run-tests-batch-and-exit

;;; Code:

(require 'ert)
(require 'cl-lib)
(require 'whispr-storage)
(require 'whispr-summary)
(require 'whispr-meeting)
(require 'whispr-buffer)
(require 'whispr)

;;;; ============================== 测试工具 ==============================

(defmacro whispr-storage-test--with-db (&rest body)
  "在临时数据库里执行 BODY；Emacs 没有内置 sqlite3 时跳过整个测试。"
  (declare (indent 0) (debug t))
  `(progn
     (skip-unless (whispr-storage-available-p))
     (let* ((dir (make-temp-file "whispr-ert-" t))
            (whispr-db-path (expand-file-name "test.db" dir)))
       (whispr-storage-close)
       (unwind-protect
           (progn ,@body)
         (whispr-storage-close)
         (setq whispr-summary--state nil)
         (ignore-errors (delete-directory dir t))))))

(defmacro whispr-storage-test--with-clean-buffers (&rest body)
  "执行 BODY，结束后杀掉 BODY 期间新建的所有缓冲区。"
  (declare (indent 0) (debug t))
  `(let ((whispr-storage-test--existing (buffer-list)))
     (unwind-protect
         (progn ,@body)
       (dolist (buffer (buffer-list))
         (unless (memq buffer whispr-storage-test--existing)
           (when (buffer-live-p buffer)
             (kill-buffer buffer)))))))

(defun whispr-storage-test--section (buffer heading)
  "返回 BUFFER 里 HEADING 标题下的正文（不含标题行）。"
  (with-current-buffer buffer
    (let ((bounds (whispr-meeting--section heading)))
      (when bounds
        (buffer-substring-no-properties (car bounds) (cdr bounds))))))

(defun whispr-storage-test--feed (format chunks)
  "新建 PARSER，依次喂入 CHUNKS，返回 (EVENTS . RESIDUAL)。"
  (let ((parser (whispr-summary--parser-create :format format))
        (events nil))
    (dolist (chunk chunks)
      (setq events (append events (whispr-summary--sse-parse parser chunk))))
    (cons events (whispr-summary--parser-residual parser))))

(defun whispr-storage-test--byte-chunks (string size)
  "把 STRING 的 UTF-8 字节按每 SIZE 字节切成块（模拟 process-filter 拆包）。"
  (let* ((bytes (encode-coding-string string 'utf-8))
         (total (length bytes))
         (chunks nil)
         (offset 0))
    (while (< offset total)
      (let ((end (min total (+ offset size))))
        (push (substring bytes offset end) chunks)
        (setq offset end)))
    (nreverse chunks)))

(defconst whispr-storage-test--openai-stream
  (concat
   "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n"
   "data: {\"choices\":[{\"delta\":{\"content\":\"我们\"}}]}\n\n"
   "data: {\"choices\":[{\"delta\":{\"content\":\"今天\"}}]}\n\n"
   "data: {\"choices\":[{\"delta\":{\"content\":\"开会。\"}}]}\n\n"
   "data: [DONE]\n\n")
  "一段正常的 OpenAI 流（含一条没有 content 的角色帧）。")

(defconst whispr-storage-test--anthropic-stream
  (concat
   "event: message_start\n"
   "data: {\"type\":\"message_start\",\"message\":{}}\n\n"
   "event: content_block_start\n"
   "data: {\"type\":\"content_block_start\",\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
   "event: content_block_delta\n"
   "data: {\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"我们\"}}\n\n"
   "event: ping\n"
   "data: {\"type\":\"ping\"}\n\n"
   "event: content_block_delta\n"
   "data: {\"type\":\"content_block_delta\",\"delta\":{\"type\":\"text_delta\",\"text\":\"开会。\"}}\n\n"
   "event: message_stop\n"
   "data: {\"type\":\"message_stop\"}\n\n")
  "一段正常的 Anthropic 流（含 message_start / ping 等无关帧）。")

(defconst whispr-storage-test--sample-session
  '(:title "会议 12-15 22:41"
    :engine "sensevoice"
    :audio-path "/tmp/whispr-ert.wav"
    :created-at "2026-12-15T22:41:32+0800"
    :duration 76.0
    :segments ((:seq-id 1 :start 65.0 :end 70.5 :speaker "me"
                :text "早上九点至下午五点。")
               (:seq-id 2 :start 70.5 :end 75.0 :speaker "system"
                :text "OK, let's ship it.")
               (:seq-id 3 :start 75.0 :end 76.0 :speaker nil
                :text "没有说话人标签的句子。"))
    :summaries ((meeting . "一句话概览。")
                (brief . "要点一\n要点二")))
  "四种导出格式断言共用的会话样本。")

;;;; ============================== 1. SQLite + FTS5 ==============================

(ert-deftest whispr-storage-test-wal-foreign-keys-and-fts ()
  "打开数据库即启用 WAL 与外键，并建立 FTS5 索引。"
  (whispr-storage-test--with-db
    (should (equal (whispr-storage-pragma "journal_mode") "wal"))
    (should (= (whispr-storage-pragma "foreign_keys") 1))
    ;; FTS5 编进来时必须真的建出虚拟表（分词器取决于构建，trigram 优先）
    (should (memq whispr-storage--fts '(trigram unicode61)))
    ;; 这台 Emacs 的 SQLite 必须带 FTS5（Emacs 29+ 官方构建默认开启）
    (should whispr-storage--fts)))

(ert-deftest whispr-storage-test-crud-and-search ()
  "建会话、追加段落、改文本、FTS/LIKE 检索、纪要、删除级联。"
  (whispr-storage-test--with-db
    (let* ((id (whispr-storage-create-session
                "会议 12-15 22:41"
                :engine "sensevoice"
                :language "auto"
                :audio-path "/tmp/whispr-ert.wav"
                :created-at "2026-12-15T22:41:32+0800"))
           (s1 (whispr-storage-append-segment
                id "我们今天讨论重构方案。"
                :seq-id 1 :start 65.0 :end 70.5 :speaker "me"))
           (s2 (whispr-storage-append-segment
                id "OK, let's ship it."
                :seq-id 2 :start 70.5 :end 75.0 :speaker "system")))
      (should (> id 0))
      (should (> s1 0))
      (should (> s2 s1))

      ;; 列表
      (let ((sessions (whispr-storage-list-sessions)))
        (should (= (length sessions) 1))
        (should (equal (plist-get (car sessions) :title) "会议 12-15 22:41"))
        (should (= (plist-get (car sessions) :segment-count) 2))
        (should (= (plist-get (car sessions) :duration) 75.0)))

      ;; 读取
      (let ((session (whispr-storage-get-session id)))
        (should (equal (plist-get session :engine) "sensevoice"))
        (should (equal (plist-get session :audio-path) "/tmp/whispr-ert.wav"))
        (should (= (length (plist-get session :segments)) 2))
        (let ((first (car (plist-get session :segments))))
          (should (= (plist-get first :start) 65.0))
          (should (= (plist-get first :end) 70.5))
          (should (equal (plist-get first :speaker) "me"))
          (should (equal (plist-get first :text) "我们今天讨论重构方案。"))))

      ;; 长查询走 FTS5（trigram），短查询走 LIKE 兜底，两者都必须命中
      (should (equal (mapcar (lambda (result) (plist-get result :text))
                             (whispr-storage-search "重构方案"))
                     '("我们今天讨论重构方案。")))
      (should (equal (mapcar (lambda (result) (plist-get result :text))
                             (whispr-storage-search "重构"))
                     '("我们今天讨论重构方案。")))
      (should (equal (mapcar (lambda (result) (plist-get result :text))
                             (whispr-storage-search "ship"))
                     '("OK, let's ship it.")))
      (let ((hit (car (whispr-storage-search "重构方案"))))
        (should (= (plist-get hit :session-id) id))
        (should (= (plist-get hit :start) 65.0))
        (should (equal (plist-get hit :title) "会议 12-15 22:41"))
        (should (equal (plist-get hit :audio-path) "/tmp/whispr-ert.wav")))

      ;; 修改文本：旧词消失、新词可检索
      (whispr-storage-update-segment s2 :text "好，就发版吧。")
      (should (null (whispr-storage-search "ship")))
      (let ((hit (car (whispr-storage-search "发版"))))
        (should (equal (plist-get hit :text) "好，就发版吧。"))
        (should (= (plist-get hit :start) 70.5)))

      ;; 纪要三列
      (should (equal (whispr-storage-save-summary id 'meeting "一句话概览。")
                     "summary_meeting"))
      (whispr-storage-save-summary id "brief" "要点一")
      (let ((session (whispr-storage-get-session id)))
        (should (equal (plist-get session :summary-meeting) "一句话概览。"))
        (should (equal (plist-get session :summary-brief) "要点一"))
        (should (equal (cdr (assq 'brief (plist-get session :summaries)))
                       "要点一")))

      ;; 删除级联：会话、段落、FTS 索引一起消失
      (whispr-storage-delete-session id)
      (should (null (whispr-storage-get-session id)))
      (should (zerop (caar (sqlite-select (whispr-storage--db)
                                          "SELECT COUNT(*) FROM segments"))))
      (should (null (whispr-storage-search "重构方案")))
      (should (null (whispr-storage-list-sessions))))))

(ert-deftest whispr-storage-test-like-fallback-escapes-wildcards ()
  "FTS5 不可用或查询过短时走 LIKE，`%' / `_' 必须当作普通字符。"
  (whispr-storage-test--with-db
    (let* ((id (whispr-storage-create-session "测试" :engine "sensevoice"))
           (whispr-storage--fts nil))
      (whispr-storage-append-segment
       id "进度 100%_完成，路径 C:\\tmp\\whispr。"
       :seq-id 1 :start 0.0 :end 1.0 :speaker "me")
      (should (equal (mapcar (lambda (hit) (plist-get hit :text))
                             (whispr-storage-search "100%_完成"))
                     '("进度 100%_完成，路径 C:\\tmp\\whispr。")))
      ;; `_' 是 LIKE 通配符；不做转义的话 “100%X完成” 会误命中
      (should (null (whispr-storage-search "100%X完成")))
      ;; `\\' 是 LIKE 的转义符本身，也必须当普通字符搜索
      (should (equal (mapcar (lambda (hit) (plist-get hit :text))
                             (whispr-storage-search "C:\\tmp\\whispr"))
                     '("进度 100%_完成，路径 C:\\tmp\\whispr。"))))))

;;;; ============================== 2. 缓冲区同步与还原 ==============================

(ert-deftest whispr-storage-test-sync-buffer-is-idempotent ()
  "实时会议写入后整体入库；重复同步不产生重复段落、不重复建会话。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-ert.wav")))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "今天先对齐目标。" :start 0.0 :end 3.0
                        :speaker "me" :id 1))
          (whispr-buffer-append-final
           buffer (list :text "然后讨论排期。" :start 3.0 :end 6.0
                        :speaker "system" :id 2))
          (let ((id (whispr-storage-sync-buffer buffer)))
            (should (integerp id))
            (should (= id whispr-storage--session-id))
            (should (= (length (plist-get (whispr-storage-get-session id) :segments)) 2))
            ;; 第二次同步：还是两段、一个会话
            (whispr-storage-sync-buffer buffer)
            (should (= (length (plist-get (whispr-storage-get-session id) :segments)) 2))
            (should (= (length (whispr-storage-list-sessions)) 1))
            ;; 缓冲区里删掉一句，同步后数据库也跟着删
            (goto-char (point-min))
            (search-forward "然后讨论排期。")
            (delete-region (line-beginning-position) (line-beginning-position 2))
            (whispr-storage-sync-buffer buffer)
            (should (= (length (plist-get (whispr-storage-get-session id) :segments)) 1))))))))

(ert-deftest whispr-storage-test-restore-keeps-timestamps-and-playback ()
  "还原成会议缓冲区后，每一句都保留时间戳属性，RET 仍能回听原声。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let* ((id (whispr-storage-create-session
                  "历史会议"
                  :engine "sensevoice"
                  :audio-path "/tmp/whispr-ert.wav"
                  :created-at "2026-12-15T22:41:32+0800"))
             (_ (whispr-storage-append-segment
                 id "早上九点至下午五点。"
                 :seq-id 1 :start 65.0 :end 70.5 :speaker "me"))
             (_ (whispr-storage-append-segment
                 id "OK, let's ship it."
                 :seq-id 2 :start 70.5 :end 75.0 :speaker "system"))
             (_ (whispr-storage-save-summary id 'meeting "一句话概览。"))
             (buffer (whispr-storage-open-session id)))
        (with-current-buffer buffer
          (should (eq major-mode 'whispr-meeting-mode))
          (should (= whispr-storage--session-id id))
          (let ((text (buffer-string)))
            (should (string-match-p (regexp-quote "#+TITLE: 历史会议") text))
            (should (string-match-p (regexp-quote "#+AUDIO: /tmp/whispr-ert.wav") text))
            (should (string-match-p (regexp-quote "一句话概览。") text)))
          ;; 第二句的属性
          (goto-char (point-min))
          (should (search-forward "ship it." nil t))
          (let ((line-beg (line-beginning-position)))
            (should (= (get-text-property line-beg 'whispr-start) 70.5))
            (should (= (get-text-property line-beg 'whispr-end) 75.0))
            (should (equal (get-text-property line-beg 'whispr-speaker) "system"))
            (should (equal (get-text-property line-beg 'whispr-audio)
                           "/tmp/whispr-ert.wav"))
            (should (integerp (get-text-property line-beg 'whispr-seg-id))))
          ;; 回车回听原声：拿到的正是这一句的秒数
          ;; 必须 `let*'：lambda 要在 `captured' 已经绑定之后创建才能闭包到它
          (let* ((captured nil)
                 (whispr-meeting-playback-function
                  (lambda (audio start end) (setq captured (list audio start end)))))
            (goto-char (point-min))
            (search-forward "ship it.")
            (whispr-meeting-return)
            (should (equal captured
                           '("/tmp/whispr-ert.wav" 70.5 75.0)))))))))

;;;; ============================== 3. SSE 解析 ==============================

(ert-deftest whispr-summary-test-sse-openai-whole ()
  "OpenAI 整段流：只取 delta.content，`[DONE]' 终止。"
  (let* ((feed (whispr-storage-test--feed
                'openai-chat
                (list (encode-coding-string whispr-storage-test--openai-stream
                                            'utf-8))))
         (events (car feed)))
    (should (equal events
                   '((:text "我们") (:text "今天") (:text "开会。") (:done))))
    (should (equal (cdr feed) ""))))

(ert-deftest whispr-summary-test-sse-openai-byte-by-byte ()
  "逐字节拆包：JSON 与 UTF-8 汉字都被切开，结果必须与整段一致。"
  (let* ((chunks (whispr-storage-test--byte-chunks
                  whispr-storage-test--openai-stream 1))
         (feed (whispr-storage-test--feed 'openai-chat chunks)))
    (should (> (length chunks) 100))
    (should (equal (car feed)
                   '((:text "我们") (:text "今天") (:text "开会。") (:done))))
    (should (equal (cdr feed) ""))
    ;; 每条事件都必须是干净的字符串（没有解码出半个汉字的替换字符）
    (dolist (event (car feed))
      (when (eq (car event) :text)
        (should-not (string-match-p "[\uFFFD]" (cadr event)))))))

(ert-deftest whispr-summary-test-sse-openai-crlf-and-comments ()
  "CRLF、注释行、空行都必须被忽略，不能污染正文。"
  (let* ((stream (concat ": keep-alive\r\n"
                         "\r\n"
                         "data: {\"choices\":[{\"delta\":{\"content\":\"甲\"}}]}\r\n"
                         "\r\n"
                         "data:{\"choices\":[{\"delta\":{\"content\":\"乙\"}}]}\n"
                         "\n"))
         (feed (whispr-storage-test--feed
                'openai-chat (list (encode-coding-string stream 'utf-8)))))
    (should (equal (car feed) '((:text "甲") (:text "乙"))))))

(ert-deftest whispr-summary-test-sse-openai-error-event ()
  "流内错误对象要变成 :error 事件，而不是静默丢弃。"
  (let ((feed (whispr-storage-test--feed
               'openai-chat
               (list (encode-coding-string
                      "data: {\"error\":{\"message\":\"invalid api key\",\"type\":\"auth\"}}\n\n"
                      'utf-8)))))
    (should (equal (car feed) '((:error "invalid api key"))))))

(ert-deftest whispr-summary-test-sse-openai-done-only-once ()
  "重复的 `[DONE]' 只产生一个 :done 事件。"
  (let ((feed (whispr-storage-test--feed
               'openai-chat
               (list (encode-coding-string
                      "data: [DONE]\n\ndata: [DONE]\n\n" 'utf-8)))))
    (should (equal (car feed) '((:done))))))

(ert-deftest whispr-summary-test-sse-anthropic-whole ()
  "Anthropic 整段流：只取 text_delta，`message_stop' 终止。"
  (let ((feed (whispr-storage-test--feed
               'anthropic-messages
               (list (encode-coding-string whispr-storage-test--anthropic-stream
                                           'utf-8)))))
    (should (equal (car feed) '((:text "我们") (:text "开会。") (:done))))
    (should (equal (cdr feed) ""))))

(ert-deftest whispr-summary-test-sse-anthropic-split ()
  "按 5 字节切块：跨 chunk 的 JSON 与多字节汉字都要正确拼接。"
  (let* ((chunks (whispr-storage-test--byte-chunks
                  whispr-storage-test--anthropic-stream 5))
         (feed (whispr-storage-test--feed 'anthropic-messages chunks)))
    (should (> (length chunks) 20))
    (should (equal (car feed) '((:text "我们") (:text "开会。") (:done))))
    (should (equal (cdr feed) ""))))

(ert-deftest whispr-summary-test-sse-anthropic-error-event ()
  "Anthropic 的 `{\"type\":\"error\"...}' 帧变成 :error 事件。"
  (let ((feed (whispr-storage-test--feed
               'anthropic-messages
               (list (encode-coding-string
                      (concat "event: error\n"
                              "data: {\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\",\"message\":\"Overloaded\"}}\n\n")
                      'utf-8)))))
    (should (equal (car feed) '((:error "Overloaded"))))))

(ert-deftest whispr-summary-test-sse-ignores-unknown-frames ()
  "没有 content 的增量帧（角色帧、ping、未知类型）不产生任何事件。"
  (should (equal (car (whispr-storage-test--feed
                       'openai-chat
                       (list (encode-coding-string
                              "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\"}}]}\n\n"
                              'utf-8))))
                 nil))
  (should (equal (car (whispr-storage-test--feed
                       'anthropic-messages
                       (list (encode-coding-string
                              "data: {\"type\":\"ping\"}\n\n" 'utf-8))))
                 nil)))

(ert-deftest whispr-summary-test-sse-malformed-json-is-an-error ()
  "坏 JSON 行产生 :error，解析器不崩、残行缓冲清空。"
  (let ((feed (whispr-storage-test--feed
               'openai-chat
               (list (encode-coding-string "data: {not json\n\n" 'utf-8)))))
    (should (= (length (car feed)) 1))
    (should (eq (car (car (car feed))) :error))
    (should (equal (cdr feed) ""))))

;;;; ============================== 4. 流式写入会议缓冲区 ==============================

(ert-deftest whispr-summary-test-stream-writes-only-summary-section ()
  "流式正文只写 `* AI 会议纪要'；不碰正文区、不抢光标、不污染撤销栈。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-ert.wav")))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "第一句正文。" :start 0.0 :end 2.0
                        :speaker "me" :id 1))
          (whispr-buffer-append-final
           buffer (list :text "第二句正文。" :start 2.0 :end 4.0
                        :speaker "system" :id 2))
          ;; 用户把光标停在正文中间（模拟「正在读上面的字」）
          (goto-char (point-min))
          (search-forward "第二句")
          (setq buffer-undo-list nil)
          (let ((point-before (point))
                (body-before (whispr-storage-test--section
                              buffer whispr-meeting--transcript-heading)))
            (setq whispr-summary--state
                  (whispr-summary--begin buffer 'meeting))
            (whispr-summary--handle-events '((:text "一句话") (:text "概览。")))
            ;; 1. 光标没动
            (should (= (point) point-before))
            ;; 2. 正文区一字未变
            (should (equal (whispr-storage-test--section
                            buffer whispr-meeting--transcript-heading)
                           body-before))
            ;; 3. 纪要区里出现子标题与正文
            (let ((summary (whispr-storage-test--section
                            buffer whispr-meeting--summary-heading)))
              (should (string-match-p "\\*\\* 会议纪要" summary))
              (should (string-match-p "一句话概览。" summary))
              (should-not (string-match-p "转写正文" summary)))
            ;; 4. 撤销栈没有被流式写入污染
            (should (null buffer-undo-list))
            ;; 5. 完成后自动入库（正文两段 + meeting 纪要）
            (whispr-summary--handle-events '((:done)))
            (should (null whispr-summary--state))
            (should (= (point) point-before))
            (let* ((id whispr-storage--session-id)
                   (session (whispr-storage-get-session id)))
              (should (integerp id))
              (should (= (length (plist-get session :segments)) 2))
              (should (equal (plist-get session :summary-meeting) "一句话概览。")))))))))

(defun whispr-storage-test--string-matches (regexp string)
  "STRING 中所有匹配 REGEXP 的片段列表。"
  (let ((start 0)
        (matches nil))
    (while (string-match regexp string start)
      (push (match-string 0 string) matches)
      (setq start (match-end 0)))
    matches))

(ert-deftest whispr-summary-test-regenerate-overwrites-same-subheading ()
  "同名子标题再次生成时覆盖旧内容，而不是越堆越多。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" nil)))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "正文。" :start 0.0 :end 1.0 :speaker "me" :id 1))
          (setq whispr-summary--state (whispr-summary--begin buffer 'brief))
          (whispr-summary--handle-events '((:text "旧要点")))
          (whispr-summary--handle-events '((:done)))
          (setq whispr-summary--state (whispr-summary--begin buffer 'brief))
          (whispr-summary--handle-events '((:text "新要点")))
          (whispr-summary--handle-events '((:done)))
          (let ((summary (whispr-storage-test--section
                          buffer whispr-meeting--summary-heading)))
            (should (string-match-p "新要点" summary))
            (should-not (string-match-p "旧要点" summary))
            (should (= (length (whispr-storage-test--string-matches
                               "\\*\\* 要点速览" summary))
                       1))
            (should (equal (plist-get (whispr-storage-get-session
                                       whispr-storage--session-id)
                                      :summary-brief)
                           "新要点"))))))))

(ert-deftest whispr-summary-test-abort-keeps-partial-and-saves ()
  "C-c C-k 中断后：状态清空、已生成文字保留并注明中断、部分内容入库。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" nil)))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "正文。" :start 0.0 :end 1.0 :speaker "me" :id 1))
          (setq whispr-summary--state (whispr-summary--begin buffer 'brief))
          (whispr-summary--handle-events '((:text "要点一")))
          (whispr-summary-abort)
          (should (null whispr-summary--state))
          (let ((summary (whispr-storage-test--section
                          buffer whispr-meeting--summary-heading)))
            (should (string-match-p "要点一" summary))
            (should (string-match-p "已中断" summary)))
          ;; 中断同样入库（部分结果比丢掉好）
          (should (equal (plist-get (whispr-storage-get-session
                                     whispr-storage--session-id)
                                    :summary-brief)
                         "要点一")))))))

;;; ============================== 5. 四种导出格式 ==============================

(ert-deftest whispr-export-test-org ()
  "Org 导出：元信息 + `* 转写正文' + `* AI 会议纪要'。"
  (should (equal
           (whispr-meeting-render whispr-storage-test--sample-session 'org)
           (concat
            "#+TITLE: 会议 12-15 22:41\n"
            "#+DATE: 2026-12-15T22:41:32+0800\n"
            "#+ENGINE: sensevoice\n"
            "#+AUDIO: /tmp/whispr-ert.wav\n"
            "\n"
            "* 转写正文\n"
            "- [00:01:05] [我] 早上九点至下午五点。\n"
            "- [00:01:10] [对方] OK, let's ship it.\n"
            "- [00:01:15] 没有说话人标签的句子。\n"
            "* AI 会议纪要\n"
            "\n"
            "** 会议纪要\n"
            "\n"
            "一句话概览。\n"
            "\n"
            "** 要点速览\n"
            "\n"
            "要点一\n"
            "要点二\n"))))

(ert-deftest whispr-export-test-markdown ()
  "Markdown 导出：标题、元信息列表、转写列表与三级纪要小标题。"
  (should (equal
           (whispr-meeting-render whispr-storage-test--sample-session 'md)
           (concat
            "# 会议 12-15 22:41\n"
            "\n"
            "- 日期：2026-12-15T22:41:32+0800\n"
            "- 引擎：sensevoice\n"
            "- 原声：/tmp/whispr-ert.wav\n"
            "\n"
            "## 转写正文\n"
            "\n"
            "- **[00:01:05] 我**：早上九点至下午五点。\n"
            "- **[00:01:10] 对方**：OK, let's ship it.\n"
            "- **[00:01:15]**：没有说话人标签的句子。\n"
            "\n"
            "## AI 会议纪要\n"
            "\n"
            "### 会议纪要\n"
            "\n"
            "一句话概览。\n"
            "\n"
            "### 要点速览\n"
            "\n"
            "要点一\n"
            "要点二\n"))))

(ert-deftest whispr-export-test-txt ()
  "TXT 导出：纯文本、无 Markdown 标记。"
  (should (equal
           (whispr-meeting-render whispr-storage-test--sample-session 'txt)
           (concat
            "会议 12-15 22:41\n"
            "2026-12-15T22:41:32+0800\n"
            "\n"
            "== 转写正文 ==\n"
            "[00:01:05] 我：早上九点至下午五点。\n"
            "[00:01:10] 对方：OK, let's ship it.\n"
            "[00:01:15] 没有说话人标签的句子。\n"
            "\n"
            "== AI 会议纪要 ==\n"
            "\n"
            "【会议纪要】\n"
            "一句话概览。\n"
            "\n"
            "【要点速览】\n"
            "要点一\n"
            "要点二\n"))))

(ert-deftest whispr-export-test-srt ()
  "SRT 导出：序号 + `HH:MM:SS,mmm --> HH:MM:SS,mmm' + 文本。"
  (should (equal
           (whispr-meeting-render whispr-storage-test--sample-session 'srt)
           (concat
            "1\n"
            "00:01:05,000 --> 00:01:10,500\n"
            "我：早上九点至下午五点。\n"
            "\n"
            "2\n"
            "00:01:10,500 --> 00:01:15,000\n"
            "对方：OK, let's ship it.\n"
            "\n"
            "3\n"
            "00:01:15,000 --> 00:01:16,000\n"
            "没有说话人标签的句子。\n"))))

(ert-deftest whispr-export-test-srt-timestamp-format ()
  "毫秒时间戳的进位与补零（0 / 3661.007 / 2.5）。"
  (should (equal (whispr-meeting-format-timestamp-ms 0) "00:00:00,000"))
  (should (equal (whispr-meeting-format-timestamp-ms 3661.007) "01:01:01,007"))
  (should (equal (whispr-meeting-format-timestamp-ms 2.5) "00:00:02,500"))
  (should (equal (whispr-meeting-format-timestamp-ms 59.9995) "00:01:00,000")))

(ert-deftest whispr-export-test-rejects-unknown-format ()
  "未知格式报错，不能静默降级成 org。"
  (should (null (whispr-meeting-normalize-format 'pdf)))
  (should-error (whispr-meeting-render whispr-storage-test--sample-session 'pdf)
                :type 'user-error))

(ert-deftest whispr-export-test-writes-current-meeting-buffer ()
  "`whispr-export' 把当前会议缓冲区写进文件并返回路径。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-ert.wav"))
            (file (make-temp-file "whispr-export-" nil ".srt")))
        (unwind-protect
            (progn
              (with-current-buffer buffer
                (whispr-buffer-append-final
                 buffer (list :text "早上九点。" :start 65.0 :end 70.5
                              :speaker "me" :id 1))
                (should (equal (whispr-export 'srt file) file)))
              (with-temp-buffer
                (insert-file-contents file)
                (should (equal (buffer-string)
                               (concat "1\n"
                                       "00:01:05,000 --> 00:01:10,500\n"
                                       "我：早上九点。\n")))))
          (kill-buffer buffer)
          (ignore-errors (delete-file file)))))))

(ert-deftest whispr-export-test-renders-stored-session ()
  "显式传入会话 plist 时，在任意缓冲区里都能导出（历史列表用这条路径）。"
  (whispr-storage-test--with-db
    (let ((file (make-temp-file "whispr-export-" nil ".md")))
      (unwind-protect
          (with-temp-buffer
            (should (equal (whispr-export "md" file whispr-storage-test--sample-session)
                           file))
            (with-temp-buffer
              (insert-file-contents file)
              (should (equal (buffer-string)
                             (whispr-meeting-render
                              whispr-storage-test--sample-session 'md)))))
        (ignore-errors (delete-file file))))))

;;;; ============================== 6. 交互入口 ==============================

(ert-deftest whispr-storage-test-history-and-search-ui ()
  "`whispr-history' 列出会话，`whispr-search' 命中后能跳回那一句。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let* ((id (whispr-storage-create-session
                  "会议 A" :engine "sensevoice"
                  :audio-path "/tmp/whispr-ert.wav"
                  :created-at "2026-12-15T22:41:32+0800"))
             (_ (whispr-storage-append-segment
                 id "我们今天讨论重构方案。"
                 :seq-id 1 :start 65.0 :end 70.5 :speaker "me"))
             (history nil)
             (results nil)
             (opened nil)
             (segment-id nil))
        ;; 1. 历史列表
        (whispr-history)
        (setq history (get-buffer "*whispr-history*"))
        (with-current-buffer history
          (should (eq major-mode 'whispr-history-mode))
          (should (= (length tabulated-list-entries) 1))
          (should (equal (caar tabulated-list-entries) id))
          ;; RET 打开当前行 → 还原成会议缓冲区
          (goto-char (point-min))
          (whispr-history-open)
          (setq opened (current-buffer))
          (should (eq major-mode 'whispr-meeting-mode))
          (should (string-match-p "我们今天讨论重构方案" (buffer-string)))
          (kill-buffer opened))
        (setq opened nil)
        ;; 2. 全文检索
        (setq segment-id (plist-get (car (whispr-storage-search "重构方案")) :segment-id))
        (whispr-search "重构方案")
        (setq results (get-buffer "*whispr-search*"))
        (with-current-buffer results
          (should (eq major-mode 'whispr-search-mode))
          (should (= (length tabulated-list-entries) 1))
          (should (equal (car (caar tabulated-list-entries)) id))
          (goto-char (point-min))
          (whispr-search-open)
          (setq opened (current-buffer))
          (should (eq major-mode 'whispr-meeting-mode))
          ;; 光标正好落在命中的那一句上
          (should (equal (get-text-property (point) 'whispr-seg-id) segment-id))
          (should (string-match-p "重构方案" (buffer-string))))
        (when (buffer-live-p opened) (kill-buffer opened))))))

(ert-deftest whispr-summary-test-request-shape ()
  "请求构造：OpenAI / Anthropic 的 URL、头与 JSON 字段。"
  (let* ((whispr-llm-api-format 'openai-chat)
         (whispr-llm-model "test-model")
         (whispr-llm-base-url "http://127.0.0.1:11434/v1/")
         (whispr-llm-api-key nil)
         (request (whispr-summary-request 'meeting "正文")))
    (should (equal (plist-get request :url)
                   "http://127.0.0.1:11434/v1/chat/completions"))
    (should (member "Content-Type: application/json" (plist-get request :headers)))
    (should-not (cl-some (lambda (header) (string-prefix-p "Authorization:" header))
                         (plist-get request :headers)))
    (let ((body (json-parse-string (plist-get request :body)
                                   :object-type 'alist :array-type 'list)))
      (should (equal (alist-get 'model body) "test-model"))
      (should (eq (alist-get 'stream body) t))
      (should (= (length (alist-get 'messages body)) 2))
      (should (string-match-p "正文" (alist-get 'content (cadr (alist-get 'messages body)))))))
  (let* ((whispr-llm-api-format 'anthropic-messages)
         (whispr-llm-model nil)
         (whispr-llm-base-url "https://api.anthropic.com/v1")
         (whispr-llm-api-key "sk-test")
         (request (whispr-summary-request 'brief "正文")))
    (should (equal (plist-get request :url) "https://api.anthropic.com/v1/messages"))
    (should (member "x-api-key: sk-test" (plist-get request :headers)))
    (should (cl-some (lambda (header) (string-prefix-p "anthropic-version:" header))
                     (plist-get request :headers)))
    (let ((body (json-parse-string (plist-get request :body)
                                   :object-type 'alist :array-type 'list)))
      (should (integerp (alist-get 'max_tokens body)))
      (should (stringp (alist-get 'system body))))))


;;;; ============================== 7. 端到端收尾 ==============================

(ert-deftest whispr-storage-test-end-session-archives-meeting ()
  "停止会议（`whispr--end-session'）时自动把缓冲区归档进 SQLite。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-ert.wav")))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "归档这一句。" :start 0.0 :end 2.0
                        :speaker "me" :id 1))
          (setq whispr--session (list :mode 'meeting :buffer buffer :state 'running))
          (whispr--end-session)
          (should (null whispr--session))
          (let ((session (whispr-storage-get-session whispr-storage--session-id)))
            (should (= (length (plist-get session :segments)) 1))
            (should (equal (plist-get (car (plist-get session :segments)) :text)
                           "归档这一句。"))
            (should (= (plist-get session :duration) 2.0))))))))

(ert-deftest whispr-summary-test-end-to-end-with-fake-curl ()
  "真正的进程链路：curl 子进程 -> SSE filter -> 缓冲区 -> SQLite。

用一个假的 curl 脚本输出两帧 delta 和 `[DONE]'，验证 `make-process' +
`process-filter' + sentinel 收尾 + 自动入库这一整条线都能跑通。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let* ((dir (make-temp-file "whispr-fake-curl-" t))
             (script (expand-file-name "fake-curl" dir))
             (buffer (whispr-meeting-create "sensevoice" nil)))
        (with-temp-file script
          (insert "#!/bin/sh\n"
                  "printf 'data: {\"choices\":[{\"delta\":{\"content\":\"一句话\"}}]}\\n\\n'\n"
                  "sleep 0.05\n"
                  "printf 'data: {\"choices\":[{\"delta\":{\"content\":\"概览。\"}}]}\\n\\n'\n"
                  "printf 'data: [DONE]\\n\\n'\n"))
        (set-file-modes script #o755)
        (unwind-protect
            (with-current-buffer buffer
              (whispr-buffer-append-final
               buffer (list :text "正文。" :start 0.0 :end 1.0 :speaker "me" :id 1))
              (let ((whispr-llm-curl-program script)
                    (deadline (+ (float-time) 10.0)))
                (whispr-summary-generate 'meeting)
                (while (and whispr-summary--state (< (float-time) deadline))
                  (accept-process-output nil 0.05))
                (should (null whispr-summary--state))
                (should (string-match-p
                         "一句话概览。"
                         (whispr-storage-test--section
                          buffer whispr-meeting--summary-heading)))
                (should (equal
                         (plist-get (whispr-storage-get-session
                                     whispr-storage--session-id)
                                    :summary-meeting)
                         "一句话概览。"))))
          (delete-directory dir t))))))

(ert-deftest whispr-summary-test-api-key-never-in-curl-argv ()
  "安全红线：API Key 只能经 0600 的 curl 配置文件传给 curl。

假 curl 把 argv 抄一份到文件，再把 `-K 配置文件' 的内容照抄一份，
验证：命令行参数里没有密钥，配置文件里只有完整请求头，且权限是 0600。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let* ((dir (make-temp-file "whispr-fake-curl-" t))
             (script (expand-file-name "fake-curl" dir))
             (argv-out (expand-file-name "argv.txt" dir))
             (config-out (expand-file-name "config.txt" dir))
             (mode-out (expand-file-name "mode.txt" dir))
             (secret "sk-whispr-secret-1234567890")
             (buffer (whispr-meeting-create "sensevoice" nil)))
        (with-temp-file script
          (insert "#!/bin/sh\n"
                  "prev=\n"
                  "for a in \"$@\"; do\n"
                  "  printf '%s\\n' \"$a\" >> \"$WHISPR_ARGV_OUT\"\n"
                  "  if [ \"$prev\" = \"-K\" ]; then\n"
                  "    cp \"$a\" \"$WHISPR_CONFIG_OUT\"\n"
                  "    ls -l \"$a\" > \"$WHISPR_MODE_OUT\"\n"
                  "  fi\n"
                  "  prev=$a\n"
                  "done\n"
                  "printf 'data: [DONE]\\n\\n'\n"))
        (set-file-modes script #o755)
        (unwind-protect
            (with-current-buffer buffer
              (whispr-buffer-append-final
               buffer (list :text "正文。" :start 0.0 :end 1.0 :speaker "me" :id 1))
              (let ((whispr-llm-curl-program script)
                    (whispr-llm-api-key secret)
                    (whispr-llm-api-format 'openai-chat)
                    (process-environment
                     (append (list (concat "WHISPR_ARGV_OUT=" argv-out)
                                   (concat "WHISPR_CONFIG_OUT=" config-out)
                                   (concat "WHISPR_MODE_OUT=" mode-out))
                             process-environment))
                    (deadline (+ (float-time) 10.0)))
                (whispr-summary-generate 'meeting)
                (while (and whispr-summary--state (< (float-time) deadline))
                  (accept-process-output nil 0.05))
                (should (null whispr-summary--state))
                (let ((argv (with-temp-buffer
                              (insert-file-contents argv-out)
                              (buffer-string))))
                  (should (string-match-p "-K" argv))
                  (should-not (string-match-p (regexp-quote secret) argv))
                  (should-not (string-match-p "Authorization" argv)))
                (let ((config (with-temp-buffer
                                (insert-file-contents config-out)
                                (buffer-string))))
                  (should (string-match-p
                           (regexp-quote (concat "Authorization: Bearer " secret))
                           config))
                  (should (string-match-p "data-binary = \"@" config)))
                (let ((mode (with-temp-buffer
                              (insert-file-contents mode-out)
                              (buffer-string))))
                  (should (string-match-p "^-rw-------" mode)))))
          (delete-directory dir t))))))

(ert-deftest whispr-summary-test-launch-failure-cleans-up ()
  "curl 不存在时：报清晰的 user-error，状态清空，不留下空的纪要小标题。"
  (whispr-storage-test--with-db
    (whispr-storage-test--with-clean-buffers
      (let ((buffer (whispr-meeting-create "sensevoice" nil)))
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "正文。" :start 0.0 :end 1.0 :speaker "me" :id 1))
          (let ((whispr-llm-curl-program "/nonexistent/whispr-curl"))
            (should-error (whispr-summary-generate 'meeting) :type 'user-error))
          (should (null whispr-summary--state))
          (should (equal (whispr-storage-test--section
                          buffer whispr-meeting--summary-heading)
                         "")))))))

(provide 'test-whispr-storage-summary)
;;; test-whispr-storage-summary.el ends here
