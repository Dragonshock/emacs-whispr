;;; whispr-refine.el --- 异步滑动上下文 LLM 纠错（同音错字 / 中英文专名）  -*- lexical-binding: t; -*-

;;; Commentary:

;; V2 可选的「实时微批纠错」：会议模式每积累若干条定稿段落（或空闲/暂停/
;; 停止时）把这一批段落连同当前热词表用 Magpie 兼容接口送进 LLM 做保守
;; 校对，仅纠正明显同音错字与中英文专有名词，绝不删减、扩写或改写原意。
;;
;; V5 升级为「滑动上下文精修 2.0」：
;;   * 每批待纠错段落自动附带同缓冲区中紧邻其前的最多
;;     `whispr-refine-context-segments' 条已定稿段落作为只读 `context'，
;;     再加上 `#+TITLE:' 会议主题与当前热词表，让模型能依据语境纠正中英
;;     混说 ASR 的音近 / 谐音 / 字母缩写拆分错词；
;;   * 模型返回里绝不允许出现只读 context 的 id：回写前逐项校验 id 与所属
;;     缓冲区都属于当前批次，误返回的 context 段落一律拦截；
;;   * 响应解析顶层必须是 JSON 数组（`null' / `false' / `{}' 一律判失败），
;;     数组子串用 Emacs 原生 `json-parse-buffer' 按 JSON 语法精确扫描（不再
;;     猜第一个 `['），思考块里的 `[x]' / `[1,2]' 与字符串内部的标签都不会
;;     误导；元素逐个校验、同一 id 只保留首次出现；外层 API 响应先解析、
;;     后清洗正文；
;;   * 实时微批按 `:buffer' 切同构批次（绝不跨会议混批），并按缓冲区记录
;;     在飞计数：全文精修启动时若还有实时请求在飞，先注册 job 等待，等
;;     其清零后自动启动第 1 批；收尾时再冲刷期间积攒的实时队列；
;;   * 回写只在 `whispr-refine--replace-segment-text' 真正成功后才写
;;     SQLite 并计入 `:changed'（dead buffer / 已删段落 / 用户手改过的陈旧
;;     响应都不虚计；陈旧判定用入队 :text 与当前正文的精确 `equal'，仅空白
;;     变化也拦截），SQLite 返回 nil 或抛错只记录最近错误、不阻断后续项；
;;     读写都临时 `widen'，不破坏用户的 narrowing；
;;   * 新增 `M-x whispr-refine-buffer'：按稳定 `:seq-id' 快照串行回溯精修
;;     整篇会议记录（上一批回写完成后才发送下一批，下一批的 context 就是
;;     刚精修过的前若干条；途中删段自动跳过、绝不越界或重跑），原地更新
;;     缓冲区与 SQLite FTS5 索引；推进用迭代 while + trampoline，空批和
;;     请求构造失败批都继续推进、同步完成回调绝不递归自身（连续数百批也
;;     保持 O(1) Lisp 栈深度）；全文精修与实时微批共用全局
;;     `whispr-refine-max-inflight' 槽位，超限时 `:waiting-slot' 等待唤醒，
;;     由带重入守卫的集中式排空循环确保空批 / 构造失败的等待者不会饿死
;;     后续排队者；
;;   * 运行统计 `whispr-refine-stats' / `whispr-refine-reset-stats' 供
;;     `whispr-doctor' 展示请求 / 成功 / 修正 / 失败与最近错误。
;;
;; 约束与安全红线：
;;   * 默认关闭（`whispr-live-refine' 为 nil），用户在配置中显式开启；
;;   * 请求头（Authorization / x-api-key）与请求体只写进 0600 权限的临时
;;     curl `-K' 配置文件，绝不出现在进程命令行参数里；进程 sentinel 退出
;;     后无论成功失败一律删除临时文件；
;;   * 模型必须返回严格 JSON 数组 `[{"id": <seq_id>, "text": "..."}]'；
;;     解析容忍思考块与 Markdown 代码围栏，但逐项校验 id 必须属于当前
;;     批次、文本非空；任何网络/JSON 失败都静默保留原文，不弹窗打断录音；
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
;; 定义在 whispr-meeting.el；本文件只读取它来定位活跃会议缓冲区
(defvar whispr-meeting--buffer)

