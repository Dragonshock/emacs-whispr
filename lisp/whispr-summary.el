;;; whispr-summary.el --- Elisp 原生流式 AI 会议纪要（OpenAI / Anthropic SSE）  -*- lexical-binding: t; -*-

;;; Commentary:

;; M4-B：不装任何第三方 Elisp 包（不依赖 gptel / request / plz），用
;; `make-process' 跑 `curl -sS -N' 直接消费 SSE 流，把增量文字实时写进
;; 当前会议缓冲区的 `* AI 会议纪要' 标题下。
;;
;;   M-x whispr-summary-generate        ;; 或会议缓冲区里 C-c C-g
;;   M-x whispr-summary-abort           ;; 或 C-c C-k 随时中断
;;
;; 三种内置中文 Prompt：会议纪要（meeting）、要点速览（brief）、
;; 口语润色（polish）。每次生成会在 `* AI 会议纪要' 下建一个
;; `** 会议纪要' / `** 要点速览' / `** 口语润色' 子标题；再次生成会覆盖
;; 同名子标题的内容，而不是越堆越长。
;;
;; 兼容两种线上协议：
;;
;;   openai-chat        POST {base}/chat/completions
;;                      choices[0].delta.content，以 data: [DONE] 结束
;;   anthropic-messages POST {base}/messages
;;                      content_block_delta.text_delta，以 message_stop 结束
;;
;; 默认值是本机 Ollama（`http://127.0.0.1:11434/v1'），开箱即用；换成
;; 任意 OpenAI / Anthropic 兼容端点只需改 `whispr-llm-base-url' 与
;; `whispr-llm-api-key'（字符串、函数或 `auth-source'）。
;;
;; 流式写入的三条纪律与 `whispr-buffer' 一致：不抢用户光标
;; （`save-excursion'）、不污染撤销栈（`buffer-undo-list' 绑成 t）、
;; 绝不写进 `* 转写正文'（只在纪要标题下的 marker 处插入）。

;;; Code:

(require 'cl-lib)
(require 'subr-x)
(require 'json)
(require 'whispr-buffer)
(require 'whispr-meeting)
(require 'whispr-storage)

(declare-function auth-source-search "auth-source" (&rest args))

(defgroup whispr-summary nil
  "AI 会议纪要：异步 SSE 流式生成。"
  :group 'whispr
  :prefix "whispr-summary-")

;;;; ============================== 配置 ==============================

(defcustom whispr-llm-base-url "http://127.0.0.1:11434/v1"
  "LLM 接口的 base URL（不含 `/chat/completions' 或 `/messages'）。

默认是本机 Ollama 的 OpenAI 兼容端点。用 OpenAI 时设为
`https://api.openai.com/v1'，用 Anthropic 时设为
`https://api.anthropic.com/v1'（并把 `whispr-llm-api-format' 改成
`anthropic-messages'）。"
  :type 'string
  :group 'whispr-summary)

(defcustom whispr-llm-api-format 'openai-chat
  "调用 LLM 使用的协议。

`openai-chat' 走 `/chat/completions'（Ollama、OpenAI、DeepSeek、
各类兼容网关）；`anthropic-messages' 走 `/messages'（Anthropic 原生）。"
  :type '(choice (const :tag "OpenAI /chat/completions" openai-chat)
                 (const :tag "Anthropic /messages" anthropic-messages))
  :group 'whispr-summary)

