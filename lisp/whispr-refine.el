;;; whispr-refine.el --- 异步微批 LLM 纠错（同音错字 / 中英文专名）  -*- lexical-binding: t; -*-

;;; Commentary:

;; V2 可选的「实时微批纠错」：会议模式每积累若干条定稿段落（或空闲/暂停/
;; 停止时）把这一批段落连同当前热词表用 Magpie 兼容接口送进 LLM 做保守
;; 校对，仅纠正明显同音错字与中英文专有名词，绝不删减、扩写或改写原意。
;;
;; 约束与安全红线：
;;   * 默认关闭（`whispr-live-refine' 为 nil），用户在配置中显式开启；
;;   * 请求头（Authorization / x-api-key）与请求体只写进 0600 权限的临时
;;     curl `-K' 配置文件，绝不出现在进程命令行参数里；进程 sentinel 退出
;;     后无论成功失败一律删除临时文件；
;;   * 模型必须返回严格 JSON 数组 `[{"id": <seq_id>, "text": "..."}]'；
;;     解析容忍 Markdown 代码围栏，但逐项校验 id 必须属于当前批次、文本
;;     非空；任何网络/JSON 失败都静默保留原文，不弹窗打断录音；
;;   * 回写走 `whispr-buffer-replace-segment-text' +
;;     `whispr-storage-update-segment-text'（若已建 session），不抢光标、
;;     不污染撤销栈、保留所有文本属性与 FTS 索引。
;;
;; 测试可通过 `whispr-refine-request-function' 注入离线请求函数，真实路径
;; 用 `make-process' 异步跑 curl。

;;; Code:

(require 'cl-lib)
(require 'subr-x)
(require 'json)
(require 'whispr-buffer)
(require 'whispr-storage)
(require 'whispr-summary)

(declare-function whispr-collect-hotwords "whispr" ())
(defvar whispr-hotwords)

(defgroup whispr-refine nil
  "会议实时微批 LLM 纠错。"
  :group 'whispr
  :prefix "whispr-")

(defcustom whispr-live-refine nil
  "是否开启会议实时微批 LLM 纠错（默认 nil，显式开启）。

开启后每积累 `whispr-live-refine-batch-size' 条定稿段落，或在
`whispr-live-refine-idle-seconds' 秒空闲 / 暂停 / 停止时异步纠错，结果
静默原地回写缓冲区与 SQLite。"
  :type 'boolean
  :group 'whispr-refine)

(defcustom whispr-live-refine-batch-size 4
  "攒够多少条定稿段落后自动触发一批纠错。"
  :type 'integer
  :group 'whispr-refine)

(defcustom whispr-live-refine-idle-seconds 6.0
  "最后一条定稿后空闲多少秒自动冲刷剩余待纠错段落。"
  :type 'number
  :group 'whispr-refine)

(defcustom whispr-refine-connect-timeout 5
  "curl 建立连接的最长秒数（`--connect-timeout'）。"
  :type 'number
  :group 'whispr-refine)