(defgroup whispr-refine nil
  "会议实时微批 LLM 纠错与全文滑动上下文精修。"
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

(defcustom whispr-refine-context-segments 8
  "随每批待纠错段落附带的前序只读上下文条数。

上下文取同一会议缓冲区中紧邻本批之前、已经定稿（且可能已被前批精修）
的最多这么多条段落；它们只用于让模型理解主题、指代与术语，绝不允许出现
在模型返回的 JSON 里，也绝不会被回写。设为 0 表示不附带上下文。"
  :type 'integer
  :group 'whispr-refine)

(defcustom whispr-refine-buffer-batch-size 8
  "`M-x whispr-refine-buffer' 全文回溯精修时每批的段落条数。

批次严格串行：上一批回写完成后，下一批才从缓冲区重新读取（此时刚被精修
过的前若干条正好成为它的 `whispr-refine-context-segments' 上下文）。"
  :type 'integer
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

;;;; ------------------------------ 运行统计 ------------------------------

(defconst whispr-refine--stats-initial
  '(:requests 0 :succeeded 0 :failed 0 :changed 0 :last-error nil)
  "精修运行统计的初始值（`whispr-refine-reset-stats' 用它复位）。

键：`:requests' 累计请求数、`:succeeded' 成功解析数、`:changed' 实际
回写的段落数、`:failed' 失败请求数、`:last-error' 最近一次错误原因。")

(defvar whispr-refine--stats (copy-sequence whispr-refine--stats-initial)
  "精修运行统计 plist，读写请走 `whispr-refine-stats' / `whispr-refine--bump'。")

(defun whispr-refine--bump (key &optional delta)
  "把统计项 KEY 累加 DELTA（默认 1），返回更新后的统计 plist。"
  (let ((current (or whispr-refine--stats
                     (copy-sequence whispr-refine--stats-initial))))
    (setq whispr-refine--stats
          (plist-put (copy-sequence current) key
                     (+ (or (plist-get current key) 0) (or delta 1)))))
  whispr-refine--stats)

(defun whispr-refine--note-error (reason)
  "只记录最近一次错误原因 REASON（不累加失败数）。"
  (setq whispr-refine--stats
        (plist-put (copy-sequence (or whispr-refine--stats
                                      whispr-refine--stats-initial))
                   :last-error (or reason "未知错误"))))

(defun whispr-refine--record-request ()
  "累加一次「发出（或尝试发出）的请求」。"
  (whispr-refine--bump :requests))

(defun whispr-refine--record-success (changed)
  "累加一次成功解析；CHANGED 为本次真正回写的段落数。"
  (whispr-refine--bump :succeeded)
  (whispr-refine--record-changed changed))

(defun whispr-refine--record-changed (changed)
  "把本次真正回写的段落数独立累加进全局 `:changed'。

与 `:ok' 无关：即使同一次响应里某段写 SQLite 失败导致整体判失败，已经
成功替换进缓冲区的段落也必须如实计入，绝不漏计也绝不虚计。"
  (when (> (or changed 0) 0)
    (whispr-refine--bump :changed changed)))

(defun whispr-refine--record-failure (reason)
  "累加一次失败并把最近错误原因记为 REASON。"
  (whispr-refine--bump :failed)
  (whispr-refine--note-error reason))

(defun whispr-refine-stats ()
  "返回当前精修运行统计 plist 的副本。

键：`:requests' 累计请求数、`:succeeded' 成功解析数、`:changed' 实际
回写的段落数、`:failed' 失败请求数、`:last-error' 最近一次错误原因
（字符串或 nil）。"
  (copy-sequence (or whispr-refine--stats whispr-refine--stats-initial)))

(defun whispr-refine-reset-stats ()
  "重置精修运行统计并返回新的统计 plist。"
  (interactive)
  (setq whispr-refine--stats (copy-sequence whispr-refine--stats-initial)))

;;;; ------------------------------ 请求队列状态 ------------------------------

(defvar whispr-refine--pending nil
  "尚未发送的待纠错段落 plist 列表（:buffer :seq-id :text :speaker :start）。")

(defvar whispr-refine--idle-timer nil
  "等待空闲冲刷的 timer；nil 表示没有。")

(defvar whispr-refine--inflight 0
  "当前已发出但尚未收到完成回调的纠错请求数量（全局，用于在飞上限）。")

(defvar whispr-refine--inflight-by-buffer nil
  "每个缓冲区当前在飞的实时微批请求数：`((BUFFER . COUNT) ...)'。

用于把实时微批与全文回溯精修按缓冲区彻底串行化：全文精修启动时若目标
缓冲区仍有在飞实时请求，就先等待；最后一个实时请求完成后立即唤醒。")

(defvar whispr-refine--buffer-jobs nil
  "进行中的全文精修任务：`((BUFFER . JOB-PLIST) ...)'，用于重入保护。

JOB-PLIST 含 `:total' / `:done' / `:changed' / `:failed' / `:batch-size'。")

;;;; ------------------------------ Prompt ------------------------------

(defconst whispr-refine--system-prompt
  (concat
   "你是一名会议转写的滑动上下文校对员。你会同时收到会议主题、当前热词表、"
   "若干条只读的前文上下文（仅供理解主题、指代与专有名词），以及一个待校对段落 JSON 数组。"
   "你只做极小、克制的纠错：允许并鼓励你依据前文语境与热词表，纠正中英混说 ASR 的"
   "典型音近、谐音与字母缩写拆分错误（例如英文缩写被拆成几个汉字数字、"
   "AI 与技术名词被同音误写、专有名词的大小写或粘连空格错误）。"
   "严禁删减任何内容，严禁扩写或总结，严禁润色或改写语序，严禁把正确内容替换成别的说法；"
   "不确定时保留原文不动。前文上下文只是只读参考："
   "严禁在返回的 JSON 数组中输出前文上下文里的 id，只能输出待校对段落里的 id。"
   "必须只返回严格 JSON 数组，格式为 [{\"id\": <整数>, \"text\": \"<纠错后的正文>\"}]，"
   "不要输出任何解释、Markdown 代码围栏或额外文字。")
  "滑动上下文纠错模型的系统 Prompt：授权依据语境纠错、严守克制回写与严格 JSON 约束。")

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

(defun whispr-refine--json-items (items)
  "把 ITEMS 序列化成 `[{\"id\":..,\"speaker\":..,\"text\":..}]' 的 JSON 字符串。"
  (let ((vector
         (vconcat
          (mapcar (lambda (item)
                    (list (cons 'id (plist-get item :seq-id))
                          (cons 'speaker (or (plist-get item :speaker) ""))
                          (cons 'text (or (plist-get item :text) ""))))
                  items))))
    (decode-coding-string
     (json-serialize vector :null-object :null :false-object :false)
     'utf-8)))

(defun whispr-refine--user-prompt (batch hotwords &optional context title)
  "为 BATCH 构造用户提示。

HOTWORDS 是当前热词列表；CONTEXT 是只读前文段落列表；TITLE 是会议主题。
有 TITLE 时先给「会议主题」，有 CONTEXT 时给出只读前文（并明确禁止在
返回 JSON 中输出这些 id），随后才是热词表与待校对段落 JSON 数组。"
  (let ((payload (whispr-refine--json-items batch))
        (context-payload (and context (whispr-refine--json-items context)))
        (title (and (stringp title) (string-trim title))))
    (concat
     (when (and title (not (string-empty-p title)))
       (format "会议主题：%s\n\n" title))
     (when context-payload
       (concat
        "前文上下文（仅供理解主题、指代与术语，严禁在返回 JSON 中输出这些 id）：\n"
        context-payload "\n\n"))
     "当前热词表（仅作参考，不要无故替换）："
     (if hotwords (string-join hotwords "、") "（空）")
     "\n\n"
     "待校对段落（JSON 数组；每段必须原样返回对应 id，text 为纠错后的正文）：\n"
     payload
     "\n\n"
     "再次强调：只纠正明显同音错字、英文缩写/技术名词的音近误写与大小写、"
     "粘连空格，以及热词表相关的专有名词；绝不删减、绝不扩写或总结、"
     "绝不改写语序；前文上下文的 id 绝不允许出现在返回的 JSON 数组中；"
     "只输出严格 JSON 数组。")))

(defun whispr-refine-request (batch &optional context title)
  "根据待纠错段落 BATCH 构造一次非流式 LLM 请求 plist。

CONTEXT 是只读前文段落（省略时自动从 BATCH 所属缓冲区的
`whispr-refine-context-segments' 条已定稿段落收集）；TITLE 是会议主题
（省略时取同一缓冲区的 `#+TITLE:'）。返回
`(:url URL :headers (\"Header: value\" ...) :body JSON-STRING)'，
复用 `whispr-summary' 的 LLM 配置与密钥解析，完全不接触网络。"
  (let* ((buffer (whispr-refine--batch-buffer batch))
         (context (or context (whispr-refine--collect-context batch)))
         (title (or title (and buffer (whispr-refine--buffer-title buffer))))
         (format whispr-llm-api-format)
         (base (string-trim-right whispr-llm-base-url "/+"))
         (model (or whispr-llm-model (whispr-summary--default-model format)))
         (key (whispr-summary--api-key))
         (system whispr-refine--system-prompt)
         (user (whispr-refine--user-prompt batch
                                           (whispr-refine--hotwords)
                                           context title)))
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

;;;; ------------------------------ 会议缓冲区扫描 ------------------------------

(defun whispr-refine--buffer-title (buffer)
  "提取 BUFFER 顶部 `#+TITLE:' 行的内容；没有则返回 nil。"
  (when (buffer-live-p buffer)
    (with-current-buffer buffer
      (save-excursion
        (save-restriction
          (widen)
          (goto-char (point-min))
          (when (re-search-forward "^#\\+TITLE:[ \t]*\\(.*\\)$" nil t)
            (let ((title (string-trim (match-string 1))))
              (unless (string-empty-p title) title))))))))

(defun whispr-refine--buffer-line-text (line)
  "去掉段落整行 LINE 的 `- [HH:MM:SS] [说话人] ' 前缀，返回正文。"
  (if (string-match
       "\\`- \\[[0-9]+:[0-9]+:[0-9]+\\]\\(?: \\[[^]\n]+\\]\\)? \\(.*\\)\\'"
       line)
      (match-string 1 line)
    (string-trim line)))

(defun whispr-refine--buffer-segments (buffer)
  "按缓冲顺序返回 BUFFER 中全部带 `whispr-seq-id' 的定稿段落。

每个元素形如 `(:buffer buf :seq-id id :speaker spk :text txt)'；兼容
`whispr-buffer-append-final' 写入的实时会议缓冲区与 `whispr-storage' 还原
的历史会议缓冲区（两者正文格式一致）。"
  (when (buffer-live-p buffer)
    (with-current-buffer buffer
      (save-excursion
        (save-restriction
          (widen)
          (goto-char (point-min))
          (let ((segments nil))
            (while (not (eobp))
              (let* ((line-beg (line-beginning-position))
                     (line-end (line-end-position))
                     (seq-id (get-text-property line-beg 'whispr-seq-id)))
                (when seq-id
                  (push (list :buffer buffer
                              :seq-id seq-id
                              :speaker (get-text-property line-beg
                                                          'whispr-speaker)
                              :text (whispr-refine--buffer-line-text
                                     (buffer-substring-no-properties
                                      line-beg line-end)))
                        segments)))
              (forward-line 1))
            (nreverse segments)))))))

(defun whispr-refine--buffer-segment-text (buffer seq-id)
  "返回 BUFFER 中 `whispr-seq-id' 为 SEQ-ID 的段落正文；找不到返回 nil。

忽略用户当前的 narrowing：临时 `widen' 后查找，退出时恢复用户的窄化。
"
  (when (and (buffer-live-p buffer) seq-id)
    (with-current-buffer buffer
      (save-restriction
        (widen)
        (save-excursion
          (goto-char (point-min))
          (let (found)
            (while (and (not found) (not (eobp)))
              (when (equal (get-text-property (line-beginning-position)
                                              'whispr-seq-id)
                           seq-id)
                (setq found (whispr-refine--buffer-line-text
                             (buffer-substring-no-properties
                              (line-beginning-position)
                              (line-end-position)))))
              (forward-line 1))
            found))))))

(defun whispr-refine--replace-segment-text (buffer seq-id new-text)
  "在 BUFFER 内（忽略 narrowing）把 SEQ-ID 段正文替换为 NEW-TEXT。

用户可能正在 narrow 缓冲区：这里临时 `widen' 以保证窄化区外的段落也能
被精确回写，退出时恢复用户的 narrowing。返回替换是否成功。"
  (when (buffer-live-p buffer)
    (with-current-buffer buffer
      (save-restriction
        (widen)
        (whispr-buffer-replace-segment-text buffer seq-id new-text)))))

(defun whispr-refine--batch-buffer (batch)
  "返回 BATCH 中第一个仍然存活的所属缓冲区；没有则返回 nil。"
  (let ((item (cl-find-if (lambda (entry)
                            (let ((buffer (plist-get entry :buffer)))
                              (and (bufferp buffer) (buffer-live-p buffer))))
                          batch)))
    (and item (plist-get item :buffer))))

(defun whispr-refine--collect-context (batch)
  "取 BATCH 所属缓冲区中紧邻本批之前的最多 N 条已定稿段落。

N 是 `whispr-refine-context-segments'。定位 BATCH 首个位于缓冲区中的段落，
往前抽取上下文，并按 id 过滤掉 BATCH 自身的任何段落（绝不包含 batch
自身）。无可用缓冲区或 N 为 0 时返回 nil。"
  (let* ((limit (max 0 (or whispr-refine-context-segments 0)))
         (buffer (whispr-refine--batch-buffer batch)))
    (when (and buffer (> limit 0))
      (let* ((segments (whispr-refine--buffer-segments buffer))
             (ids (delq nil
                        (mapcar (lambda (item)
                                  (whispr-refine--normalize-id
                                   (plist-get item :seq-id)))
                                batch)))
             (pos (cl-position-if
                   (lambda (segment)
                     (let ((id (whispr-refine--normalize-id
                                (plist-get segment :seq-id))))
                       (and id (member id ids))))
                   segments)))
        (when pos
          (let ((before (cl-subseq segments (max 0 (- pos limit)) pos)))
            (setq before
                  (cl-remove-if
                   (lambda (segment)
                     (member (whispr-refine--normalize-id
                              (plist-get segment :seq-id))
                             ids))
                   before))
            (when before
              (mapcar (lambda (segment)
                        (list :buffer buffer
                              :seq-id (plist-get segment :seq-id)
                              :speaker (plist-get segment :speaker)
                              :text (plist-get segment :text)))
                      before))))))))

;;;; ------------------------------ 响应解析 ------------------------------

(defun whispr-refine--alist-p (value)
  "VALUE 是非空、每项都是 cons 的 alist 时返回真。"
  (and (listp value)
       (consp value)
       (consp (car value))))

(defun whispr-refine--seq-first (sequence)
  "取 SEQUENCE（向量或列表）的第一个元素；空或非法时返回 nil。"
  (cond ((vectorp sequence)
         (and (> (length sequence) 0) (aref sequence 0)))
        ((consp sequence) (car sequence))
        (t nil)))

(defun whispr-refine--json-parse (text)
  "用统一的安全选项解析 TEXT；非法 JSON 返回 `:whispr-invalid'。

Emacs 的 `json-parse-string' 只接受 `:array-type' 为 `array'（返回向量）
或 `list'；这里固定 `array'，以便用 `vectorp' 精确判定“顶层是数组”。
`null' 与 `false' 分别解析为 `:null' / `:false'，不会被当成空数组。"
  (condition-case nil
      (json-parse-string text
                         :object-type 'alist
                         :array-type 'array
                         :null-object :null
                         :false-object :false)
    (error :whispr-invalid)))

(defun whispr-refine--json-array-value (text)
  "TEXT（去空白后）本身是合法 JSON 数组时返回解析出的向量，否则 nil。

只接受顶层数组：`null' / `false' / `{}' / 数字 / 字符串一律返回 nil。"
  (let ((s (and (stringp text) (string-trim text))))
    (when (and s (not (string-empty-p s)))
      (let ((parsed (whispr-refine--json-parse s)))
        (and (not (eq parsed :whispr-invalid))
             (vectorp parsed)
             parsed)))))

(defun whispr-refine--strip-think (text)
  "剥离正文 TEXT 外围的思考块标签，返回剩余正文。

安全红线（绝不误伤 JSON 字面量，也绝不放行草稿数组）：
* 若 TEXT（去空白后）本身已是合法 JSON 数组，原样返回；
* 开头：从开头匹配思考块，并区分闭合标签的真实身份：
  - 闭合标签在数组开头之前 → 真外层块，整块剥掉；
  - 闭合标签被某个 JSON 数组包在内部（原生 `json-parse-buffer' 判定：
    存在以 `[' 开头、结束位置严格大于闭合标签位置的数组）→ 视为未闭合，
    从 `[' 起保留完整数组（字符串内的标签一字不删）；
  - 其余情况（如 think draft [数组] /think 这类数组已在闭合标签前结束
    的草稿块）→ 闭合标签是真的外层结尾，整段思考块全部剥除，绝不残留
    草稿数组；
  - 没有闭合标签 → 未闭合，剥到 `[' 或只剥开标签；
* 末尾：只剥离以闭合标签收尾的尾部思考块；
* 绝不对整串做全局替换。"
  (let ((raw (string-trim (or text ""))))
    (if (whispr-refine--json-array-value raw)
        raw
      (let* ((s (whispr-refine--multibyte-string raw))
             (open-re (concat "<" "think\\b[^>]*>"))
             (close-re (concat "</" "think[ \t\r\n]*>")))
        ;; 开头：只在第一个 `['（或围栏起始）之前剥离
        (let ((changed t))
          (while changed
            (setq changed nil)
            (when (string-match (concat "\\`[ \t\r\n]*" open-re) s)
              (let* ((open-beg (match-beginning 0))
                     (open-end (match-end 0))
                     (close-pos (string-match close-re s open-end))
                     (close-end (and close-pos (match-end 0)))
                     (arr-pos (or (string-match "\\[" s open-end)
                                  (and (string-match "\\`[ \t\r\n]*```" s)
                                       (match-beginning 0)))))
                (cond
                 ;; 闭合标签在数组之前：真外层块，整块剥掉
                 ((and close-pos
                       (or (null arr-pos) (< close-pos arr-pos)))
                  (setq s (concat (substring s 0 open-beg)
                                  (substring s close-end))
                        changed t))
                 ;; 闭合标签被 JSON 数组包在内部（arr-end > close-pos）：
                 ;; 视为未闭合，从 `[' 起保留完整数组
                 ((and close-pos arr-pos
                       (whispr-refine--json-array-spans-pos-p
                        s open-end close-pos))
                  (setq s (substring s arr-pos)
                        changed t))
                 ;; 无闭合标签：未闭合
                 ((null close-pos)
                  (setq s (if arr-pos
                              (substring s arr-pos)
                            (concat (substring s 0 open-beg)
                                    (substring s open-end)))
                        changed t))
                 ;; 闭合标签是真的外层结尾（草稿数组已在它之前结束）
                 (t
                  (setq s (concat (substring s 0 open-beg)
                                  (substring s close-end))
                        changed t)))))))
        ;; 末尾：只剥离以闭合标签收尾的尾部思考块
        (let ((changed t))
          (while changed
            (setq changed nil)
            (let ((pos 0)
                  (last nil))
              (while (string-match open-re s pos)
                (setq last (match-beginning 0)
                      pos (match-end 0)))
              (when (and last
                         (string-match (concat close-re "[ \t\r\n]*\\'")
                                       s last))
                (setq s (substring s 0 last)
                      changed t)))))
        (string-trim s)))))

(defun whispr-refine--strip-fences (text)
  "剥离字符串 TEXT 外层的 Markdown 代码围栏（不触碰正文内部字面量）。"
  (let ((s (string-trim (or text ""))))
    (if (string-match-p "\\`[ \t]*```" s)
        (progn
          (setq s (replace-regexp-in-string "\\`[ \t]*```[^\n]*" "" s t t))
          (setq s (replace-regexp-in-string "```[ \t]*\\'" "" s t t))
          (string-trim s))
      s)))

(defun whispr-refine--clean-content (text)
  "把模型正文 TEXT 清洗成可解析的 JSON 文本。

先剥外层围栏；剥完已是合法 JSON 数组时原样返回（内部字面量一字不动），
否则再剥离思考块标签，并补剥一次围栏（思考块可能包在围栏之外）。"
  (let ((s (string-trim (or text ""))))
    (unless (whispr-refine--json-array-value s)
      (let ((fenced (whispr-refine--strip-fences s)))
        (setq s (if (whispr-refine--json-array-value fenced)
                    fenced
                  (whispr-refine--strip-think fenced))))
      (unless (whispr-refine--json-array-value s)
        (setq s (whispr-refine--strip-fences s))))
    s))

(defun whispr-refine--extract-content (response)
  "从 LLM 原始响应 RESPONSE 中取出模型正文；无法解析返回 nil。

**先**按外层 API 响应格式（OpenAI `choices' / Anthropic `content'）直接
解析原始字符串，绝不在解析外层 JSON 之前就全局剥离思考块（否则会误伤
正文 JSON 字符串里的同名字面量）；只有外层不是 JSON 时才按纯正文处理。"
  (when (stringp response)
    (let* ((raw (string-trim response))
           (parsed (whispr-refine--json-parse raw)))
      (cond
       ((eq parsed :whispr-invalid)
        (let ((cleaned (whispr-refine--clean-content response)))
          (unless (string-empty-p cleaned) cleaned)))
       ((vectorp parsed) raw)
       ((not (whispr-refine--alist-p parsed)) nil)
       ((consp (assoc 'error parsed)) nil)
       ((assoc 'choices parsed)
        (let* ((choices (cdr (assoc 'choices parsed)))
               (choice (whispr-refine--seq-first choices))
               (message (and (whispr-refine--alist-p choice)
                             (cdr (assoc 'message choice))))
               (content (and (whispr-refine--alist-p message)
                             (cdr (assoc 'content message)))))
          (cond
           ((stringp content) content)
           ((or (vectorp content) (listp content))
            (let ((texts (delq nil
                               (mapcar
                                (lambda (part)
                                  (when (whispr-refine--alist-p part)
                                    (let ((text (cdr (assoc 'text part))))
                                      (and (stringp text) text))))
                                (append content nil)))))
              (when texts (string-join texts ""))))
           (t nil))))
       ((assoc 'content parsed)
        (let ((blocks (cdr (assoc 'content parsed))))
          (cond
           ((stringp blocks) blocks)
           ((or (vectorp blocks) (listp blocks))
            (let ((texts (delq nil
                               (mapcar
                                (lambda (block)
                                  (when (and (whispr-refine--alist-p block)
                                             (equal (cdr (assoc 'type block))
                                                    "text"))
                                    (let ((text (cdr (assoc 'text block))))
                                      (and (stringp text) text))))
                                (append blocks nil)))))
              (when texts (string-join texts ""))))
           (t nil))))
       (t nil)))))

(defun whispr-refine--response-error (response)
  "若 RESPONSE 是 API 错误对象则返回可读错误原因；否则返回 nil。"
  (when (stringp response)
    (let ((parsed (whispr-refine--json-parse (string-trim response))))
      (when (and (not (eq parsed :whispr-invalid))
                 (whispr-refine--alist-p parsed)
                 (consp (assoc 'error parsed)))
        (let* ((err (cdr (assoc 'error parsed)))
               (msg (cond ((stringp err) err)
                          ((whispr-refine--alist-p err)
                           (cdr (assoc 'message err)))
                          (t nil))))
          (format "API error: %s" (or msg "未知错误")))))))

(defun whispr-refine--normalize-id (id)
  "把 ID（整数 / 数字字符串 / 浮点整数）规范成整数；不可识别返回 nil。"
  (cond
   ((integerp id) id)
   ((and (floatp id) (= id (truncate id))) (truncate id))
   ((and (stringp id)
         (string-match-p "\\`-?[0-9]+\\'" (string-trim id)))
    (string-to-number (string-trim id)))
   (t nil)))

(defun whispr-refine--json-tail-clean-p (tail)
  "TAIL 只含空白、可选的闭合围栏与**成对完整**的尾部思考块时返回真。

数学上严格：数组 `]' 之后只允许空白、可选的关闭围栏 ```` ``` ````、以及
成对完整的 think 尾部思考块。一旦出现**孤立的闭合标签**（或任何其他实义
字符），立即返回 nil 拒绝——它证明刚解析出的数组位于外层思考块内部
（例如只输出草稿数组的 think draft [...] /think），绝不能被当成合法纠正
结果写回正文。

实现注意：Emacs 正则的串首锚定（反引号转义）只会匹配下标 0，与
`string-match' 的非零 START 参数无关；因此这里每轮都取
`(substring s pos)' 再匹配，并用匹配长度单调推进 `pos'（每个分支的匹配
长度都 > 0，循环必然终止）。"
  (let ((s (or tail ""))
        (open-re (concat "<" "think\\b[^>]*>"))
        (close-re (concat "</" "think[ \t\r\n]*>"))
        (pos 0)
        (ok t))
    (while (and ok (< pos (length s)))
      (let* ((rest (substring s pos))
             (step nil))
        (cond
         ;; 关闭围栏（可带前后空白）
         ((string-match "\\`[ \t\r\n]*```[`]*[ \t\r\n]*" rest)
          (setq step (match-end 0)))
         ;; 成对完整的尾部思考块：整块跳过
         ((string-match (concat "\\`[ \t\r\n]*" open-re) rest)
          (let ((open-end (match-end 0)))
            (if (string-match close-re rest open-end)
                (setq step (match-end 0))
              (setq ok nil))))
         ;; 孤立闭合标签 → 数组在外层思考块内部 → 拒绝
         ((string-match (concat "\\`[ \t\r\n]*" close-re) rest)
          (setq ok nil))
         ;; 纯空白
         ((string-match "\\`[ \t\r\n]+" rest)
          (setq step (match-end 0)))
         ;; 其他实义字符 → 拒绝
         (t (setq ok nil)))
        (when (and ok step)
          (if (> step 0)
              (setq pos (+ pos step))
            (setq ok nil)))))
    (and ok (>= pos (length s)))))

(defun whispr-refine--multibyte-string (text)
  "把 TEXT 规范成多字节字符串：unibyte 的 UTF-8 字节串按 UTF-8 解码。"
  (if (multibyte-string-p text)
      text
    (decode-coding-string text 'utf-8)))

(defun whispr-refine--json-array-spans-pos-p (string from limit)
  "判断 STRING 中 FROM..LIMIT 之间某个 `[' 的 JSON 向量是否跨过 LIMIT。

用 Emacs 原生 `json-parse-buffer' 完整解析（理解字符串转义、嵌套引号与
括号平衡）：存在某个 `['，其解析出的数组结束位置严格大于 LIMIT，返回
非 nil。这是区分“闭合标签在 JSON 字符串字面量内部”与“闭合标签是真正的
外层思考块结尾”的数学判据。"
  (when (and (stringp string)
             (integerp from)
             (integerp limit)
             (< from limit))
    (let* ((s (whispr-refine--multibyte-string string)))
      (with-temp-buffer
        (insert s)
        (let ((search-pos from)
              (found nil))
          (while (and (not found)
                      (< search-pos limit)
                      (string-match "\\[" s search-pos)
                      (< (match-beginning 0) limit))
            (let ((start (match-beginning 0)))
              (setq search-pos (1+ start))
              (condition-case nil
                  (progn
                    (goto-char (1+ start))
                    (let ((value (json-parse-buffer
                                  :object-type 'alist
                                  :array-type 'array
                                  :null-object :null
                                  :false-object :false)))
                      (when (and (vectorp value)
                                 (> (1- (point)) limit))
                        (setq found t))))
                (error nil))))
          found)))))

(defun whispr-refine--scan-json-array (string)
  "在 STRING 中按 JSON 语法扫描出一个合法数组，返回 `(START . END)' 或 nil。

逐个 `[' 位置调用 Emacs 原生 C 解析器 `json-parse-buffer'：它完整理解
JSON 字符串转义、嵌套引号与括号平衡，绝不会被字符串里的思考块标签、
`]' 或推理文字里的 `[x]' 迷惑。数组之后只允许空白、Markdown 围栏与尾部
思考块（否则继续向右找下一个 `['）。返回的起止下标相对于按 UTF-8 解码
后的多字节字符串。"
  (let ((s (and (stringp string)
                (not (string-empty-p string))
                (whispr-refine--multibyte-string string))))
    (when s
      (with-temp-buffer
        (insert s)
        (let ((search-pos 0)
              (found nil))
          (while (and (not found)
                      (string-match "\\[" s search-pos))
            (let ((start (match-beginning 0)))
              (setq search-pos (1+ start))
              (condition-case nil
                  (progn
                    (goto-char (1+ start))
                    (let* ((value (json-parse-buffer
                                   :object-type 'alist
                                   :array-type 'array
                                   :null-object :null
                                   :false-object :false))
                           (end (1- (point))))
                      (when (and (vectorp value)
                                 (whispr-refine--json-tail-clean-p
                                  (substring s end)))
                        (setq found (cons start end)))))
                (error nil))))
          found)))))

(defun whispr-refine--find-array-substring (text)
  "按优先级在 TEXT 中找出合法 JSON 数组子串，返回子串或 nil。

(a) 整串（去空白后）本身就是合法数组；
(b) 从左到右依次尝试每个闭合思考标签之后的后缀（思考块里的 `[x]'、
    `[1,2]' 因此被精准跳过）；
(c) 兜底用 JSON 语法扫描整串（未闭合思考块里含 `[' 时也能在 `[' 处用
    原生解析器完整解析出整个数组，字符串内部的标签一字不删）。"
  (let* ((s (whispr-refine--multibyte-string
             (string-trim (or text ""))))
         (close-re (concat "</" "think[ \t\r\n]*>")))
    (cond
     ((whispr-refine--json-array-value s) s)
     (t
      (let ((pos 0)
            (result nil))
        (while (and (not result)
                    (string-match close-re s pos))
          (setq pos (match-end 0))
          (let* ((suffix (substring s pos))
                 (span (whispr-refine--scan-json-array suffix)))
            (when span
              (setq result
                    (substring suffix (car span) (cdr span))))))
        (or result
            (let ((span (whispr-refine--scan-json-array s)))
              (and span
                   (substring s (car span) (cdr span))))))))))

(defun whispr-refine--parse-corrections* (content)
  "解析 CONTENT，返回 `(:ok BOOL :items ((ID . TEXT) ...) :error REASON)'。

顶层必须是 JSON 数组才算成功：空数组 `[]' 精确返回
`(:ok t :items nil :error nil)'；`null' / `false' / `{}' / 数字 / 字符串 /
对象一律判为解析失败（`:ok nil'，绝不把 null 当成空数组）。数组子串由
`whispr-refine--find-array-substring' 按 JSON 语法精确提取（不靠猜第一个
`['）；元素逐个校验：只有本身是 alist 的元素才提取有效 id 与非空 text，
非法元素被跳过，同一 id 重复出现只保留首次出现。"
  (if (not (stringp content))
      (list :ok nil :items nil :error "响应正文不是字符串")
    (let* ((cleaned (whispr-refine--clean-content content))
           (array (whispr-refine--find-array-substring cleaned))
           (parsed (and array (whispr-refine--json-parse array))))
      (cond
       ((not array)
        (list :ok nil :items nil
              :error "模型响应中没有合法 JSON 数组"))
       ((not (vectorp parsed))
        (list :ok nil :items nil :error "模型响应顶层不是 JSON 数组"))
       (t
        (let ((items nil)
              (seen nil))
          (dolist (item (append parsed nil))
            (when (whispr-refine--alist-p item)
              (let* ((id (whispr-refine--normalize-id
                          (cdr (assoc 'id item))))
                     (text (cdr (assoc 'text item)))
                     (trimmed (and (stringp text)
                                   (string-trim
                                    (replace-regexp-in-string
                                     "[ \t\r\n]+" " " text)))))
                (when (and id trimmed (not (string-empty-p trimmed))
                           (not (memql id seen)))
                  (push id seen)
                  (push (cons id trimmed) items)))))
          (list :ok t :items (nreverse items) :error nil)))))))

(defun whispr-refine--parse-corrections (content)
  "解析 CONTENT 为 `((ID . TEXT) ...)'；格式非法或空数组返回 nil。"
  (let ((parsed (whispr-refine--parse-corrections* content)))
    (and (plist-get parsed :ok) (plist-get parsed :items))))

;;;; ------------------------------ 回写 ------------------------------

(defun whispr-refine--apply-response (batch response)
  "解析 RESPONSE 并把属于 BATCH 的纠错原地回写。

返回 `(:ok BOOL :changed N :error REASON)'。安全红线：
* 只接受 id 属于 BATCH、且与批次属于同一缓冲区的项（模型误把只读
  context 的 id 放进 JSON 也一律拦截，绝不回写前文）；
* 缓冲区已关闭、目标段落已不存在、或该段正文在请求在飞期间被用户手改
  （与入队时的 `:text' 不一致）时一律跳过：不覆盖、不写库、不计数；
* 只有 `whispr-refine--replace-segment-text' 确实成功、且新旧文本不同才
  递增本次 `:changed' 并继续写 SQLite；
* SQLite 返回 nil 或抛错都记为 storage-err（写 `:last-error'、返回
  `:ok nil'），但绝不阻断后续项；每次成功的缓冲替换都会独立累加进全局
  `:changed'（即使本次响应最终判为失败）。"
  (condition-case err
      (let ((api-error (whispr-refine--response-error response)))
        (if api-error
            (progn
              (whispr-refine--record-failure api-error)
              (list :ok nil :changed 0 :error api-error))
          (let* ((content (whispr-refine--extract-content response))
                 (parsed (whispr-refine--parse-corrections* content))
                 (batch-buffer (whispr-refine--batch-buffer batch)))
            (if (not (plist-get parsed :ok))
                (let ((reason (or (plist-get parsed :error)
                                  "模型响应不是合法 JSON 数组（解析失败）")))
                  (whispr-refine--record-failure reason)
                  (list :ok nil :changed 0 :error reason))
              (let ((changed 0)
                    (storage-error nil))
                (dolist (pair (plist-get parsed :items))
                  (let* ((id (car pair))
                         (new-text (cdr pair))
                         (item (cl-find
                                id batch
                                :key (lambda (entry)
                                       (whispr-refine--normalize-id
                                        (plist-get entry :seq-id)))
                                :test #'equal)))
                    (when (and item
                               batch-buffer
                               (eq (plist-get item :buffer) batch-buffer)
                               (buffer-live-p batch-buffer))
                      (let* ((seq-id (or (plist-get item :seq-id) id))
                             (sent-text (plist-get item :text))
                             (current-text
                              (whispr-refine--buffer-segment-text
                               batch-buffer seq-id))
                             ;; 陈旧响应作废：只要入队时带了 :text（含空串），
                             ;; 就必须与缓冲区当前正文逐字相等；任何用户手改
                             ;; （哪怕只是多打了空格）都不允许被覆盖。
                             (user-edited
                              (and (plist-member item :text)
                                   (not (and (stringp sent-text)
                                             (stringp current-text)
                                             (equal current-text
                                                    sent-text))))))
                        (unless user-edited
                          (let ((old-normalized
                                 (and (stringp current-text)
                                      (string-trim
                                       (replace-regexp-in-string
                                        "[ \t\r\n]+" " " current-text)))))
                            (unless (equal old-normalized new-text)
                              ;; 缓冲替换成功是计数与写库的唯一前提
                              (when (whispr-refine--replace-segment-text
                                     batch-buffer seq-id new-text)
                                (setq changed (1+ changed))
                                (let ((session-id
                                       (with-current-buffer batch-buffer
                                         (and (boundp
                                               'whispr-storage--session-id)
                                              whispr-storage--session-id))))
                                  (when (and session-id
                                             (fboundp
                                              'whispr-storage-update-segment-text))
                                    (condition-case write-err
                                        (unless
                                            (whispr-storage-update-segment-text
                                             session-id seq-id new-text)
                                          (setq storage-error
                                                (format
                                                 "SQLite 更新失败（seq-id %s 未找到）"
                                                 seq-id)))
                                      (error
                                       (setq storage-error
                                             (format "写入 SQLite 失败：%s"
                                                     (error-message-string
                                                      write-err)))))))))))))))
                (if storage-error
                    (progn
                      (whispr-refine--record-failure storage-error)
                      ;; 已成功回写的缓冲段独立计入 :changed（与 :ok 无关）
                      (whispr-refine--record-changed changed)
                      (list :ok nil :changed changed :error storage-error))
                  (whispr-refine--record-success changed)
                  (list :ok t :changed changed :error nil)))))))
    (error
     (let ((reason (format "回写失败：%s" (error-message-string err))))
       (whispr-refine--record-failure reason)
       (list :ok nil :changed 0 :error reason)))))

;;;; ------------------------------ curl 传输 ------------------------------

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
  "curl 进程退出时清理临时文件并把响应交给回调（成功/失败都清理）。

失败时把可读原因（例如 `curl 退出码 7'）作为回调的第二个参数传出，并
立即记录到 `:last-error'；失败计数由完成回调统一累加，避免重复计数。"
  (when (memq (process-status process) '(exit signal failed closed))
    (unless (process-get process 'whispr-refine-done)
      (process-put process 'whispr-refine-done t)
      (let* ((out-buffer (process-get process 'whispr-refine-out-buffer))
             (callback (process-get process 'whispr-refine-callback))
             (exit (process-exit-status process))
             (ok (and (integerp exit) (zerop exit)))
             (output (when (buffer-live-p out-buffer)
                       (with-current-buffer out-buffer
                         (buffer-substring-no-properties
                          (point-min) (point-max))))))
        (whispr-refine--cleanup-process process)
        (when (functionp callback)
          (if ok
              (funcall callback output)
            (let ((reason
                   (cond
                    ((and (integerp exit) (> exit 0))
                     (format "curl 退出码 %d" exit))
                    ((and (integerp exit) (< exit 0))
                     (format "curl 被信号 %d 终止" (- exit)))
                    (t
                     (format "curl 异常退出（status %s，exit %s）"
                             (process-status process) exit)))))
              (whispr-refine--note-error reason)
              (funcall callback nil reason))))))))

(defun whispr-refine--launch-curl (request callback)
  "用 0600 临时 curl `-K' 配置异步发送 REQUEST，结果回调 CALLBACK。"
  (let ((curl (and (stringp whispr-llm-curl-program)
                   (condition-case nil
                       (executable-find whispr-llm-curl-program)
                     (error nil)))))
    (if (not curl)
        (progn
          (when (functionp callback)
            (funcall callback nil "curl 不可用（找不到 whispr-llm-curl-program）"))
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
             (funcall callback nil "curl 进程启动失败"))
           nil))))))

(defun whispr-refine--send-request (request callback)
  "发送 REQUEST，收到响应后调用 CALLBACK（离线测试可注入请求函数）。

CALLBACK 可接受第二个参数：失败原因（字符串）。无论成功、失败还是注入
函数抛错，都保证最终恰好调用一次 CALLBACK（异步函数交出第二个参数回调
时由该回调完成），避免调用方计数泄漏。"
  (if whispr-refine-request-function
      (let* ((called nil)
             (wrapped (lambda (response &optional reason)
                        (unless called
                          (setq called t)
                          (funcall callback response reason))))
             (async nil)
             (failed nil)
             (failure nil)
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
          (error (setq failed t)
                 (setq failure "注入请求函数抛错")))
        (cond
         ((and (stringp result) (not called))
          (funcall wrapped result))
         (failed
          (funcall wrapped nil (or failure "注入请求函数失败")))
         ((and (not async) (not called))
          ;; 同步失败 / 返回值非法：显式以 nil 完成，绝不能卡住 inflight
          (funcall wrapped nil "注入请求函数没有返回可解析的响应")))
        nil)
    (whispr-refine--launch-curl request callback)))

;;;; ------------------------------ 微批队列 ------------------------------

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

(defun whispr-refine--buffer-locked-p (buffer)
  "BUFFER 是否正在全文回溯精修中（此时实时微批必须让路）。"
  (and (bufferp buffer) (whispr-refine--job buffer)))

(defun whispr-refine--buffer-inflight (buffer)
  "BUFFER 当前在飞的实时微批请求数。"
  (or (cdr (assq buffer whispr-refine--inflight-by-buffer)) 0))

(defun whispr-refine--buffer-inflight-bump (buffer delta)
  "把 BUFFER 的在飞实时请求数增减 DELTA；降到 0 时清掉该项，返回新计数。"
  (let ((count (max 0 (+ (whispr-refine--buffer-inflight buffer) delta))))
    (if (zerop count)
        (setq whispr-refine--inflight-by-buffer
              (assq-delete-all buffer whispr-refine--inflight-by-buffer))
      (setf (alist-get buffer whispr-refine--inflight-by-buffer
                       nil nil #'eq)
            count))
    count))

(defun whispr-refine--buffer-resume-waiting (buffer)
  "BUFFER 最后一个在飞实时请求结束后，唤醒等待中的全文精修 job。

全文精修启动时若该缓冲区还有实时请求在飞，会把 job 标记 `:waiting-live'
并暂不发第 1 批；这里在计数降到 0 的瞬间把它启动起来。"
  (let ((job (whispr-refine--job buffer)))
    (when (and job (plist-get job :waiting-live))
      (whispr-refine--job-update buffer :waiting-live nil)
      (whispr-refine--buffer-step buffer))))

(defvar whispr-refine--draining-waiters nil
  "`whispr-refine--resume-waiting-slot' 的重入守卫，防止排空过程递归自身。")

(defun whispr-refine--resume-waiting-slot ()
  "集中式排空等待全局并发槽位的全文 job（带重入守卫的迭代调度器）。

只要还有空闲槽位（`whispr-refine--inflight' 小于
`whispr-refine-max-inflight'）且存在 `:waiting-slot' 的 job，就循环取出
下一个等待者、清掉标志并推进它。若该 job 因整批被删光或请求构造失败而
直接结束、根本没占用槽位，在飞数仍低于上限，`while' 会立刻继续唤醒下
一个排队者，绝不饿死任何 job。排空后顺带冲刷实时微批队列。"
  (unless whispr-refine--draining-waiters
    (let ((whispr-refine--draining-waiters t))
      (while (and (< whispr-refine--inflight
                     (max 1 whispr-refine-max-inflight))
                  (cl-some (lambda (entry)
                             (plist-get (cdr entry) :waiting-slot))
                           whispr-refine--buffer-jobs))
        (let ((entry (cl-find-if
                      (lambda (candidate)
                        (plist-get (cdr candidate) :waiting-slot))
                      whispr-refine--buffer-jobs)))
          (whispr-refine--job-update (car entry) :waiting-slot nil)
          (whispr-refine--buffer-step (car entry))))
      (whispr-refine-flush))))

(defun whispr-refine--take-batch ()
  "从 `whispr-refine--pending' 取出一批同缓冲区的待纠错段落。

批次只包含与首个可发送项相同 `:buffer' 的项（同构批次，杜绝两个会议
缓冲混在一批里互相泄漏上下文 / 标题或发生 seq-id 碰撞）；其他缓冲区的
项原样留在 pending 中等待下一次 flush；正在全文精修中的缓冲区整体跳过。
没有可发送项时返回 nil。"
  (let* ((head (cl-find-if
                (lambda (item)
                  (not (whispr-refine--buffer-locked-p
                        (plist-get item :buffer))))
                whispr-refine--pending))
         (buffer (and head (plist-get head :buffer))))
    (when head
      (let ((batch nil)
            (rest nil))
        (dolist (item whispr-refine--pending)
          (if (eq (plist-get item :buffer) buffer)
              (push item batch)
            (push item rest)))
        (setq whispr-refine--pending (nreverse rest))
        (nreverse batch)))))

(defun whispr-refine-flush ()
  "立刻把当前积攒的待纠错段落作为一批发送；没有可发送批次时返回 nil。

批次只含同一缓冲区的段落；正在全文回溯精修的缓冲区会被跳过（其项留在
pending 里，待 `whispr-refine-buffer' 收尾时自动冲刷）。若在飞请求数已达
`whispr-refine-max-inflight'，则保留队列不动，等前序完成后再冲刷。"
  (interactive)
  (when whispr-refine--idle-timer
    (ignore-errors (cancel-timer whispr-refine--idle-timer))
    (setq whispr-refine--idle-timer nil))
  (when (< whispr-refine--inflight
           (max 1 whispr-refine-max-inflight))
    (let ((batch (whispr-refine--take-batch)))
      (when batch
        (let ((batch-buffer (plist-get (car batch) :buffer)))
          (whispr-refine--record-request)
          (let ((request (condition-case err
                             (whispr-refine-request batch)
                           (error
                            (whispr-refine--record-failure
                             (format "请求构造失败：%s"
                                     (error-message-string err)))
                            nil))))
            (if (not request)
                (progn
                  ;; 请求构造失败：保留队列顺序，避免静默丢掉待纠错段落
                  (setq whispr-refine--pending
                        (append batch whispr-refine--pending))
                  nil)
              (let ((done nil))
                (setq whispr-refine--inflight
                      (1+ whispr-refine--inflight))
                ;; 先记在该缓冲区名下：全文精修据此等待，绝不并发
                (whispr-refine--buffer-inflight-bump batch-buffer 1)
                (let ((finish
                       (lambda (response &optional reason)
                         (unless done
                           (setq done t)
                           (if response
                               (whispr-refine--apply-response
                                batch response)
                             (whispr-refine--record-failure
                              (or reason "请求失败（无响应）")))
                           (setq whispr-refine--inflight
                                 (max 0 (1- whispr-refine--inflight)))
                           ;; 最后一个在飞实时请求：唤醒等待中的全文精修
                           (when (zerop
                                  (whispr-refine--buffer-inflight-bump
                                   batch-buffer -1))
                             (whispr-refine--buffer-resume-waiting
                              batch-buffer))
                           ;; 全局槽位刚释放：唤醒等待槽位的全文精修 job
                           (whispr-refine--resume-waiting-slot)
                           (whispr-refine-flush)))))
                  (condition-case err
                      (whispr-refine--send-request request finish)
                    (error (funcall finish nil
                                    (format "发送失败：%s"
                                            (error-message-string err))))))
                t))))))))

;;;; ------------------------------ 全文回溯精修 ------------------------------

(defun whispr-refine--job (buffer)
  "返回 BUFFER 正在进行的全文精修任务 plist；没有返回 nil。"
  (cdr (assq buffer whispr-refine--buffer-jobs)))

(defun whispr-refine--job-set (buffer job)
  "把 BUFFER 的精修任务设为 JOB（nil 表示结束），返回 JOB。"
  (let ((entry (assq buffer whispr-refine--buffer-jobs)))
    (cond
     ((null job)
      (when entry
        (setq whispr-refine--buffer-jobs
              (delq entry whispr-refine--buffer-jobs))))
     (entry (setcdr entry job))
     (t (push (cons buffer job) whispr-refine--buffer-jobs))))
  job)

(defun whispr-refine--job-update (buffer &rest updates)
  "按 `:key value' 形式的 UPDATES 更新 BUFFER 的精修任务，返回新任务。"
  (let ((job (whispr-refine--job buffer)))
    (when job
      (while updates
        (setq job (plist-put job (car updates) (cadr updates))
              updates (cddr updates)))
      (whispr-refine--job-set buffer job))
    job))

(defun whispr-refine--buffer-advance (buffer count changed ok)
  "把 BUFFER 的精修任务推进 COUNT 段，累计修正 CHANGED，失败按 OK 累计。"
  (let* ((job (whispr-refine--job buffer))
         (done (+ (or (plist-get job :done) 0) count))
         (total (or (plist-get job :total) done))
         (failed (+ (or (plist-get job :failed) 0) (if ok 0 1))))
    (whispr-refine--job-update
     buffer :done done
     :changed (+ (or (plist-get job :changed) 0) changed)
     :failed failed)
    (message "Whispr 精修中 %d/%d..." done total)))

(defun whispr-refine--buffer-find-segment (segments seq-id)
  "在 SEGMENTS 中按稳定 SEQ-ID 找回当前最新段落；段落已删除返回 nil。"
  (and seq-id
       (cl-find (whispr-refine--normalize-id seq-id)
                segments
                :key (lambda (segment)
                       (whispr-refine--normalize-id
                        (plist-get segment :seq-id)))
                :test #'equal)))

(defun whispr-refine--buffer-step (buffer)
  "推进 BUFFER 的全文精修：迭代 + trampoline，O(1) Lisp 栈深度。

每批从任务快照的 `:remaining-ids' 头部取最多 `:batch-size' 个 id，再从
缓冲区**当前**段落表中按 id 找回最新正文组成真实 batch（途中删段自动
跳过、插段不重跑、绝不越界）。

`continue' 明确区分两种结局：
* 空批（整批段落被用户删光）与请求构造失败：推进游标后**继续**下一批，
  绝不能让 job 停在半路永久卡死；
* 真正发出异步请求：退出循环等回调。
全局并发上限由 `whispr-refine-max-inflight' / `whispr-refine--inflight'
统一约束：没有槽位时标记 `:waiting-slot' 并退出，等任一请求完成时唤醒。

防递归：本函数处理期间把 job 标记 `:stepping'；同步完成回调检测到它时
只置 `:step-again t' 交给本函数的 `while' 循环继续，**绝不递归调用自身**。"
  (let ((job (whispr-refine--job buffer)))
    (cond
     ((null job) nil)
     ((plist-get job :stepping)
      ;; 同步回调在 step 返回前重入：记下标志，交给外层 while 继续
      (whispr-refine--job-update buffer :step-again t)
      nil)
     (t
      (whispr-refine--job-update buffer :stepping t :step-again nil)
      (unwind-protect
          (let ((continue t))
            (while continue
              (let ((job (whispr-refine--job buffer)))
                (cond
                 ((null job)
                  (setq continue nil))
                 ((not (buffer-live-p buffer))
                  (whispr-refine--buffer-finish buffer)
                  (setq continue nil))
                 ((plist-get job :waiting-live)
                  ;; 还有实时请求在飞：等 finish 回调唤醒，本帧退出
                  (setq continue nil))
                 ((null (plist-get job :remaining-ids))
                  (whispr-refine--buffer-finish buffer)
                  (setq continue nil))
                 (t
                  (whispr-refine--job-update buffer :step-again nil)
                  (let* ((remaining (plist-get job :remaining-ids))
                         (batch-size
                          (max 1 (or (plist-get job :batch-size) 8)))
                         (ids (cl-subseq remaining
                                         0
                                         (min (length remaining)
                                              batch-size)))
                         (segments (whispr-refine--buffer-segments buffer))
                         (batch (delq nil
                                      (mapcar
                                       (lambda (id)
                                         (whispr-refine--buffer-find-segment
                                          segments id))
                                       ids))))
                    (cond
                     ;; 1) 整批段落都被用户删光：推进游标后继续下一批
                     ((null batch)
                      (whispr-refine--job-update
                       buffer :remaining-ids (nthcdr (length ids) remaining))
                      (whispr-refine--buffer-advance
                       buffer (length ids) 0 t))
                     ;; 2) 全局并发槽位已满：不消费本批，标记等待后退出
                     ((>= whispr-refine--inflight
                          (max 1 whispr-refine-max-inflight))
                      (whispr-refine--job-update buffer :waiting-slot t)
                      (setq continue nil))
                     (t
                      (whispr-refine--job-update
                       buffer :remaining-ids (nthcdr (length ids) remaining))
                      (let* ((title (whispr-refine--buffer-title buffer))
                             ;; 每批现读：上一批回写后的正文就是本批上下文
                             (context
                              (whispr-refine--collect-context batch))
                             (request nil)
                             (error-text nil))
                        (whispr-refine--record-request)
                        (condition-case err
                            (setq request
                                  (whispr-refine-request
                                   batch context title))
                          (error
                           (setq error-text
                                 (format "请求构造失败：%s"
                                         (error-message-string err)))))
                        (if (null request)
                            ;; 3) 请求构造失败：记失败、推进后继续下一批
                            (progn
                              (whispr-refine--record-failure
                               (or error-text "请求构造失败"))
                              (whispr-refine--buffer-advance
                               buffer (length ids) 0 nil))
                          ;; 4) 真正发出：占用一个全局槽位
                          (setq whispr-refine--inflight
                                (1+ whispr-refine--inflight))
                          (let ((done nil))
                            (let ((callback
                                   (lambda (response &optional reason)
                                     (unless done
                                       (setq done t)
                                       (let ((result
                                              (if response
                                                  (whispr-refine--apply-response
                                                   batch response)
                                                (progn
                                                  (whispr-refine--record-failure
                                                   (or reason
                                                       "请求失败（无响应）"))
                                                  nil))))
                                         (whispr-refine--buffer-advance
                                          buffer (length ids)
                                          (or (plist-get result :changed) 0)
                                          (plist-get result :ok)))
                                       (setq whispr-refine--inflight
                                             (max 0
                                                  (1- whispr-refine--inflight)))
                                       ;; 释放槽位：先唤醒等待槽位的其它
                                       ;; 全文 job，再冲刷实时队列
                                       (whispr-refine--resume-waiting-slot)
                                       (whispr-refine-flush)
                                       (when (whispr-refine--job buffer)
                                         (if (plist-get
                                              (whispr-refine--job buffer)
                                              :stepping)
                                             ;; 同步完成：交给外层 while 继续
                                             (whispr-refine--job-update
                                              buffer :step-again t)
                                           ;; 异步完成：从新栈帧继续
                                           (whispr-refine--buffer-step
                                            buffer)))))))
                              (condition-case err
                                  (whispr-refine--send-request
                                   request callback)
                                (error
                                 (funcall callback
                                          nil
                                          (format "发送失败：%s"
                                                  (error-message-string
                                                   err)))))))
                          ;; 同步完成 → 继续下一批；异步在飞 → 退出等回调
                          (unless (plist-get (whispr-refine--job buffer)
                                             :step-again)
                            (setq continue nil))))))))))))
        (whispr-refine--job-update buffer :stepping nil :step-again nil))))))

(defun whispr-refine--buffer-finish (buffer)
  "结束 BUFFER 的全文精修，汇报汇总并返回结果 plist。

收尾后立即 `whispr-refine-flush' 一次：精修期间该缓冲区被锁定，实时
微批项只能留在 pending 里，现在必须自动冲刷出发（其他缓冲区照常）。"
  (let* ((job (whispr-refine--job buffer))
         (total (or (plist-get job :total) 0))
         (done (or (plist-get job :done) 0))
         (changed (or (plist-get job :changed) 0))
         (failed (or (plist-get job :failed) 0)))
    (when job
      (whispr-refine--job-set buffer nil)
      (message "Whispr 全文精修完成：共处理 %d 段，修正 %d 段（失败 %d 批）"
               done changed failed)
      (whispr-refine-flush)
      (list :total total :processed done :changed changed :failed failed))))

(defun whispr-refine--target-buffer (&optional buffer)
  "确定全文精修的目标缓冲区：BUFFER > 当前会议缓冲区 > 活跃会议缓冲区。"
  (cond
   ((bufferp buffer) buffer)
   ((derived-mode-p 'whispr-meeting-mode) (current-buffer))
   ((and (boundp 'whispr-meeting--buffer)
         (buffer-live-p whispr-meeting--buffer))
    whispr-meeting--buffer)
   (t (current-buffer))))

;;;###autoload
(defun whispr-refine-buffer (&optional buffer)
  "对整个会议缓冲区做串行滑动上下文精修（V5）。

BUFFER 省略时取当前 `whispr-meeting-mode' 缓冲区（没有则取活跃会议
缓冲区）。先提取全部带 `whispr-seq-id' 的定稿段落，再按
`whispr-refine-buffer-batch-size' 切批；每批以刚刚精修过的前
`whispr-refine-context-segments' 段作为只读上下文，上一批回写完成后才
发送下一批，因此绝不并发乱序。进度与汇总在 echo area 回报，缓冲区与
SQLite FTS5 索引原地更新。同一缓冲区已在精修中时不会重复启动。"
  (interactive)
  (let* ((buffer (whispr-refine--target-buffer buffer))
         (segments (whispr-refine--buffer-segments buffer)))
    (cond
     ((not (buffer-live-p buffer))
      (user-error "Whispr：目标缓冲区不存在"))
     ((whispr-refine--job buffer)
      (let ((job (whispr-refine--job buffer)))
        (message "Whispr：该缓冲区已在全文精修中（%d/%d），不重复启动"
                 (or (plist-get job :done) 0)
                 (or (plist-get job :total) 0)))
      nil)
     ((null segments)
      (user-error "Whispr：缓冲区里还没有任何定稿段落，无法精修"))
     (t
      (let* ((batch-size (max 1 (or whispr-refine-buffer-batch-size 8)))
             (inflight (whispr-refine--buffer-inflight buffer))
             (waiting (> inflight 0)))
        ;; 先注册 job（立刻阻止后续新实时批次），再决定是否等待在飞请求。
        ;; 快照稳定的 seq-id 列表：后续每批都按 id 回找最新正文，用户在
        ;; 精修途中删段自动跳过、插段也不会造成下标偏移或重跑。
        (whispr-refine--job-set
         buffer (list :total (length segments) :done 0 :changed 0 :failed 0
                      :batch-size batch-size
                      :waiting-live waiting
                      :stepping nil
                      :step-again nil
                      :remaining-ids
                      (mapcar (lambda (segment)
                                (plist-get segment :seq-id))
                              segments)))
        (if waiting
            (message "Whispr：%d 个实时微批请求在飞，待其完成后再开始全文精修（共 %d 段）"
                     inflight (length segments))
          (message "Whispr 精修中 0/%d..." (length segments)))
        (unless waiting
          (whispr-refine--buffer-step buffer))
        t)))))

(provide 'whispr-refine)
;;; whispr-refine.el ends here