(defcustom whispr-llm-model nil
  "模型名；nil 表示按协议取默认值。

`openai-chat' 默认 `qwen2.5:7b'（Ollama 常见本地模型），
`anthropic-messages' 默认 `claude-sonnet-4-5'。"
  :type '(choice (const :tag "按协议默认" nil) string)
  :group 'whispr-summary)

(defcustom whispr-llm-api-key nil
  "API key；本地 Ollama 不需要，保持 nil 即可。

可以是：nil（不发认证头）、明文字符串、返回字符串的函数，或符号
`auth-source'（用 `auth-source-search' 按 base URL 的主机名查找）。"
  :type '(choice (const :tag "不需要" nil)
                 (string :tag "明文 key")
                 (function :tag "返回 key 的函数")
                 (const :tag "auth-source" auth-source))
  :group 'whispr-summary)

(defcustom whispr-llm-temperature 0.3
  "生成纪要时的采样温度。纪要要忠于原文，所以默认偏保守。"
  :type 'number
  :group 'whispr-summary)

(defcustom whispr-llm-max-tokens 4096
  "Anthropic 协议的 `max_tokens'。"
  :type 'integer
  :group 'whispr-summary)

(defcustom whispr-llm-anthropic-version "2023-06-01"
  "Anthropic 协议要求的 `anthropic-version' 头。"
  :type 'string
  :group 'whispr-summary)

(defcustom whispr-llm-curl-program "curl"
  "执行流式 HTTP 请求的 curl 可执行文件。macOS 自带 `/usr/bin/curl'。"
  :type 'string
  :group 'whispr-summary)

(defcustom whispr-summary-max-chars 60000
  "送进 LLM 的转写文本上限（字符数）。

超出时截断并在末尾注明；小型本地模型上下文有限，宁可有截断提示也
不要因为超长请求直接失败。"
  :type 'integer
  :group 'whispr-summary)

;;;; ============================== Prompt 模板 ==============================

(defconst whispr-summary-prompts
  '((meeting
     . (:system
        "你是一名专业的中文会议记录员。你只根据用户提供的会议转写原文工作，\
绝不编造原文里没有的事实、数字、人名或结论。语言以原文为主（中英混说时\
保留英文术语），风格是克制、准确、可直接归档的书面中文。"
        :instruction
        "请把下面的会议转写整理成一份会议纪要，使用 Markdown 结构，包含：\
\n\n1. 一句话概览\n2. 讨论要点（按主题分组，每个主题一节，保留关键数字、\
人名与术语）\n3. 决策与结论\n4. 待办事项（每条注明负责人与时间，原文没提就\
写「未指定」）\n\n只输出纪要正文，不要复述这些要求。会议转写如下："))
    (brief
     . (:system
        "你是一名高效的中文助理。你只根据用户提供的会议转写原文工作，\
绝不编造。输出要短、要能一眼看完。"
        :instruction
        "请用不超过 8 条要点概括下面这段会议内容，每条一句话、按重要性排序，\
不要编造，不要重复。只输出要点列表。会议转写如下："))
    (polish
     . (:system
        "你是一名严谨的中文文字编辑。你只改写用户提供的转写文字，不添加\
原文没有的信息，不改变原意与结论。"
        :instruction
        "请把下面的会议口语转写润色为通顺、专业、可读的书面中文：保持原意\
与信息量，去掉口头禅、语气词与重复，纠正明显的识别错别字，按语义分段。\
只输出润色后的正文。转写如下：")))
  "三种内置中文 Prompt：会议纪要 / 要点速览 / 口语润色。")

;;;; ============================== 请求构造 ==============================

(defun whispr-summary--default-model (format)
  "协议 FORMAT 的默认模型名。"
  (pcase format
    ('anthropic-messages "claude-sonnet-4-5")
    (_ "qwen2.5:7b")))

(defun whispr-summary--auth-host ()
  "从 `whispr-llm-base-url' 里取出主机名（`auth-source' 用）。"
  (if (and (stringp whispr-llm-base-url)
           (string-match "\\`[a-zA-Z][a-zA-Z0-9+.-]*://\\([^/:]+\\)"
                         whispr-llm-base-url))
      (match-string 1 whispr-llm-base-url)
    "api.anthropic.com"))

(defun whispr-summary--normalize-key (key)
  "把 KEY（可能是函数）规范成字符串或 nil。"
  (cond ((functionp key) (whispr-summary--normalize-key (ignore-errors (funcall key))))
        ((and (stringp key) (not (string-empty-p (string-trim key)))) (string-trim key))
        (t nil)))

(defun whispr-summary--api-key ()
  "解析 `whispr-llm-api-key'：明文 / 函数 / `auth-source' / nil。"
  (let ((key whispr-llm-api-key))
    (cond
     ((null key) nil)
     ((eq key 'auth-source)
      (require 'auth-source nil t)
      (let* ((entry (car (auth-source-search :host (whispr-summary--auth-host)
                                             :max 1
                                             :require '(:secret))))
             (secret (plist-get entry :secret)))
        (whispr-summary--normalize-key secret)))
     (t (whispr-summary--normalize-key key)))))

(defun whispr-summary--normalize-kind (kind)
  "把 KIND（符号或字符串）规范成 meeting / brief / polish。"
  (cond
   ((null kind) 'meeting)
   ((memq kind '(meeting brief polish)) kind)
   ((stringp kind)
    (pcase (downcase (string-trim kind))
      ((or "meeting" "会议纪要") 'meeting)
      ((or "brief" "要点速览" "要点") 'brief)
      ((or "polish" "口语润色" "润色") 'polish)
      (_ (user-error "whispr：未知的纪要类型 %S（可选 meeting / brief / polish）" kind))))
   (t (user-error "whispr：未知的纪要类型 %S（可选 meeting / brief / polish）" kind))))

(defun whispr-summary-request (kind transcript)
  "构造 KIND 类型、基于 TRANSCRIPT 的一次流式请求，返回 plist。

返回 `(:url URL :headers (\"Header: value\" ...) :body JSON-STRING)'，
完全不接触网络，方便测试与排查。"
  (let* ((kind (whispr-summary--normalize-kind kind))
         (prompt (alist-get kind whispr-summary-prompts))
         (system (plist-get prompt :system))
         (instruction (plist-get prompt :instruction))
         (user (concat instruction "\n\n" transcript))
         (key (whispr-summary--api-key))
         (base (string-trim-right whispr-llm-base-url "/+"))
         (format whispr-llm-api-format)
         (model (or whispr-llm-model (whispr-summary--default-model format))))
    (pcase format
      ('openai-chat
       (list :url (concat base "/chat/completions")
             :headers (append '("Content-Type: application/json"
                                "Accept: text/event-stream")
                              (when key (list (concat "Authorization: Bearer " key))))
             :body (json-serialize
                    (list (cons 'model model)
                          (cons 'stream t)
                          (cons 'temperature whispr-llm-temperature)
                          (cons 'messages
                                (vector (list (cons 'role "system")
                                              (cons 'content system))
                                        (list (cons 'role "user")
                                              (cons 'content user)))))
                    :null-object :null :false-object :false)))
      ('anthropic-messages
       (list :url (concat base "/messages")
             :headers (append (list "Content-Type: application/json"
                                    "Accept: text/event-stream"
                                    (concat "anthropic-version: "
                                            whispr-llm-anthropic-version))
                              (when key (list (concat "x-api-key: " key))))
             :body (json-serialize
                    (list (cons 'model model)
                          (cons 'max_tokens whispr-llm-max-tokens)
                          (cons 'stream t)
                          (cons 'temperature whispr-llm-temperature)
                          (cons 'system system)
                          (cons 'messages
                                (vector (list (cons 'role "user")
                                              (cons 'content user)))))
                    :null-object :null :false-object :false)))
      (_ (user-error "whispr：未知的 LLM 协议 %S（可选 openai-chat / anthropic-messages）"
                     format)))))

;;;; ============================== SSE 增量解析 ==============================

(cl-defstruct (whispr-summary--parser (:constructor whispr-summary--parser-create (&key format)))
  "一次 SSE 流的解析状态。"
  format
  (residual "")
  (done nil)
  (errored nil))

(defun whispr-summary--sse-extract (parser payload)
  "从一条已解码的 SSE PAYLOAD 里提取增量事件。

返回事件列表：`(:text STRING)' / `(:done)' / `(:error MESSAGE)'。
PARSER 的 `format' 决定按哪种协议解释。"
  (let ((parsed (condition-case nil
                    (json-parse-string payload
                                       :object-type 'alist
                                       :array-type 'list
                                       :null-object nil
                                       :false-object nil)
                  (error 'whispr-summary-parse-error))))
    (if (eq parsed 'whispr-summary-parse-error)
        (list (list :error (format "无法解析 SSE 数据：%s" payload)))
      (let ((top-error (alist-get 'error parsed)))
        (cond
         ;; 两种协议的错误都可能是顶层 error 对象（OpenAI 的流内错误、
         ;; Anthropic 的 `{"type":"error","error":{"message":...}}'）。
         ((and top-error (not (equal top-error :null)))
          (list (list :error
                      (cond ((stringp top-error) top-error)
                            ((alist-get 'message top-error))
                            (t (format "%S" top-error))))))
         ((eq (whispr-summary--parser-format parser) 'anthropic-messages)
          (whispr-summary--extract-anthropic parser parsed))
         (t (whispr-summary--extract-openai parsed)))))))

(defun whispr-summary--extract-openai (parsed)
  "OpenAI `choices[0].delta.content' 的增量。"
  (let* ((choices (alist-get 'choices parsed))
         (first (car choices))
         (delta (alist-get 'delta first))
         (content (alist-get 'content delta)))
    (if (stringp content)
        (list (list :text content))
      nil)))

(defun whispr-summary--extract-anthropic (parser parsed)
  "Anthropic `content_block_delta.text_delta' 的增量与 `message_stop' 终止。"
  (pcase (alist-get 'type parsed)
    ("content_block_delta"
     (let ((text (alist-get 'text (alist-get 'delta parsed))))
       (if (stringp text) (list (list :text text)) nil)))
    ("content_block_start"
     (let ((text (alist-get 'text (alist-get 'content_block parsed))))
       (if (and (stringp text) (not (string-empty-p text)))
           (list (list :text text))
         nil)))
    ("message_stop"
     (unless (whispr-summary--parser-done parser)
       (setf (whispr-summary--parser-done parser) t)
       (list '(:done))))
    (_ nil)))

(defun whispr-summary--sse-parse-line (parser line)
  "解析一行 SSE LINE，返回事件列表。

容忍 CRLF；忽略注释（`:` 开头）与 `event:' / `id:' / `retry:' 行。
`data:' 后的内容可以是 `[DONE]' 或一条 JSON。"
  (let ((line (if (and (> (length line) 0)
                       (eq (aref line (1- (length line))) ?\r))
                  (substring line 0 -1)
                line)))
    (cond
     ((string-empty-p line) nil)
     ((string-prefix-p ":" line) nil)
     ((string-prefix-p "event:" line) nil)
     ((string-prefix-p "id:" line) nil)
     ((string-prefix-p "retry:" line) nil)
     (t
      (let ((payload (cond ((string-prefix-p "data:" line)
                            (string-trim-left (substring line 5)))
                           (t (string-trim line)))))
        (cond
         ((string-empty-p payload) nil)
         ((equal payload "[DONE]")
          (unless (whispr-summary--parser-done parser)
            (setf (whispr-summary--parser-done parser) t)
            (list '(:done))))
         (t (whispr-summary--sse-extract parser payload))))))))

(defun whispr-summary--sse-parse (parser bytes)
  "把一段原始字节 BYTES 喂给 PARSER，返回本次新产生的完整事件列表。

BYTES 是**未解码的字节**（multibyte 字符串会被先编码成 UTF-8）。只在
换行处切分并整行 `decode-coding-string'，所以一个汉字或一条 JSON 被
拆到两次 `process-filter' 里也不会出现半个字符、半个对象。
解析器自己保存跨 chunk 的残行（`whispr-summary--parser-residual'）。"
  (let* ((bytes (if (multibyte-string-p bytes)
                    (encode-coding-string bytes 'utf-8)
                  bytes))
         (data (concat (whispr-summary--parser-residual parser) bytes))
         (lines nil)
         (rest data)
         pos)
    (while (setq pos (string-search "\n" rest))
      (push (substring rest 0 pos) lines)
      (setq rest (substring rest (1+ pos))))
    (setf (whispr-summary--parser-residual parser) rest)
    (let ((events nil))
      (dolist (line (nreverse lines))
        (setq events (append events
                             (whispr-summary--sse-parse-line
                              parser (decode-coding-string line 'utf-8)))))
      events)))

;;;; ============================== 转写正文取值 ==============================

(defun whispr-summary--transcript (&optional buffer)
  "把 BUFFER（默认当前）的 `* 转写正文' 拼成送给 LLM 的纯文本。

每句一行 `[HH:MM:SS] 我 文本'；超过 `whispr-summary-max-chars' 时截断
并标注，避免小模型上下文溢出后整次请求失败。"
  (let* ((session (whispr-meeting-buffer-session (or buffer (current-buffer))))
         (lines (mapcar (lambda (segment)
                          (let ((label (whispr-buffer-speaker-label
                                        (plist-get segment :speaker))))
                            (format "[%s]%s %s"
                                    (whispr-buffer-format-timestamp
                                     (plist-get segment :start))
                                    (if label (format " %s" label) "")
                                    (plist-get segment :text))))
                        (plist-get session :segments)))
         (text (mapconcat #'identity lines "\n")))
    (if (> (length text) whispr-summary-max-chars)
        (concat (substring text 0 whispr-summary-max-chars)
                "\n……（转写过长，已截断）")
      text)))

;;;; ============================== 流式写缓冲区 ==============================

(defvar whispr-summary--state nil
  "当前正在进行的生成状态 plist；nil 表示空闲。

键：:buffer（目标缓冲区）、:kind（纪要类型）、:marker（正文写入点）、
:text（已收到的正文）、:parser（SSE 解析器）、:process（curl 进程）。")

(defun whispr-summary--ensure-heading ()
  "把 `* AI 会议纪要' 标题补上，并返回标题行之后的位置。

只做插入，不改动 `* 转写正文' 的任何内容。"
  (goto-char (point-min))
  (if (re-search-forward
       (concat "^" (regexp-quote whispr-meeting--summary-heading) "[ \t]*$")
       nil t)
      (min (point-max) (1+ (line-end-position)))
    (goto-char (point-max))
    (unless (bolp) (insert "\n"))
    (insert "\n" whispr-meeting--summary-heading "\n")
    (point)))

(defun whispr-summary--section-end (start)
  "从 START 开始的纪要区结束位置（下一个顶层标题之前）。"
  (save-excursion
    (goto-char start)
    (if (re-search-forward "^\\* " nil t)
        (line-beginning-position)
      (point-max))))

(defun whispr-summary--prepare-target (buffer kind)
  "在 BUFFER 的纪要区准备 KIND 的落笔点。

返回 `(:anchor POS :heading-start POS-OR-NIL)'：`:anchor' 是流式写入点；
`:heading-start' 非 nil 表示这里的 `** 会议纪要' 小标题是本次新建的
（启动失败时可以整段撤回），nil 表示复用/清空了已有的同名小标题。"
  (with-current-buffer buffer
    (save-excursion
      (let* ((inhibit-read-only t)
             (buffer-undo-list t)
             (label (whispr-meeting--summary-label kind))
             (start (whispr-summary--ensure-heading))
             (end (whispr-summary--section-end start))
             (sub-re (concat "^\\*\\* " (regexp-quote label) "[ \t]*$")))
        (goto-char start)
        (if (re-search-forward sub-re end t)
            (let* ((body-start (min (point-max) (1+ (line-end-position))))
                   (body-end (save-excursion
                               (goto-char body-start)
                               (if (re-search-forward "^\\*\\* " end t)
                                   (line-beginning-position)
                                 end))))
              (delete-region body-start body-end)
              (list :anchor body-start :heading-start nil))
          (goto-char end)
          (let ((trim-start (save-excursion (skip-chars-backward " \t\n" start)
                                            (point))))
            (when (< trim-start end)
              (delete-region trim-start end))
            (goto-char trim-start)
            (insert (if (bolp) "" "\n") "** " label "\n\n")
            (list :anchor (point) :heading-start trim-start)))))))

(defun whispr-summary--begin (buffer kind)
  "为 BUFFER 的 KIND 纪要准备落笔点，返回全新的流状态 plist。"
  (let* ((target (whispr-summary--prepare-target buffer kind))
         (marker (copy-marker (plist-get target :anchor) t)))
    (list :buffer buffer
          :kind kind
          :marker marker
          :heading-start (plist-get target :heading-start)
          :text ""
          :parser (whispr-summary--parser-create :format whispr-llm-api-format)
          :process nil)))

(defun whispr-summary--cancel-target (state)
  "撤回 STATE 里刚为本次生成新建、且一个字都没写的纪要小标题。

只在启动请求就失败时用：避免缓冲区里留下孤零零的 `** 会议纪要'。
已有同名小标题（用户此前生成过）时不删除任何东西。"
  (when (and state
             (buffer-live-p (plist-get state :buffer))
             (string-empty-p (string-trim (or (plist-get state :text) "")))
             (plist-get state :heading-start))
    (with-current-buffer (plist-get state :buffer)
      (save-excursion
        (let ((inhibit-read-only t)
              (buffer-undo-list t))
          (delete-region (plist-get state :heading-start)
                         (marker-position (plist-get state :marker))))))))

(defun whispr-summary--insert-text (text)
  "把 TEXT 追加到当前流式写入点。

不移动用户光标（`save-excursion'）、不记撤销（`buffer-undo-list' 为 t）、
不碰 `* 转写正文'。流已经结束时什么也不做。"
  (let ((state whispr-summary--state))
    (when (and state (stringp text) (not (string-empty-p text)))
      (let ((buffer (plist-get state :buffer))
            (marker (plist-get state :marker)))
        (when (buffer-live-p buffer)
          (with-current-buffer buffer
            (save-excursion
              (let ((inhibit-read-only t)
                    (buffer-undo-list t))
                (goto-char marker)
                (insert text)
                (move-marker marker (point))))))
        (setq whispr-summary--state
              (plist-put whispr-summary--state :text
                         (concat (or (plist-get whispr-summary--state :text) "")
                                 text)))))))

(defun whispr-summary--finish (status &optional note)
  "结束当前流：STATUS 为 `done' / `aborted' / `error'。

把正文末尾补一个换行，`done' 与 `aborted' 都把已生成的内容存进历史库，
然后清空状态。可重复调用。"
  (let ((state whispr-summary--state))
    (when state
      (setq whispr-summary--state nil)
      (let ((buffer (plist-get state :buffer))
            (kind (plist-get state :kind))
            (text (or (plist-get state :text) ""))
            (marker (plist-get state :marker)))
        (when (buffer-live-p buffer)
          (with-current-buffer buffer
            (save-excursion
              (let ((inhibit-read-only t)
                    (buffer-undo-list t))
                (goto-char marker)
                (when (string-empty-p (string-trim text))
                  (insert "（没有生成任何内容）"))
                (insert "\n")
                (when (eq status 'aborted)
                  (insert "（已中断，以上为已生成的部分）\n")))))
          (when (and (memq status '(done aborted))
                     (not (string-empty-p (string-trim text))))
            (condition-case err
                (let ((session-id (whispr-storage-ensure-session buffer)))
                  (whispr-storage-save-summary session-id kind (string-trim text)))
              (error (message "whispr：纪要保存失败：%s"
                              (error-message-string err))))))
        (message "whispr：%s"
                 (or note
                     (pcase status
                       ('done "AI 纪要已生成并保存")
                       ('aborted "已中断（保留已生成的部分）")
                       (_ "AI 纪要生成失败"))))))))

(defun whispr-summary--handle-events (events)
  "把解析出来的 EVENTS 作用到界面上。"
  (dolist (event events)
    (pcase event
      (`(:text ,text) (whispr-summary--insert-text text))
      (`(:done) (whispr-summary--finish 'done))
      (`(:error ,message)
       (whispr-summary--finish 'error (format "AI 纪要生成失败：%s" message))))))

;;;; ============================== 进程管理 ==============================

(defun whispr-summary--filter (process chunk)
  "curl 的 process-filter：按 SSE 逐行解析并实时写入缓冲区。"
  (let ((parser (process-get process 'whispr-sse-parser)))
    (when parser
      (whispr-summary--handle-events (whispr-summary--sse-parse parser chunk)))))

(defun whispr-summary--sentinel (process _event)
  "curl 退出时收尾：正常退出视为完成，非零退出给出可操作的提示。"
  (when (memq (process-status process) '(exit signal failed closed))
    (let ((body-file (process-get process 'whispr-body-file))
          (config-file (process-get process 'whispr-config-file))
          (aborted (process-get process 'whispr-aborted)))
      (when body-file (ignore-errors (delete-file body-file)))
      (when config-file (ignore-errors (delete-file config-file)))
      (when (and whispr-summary--state
                 (eq process (plist-get whispr-summary--state :process)))
        (let* ((exit (process-exit-status process))
               (status (cond (aborted 'aborted)
                             ((and (integerp exit) (zerop exit)) 'done)
                             (t 'error))))
          (whispr-summary--finish
           status
           (pcase status
             ('aborted "已中断（保留已生成的部分）")
             ('done "AI 纪要已生成并保存")
             (_ (format "AI 纪要生成中断（curl 退出码 %s，检查 %s 是否可达）"
                        exit whispr-llm-base-url)))))))))

(defun whispr-summary--curl-quote (string)
  "把 STRING 变成 curl 配置文件里安全的双引号值。

反斜杠与双引号都转义，换行一律压成空格：配置文件是按行解析的。"
  (let ((escaped (replace-regexp-in-string
                  "[\"\\\\]" (lambda (match) (concat "\\" match))
                  (or string "") t t)))
    (concat "\"" (replace-regexp-in-string "[\r\n]+" " " escaped t t) "\"")))

(defun whispr-summary--curl-config (request body-file)
  "生成 curl 配置文件的内容：URL、请求头、请求体都只写在这里。

配置文件由 `whispr-summary--launch' 以 0600 权限创建，并且只把文件路径
交给 curl（`-K FILE'）。API Key 因此永远不会出现在进程命令行上。"
  (concat
   (format "url = %s\n" (whispr-summary--curl-quote (plist-get request :url)))
   (mapconcat (lambda (header)
                (format "header = %s\n"
                        (whispr-summary--curl-quote header)))
              (plist-get request :headers)
              "")
   (format "data-binary = %s\n"
           (whispr-summary--curl-quote (concat "@" body-file)))))

(defun whispr-summary--launch (request)
  "用 `curl -sS -N' 发起 REQUEST，返回进程对象。

请求体写进临时文件用 `data-binary = @file' 传入：转写很长时也不会撞上
命令行参数长度上限，也不需要任何 shell 转义。

URL 与全部请求头（含 `Authorization' / `x-api-key'）都写进一个 0600
权限的临时 curl 配置文件，命令行上只有 `-K 配置文件路径'：本机其他用户
即使 `ps aux' 也看不到 API Key。两个临时文件都在进程退出时删掉。"
  (let* ((curl (or (executable-find whispr-llm-curl-program)
                   (user-error "whispr：找不到 %s（macOS 自带的 /usr/bin/curl 即可）"
                               whispr-llm-curl-program)))
         (body-file (make-temp-file "whispr-llm-" nil ".json"))
         (config-file (make-temp-file "whispr-llm-" nil ".curlrc"))
         (args (list curl "-sS" "-N" "-K" config-file))
         process)
    (unwind-protect
        (progn
          (let ((coding-system-for-write 'utf-8-unix))
            (with-temp-file body-file
              (insert (or (plist-get request :body) "")))
            (with-temp-file config-file
              (insert (whispr-summary--curl-config request body-file))))
          (set-file-modes body-file #o600)
          (set-file-modes config-file #o600)
          (condition-case err
              (setq process (make-process
                             :name "whispr-summary"
                             :command args
                             :coding 'binary
                             :connection-type 'pipe
                             :filter #'whispr-summary--filter
                             :sentinel #'whispr-summary--sentinel
                             :noquery t))
            (error
             (ignore-errors (delete-file body-file))
             (ignore-errors (delete-file config-file))
             (signal (car err) (cdr err)))))
      (unless process
        (ignore-errors (delete-file body-file))
        (ignore-errors (delete-file config-file))))
    (process-put process 'whispr-body-file body-file)
    (process-put process 'whispr-config-file config-file)
    (process-put process 'whispr-sse-parser
                 (plist-get whispr-summary--state :parser))
    process))

(defun whispr-summary--read-kind ()
  "交互选择纪要类型。"
  (let* ((choices (mapcar (lambda (pair) (cons (cdr pair) (car pair)))
                          whispr-meeting-summary-labels))
         (label (completing-read "生成哪种 AI 纪要: " choices nil t
                                 nil nil (cdr (car choices)))))
    (or (cdr (assoc label choices)) 'meeting)))

;;;###autoload
(defun whispr-summary-generate (&optional kind)
  "为当前会议缓冲区流式生成 KIND 纪要（`meeting' / `brief' / `polish'）。

交互调用会让你选一种；生成的内容实时写进 `* AI 会议纪要' 下的对应
子标题，完成后自动存入 `whispr-storage'。生成过程中按 C-c C-k（或
`M-x whispr-summary-abort'）随时中断，已生成的部分会保留并入库。"
  (interactive (list (whispr-summary--read-kind)))
  (unless (derived-mode-p 'whispr-meeting-mode)
    (user-error "whispr：请在会议缓冲区（whispr-meeting-mode）里生成 AI 纪要"))
  (when whispr-summary--state
    (user-error "whispr：纪要正在生成中（C-c C-k 可中断）"))
  (let* ((kind (whispr-summary--normalize-kind kind))
         (transcript (whispr-summary--transcript)))
    (when (string-empty-p transcript)
      (user-error "whispr：`* 转写正文' 还没有内容，先录一段再生成纪要"))
    (let* ((request (whispr-summary-request kind transcript))
           (state (whispr-summary--begin (current-buffer) kind))
           (process nil))
      (setq whispr-summary--state state)
      (condition-case err
          (setq process (whispr-summary--launch request))
        (error
         (whispr-summary--cancel-target whispr-summary--state)
         (setq whispr-summary--state nil)
         (user-error "whispr：启动 AI 纪要失败（%s）" (error-message-string err))))
      (when whispr-summary--state
        (setq whispr-summary--state
              (plist-put whispr-summary--state :process process)))
      (message "whispr：正在用 %s 生成「%s」…（C-c C-k 中断）"
               (or whispr-llm-model (whispr-summary--default-model whispr-llm-api-format))
               (whispr-meeting--summary-label kind))
      kind)))

;;;###autoload
(defun whispr-summary-abort ()
  "中断正在进行的流式生成。

C-c C-k 绑定到这里。已收到的正文保留在缓冲区里，并注明「已中断」；
中断也会把已生成的部分存进历史库。"
  (interactive)
  (let ((state whispr-summary--state))
    (cond
     ((null state)
      (message "whispr：当前没有正在生成的 AI 纪要"))
     (t
      (let ((process (plist-get state :process)))
        (when (process-live-p process)
          (process-put process 'whispr-aborted t)
          (delete-process process)))
      (whispr-summary--finish 'aborted)))))

(provide 'whispr-summary)
;;; whispr-summary.el ends here