(defcustom whispr-refine-max-time 25
  "curl 单次纠错请求的总时限秒数（`--max-time'），防止请求挂死。"
  :type 'number
  :group 'whispr-refine)

(defcustom whispr-refine-max-inflight 2
  "同时在飞的纠错请求上限；超出的批次留在队列中等待前序完成后自动发送。"
  :type 'integer
  :group 'whispr-refine)

(defvar whispr-refine-request-function nil
  "可注入的请求函数（ERT 离线单测用）。

非 nil 时由它替代真实 curl 进程：函数接收请求 plist（与
`whispr-refine-request' 返回值同构），返回响应 JSON 字符串；若函数接受
第二个参数，也可异步调用 `(funcall FN REQUEST CALLBACK)'。nil（默认）
走真实 `make-process' 异步 curl。")

(defvar whispr-refine--pending nil
  "尚未发送的待纠错段落 plist 列表（:buffer :seq-id :text :speaker :start）。")

(defvar whispr-refine--idle-timer nil
  "等待空闲冲刷的 timer；nil 表示没有。")

(defvar whispr-refine--inflight 0
  "当前已发出但尚未收到完成回调的纠错请求数量。")

(defconst whispr-refine--system-prompt
  "你是一名会议转写的保守校对员。你只做极小、克制的纠错：只允许纠正明显的同音错字，以及参考当前热词表纠正中英文专有名词的识别错误。严禁删减任何内容，严禁扩写，严禁改写原意或调整语序，严禁把正确内容替换成别的说法。不确定时保留原文不动。必须只返回严格 JSON 数组，格式为 [{\"id\": <段落编号>, \"text\": \"<纠错后的正文>\"}]，不要输出任何解释、Markdown 代码围栏或额外文字。"
  "纠错模型的系统 Prompt：严守克制纠错与严格 JSON 数组约束。")

(defun whispr-refine--hotwords ()
  "取当前合并后的热词列表（兼容 `whispr-collect-hotwords' 未加载）。"
  (cond
   ((fboundp 'whispr-collect-hotwords)
    (condition-case nil
        (whispr-collect-hotwords)
      (error nil)))
   ((and (boundp 'whispr-hotwords) whispr-hotwords)
    (let ((value whispr-hotwords))
      (cond
       ((stringp value)
        (delq nil (mapcar (lambda (part)
                            (let ((part (string-trim part)))
                              (unless (string-empty-p part) part)))
                          (split-string value "[,，、\r\n]+" t))))
       ((listp value)
        (delq nil (mapcar (lambda (part)
                            (and (stringp part)
                                 (let ((part (string-trim part)))
                                   (unless (string-empty-p part) part))))
                          value)))
       (t nil))))
   (t nil)))

(defun whispr-refine--user-prompt (batch hotwords)
  "为 BATCH 构造用户提示，HOTWORDS 是当前热词列表。"
  (let* ((items (vconcat
                 (mapcar (lambda (item)
                           (list (cons 'id (plist-get item :seq-id))
                                 (cons 'speaker (or (plist-get item :speaker) ""))
                                 (cons 'text (or (plist-get item :text) ""))))
                         batch)))
         (payload (decode-coding-string
                   (json-serialize items
                                   :null-object :null
                                   :false-object :false)
                   'utf-8)))
    (concat
     "当前热词表（仅作参考，不要无故替换）："
     (if hotwords (string-join hotwords "、") "（空）")
     "\n\n"
     "待校对段落（JSON 数组；每段必须原样返回对应 id，text 为纠错后的正文）：\n"
     payload
     "\n\n"
     "再次强调：只纠正明显同音错字、全大写英文大小写与粘连空格，以及热词表相关的"
     "中英文专有名词，绝不删减、绝不扩写、绝不改写原意；只输出严格 JSON 数组。")))

(defun whispr-refine-request (batch)
  "根据待纠错段落 BATCH 构造一次非流式 LLM 请求 plist。

返回 `(:url URL :headers (\"Header: value\" ...) :body JSON-STRING)'，
复用 `whispr-summary' 的 LLM 配置与密钥解析，完全不接触网络。"
  (let* ((format whispr-llm-api-format)
         (base (string-trim-right whispr-llm-base-url "/+"))
         (model (or whispr-llm-model (whispr-summary--default-model format)))
         (key (whispr-summary--api-key))
         (system whispr-refine--system-prompt)
         (user (whispr-refine--user-prompt batch (whispr-refine--hotwords))))
    (pcase format
      ('openai-chat
       (list :url (concat base "/chat/completions")
             :headers (append '("Content-Type: application/json"
                                "Accept: application/json")
                              (when key
                                (list (concat "Authorization: Bearer " key))))
             :body (json-serialize
                    (list (cons 'model model)
                          (cons 'temperature 0.0)
                          (cons 'messages
                                (vector (list (cons 'role "system")
                                              (cons 'content system))
                                        (list (cons 'role "user")
                                              (cons 'content user)))))
                    :null-object :null :false-object :false)))
      ('anthropic-messages
       (list :url (concat base "/messages")
             :headers (append (list "Content-Type: application/json"
                                    "Accept: application/json"
                                    (concat "anthropic-version: "
                                            whispr-llm-anthropic-version))
                              (when key (list (concat "x-api-key: " key))))
             :body (json-serialize
                    (list (cons 'model model)
                          (cons 'max_tokens whispr-llm-max-tokens)
                          (cons 'temperature 0.0)
                          (cons 'system system)
                          (cons 'messages
                                (vector (list (cons 'role "user")
                                              (cons 'content user)))))
                    :null-object :null :false-object :false)))
      (_ (user-error "whispr：未知的 LLM 协议 %S（可选 openai-chat / anthropic-messages）"
                     format)))))

(defun whispr-refine--strip-fences (text)
  "剥离字符串 TEXT 外层的 Markdown 代码围栏。"
  (let ((s (string-trim (or text ""))))
    (if (string-match-p "\\`[ \t]*```" s)
        (progn
          (setq s (replace-regexp-in-string "\\`[ \t]*```[^\n]*" "" s t t))
          (setq s (replace-regexp-in-string "```[ \t]*\\'" "" s t t))
          (string-trim s))
      s)))

(defun whispr-refine--extract-content (response)
  "从 LLM 原始响应 RESPONSE 中取出模型正文；无法解析返回 nil。"
  (when (stringp response)
    (let* ((cleaned (whispr-refine--strip-fences response))
           (parsed (condition-case nil
                       (json-parse-string cleaned
                                          :object-type 'alist
                                          :array-type 'list
                                          :null-object nil
                                          :false-object nil)
                     (error 'parse-failed))))
      (cond
       ((eq parsed 'parse-failed)
        (unless (string-empty-p cleaned) cleaned))
       ((and (listp parsed)
             (consp (assoc 'error parsed)))
        nil)
       ((and (listp parsed) (assoc 'choices parsed))
        (let* ((choice (car (cdr (assoc 'choices parsed))))
               (message (cdr (assoc 'message choice)))
               (content (cdr (assoc 'content message))))
          (cond
           ((stringp content) content)
           ((and (listp content) (listp (car-safe content)))
            (mapconcat (lambda (part)
                         (or (and (listp part) (cdr (assoc 'text part))) ""))
                       content ""))
           (t nil))))
       ((and (listp parsed) (assoc 'content parsed))
        (let ((blocks (cdr (assoc 'content parsed))))
          (cond
           ((stringp blocks) blocks)
           ((listp blocks)
            (let ((texts
                   (delq nil
                         (mapcar (lambda (block)
                                   (when (and (listp block)
                                              (equal (cdr (assoc 'type block)) "text"))
                                     (let ((text (cdr (assoc 'text block))))
                                       (and (stringp text) text))))
                                 blocks))))
              (when texts (string-join texts ""))))
           (t nil))))
       (t cleaned)))))

(defun whispr-refine--normalize-id (id)
  "把 ID（整数 / 数字字符串 / 浮点整数）规范成整数；不可识别返回 nil。"
  (cond
   ((integerp id) id)
   ((and (floatp id) (= id (truncate id))) (truncate id))
   ((and (stringp id)
         (string-match-p "\\`-?[0-9]+\\'" (string-trim id)))
    (string-to-number (string-trim id)))
   (t nil)))

(defun whispr-refine--parse-corrections (content)
  "解析 CONTENT 为 ((ID . TEXT) ...)；格式非法返回 nil。"
  (when (stringp content)
    (let* ((cleaned (whispr-refine--strip-fences content))
           (parsed (condition-case nil
                       (json-parse-string cleaned
                                          :object-type 'alist
                                          :array-type 'list
                                          :null-object nil
                                          :false-object nil)
                     (error nil))))
      (when (listp parsed)
        (let ((items nil))
          (dolist (item parsed)
            (when (and (listp item)
                       (consp (car item))
                       (consp (cdr item)))
              (let* ((id-raw (cdr (assoc 'id item)))
                     (text (cdr (assoc 'text item)))
                     (id (whispr-refine--normalize-id id-raw))
                     (trimmed (and (stringp text)
                                   (string-trim
                                    (replace-regexp-in-string
                                     "[ \t\r\n]+" " " text)))))
                (when (and id
                           (stringp trimmed)
                           (not (string-empty-p trimmed)))
                  (push (cons id trimmed) items)))))
          (nreverse items))))))

(defun whispr-refine--apply-response (batch response)
  "解析 RESPONSE 并把匹配 BATCH 的纠错原地回写；任何失败静默保留原文。"
  (condition-case nil
      (let* ((content (whispr-refine--extract-content response))
             (corrections (and content
                               (whispr-refine--parse-corrections content))))
        (dolist (pair corrections)
          (let* ((id (car pair))
                 (new-text (cdr pair))
                 (item (cl-find id batch
                                :key (lambda (entry)
                                       (whispr-refine--normalize-id
                                        (plist-get entry :seq-id)))
                                :test #'equal)))
            (when item
              (let* ((buffer (plist-get item :buffer))
                     (seq-id (plist-get item :seq-id))
                     (session-id (and (buffer-live-p buffer)
                                      (with-current-buffer buffer
                                        (and (boundp 'whispr-storage--session-id)
                                             whispr-storage--session-id)))))
                (when (buffer-live-p buffer)
                  (whispr-buffer-replace-segment-text buffer seq-id new-text))
                (when (and session-id
                           (fboundp 'whispr-storage-update-segment-text))
                  (whispr-storage-update-segment-text
                   session-id seq-id new-text))))))
        t)
    (error nil)))

(defun whispr-refine--cleanup-process (process)
  "删除 PROCESS 关联的临时文件并清空引用（幂等）。"
  (let ((body-file (process-get process 'whispr-refine-body-file))
        (config-file (process-get process 'whispr-refine-config-file))
        (out-buffer (process-get process 'whispr-refine-out-buffer)))
    (when (stringp body-file)
      (ignore-errors (delete-file body-file)))
    (when (stringp config-file)
      (ignore-errors (delete-file config-file)))
    (when (buffer-live-p out-buffer)
      (ignore-errors (kill-buffer out-buffer)))
    (process-put process 'whispr-refine-body-file nil)
    (process-put process 'whispr-refine-config-file nil)
    (process-put process 'whispr-refine-out-buffer nil)))

(defun whispr-refine--sentinel (process _event)
  "curl 进程退出时清理临时文件并把响应交给回调（成功/失败都清理）。"
  (when (memq (process-status process) '(exit signal failed closed))
    (unless (process-get process 'whispr-refine-done)
      (process-put process 'whispr-refine-done t)
      (let* ((out-buffer (process-get process 'whispr-refine-out-buffer))
             (callback (process-get process 'whispr-refine-callback))
             (exit (process-exit-status process))
             (output (when (buffer-live-p out-buffer)
                       (with-current-buffer out-buffer
                         (buffer-substring-no-properties
                          (point-min) (point-max))))))
        (whispr-refine--cleanup-process process)
        (when (functionp callback)
          (funcall callback (if (and (integerp exit) (zerop exit))
                                output
                              nil)))))))

(defun whispr-refine--launch-curl (request callback)
  "用 0600 临时 curl `-K' 配置异步发送 REQUEST，结果回调 CALLBACK。"
  (let ((curl (and (stringp whispr-llm-curl-program)
                   (condition-case nil
                       (executable-find whispr-llm-curl-program)
                     (error nil)))))
    (if (not curl)
        (progn
          (when (functionp callback)
            (funcall callback nil))
          nil)
      (let* ((body-file (make-temp-file "whispr-refine-" nil ".json"))
             (config-file (make-temp-file "whispr-refine-" nil ".curlrc"))
             (out-buffer (generate-new-buffer " *whispr-refine-curl*"))
             (args (list curl "-sS"
                         "--connect-timeout"
                         (number-to-string whispr-refine-connect-timeout)
                         "--max-time"
                         (number-to-string whispr-refine-max-time)
                         "-K" config-file)))
        (condition-case nil
            (progn
              (let ((coding-system-for-write 'utf-8-unix))
                (with-temp-file body-file
                  (insert (or (plist-get request :body) "")))
                (with-temp-file config-file
                  (insert (whispr-summary--curl-config request body-file))))
              (set-file-modes body-file #o600)
              (set-file-modes config-file #o600)
              (let ((process
                     (make-process
                      :name "whispr-refine"
                      :command args
                      :coding 'utf-8
                      :buffer out-buffer
                      :connection-type 'pipe
                      :sentinel #'whispr-refine--sentinel
                      :noquery t)))
                (process-put process 'whispr-refine-body-file body-file)
                (process-put process 'whispr-refine-config-file config-file)
                (process-put process 'whispr-refine-out-buffer out-buffer)
                (process-put process 'whispr-refine-callback callback)
                process))
          (error
           (ignore-errors (delete-file body-file))
           (ignore-errors (delete-file config-file))
           (when (buffer-live-p out-buffer)
             (ignore-errors (kill-buffer out-buffer)))
           (when (functionp callback)
             (funcall callback nil))
           nil))))))

(defun whispr-refine--send-request (request callback)
  "发送 REQUEST，收到响应后调用 CALLBACK（离线测试可注入请求函数）。

无论成功、失败还是注入函数抛错，都保证最终恰好调用一次 CALLBACK
（异步函数交出第二个参数回调时由该回调完成），避免调用方计数泄漏。"
  (if whispr-refine-request-function
      (let* ((called nil)
             (wrapped (lambda (response)
                        (unless called
                          (setq called t)
                          (funcall callback response))))
             (async nil)
             (failed nil)
             (result nil))
        (condition-case nil
            (setq result (funcall whispr-refine-request-function request))
          (wrong-number-of-arguments
           (setq async t)
           (unless (condition-case nil
                       (progn
                         (funcall whispr-refine-request-function request wrapped)
                         t)
                     (error (setq failed t) nil))
             (setq async nil)))
          (error (setq failed t)))
        (cond
         ((and (stringp result) (not called))
          (funcall wrapped result))
         ((and (not async) (not called))
          ;; 同步失败 / 返回值非法 / 抛错：显式以 nil 完成，绝不能卡住 inflight
          (funcall wrapped nil))
         ((and failed (not called))
          (funcall wrapped nil)))
        nil)
    (whispr-refine--launch-curl request callback)))

(defun whispr-refine-enqueue (event &optional buffer)
  "把定稿 EVENT 加入微批队列，达到批大小或空闲后自动冲刷。

EVENT 至少带 `:text' 与 `:id'/`:seq'；BUFFER 为所属会议缓冲区（缺省当前）。
也兼容 `(whispr-refine-enqueue BUFFER EVENT)' 的参数顺序。"
  (when (bufferp event)
    (let ((tmp event))
      (setq event buffer
            buffer tmp)))
  (let* ((seq-id (or (plist-get event :id)
                     (plist-get event :seq)
                     (plist-get event :seq-id)))
         (text (plist-get event :text))
         (buf (or buffer (current-buffer))))
    (when (and seq-id
               (stringp text)
               (not (string-empty-p (string-trim text))))
      (setq whispr-refine--pending
            (append whispr-refine--pending
                    (list (list :buffer buf
                                :seq-id seq-id
                                :text text
                                :speaker (plist-get event :speaker)
                                :start (plist-get event :start)))))
      (when whispr-refine--idle-timer
        (ignore-errors (cancel-timer whispr-refine--idle-timer))
        (setq whispr-refine--idle-timer nil))
      (if (>= (length whispr-refine--pending)
              (max 1 whispr-live-refine-batch-size))
          (whispr-refine-flush)
        (setq whispr-refine--idle-timer
              (run-with-idle-timer
               (max 0.01 (float whispr-live-refine-idle-seconds))
               nil #'whispr-refine-flush)))
      t)))

(defun whispr-refine-flush ()
  "立刻把当前积攒的待纠错段落作为一批发送；没有待处理段落时返回 nil。

若在飞请求数已达到 `whispr-refine-max-inflight'，则保留 `pending' 队列
不动，等前序请求完成回调递减计数后自动再次调用本函数冲刷。"
  (interactive)
  (when whispr-refine--idle-timer
    (ignore-errors (cancel-timer whispr-refine--idle-timer))
    (setq whispr-refine--idle-timer nil))
  (when (and whispr-refine--pending
             (< whispr-refine--inflight
                (max 1 whispr-refine-max-inflight)))
    (let ((batch whispr-refine--pending))
      (setq whispr-refine--pending nil)
      (let ((request (condition-case nil
                         (whispr-refine-request batch)
                       (error nil))))
        (if (not request)
            (progn
              ;; 请求构造失败：保留队列顺序，避免静默丢掉待纠错段落
              (setq whispr-refine--pending (append batch whispr-refine--pending))
              nil)
          (let ((done nil))
            (setq whispr-refine--inflight (1+ whispr-refine--inflight))
            (let ((finish
                   (lambda (response)
                     (unless done
                       (setq done t)
                       (when response
                         (condition-case nil
                             (whispr-refine--apply-response batch response)
                           (error nil)))
                       (setq whispr-refine--inflight
                             (max 0 (1- whispr-refine--inflight)))
                       (whispr-refine-flush)))))
              (condition-case nil
                  (whispr-refine--send-request request finish)
                (error (funcall finish nil))))
            t))))))

(provide 'whispr-refine)
;;; whispr-refine.el ends here
