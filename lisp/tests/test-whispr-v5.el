;;; test-whispr-v5.el --- V5-4a 滑动上下文精修 2.0 / qwen3 / doctor ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; V5-4a 的验收点（蓝图 §2.5 + §3 V5-4a）：
;;
;;   1. 会议缓冲区扫描：`whispr-refine--buffer-title' 取 `#+TITLE:'，
;;      `whispr-refine--buffer-segments' 按缓冲顺序提取带 `whispr-seq-id' 的
;;      定稿段落（正文不含 `- [HH:MM:SS] [说话人] ' 前缀），
;;      `whispr-refine--collect-context' 精确取紧邻本批之前的前 N 条，
;;      绝不混入 batch 自身，配置为 0 时不附带。
;;   2. 响应解析加固：推理模型的思考块（think 标签对，跨行 / 多个 /
;;      未闭合）先被剥离，
;;      再容忍 Markdown 代码围栏；空数组视为「成功但无修正」。
;;   3. 回写边界：模型误把只读 context 的 id 放进 JSON 时被严格拦截，
;;      前文一个字都不改，只有 batch 内的段落计数与回写。
;;   4. `whispr-refine-stats' 在成功 / 无修正 / 失败路径准确累加
;;      （:requests :succeeded :changed :failed :last-error）。
;;   5. `M-x whispr-refine-buffer'：18 段多批次串行滑动精修（第 2 批收到的
;;      上下文必须是第 1 批精修后的最新正文）、同步更新 buffer 与 storage、
;;      echo area 进度与汇总、同缓冲重入保护。
;;   6. `qwen3' 进入 `whispr-engine' / `whispr-meeting-engine' 的 Customize
;;      枚举，`whispr-doctor' 展示 Qwen3-ASR / TEN-VAD 就绪状态与精修统计。
;;   7. 解析契约：顶层必须是 JSON 数组（`null' / `false' / `{}' / 原子值
;;      判失败），空数组精确返回无修正，数组内非法元素被逐个跳过。
;;   8. JSON 感知的思考块剥离：正文已是数组时字符串字面量里的标签一字不删
;;      （含外层 API JSON 包装路径）。
;;   9. 实时微批按 `:buffer' 切同构批次，多会议混队绝不串上下文 / 标题。
;;  10. 全文精修与实时微批按缓冲区串行互斥：锁定期间不发请求，收尾后自动
;;      冲刷期间积攒的实时队列。
;;  11. dead buffer / 段落已删 / 库写失败都不虚计 `:changed'、不单方面写库，
;;      库写失败不阻断后续项。
;;  12. 全文精修按稳定 `:seq-id' 快照推进：途中删段自动跳过、插段不重跑，
;;      绝不越界或卡死 job；`while' + trampoline 迭代，200 批同步失败也
;;      不递归自身（max-depth 1）。
;;  13. 思考块只剥最外围：开头/末尾包围数组的标签被剥除，数组字符串字面量
;;      内部的同名字面量一字不删（裸串与围栏两种包裹）。
;;  14. 按缓冲区记录在飞实时请求：全文精修启动时有在飞请求则先等待，实时
;;      回调清零后自动启动第 1 批。
;;  15. 陈旧响应保护：请求在飞期间用户手改了该段，响应回来绝不覆盖。
;;  16. SQLite 返回 nil 与 `:changed` 独立统计；同一 id 重复只写回一次；
;;      narrowing 下全文精修仍能更新窄化区外段落且不破坏窄化。
;;  17. `--buffer-step` 的 continue 语义：中间整批被删光 / 每批请求构造失败
;;      都推进游标继续，job 绝不永久卡死；全局并发上限 `max-inflight`
;;      接入全文精修，3 个缓冲区并发时同时在飞始终 <= 2 且自动续跑。
;;  18. 前导思考块的闭合标签落在 JSON 字符串内部时视为未闭合，绝不截断
;;      字面量（裸串与围栏包裹均可解析）。
;;  19. 陈旧响应按精确 `equal` 判定：仅空白变化、或原空串段被用户填入内容
;;      都拦截；未传 `:text` 的旧调用方保持旧语义。
;;  20. 删除未使用的 `whispr-refine--segment-current-text` 死代码。
;;  21. 槽位排空调度器：A 在飞、B/C 排队时，排在最前的等待者变成空批或
;;      请求构造失败（都不消耗槽位）后，循环继续唤醒后续排队者，全部收尾。
;;  22. JSON 语法感知提取（`json-parse-buffer'）：跳过思考块里的 `[x]' /
;;      `[1,2]'，未闭合思考含 `[x]' 且数组字符串内含闭合标签也完整保留。
;;  23. 只有草稿数组的思考块（`think draft [数组] /think`、`[1,2]' 版本及
;;      围栏版）必须判解析失败，经 apply-response 绝不改 buffer / SQLite；
;;      数组之后的孤立闭合标签一律不算合法尾部。
;;  24. 尾部清洗用 `(substring s pos)' 逐段匹配（Emacs 串首锚定只认下标 0）：
;;      空白后的成对块、多个成对块、围栏 + 尾部块都放行，孤立闭合标签拒绝。
;;
;; 全部离线：`whispr-refine-request-function' 注入请求函数，不建 socket、
;; 不跑 curl、不碰真实 LLM。
;;
;; 运行：
;;   emacs --batch -L lisp -L lisp/tests -l ert -l lisp/tests/test-whispr-v5.el \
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

;;;; ============================== 测试夹具 ==============================

(defmacro whispr-v5-test--with-clean-state (&rest body)
  "隔离 refine 全局状态（队列 / 在飞 / 任务 / 统计）并回收新建缓冲区。"
  (declare (indent 0) (debug t))
  `(let ((whispr-refine--pending nil)
         (whispr-refine--idle-timer nil)
         (whispr-refine--inflight 0)
         (whispr-refine--inflight-by-buffer nil)
         (whispr-refine--buffer-jobs nil)
         (whispr-refine--stats (copy-sequence whispr-refine--stats-initial))
         (whispr-refine-request-function nil)
         (whispr-refine-context-segments 8)
         (whispr-refine-buffer-batch-size 8)
         (whispr-live-refine nil)
         (whispr-v5-test--existing (buffer-list)))
     (unwind-protect
         (progn ,@body)
       (when (timerp whispr-refine--idle-timer)
         (ignore-errors (cancel-timer whispr-refine--idle-timer)))
       (setq whispr-refine--pending nil
             whispr-refine--idle-timer nil
             whispr-refine--inflight 0
             whispr-refine--buffer-jobs nil)
       (dolist (buffer (buffer-list))
         (unless (memq buffer whispr-v5-test--existing)
           (when (buffer-live-p buffer)
             (ignore-errors (kill-buffer buffer))))))))

(defun whispr-v5-test--buffer (n &optional title)
  "创建带 N 段定稿段落的会议缓冲区，并把 `#+TITLE:' 改成 TITLE。

段落正文形如「第K段旧词。」，说话人交替 spk1 / spk2，`whispr-seq-id' 为
1..N，与真实 `whispr-buffer-append-final' 写入的格式完全一致。"
  (let ((buffer (whispr-meeting-create "qwen3" "/tmp/v5.wav" "zh")))
    (with-current-buffer buffer
      (when title
        (let ((inhibit-read-only t)
              (buffer-undo-list t))
          (save-excursion
            (goto-char (point-min))
            (when (re-search-forward "^#\\+TITLE:.*$" nil t)
              (replace-match (format "#+TITLE: %s" title) t t)))))
      (dotimes (i n)
        (let ((seq (1+ i)))
          (whispr-buffer-append-final
           buffer (list :text (format "第%d段旧词。" seq)
                        :start (float i) :end (float (1+ i))
                        :speaker (format "spk%d" (1+ (% i 2)))
                        :id seq)))))
    buffer))

(defun whispr-v5-test--user-prompt (request)
  "从 REQUEST plist 里取出 user 消息正文（兼容两种 LLM 协议）。"
  (let* ((body (json-parse-string (plist-get request :body)
                                  :object-type 'alist
                                  :array-type 'list))
         (messages (alist-get 'messages body))
         (user (alist-get 'content (car (last messages)))))
    (or (and (stringp user) user) "")))

(defun whispr-v5-test--request-system (request)
  "从 REQUEST plist 里取出 system 指令（兼容两种 LLM 协议）。"
  (let* ((body (json-parse-string (plist-get request :body)
                                  :object-type 'alist
                                  :array-type 'list))
         (messages (alist-get 'messages body))
         (system (or (alist-get 'system body)
                     (and (> (length messages) 1)
                          (alist-get 'content (car messages))))))
    (or (and (stringp system) system) "")))

;;;; ============================== 1. 缓冲区扫描与滑动上下文 ==============================

(defun whispr-v5-test--delete-segment (buffer seq-id)
  "删除 BUFFER 中 `whispr-seq-id' 为 SEQ-ID 的整行；成功返回 t。"
  (with-current-buffer buffer
    (save-excursion
      (goto-char (point-min))
      (let (found)
        (while (and (not found) (not (eobp)))
          (if (equal (get-text-property (line-beginning-position)
                                        'whispr-seq-id)
                     seq-id)
              (let ((inhibit-read-only t)
                    (buffer-undo-list t))
                (delete-region (line-beginning-position)
                               (min (point-max) (1+ (line-end-position))))
                (setq found t))
            (forward-line 1)))
        found))))

(defun whispr-v5-test--append-segment (buffer seq-id)
  "在 BUFFER 末尾追加一条 seq-id 为 SEQ-ID 的定稿段落。"
  (whispr-buffer-append-final
   buffer (list :text (format "第%d段旧词。" seq-id)
                :start 0.0 :end 1.0
                :speaker "spk1" :id seq-id))
  seq-id)

(ert-deftest whispr-v5-test-buffer-segments-title-and-context ()
  "按缓冲顺序提取定稿段落与 `#+TITLE:'，并精确抽取前 N 条只读上下文。"
  (whispr-v5-test--with-clean-state
   (let ((buffer (whispr-v5-test--buffer 12 "V5 测试会议")))
     (unwind-protect
         (let ((segments (whispr-refine--buffer-segments buffer)))
           ;; 段数与顺序：1..12，正文已去掉时间戳 / 说话人前缀
           (should (= (length segments) 12))
           (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                  segments)
                          (cl-loop for i from 1 to 12 collect i)))
           (should (equal (plist-get (nth 0 segments) :text) "第1段旧词。"))
           (should (equal (plist-get (nth 0 segments) :speaker) "spk1"))
           (should (eq (plist-get (nth 0 segments) :buffer) buffer))
           ;; 标题
           (should (equal (whispr-refine--buffer-title buffer) "V5 测试会议"))
           (should-not (whispr-refine--buffer-title (generate-new-buffer " *no-title*")))
           ;; 默认 8 条上下文：batch = id 9/10，context 只能是 1..8
           (let* ((batch (cl-subseq segments 8 10))
                  (context (whispr-refine--collect-context batch)))
             (should (= (length context) 8))
             (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                    context)
                            '(1 2 3 4 5 6 7 8)))
             (should (equal (mapcar (lambda (seg) (plist-get seg :text))
                                    context)
                            (cl-loop for i from 1 to 8
                                     collect (format "第%d段旧词。" i))))
             (should-not
              (cl-intersection
               (mapcar (lambda (seg) (plist-get seg :seq-id)) batch)
               (mapcar (lambda (seg) (plist-get seg :seq-id)) context))))
           ;; 靠近开头时不足 N 条，且仍然是紧邻本批之前的那些段
           (let* ((batch (cl-subseq segments 2 4))
                  (context (whispr-refine--collect-context batch)))
             (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                    context)
                            '(1 2))))
           ;; batch 自身绝不混入 context：即使 batch 只有中间的 id
           (let* ((batch (list (nth 4 segments) (nth 5 segments)))
                  (context (whispr-refine--collect-context batch)))
             (should (equal (mapcar (lambda (seg) (plist-get seg :seq-id))
                                    context)
                            '(1 2 3 4))))
           ;; 配置为 0 时不附带
           (let ((whispr-refine-context-segments 0))
             (should-not (whispr-refine--collect-context
                          (cl-subseq segments 8 10))))
           ;; 首批没有前文
           (should-not (whispr-refine--collect-context
                        (cl-subseq segments 0 8))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-request-auto-context-and-title ()
  "单参调用 `whispr-refine-request' 时自动补齐 context 与 `#+TITLE:' 主题。"
  (whispr-v5-test--with-clean-state
   (let ((buffer (whispr-v5-test--buffer 6 "自动补全会议")))
     (unwind-protect
         (let* ((segments (whispr-refine--buffer-segments buffer))
                (batch (cl-subseq segments 4 6))
                (whispr-hotwords nil)
                (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
                (request (whispr-refine-request batch))
                (user (whispr-v5-test--user-prompt request))
                (system (whispr-v5-test--request-system request)))
           ;; 主题 + 只读前文 + 热词表 + 待校对段落
           (should (string-match-p (regexp-quote "会议主题：自动补全会议") user))
           (should (string-match-p (regexp-quote "前文上下文") user))
           (should (string-match-p (regexp-quote "严禁在返回 JSON 中输出这些 id")
                                   user))
           (should (string-match-p (regexp-quote "第1段旧词。") user))
           (should (string-match-p (regexp-quote "第4段旧词。") user))
           (should (string-match-p (regexp-quote "第5段旧词。") user))
           (should (string-match-p (regexp-quote "第6段旧词。") user))
           (should (string-match-p (regexp-quote "当前热词表") user))
           (should (string-match-p (regexp-quote "待校对段落") user))
           ;; System Prompt：授权依据语境纠错 + 严禁删减/扩写/改写语序
           (should (string-match-p (regexp-quote "JSON 数组") system))
           (should (string-match-p (regexp-quote "严禁删减") system))
           (should (string-match-p (regexp-quote "严禁扩写") system))
           (should (string-match-p (regexp-quote "严禁润色或改写语序") system))
           (should (string-match-p (regexp-quote "音近") system))
           ;; title 显式覆盖
           (let ((custom (whispr-refine-request batch nil "手写主题")))
             (should (string-match-p
                      (regexp-quote "会议主题：手写主题")
                      (whispr-v5-test--user-prompt custom)))))
       (kill-buffer buffer)))))

;;;; ============================== 2. 思考块 / 围栏剥离 ==============================

;; 思考块标签拆开拼接：避免源码里出现完整的 HTML 风格标签字面量。
(defconst whispr-v5-test--think-beg (concat "<" "think>")
  "推理模型思考块的起始标签。")
(defconst whispr-v5-test--think-end (concat "</" "think>")
  "推理模型思考块的结束标签。")

(ert-deftest whispr-v5-test-strip-think-and-fences ()
  "剥离思考块与围栏；正文本身是 JSON 数组时绝不触碰内部字符串字面量。"
  (let ((beg whispr-v5-test--think-beg)
        (end whispr-v5-test--think-end))
    ;; 纯围栏
    (should (equal (whispr-refine--strip-fences
                    "```json\n[{\"id\":1,\"text\":\"Acme 公司\"}]\n```")
                   "[{\"id\":1,\"text\":\"Acme 公司\"}]"))
    ;; 单块（同一行）
    (should (equal (whispr-refine--strip-think
                    (concat beg "嗯，想一下。" end
                            "[{\"id\":1,\"text\":\"对公转账\"}]"))
                   "[{\"id\":1,\"text\":\"对公转账\"}]"))
    ;; 开头跨行思考块（只在最外围剥离）
    (should (equal (whispr-refine--strip-think
                    (concat beg "第一段推理\n第二段推理\n" end "middle"))
                   "middle"))
    ;; 开头连续多个思考块（只在最外围剥离）
    (should (equal (whispr-refine--strip-think
                    (concat beg "x" end beg "y" end "c"))
                   "c"))
    ;; 正文中间的思考块标签不属于外围，原样保留（不误伤内部字面量）
    (should (equal (whispr-refine--strip-think
                    (concat "before\n" beg "推理\n" end "middle"))
                   (concat "before\n" beg "推理\n" end "middle")))
    ;; 未闭合：剥掉开标签与 `[' 之前的推理文字，数组本身完整保留
    (should (equal (whispr-refine--strip-think
                    (concat beg "推理中[{\"id\":3,\"text\":\"y\"}]"))
                   "[{\"id\":3,\"text\":\"y\"}]"))
    ;; 思考块 + 围栏组合在解析层完整可用
    (should (equal (whispr-refine--parse-corrections
                    (concat "```json\n" beg "嗯，先看看热词。" end
                            "\n[{\"id\":2,\"text\":\"x\"}]\n```"))
                   '((2 . "x"))))
    (should (equal (whispr-refine--parse-corrections
                    (concat "让我想想。\n" beg "推理" end
                            "\n```json\n[{\"id\":9,\"text\":\"Acme 公司\"}]\n```"))
                   '((9 . "Acme 公司"))))
    ;; JSON 字符串字面量里的标签必须一字不删
    (let* ((literal (concat "字面 " "<" "think>保留<" "/think> 正文"))
           (array (json-serialize
                   (vector (list (cons 'id 5) (cons 'text literal))))))
      (should (equal (whispr-refine--strip-think array) array))
      (should (equal (whispr-refine--clean-content array) array))
      (should (equal (whispr-refine--parse-corrections array)
                     (list (cons 5 literal)))))
    ;; 外层 API JSON 包装里的正文字面量同样不被误伤
    (let* ((literal (concat "字面 " "<" "think>保留<" "/think> 正文"))
           (inner (decode-coding-string
                   (json-serialize
                    (vector (list (cons 'id 6) (cons 'text literal))))
                   'utf-8))
           (response (json-serialize
                      (list (cons 'choices
                                  (vector
                                   (list (cons 'message
                                               (list (cons 'content
                                                           inner))))))))))
      (should (equal (whispr-refine--parse-corrections
                      (whispr-refine--extract-content response))
                     (list (cons 6 literal)))))
    ;; 外围思考块包裹数组：外围被剥除，内部字面量一字不删（裸串 + 围栏）
    (let* ((inner-text (concat "keep " "<" "think>x" "/think>"))
           (array (decode-coding-string
                   (json-serialize
                    (vector (list (cons 'id 1) (cons 'text inner-text))))
                   'utf-8))
           (wrapped (concat beg "r" end array))
           (fenced (concat "```json\n" beg "r" end "\n" array "\n```")))
      (should (equal (whispr-refine--strip-think wrapped) array))
      (should (equal (whispr-refine--parse-corrections wrapped)
                     (list (cons 1 inner-text))))
      (should (equal (whispr-refine--parse-corrections fenced)
                     (list (cons 1 inner-text)))))
    ;; 空数组是「成功但无修正」
    (let ((parsed (whispr-refine--parse-corrections* "[]")))
      (should (plist-get parsed :ok))
      (should-not (plist-get parsed :items))
      (should-not (plist-get parsed :error)))
    ;; 纯文本不是合法响应
    (should-not (plist-get (whispr-refine--parse-corrections* "not json at all")
                           :ok))))

(ert-deftest whispr-v5-test-parse-corrections-json-contract ()
  "顶层必须是 JSON 数组；null / false / {} / 原子值一律解析失败。"
  (dolist (bad '("null" "false" "true" "{}" "0" "3.5" "\"text\""
                 "{\"id\":1,\"text\":\"x\"}"))
    (let ((parsed (whispr-refine--parse-corrections* bad)))
      (should-not (plist-get parsed :ok))
      (should (stringp (plist-get parsed :error)))
      (should-not (whispr-refine--parse-corrections bad))))
  ;; 数组内非法元素被跳过，合法元素照常提取（绝不只看第一个元素）
  (let ((parsed
         (whispr-refine--parse-corrections*
          (concat "[null, false, {}, 3, \"s\","
                  " {\"id\":1,\"text\":\"x\"},"
                  " {\"id\":2,\"text\":\"  \"},"
                  " {\"id\":3,\"text\":\"y\"}]"))))
    (should (plist-get parsed :ok))
    (should (equal (plist-get parsed :items) '((1 . "x") (3 . "y")))))
  ;; 全是非法元素：数组本身合法、无修正、无错误
  (let ((parsed (whispr-refine--parse-corrections* "[null, false, {}]")))
    (should (plist-get parsed :ok))
    (should-not (plist-get parsed :items))
    (should-not (plist-get parsed :error)))
  ;; 空数组精确回包
  (should (equal (whispr-refine--parse-corrections* "[]")
                 '(:ok t :items nil :error nil)))
  ;; 同一 id 重复出现（文本不同）只保留首次
  (should (equal (whispr-refine--parse-corrections
                  (concat "[{\"id\":1,\"text\":\"第一次\"},"
                          "{\"id\":1,\"text\":\"第二次\"}]"))
                 '((1 . "第一次"))))
  (let ((parsed (whispr-refine--parse-corrections*
                 (concat "[{\"id\":2,\"text\":\"\"},"
                         "{\"id\":2,\"text\":\"后到\"}]"))))
    ;; 首次出现是空文本（被跳过）时，后续合法项仍可生效
    (should (equal (plist-get parsed :items) '((2 . "后到"))))))

(ert-deftest whispr-v5-test-apply-response-rejects-context-ids ()
  "模型误把只读 context 的 id 放进 JSON 时绝不改写前文，只回写 batch。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 6 "拦截测试"))
          (segments (whispr-refine--buffer-segments buffer))
          (batch (cl-subseq segments 4 6))
          (storage-updates nil))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 99))
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (session-id seq-id new-text)
                        (push (list session-id seq-id new-text) storage-updates)
                        t)))
             (let* ((response
                     (concat
                      "[{\"id\":1,\"text\":\"第1段被误改。\"},"
                      "{\"id\":2,\"text\":\"第2段被误改。\"},"
                      "{\"id\":5,\"text\":\"第5段新词。\"}]"))
                    (result (whispr-refine--apply-response batch response)))
               (should (plist-get result :ok))
               (should (= (plist-get result :changed) 1))
               ;; 前文（context 里的 id 1/2）一个字都没改
               (should (equal (whispr-refine--buffer-segment-text buffer 1)
                              "第1段旧词。"))
               (should (equal (whispr-refine--buffer-segment-text buffer 2)
                              "第2段旧词。"))
               ;; batch 内的 id 5 正常回写
               (should (equal (whispr-refine--buffer-segment-text buffer 5)
                              "第5段新词。"))
               (should (equal storage-updates '((99 5 "第5段新词。"))))
               (let ((stats (whispr-refine-stats)))
                 (should (= (plist-get stats :succeeded) 1))
                 (should (= (plist-get stats :changed) 1))))))
       (kill-buffer buffer)))))

;;;; ============================== 4. 运行统计 ==============================

(ert-deftest whispr-v5-test-refine-stats-accounting ()
  "成功 / 无实际修正 / 解析失败三条路径的统计累加与最近错误记录。"
  (whispr-v5-test--with-clean-state
   (let ((buffer (whispr-v5-test--buffer 4 "统计测试")))
     (unwind-protect
         (with-current-buffer buffer
           (let ((whispr-live-refine t)
                 (whispr-live-refine-batch-size 10)
                 (whispr-live-refine-idle-seconds 60.0)
                 (whispr-hotwords nil)
                 (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
                 (whispr-refine-request-function
                  (lambda (_request)
                    "[{\"id\":3,\"text\":\"第3段新词。\"}]")))
             (whispr-refine-reset-stats)
             (should (equal (whispr-refine-stats) whispr-refine--stats-initial))
             ;; 成功且确实修正 1 段
             (whispr-refine-enqueue (list :id 3 :text "第3段旧词。") buffer)
             (should (whispr-refine-flush))
             (let ((stats (whispr-refine-stats)))
               (should (= (plist-get stats :requests) 1))
               (should (= (plist-get stats :succeeded) 1))
               (should (= (plist-get stats :changed) 1))
               (should (= (plist-get stats :failed) 0))
               (should-not (plist-get stats :last-error)))
             ;; 同一文本再回一次：成功但不计入修正
             (whispr-refine-enqueue (list :id 3 :text "第3段新词。") buffer)
             (should (whispr-refine-flush))
             (let ((stats (whispr-refine-stats)))
               (should (= (plist-get stats :requests) 2))
               (should (= (plist-get stats :succeeded) 2))
               (should (= (plist-get stats :changed) 1))
               (should (= (plist-get stats :failed) 0)))
             ;; 解析失败：失败数 +1、最近错误可读、原文保留
             (let ((whispr-refine-request-function
                    (lambda (_request) "not json at all")))
               (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
               (should (whispr-refine-flush)))
             (let ((stats (whispr-refine-stats)))
               (should (= (plist-get stats :requests) 3))
               (should (= (plist-get stats :succeeded) 2))
               (should (= (plist-get stats :failed) 1))
               (should (stringp (plist-get stats :last-error)))
               (should (string-match-p "JSON"
                                       (plist-get stats :last-error))))
             (should (equal (whispr-refine--buffer-segment-text buffer 1)
                            "第1段旧词。"))
             ;; 复位
             (whispr-refine-reset-stats)
             (should (equal (whispr-refine-stats) whispr-refine--stats-initial))))
       (kill-buffer buffer)))))

;;;; ============================== 5. 全文回溯精修 ==============================

(ert-deftest whispr-v5-test-refine-buffer-sliding-multi-batch ()
  "18 段按 8 条一批串行滑动：后批上下文就是前批精修后的最新正文。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 18 "全文精修"))
          (requests nil)
          (storage-updates nil)
          (messages nil)
          (call 0))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 4242))
           (let ((whispr-refine-buffer-batch-size 8)
                 (whispr-refine-context-segments 8)
                 (whispr-refine-request-function
                  (lambda (request)
                    (push request requests)
                    (setq call (1+ call))
                    (let ((start (1+ (* (1- call) 8)))
                          (end (min 18 (* call 8))))
                      (json-serialize
                       (vconcat
                        (cl-loop for id from start to end
                                 collect (list (cons 'id id)
                                               (cons 'text
                                                     (format "第%d段新词%d。"
                                                             id call))))))))))
             (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                        (lambda (session-id seq-id new-text)
                          (push (list session-id seq-id new-text)
                                storage-updates)
                          t))
                       ((symbol-function 'message)
                        (lambda (format-string &rest args)
                          (push (apply #'format format-string args) messages)
                          nil)))
               (should (whispr-refine-buffer buffer))))
           ;; 三批按序发出，18 段全部回写 buffer 与 storage
           (should (= (length requests) 3))
           (should (= (length storage-updates) 18))
           (should (cl-every (lambda (update) (= (car update) 4242))
                             storage-updates))
           ;; 请求是按批顺序 push 的：nth 2 = 第 1 批，nth 1 = 第 2 批，nth 0 = 第 3 批
           (let ((user1 (whispr-v5-test--user-prompt (nth 2 requests)))
                 (user2 (whispr-v5-test--user-prompt (nth 1 requests)))
                 (user3 (whispr-v5-test--user-prompt (nth 0 requests))))
             ;; 首批带主题、无前文
             (should (string-match-p (regexp-quote "会议主题：全文精修") user1))
             (should-not (string-match-p
                          (regexp-quote "前文上下文（仅供理解") user1))
             ;; 第 2 批的上下文是第 1 批精修后的正文，待校对段落仍是旧正文
             (should (string-match-p (regexp-quote "前文上下文（仅供理解") user2))
             (should (string-match-p (regexp-quote "第1段新词1。") user2))
             (should (string-match-p (regexp-quote "第8段新词1。") user2))
             (should-not (string-match-p (regexp-quote "第1段旧词。") user2))
             (should (string-match-p (regexp-quote "第9段旧词。") user2))
             ;; 第 3 批的上下文是第 2 批精修后的正文
             (should (string-match-p (regexp-quote "第9段新词2。") user3))
             (should (string-match-p (regexp-quote "第16段新词2。") user3))
             (should-not (string-match-p (regexp-quote "第9段旧词。") user3)))
           ;; 缓冲区正文：每批的修正都落到了正确的 seq-id
           (should (equal (whispr-refine--buffer-segment-text buffer 1)
                          "第1段新词1。"))
           (should (equal (whispr-refine--buffer-segment-text buffer 8)
                          "第8段新词1。"))
           (should (equal (whispr-refine--buffer-segment-text buffer 9)
                          "第9段新词2。"))
           (should (equal (whispr-refine--buffer-segment-text buffer 16)
                          "第16段新词2。"))
           (should (equal (whispr-refine--buffer-segment-text buffer 17)
                          "第17段新词3。"))
           (should (equal (whispr-refine--buffer-segment-text buffer 18)
                          "第18段新词3。"))
           ;; echo area 进度与汇总
           (should (cl-some (lambda (msg)
                              (string-match-p
                               (regexp-quote "Whispr 精修中 8/18...") msg))
                            messages))
           (should (cl-some (lambda (msg)
                              (string-match-p
                               (regexp-quote "Whispr 精修中 18/18...") msg))
                            messages))
           (should (cl-some
                   (lambda (msg)
                     (string-match-p
                      (regexp-quote
                       "Whispr 全文精修完成：共处理 18 段，修正 18 段（失败 0 批）")
                      msg))
                   messages))
           ;; 结束后任务已清除，可再次启动
           (should-not (whispr-refine--job buffer))
           ;; 统计同样是 3 次请求 / 3 次成功 / 18 段修正
           (let ((stats (whispr-refine-stats)))
             (should (= (plist-get stats :requests) 3))
             (should (= (plist-get stats :succeeded) 3))
             (should (= (plist-get stats :changed) 18))
             (should (= (plist-get stats :failed) 0))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-reentrancy-guard ()
  "同缓冲区已在全文精修中时不重复启动，也不会多发请求。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 4 "重入测试"))
          (requests 0)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 2)
               (whispr-refine-context-segments 2)
               (whispr-refine-request-function
                (lambda (_request callback)
                  (setq requests (1+ requests))
                  (push callback callbacks)
                  nil)))
           ;; 第一次启动：请求挂起（回调尚未调用）
           (should (whispr-refine-buffer buffer))
           (should (= requests 1))
           (should (whispr-refine--job buffer))
           ;; 再次启动被重入保护拦住
           (should-not (whispr-refine-buffer buffer))
           (should (= requests 1))
           ;; 第 1 批回写完成 → 自动发第 2 批
           (funcall (car callbacks)
                    (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                            "{\"id\":2,\"text\":\"第2段新词。\"}]"))
           (should (= requests 2))
           (should (equal (whispr-refine--buffer-segment-text buffer 1)
                          "第1段新词。"))
           ;; 第 2 批完成后任务清除，可以再次启动
           (funcall (car callbacks)
                    (concat "[{\"id\":3,\"text\":\"第3段新词。\"},"
                            "{\"id\":4,\"text\":\"第4段新词。\"}]"))
           (should (= requests 2))
           (should-not (whispr-refine--job buffer))
           (should (equal (whispr-refine--buffer-segment-text buffer 4)
                          "第4段新词。")))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-empty-buffer-signals ()
  "没有任何定稿段落时给出友好的 `user-error'，不发请求。"
  (whispr-v5-test--with-clean-state
   (let ((buffer (whispr-v5-test--buffer 0 "空会议"))
         (requests 0))
     (unwind-protect
         (let ((whispr-refine-request-function
                (lambda (_request) (setq requests (1+ requests)) "[]")))
           (should-error (whispr-refine-buffer buffer) :type 'user-error)
           (should (= requests 0))
           (should-not (whispr-refine--job buffer)))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-flush-batches-per-buffer ()
  "pending 混有两个会议时，每批只取同一缓冲区的段落，绝不跨会议串上下文。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer-a (whispr-v5-test--buffer 3 "会议甲"))
          (buffer-b (whispr-v5-test--buffer 3 "会议乙"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-live-refine t)
               (whispr-live-refine-batch-size 10)
               (whispr-live-refine-idle-seconds 60.0)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (whispr-refine-enqueue (list :id 1 :text "甲一。") buffer-a)
           (whispr-refine-enqueue (list :id 2 :text "甲二。") buffer-a)
           (whispr-refine-enqueue (list :id 3 :text "乙三。") buffer-b)
           (should (= (length whispr-refine--pending) 3))
           ;; 第一批只发 buffer-a 的两项，buffer-b 的项留在队列里
           (should (whispr-refine-flush))
           (should (= (length requests) 1))
           (let ((user (whispr-v5-test--user-prompt (nth 0 requests))))
             (should (string-match-p (regexp-quote "会议主题：会议甲") user))
             (should (string-match-p (regexp-quote "甲一。") user))
             (should (string-match-p (regexp-quote "甲二。") user))
             (should-not (string-match-p (regexp-quote "乙三。") user))
             (should-not (string-match-p (regexp-quote "会议主题：会议乙")
                                         user)))
           (should (= (length whispr-refine--pending) 1))
           (should (eq (plist-get (car whispr-refine--pending) :buffer)
                       buffer-b))
           ;; 前一批完成后自动冲刷第二批：只含 buffer-b
           (funcall (car callbacks) "[]")
           (should (= (length requests) 2))
           (let ((user (whispr-v5-test--user-prompt (nth 0 requests))))
             (should (string-match-p (regexp-quote "会议主题：会议乙") user))
             (should (string-match-p (regexp-quote "乙三。") user))
             (should-not (string-match-p (regexp-quote "甲一。") user))
             (should-not (string-match-p (regexp-quote "会议主题：会议甲")
                                         user)))
           (should-not whispr-refine--pending)
           (funcall (car callbacks) "[]")
           (should (= whispr-refine--inflight 0)))
       (kill-buffer buffer-a)
       (kill-buffer buffer-b)))))

(ert-deftest whispr-v5-test-refine-buffer-blocks-live-flush-until-done ()
  "全文精修期间同缓冲的实时微批不并发；收尾后自动冲刷。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 4 "互斥测试"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 2)
               (whispr-refine-context-segments 2)
               (whispr-live-refine t)
               (whispr-live-refine-batch-size 10)
               (whispr-live-refine-idle-seconds 60.0)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (should (whispr-refine-buffer buffer))
           (should (= (length requests) 1))
           (should (whispr-refine--job buffer))
           ;; 全文精修进行中：实时入队 + 主动 flush 都不许并发发请求
           (whispr-refine-enqueue (list :id 3 :text "第3段旧词。") buffer)
           (should-not (whispr-refine-flush))
           (should (= (length requests) 1))
           (should (= (whispr-refine--buffer-inflight buffer) 0))
           (should (= (length whispr-refine--pending) 1))
           ;; 全文精修第 1 批完成 → 第 2 批（仍是全文精修的批次）
           (funcall (car callbacks)
                    (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                            "{\"id\":2,\"text\":\"第2段新词。\"}]"))
           (should (= (length requests) 2))
           (should (= (length whispr-refine--pending) 1))
           ;; 第 2 批完成 → job 结束 → 自动冲刷实时队列
           (funcall (car callbacks)
                    (concat "[{\"id\":3,\"text\":\"第3段新词。\"},"
                            "{\"id\":4,\"text\":\"第4段新词。\"}]"))
           (should-not (whispr-refine--job buffer))
           (should (= (length requests) 3))
           (should-not whispr-refine--pending)
           (should (= whispr-refine--inflight 1))
           ;; 第 3 个请求是实时微批：只含实时入队的 id 3，上下文是刚精修的正文
           (let ((user (whispr-v5-test--user-prompt (nth 0 requests))))
             (should (string-match-p (regexp-quote "第3段旧词。") user))
             (should (string-match-p (regexp-quote "第1段新词。") user))
             (should-not (string-match-p "\"id\":4" user)))
           ;; 完成实时请求，计数归零
           (funcall (car callbacks) "[]")
           (should (= whispr-refine--inflight 0)))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-apply-response-buffer-consistency ()
  "dead buffer / 段落已删 / 库写失败都不虚计 :changed，且不单方面写库。"
  (whispr-v5-test--with-clean-state
   ;; 1) 段落已删除 + 2) 正常段落
   (let* ((buffer (whispr-v5-test--buffer 3 "一致性"))
          (batch (cl-subseq (whispr-refine--buffer-segments buffer) 0 2))
          (storage-updates nil))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 7))
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (session-id seq-id new-text)
                        (push (list session-id seq-id new-text)
                              storage-updates)
                        t)))
             (should (whispr-v5-test--delete-segment buffer 1))
             (let ((result
                    (whispr-refine--apply-response
                     batch "[{\"id\":1,\"text\":\"不存在\"}]")))
               (should (plist-get result :ok))
               (should (= (plist-get result :changed) 0))
               (should-not storage-updates)
               (should (equal (whispr-refine--buffer-segment-text buffer 2)
                              "第2段旧词。")))
             (let ((result
                    (whispr-refine--apply-response
                     batch "[{\"id\":2,\"text\":\"第2段新词。\"}]")))
               (should (plist-get result :ok))
               (should (= (plist-get result :changed) 1))
               (should (equal storage-updates '((7 2 "第2段新词。"))))
               (should (equal (whispr-refine--buffer-segment-text buffer 2)
                              "第2段新词。")))))
       (kill-buffer buffer)))
   ;; 3) 缓冲区已关闭：不计数、不写库
   (let* ((buffer (whispr-v5-test--buffer 2 "死缓冲"))
          (batch (whispr-refine--buffer-segments buffer))
          (storage-called nil))
     (with-current-buffer buffer
       (setq-local whispr-storage--session-id 8))
     (kill-buffer buffer)
     (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                (lambda (&rest _) (setq storage-called t) t)))
       (let ((result
              (whispr-refine--apply-response
               batch "[{\"id\":1,\"text\":\"新\"}]")))
         (should (plist-get result :ok))
         (should (= (plist-get result :changed) 0))
         (should-not storage-called))))
   ;; 4) 库写失败：捕获并记录，不阻断后续项
   (let* ((buffer (whispr-v5-test--buffer 2 "库写失败"))
          (batch (whispr-refine--buffer-segments buffer))
          (calls nil))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 9))
           (whispr-refine-reset-stats)
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (_session-id seq-id _new-text)
                        (push seq-id calls)
                        (if (= seq-id 1) (error "disk full") t))))
             (let ((result
                    (whispr-refine--apply-response
                     batch
                     (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                             "{\"id\":2,\"text\":\"第2段新词。\"}]"))))
               (should-not (plist-get result :ok))
               (should (= (plist-get result :changed) 2))
               (should (string-match-p "写入 SQLite 失败"
                                       (plist-get result :error)))
               (should (equal (sort (copy-sequence calls) #'<) '(1 2)))
               (should (equal (whispr-refine--buffer-segment-text buffer 2)
                              "第2段新词。"))
               (let ((stats (whispr-refine-stats)))
                 (should (= (plist-get stats :failed) 1))
                 (should (string-match-p "写入 SQLite 失败"
                                         (plist-get stats :last-error)))))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-skips-deleted-segments ()
  "精修途中删除/插入段落时按稳定 seq-id 推进，不越界、不重跑、不卡死。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 8 "删除测试"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 4)
               (whispr-refine-context-segments 4)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (should (whispr-refine-buffer buffer))
           (should (= (length requests) 1))
           ;; 第 1 批在飞期间：删掉后续 5/6/7 段，并插入一条新段
           (should (whispr-v5-test--delete-segment buffer 5))
           (should (whispr-v5-test--delete-segment buffer 6))
           (should (whispr-v5-test--delete-segment buffer 7))
           (should (whispr-v5-test--append-segment buffer 99))
           ;; 第 1 批回写：1..4 仍在
           (funcall (car callbacks)
                    (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                            "{\"id\":2,\"text\":\"第2段新词。\"},"
                            "{\"id\":3,\"text\":\"第3段新词。\"},"
                            "{\"id\":4,\"text\":\"第4段新词。\"}]"))
           ;; 第 2 批按稳定 id 队列推进：只剩 id 8，绝不越界
           (should (= (length requests) 2))
           (let ((user (whispr-v5-test--user-prompt (nth 0 requests))))
             (should (string-match-p "\"id\":8" user))
             (should-not (string-match-p "\"id\":5" user))
             (should-not (string-match-p "\"id\":6" user))
             (should-not (string-match-p "\"id\":7" user))
             (should-not (string-match-p "\"id\":99" user)))
           (funcall (car callbacks)
                    "[{\"id\":8,\"text\":\"第8段新词。\"}]")
           (should-not (whispr-refine--job buffer))
           (should (equal (whispr-refine--buffer-segment-text buffer 8)
                          "第8段新词。"))
           ;; 精修途中插入的新段原样保留（不在快照队列里，不重跑）
           (should (equal (whispr-refine--buffer-segment-text buffer 99)
                          "第99段旧词。"))
           (let ((stats (whispr-refine-stats)))
             (should (= (plist-get stats :requests) 2))
             (should (= (plist-get stats :succeeded) 2))
             (should (= (plist-get stats :changed) 5))
             (should (= (plist-get stats :failed) 0))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-apply-response-skips-stale-user-edit ()
  "请求在飞期间用户手改了段落：陈旧响应绝不覆盖，也不写库/计数。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 3 "陈旧测试"))
          (requests nil)
          (callbacks nil)
          (storage-updates nil))
     (unwind-protect
         (let ((whispr-live-refine t)
               (whispr-live-refine-batch-size 10)
               (whispr-live-refine-idle-seconds 60.0)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 21))
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (session-id seq-id new-text)
                        (push (list session-id seq-id new-text)
                              storage-updates)
                        t)))
             (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
             (should (whispr-refine-flush))
             (should (= (length requests) 1))
             ;; 用户在请求在飞期间手改该段
             (should (whispr-buffer-replace-segment-text
                      buffer 1 "用户手改。"))
             ;; 陈旧响应回来：绝不覆盖、不写库、不计数
             (funcall (car callbacks)
                      "[{\"id\":1,\"text\":\"第1段纠错后。\"}]")
             (should (equal (whispr-refine--buffer-segment-text buffer 1)
                            "用户手改。"))
             (should-not storage-updates)
             (should (= (plist-get (whispr-refine-stats) :changed) 0))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-waits-for-live-request ()
  "全文精修启动时有在飞实时请求：先注册 job 等待，等其实时回调结束再发第 1 批。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 4 "等待测试"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-live-refine t)
               (whispr-live-refine-batch-size 10)
               (whispr-live-refine-idle-seconds 60.0)
               (whispr-refine-buffer-batch-size 2)
               (whispr-refine-context-segments 2)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           ;; 1. 先发实时请求并挂起：该缓冲在飞计数为 1
           (whispr-refine-enqueue (list :id 1 :text "第1段旧词。") buffer)
           (should (whispr-refine-flush))
           (should (= (length requests) 1))
           (should (= (whispr-refine--buffer-inflight buffer) 1))
           ;; 2. 启动全文精修：job 已注册，但第 1 批尚未发出
           (should (whispr-refine-buffer buffer))
           (should (whispr-refine--job buffer))
           (should (plist-get (whispr-refine--job buffer) :waiting-live))
           (should (= (length requests) 1))
           ;; 3. 实时回调完成 → 计数归零 → 全文第 1 批自动启动
           (funcall (car callbacks) "[]")
           (should-not (plist-get (whispr-refine--job buffer) :waiting-live))
           (should (= (length requests) 2))
           (should (= (whispr-refine--buffer-inflight buffer) 0))
           ;; 完成全文第 1 批（ids 1,2）
           (funcall (car callbacks)
                    (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                            "{\"id\":2,\"text\":\"第2段新词。\"}]"))
           (should (= (length requests) 3))
           (funcall (car callbacks)
                    (concat "[{\"id\":3,\"text\":\"第3段新词。\"},"
                            "{\"id\":4,\"text\":\"第4段新词。\"}]"))
           (should-not (whispr-refine--job buffer))
           (should (equal (whispr-refine--buffer-segment-text buffer 4)
                          "第4段新词。")))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-apply-response-storage-nil-return ()
  "SQLite 返回 nil：记失败（:last-error 非空），已写回缓冲的段仍计入 :changed。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 3 "库返回nil"))
          (batch (whispr-refine--buffer-segments buffer)))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 11))
           (whispr-refine-reset-stats)
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (_session-id seq-id _new-text)
                        (not (= seq-id 2)))))
             (let ((result
                    (whispr-refine--apply-response
                     batch
                     (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                             "{\"id\":2,\"text\":\"第2段新词。\"},"
                             "{\"id\":3,\"text\":\"第3段新词。\"}]"))))
               (should-not (plist-get result :ok))
               (should (= (plist-get result :changed) 3))
               (should (string-match-p "SQLite" (plist-get result :error)))
               (should (equal (whispr-refine--buffer-segment-text buffer 2)
                              "第2段新词。"))
               (let ((stats (whispr-refine-stats)))
                 (should (= (plist-get stats :failed) 1))
                 (should (stringp (plist-get stats :last-error)))
                 (should (string-match-p "SQLite"
                                         (plist-get stats :last-error)))
                 (should (= (plist-get stats :changed) 3))
                 (should (= (plist-get stats :succeeded) 0))))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-iterative-stress-no-stack ()
  "200 批连续同步失败也只在同一栈帧里迭代：max-depth 为 1、job 干净收尾。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 200 "压力测试"))
          (requests 0)
          (original (symbol-function 'whispr-refine--buffer-step))
          (depth 0)
          (max-depth 0)
          (messages nil))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 1)
               (whispr-refine-context-segments 1)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (max-lisp-eval-depth 1000)
               (whispr-refine-request-function
                (lambda (_request)
                  (setq requests (1+ requests))
                  (error "模拟网络失败"))))
           (cl-letf (((symbol-function 'whispr-refine--buffer-step)
                      (lambda (buf)
                        (setq depth (1+ depth)
                              max-depth (max max-depth depth))
                        (unwind-protect
                            (funcall original buf)
                          (setq depth (1- depth)))))
                     ((symbol-function 'message)
                      (lambda (format-string &rest args)
                        (push (apply #'format format-string args) messages)
                        nil)))
             (should (whispr-refine-buffer buffer))
             ;; 同步失败批全部由 while 循环消化，绝不递归自身
             (should (= max-depth 1))
             (should (= requests 200))
             (should-not (whispr-refine--job buffer))
             (let ((stats (whispr-refine-stats)))
               (should (= (plist-get stats :requests) 200))
               (should (= (plist-get stats :failed) 200))
               (should (= (plist-get stats :changed) 0)))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-with-narrowing ()
  "用户窄化缓冲区时全文精修仍更新窄化区外段落，且不破坏 narrowing。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 6 "窄化测试"))
          (requests nil))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 6)
               (whispr-refine-context-segments 2)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request)
                  (push request requests)
                  (json-serialize
                   (vconcat
                    (cl-loop for id from 1 to 6
                             collect
                             (list (cons 'id id)
                                   (cons 'text
                                         (format "第%d段新词。" id)))))))))
           (with-current-buffer buffer
             (goto-char (point-min))
             (forward-line 2)
             (let ((narrow-beg (point)))
               (forward-line 2)
               (narrow-to-region narrow-beg (point))
               (should (buffer-narrowed-p))
               (let ((before-min (point-min))
                     (before-max (point-max)))
                 (should (whispr-refine-buffer buffer))
                 ;; 窄化区外（id 1 与 id 6）也被成功写回
                 (should (equal (whispr-refine--buffer-segment-text buffer 1)
                                "第1段新词。"))
                 (should (equal (whispr-refine--buffer-segment-text buffer 6)
                                "第6段新词。"))
                 ;; narrowing 范围原样保留
                 (should (equal (point-min) before-min))
                 (should (equal (point-max) before-max))
                 (should (buffer-narrowed-p))))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-apply-response-dedupes-ids ()
  "同一 id 在一条响应里出现两次不同文本：只写回一次，:changed 精确为 1。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 2 "去重测试"))
          (batch (whispr-refine--buffer-segments buffer))
          (storage-updates nil))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 31))
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (session-id seq-id new-text)
                        (push (list session-id seq-id new-text)
                              storage-updates)
                        t)))
             (whispr-refine-reset-stats)
             (let ((result
                    (whispr-refine--apply-response
                     batch
                     (concat "[{\"id\":1,\"text\":\"第1段第一次。\"},"
                             "{\"id\":1,\"text\":\"第1段第二次。\"}]"))))
               (should (plist-get result :ok))
               (should (= (plist-get result :changed) 1))
               (should (equal (whispr-refine--buffer-segment-text buffer 1)
                              "第1段第一次。"))
               (should (equal storage-updates
                              '((31 1 "第1段第一次。"))))
               (should (= (plist-get (whispr-refine-stats) :changed) 1)))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-strip-think-leading-closing-inside-json ()
  "前导思考块的闭合标签落在 JSON 字符串内部时，绝不截断字面量。"
  (let* ((beg whispr-v5-test--think-beg)
         (end whispr-v5-test--think-end)
         (inner (concat "literal " end " keep"))
         (array (decode-coding-string
                 (json-serialize
                  (vector (list (cons 'id 1) (cons 'text inner))))
                 'utf-8))
         (wrapped (concat beg "reason\n" array))
         (fenced (concat "```json\n" beg "reason\n" array "\n```")))
    (should (equal (whispr-refine--strip-think wrapped) array))
    (should (equal (whispr-refine--parse-corrections wrapped)
                   (list (cons 1 inner))))
    (should (equal (whispr-refine--parse-corrections fenced)
                   (list (cons 1 inner))))))

(ert-deftest whispr-v5-test-refine-buffer-skips-all-deleted-batch ()
  "中间整批段落被删光时推进游标继续下一批，job 绝不卡死。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 12 "空批测试"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 4)
               (whispr-refine-context-segments 4)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (should (whispr-refine-buffer buffer))
           (should (= (length requests) 1))
           ;; 第 1 批在飞：删光中间第 2 批（id 5..8）
           (dolist (id '(5 6 7 8))
             (should (whispr-v5-test--delete-segment buffer id)))
           (funcall (car callbacks)
                    (concat "[{\"id\":1,\"text\":\"第1段新词。\"},"
                            "{\"id\":2,\"text\":\"第2段新词。\"},"
                            "{\"id\":3,\"text\":\"第3段新词。\"},"
                            "{\"id\":4,\"text\":\"第4段新词。\"}]"))
           ;; 空批被跳过：job 仍在，第 3 批（id 9..12）继续发出
           (should (whispr-refine--job buffer))
           (should (= (length requests) 2))
           (let ((user (whispr-v5-test--user-prompt (nth 0 requests))))
             (should (string-match-p "\"id\":9" user))
             (should (string-match-p "\"id\":12" user))
             (should-not (string-match-p "\"id\":5" user)))
           (funcall (car callbacks)
                    (concat "[{\"id\":9,\"text\":\"第9段新词。\"},"
                            "{\"id\":10,\"text\":\"第10段新词。\"},"
                            "{\"id\":11,\"text\":\"第11段新词。\"},"
                            "{\"id\":12,\"text\":\"第12段新词。\"}]"))
           (should-not (whispr-refine--job buffer))
           (should (equal (whispr-refine--buffer-segment-text buffer 12)
                          "第12段新词。"))
           (should (= (plist-get (whispr-refine-stats) :failed) 0))
           (should (= (plist-get (whispr-refine-stats) :changed) 8)))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-request-construction-failure-ends ()
  "请求构造每批都失败时：全部记失败、游标推进、job 干净解除。"
  (whispr-v5-test--with-clean-state
   (let ((buffer (whispr-v5-test--buffer 12 "构造失败")))
     (unwind-protect
         (let ((whispr-refine-buffer-batch-size 4)
               (whispr-refine-context-segments 4)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-llm-api-format 'no-such-protocol)
               (whispr-refine-request-function (lambda (_request) "[]")))
           (whispr-refine-reset-stats)
           (should (whispr-refine-buffer buffer))
           (should-not (whispr-refine--job buffer))
           (let ((stats (whispr-refine-stats)))
             (should (= (plist-get stats :requests) 3))
             (should (= (plist-get stats :failed) 3))
             (should (= (plist-get stats :succeeded) 0))
             (should (= (plist-get stats :changed) 0))
             (should (stringp (plist-get stats :last-error)))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-apply-response-stale-exact-whitespace-and-empty ()
  "精确 equal：仅空白变化 / 原空串被填充都判为陈旧，绝不覆盖。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 2 "精确陈旧"))
          (segments (whispr-refine--buffer-segments buffer)))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 41))
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (&rest _) (error "陈旧响应不应写库"))))
             ;; 1) 用户在前面多打一个空格：精确相等失败 → 陈旧
             (let ((batch (list (nth 0 segments))))
               (should (whispr-buffer-replace-segment-text
                        buffer 1 " 第1段旧词。"))
               (whispr-refine-reset-stats)
               (let ((result
                      (whispr-refine--apply-response
                       batch "[{\"id\":1,\"text\":\"第1段纠错后。\"}]")))
                 (should (plist-get result :ok))
                 (should (= (plist-get result :changed) 0))
                 (should (equal (whispr-refine--buffer-segment-text buffer 1)
                                " 第1段旧词。"))
                 (should (= (plist-get (whispr-refine-stats) :changed) 0))))
             ;; 2) 入队时是空串、缓冲区已被用户填入内容：仍然拦截
             (let ((batch (list (list :buffer buffer :seq-id 2
                                      :speaker "spk2" :text ""))))
               (should (whispr-buffer-replace-segment-text
                        buffer 2 "用户填写的内容。"))
               (whispr-refine-reset-stats)
               (let ((result
                      (whispr-refine--apply-response
                       batch "[{\"id\":2,\"text\":\"模型纠错。\"}]")))
                 (should (plist-get result :ok))
                 (should (= (plist-get result :changed) 0))
                 (should (equal (whispr-refine--buffer-segment-text buffer 2)
                                "用户填写的内容。"))))
             ;; 3) 旧调用方没传 :text：保持旧语义，直接回写
             (let ((batch (list (list :buffer buffer :seq-id 2
                                      :speaker "spk2"))))
               (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                          (lambda (&rest _) t)))
                 (let ((result
                        (whispr-refine--apply-response
                         batch "[{\"id\":2,\"text\":\"旧调用方纠错。\"}]")))
                   (should (plist-get result :ok))
                   (should (= (plist-get result :changed) 1))
                   (should (equal
                            (whispr-refine--buffer-segment-text buffer 2)
                            "旧调用方纠错。")))))))
       (kill-buffer buffer)))))

(ert-deftest whispr-v5-test-refine-buffer-respects-max-inflight ()
  "3 个缓冲区并发全文精修：同时在飞始终 <= max-inflight，槽位释放后自动续跑。"
  (whispr-v5-test--with-clean-state
   (let* ((buffers (list (whispr-v5-test--buffer 4 "并发甲")
                         (whispr-v5-test--buffer 4 "并发乙")
                         (whispr-v5-test--buffer 4 "并发丙")))
          (requests nil)
          (callbacks nil)
          (max-seen 0))
     (unwind-protect
         (let ((whispr-refine-max-inflight 2)
               (whispr-refine-buffer-batch-size 2)
               (whispr-refine-context-segments 2)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (dolist (buffer buffers)
             (should (whispr-refine-buffer buffer))
             (setq max-seen (max max-seen whispr-refine--inflight)))
           ;; 只有 2 个在飞，第 3 个等待全局槽位
           (should (= whispr-refine--inflight 2))
           (should (= (length requests) 2))
           (should (cl-some #'whispr-refine--job buffers))
           ;; 逐个完成回调，驱动全部任务收尾
           (let ((guard 0))
             (while (and (cl-some #'whispr-refine--job buffers)
                         (< guard 40))
               (setq guard (1+ guard))
               (setq max-seen (max max-seen whispr-refine--inflight))
               (should (<= max-seen 2))
               (if callbacks
                   (let ((callback (car callbacks)))
                     (setq callbacks (cdr callbacks))
                     (funcall callback "[]"))
                 (setq guard 40))))
           (should (cl-every (lambda (buffer)
                               (null (whispr-refine--job buffer)))
                             buffers))
           (should (= whispr-refine--inflight 0))
           (should (= max-seen 2))
           ;; 每缓冲 2 批 × 3 = 6 个请求
           (should (= (length requests) 6)))
       (dolist (buffer buffers)
         (when (buffer-live-p buffer)
           (kill-buffer buffer)))))))

(ert-deftest whispr-v5-test-drain-waiters-continues-past-empty-job ()
  "槽位排空调度器：等待者变成空批后必须继续唤醒下一个排队者，绝不饿死。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer-a (whispr-v5-test--buffer 4 "排空甲"))
          (buffer-b (whispr-v5-test--buffer 4 "排空乙"))
          (buffer-c (whispr-v5-test--buffer 4 "排空丙"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-refine-max-inflight 1)
               (whispr-refine-buffer-batch-size 2)
               (whispr-refine-context-segments 2)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           ;; A 在飞；B、C 排队（job 列表是 push 序，C 排在 B 前）
           (should (whispr-refine-buffer buffer-a))
           (should (whispr-refine-buffer buffer-b))
           (should (whispr-refine-buffer buffer-c))
           (should (= whispr-refine--inflight 1))
           (should (= (length requests) 1))
           (should (plist-get (whispr-refine--job buffer-b) :waiting-slot))
           (should (plist-get (whispr-refine--job buffer-c) :waiting-slot))
           ;; 先把排在最前的等待者 C 的段落删光，让它醒来后成为空批
           (dotimes (i 4)
             (should (whispr-v5-test--delete-segment buffer-c (1+ i))))
           ;; A 完成：C 空批立即收尾且不占槽位 → 必须继续唤醒 B
           (funcall (car callbacks) "[]")
           (should-not (whispr-refine--job buffer-c))
           (should (= (length requests) 2))
           (should (= whispr-refine--inflight 1))
           (should (whispr-refine--job buffer-a))
           (should (whispr-refine--job buffer-b))
           ;; 依次完成剩余回调，直到全部结束
           (let ((guard 0))
             (while (and (cl-some #'whispr-refine--job
                                  (list buffer-a buffer-b buffer-c))
                         (< guard 20))
               (setq guard (1+ guard))
               (if callbacks
                   (let ((callback (car callbacks)))
                     (setq callbacks (cdr callbacks))
                     (funcall callback "[]"))
                 (setq guard 20))))
           (should-not whispr-refine--buffer-jobs)
           (should (= whispr-refine--inflight 0))
           (should (= (length requests) 4))
           (should (= (plist-get (whispr-refine-stats) :failed) 0)))
       (dolist (buffer (list buffer-a buffer-b buffer-c))
         (when (buffer-live-p buffer)
           (kill-buffer buffer)))))))

(ert-deftest whispr-v5-test-drain-waiters-continues-past-failed-job ()
  "请求构造失败的等待者不占槽位：排空循环继续唤醒后续排队者并全部收尾。"
  (whispr-v5-test--with-clean-state
   (let* ((buffer-a (whispr-v5-test--buffer 4 "失败甲"))
          (buffer-b (whispr-v5-test--buffer 4 "失败乙"))
          (buffer-c (whispr-v5-test--buffer 4 "失败丙"))
          (requests nil)
          (callbacks nil))
     (unwind-protect
         (let ((whispr-refine-max-inflight 1)
               (whispr-refine-buffer-batch-size 2)
               (whispr-refine-context-segments 2)
               (whispr-hotwords nil)
               (whispr-hotwords-file "/nonexistent/whispr-hotwords.txt")
               (whispr-refine-request-function
                (lambda (request callback)
                  (push request requests)
                  (push callback callbacks)
                  nil)))
           (should (whispr-refine-buffer buffer-a))
           (should (whispr-refine-buffer buffer-b))
           (should (whispr-refine-buffer buffer-c))
           (should (= whispr-refine--inflight 1))
           (should (= (length requests) 1))
           ;; A 还没完成就把协议改坏：B、C 醒来时每一批都构造失败
           (let ((whispr-llm-api-format 'no-such-protocol))
             (funcall (car callbacks) "[]"))
           ;; 排空循环越过所有“零槽位消耗”的失败者，最终全部收尾
           (should-not whispr-refine--buffer-jobs)
           (should (= whispr-refine--inflight 0))
           ;; B、C 各 2 批 + A 的第 2 批 = 5 次失败
           (should (= (plist-get (whispr-refine-stats) :failed) 5))
           (should (= (plist-get (whispr-refine-stats) :succeeded) 1)))
       (dolist (buffer (list buffer-a buffer-b buffer-c))
         (when (buffer-live-p buffer)
           (kill-buffer buffer)))))))

(ert-deftest whispr-v5-test-scan-json-array-skips-reasoning-brackets ()
  "思考块里的 [x] / [1,2] 不被误识别；真实纠正数组由 JSON 解析器精确取出。"
  (let* ((beg whispr-v5-test--think-beg)
         (end whispr-v5-test--think-end)
         (inner "ok")
         (array (decode-coding-string
                 (json-serialize
                  (vector (list (cons 'id 1) (cons 'text inner))))
                 'utf-8))
         (raw (concat beg "reason [x] [1,2] " end array))
         (fenced (concat "```json\n" raw "\n```")))
    (should (equal (whispr-refine--parse-corrections raw)
                   (list (cons 1 inner))))
    (should (equal (whispr-refine--parse-corrections fenced)
                   (list (cons 1 inner))))))

(ert-deftest whispr-v5-test-scan-json-array-unclosed-think-with-brackets ()
  "未闭合思考含 [x] 且 JSON 字符串内含闭合标签：完整解析、一字不删。"
  (let* ((beg whispr-v5-test--think-beg)
         (end whispr-v5-test--think-end)
         (inner (concat "literal " end " keep"))
         (array (decode-coding-string
                 (json-serialize
                  (vector (list (cons 'id 1) (cons 'text inner))))
                 'utf-8))
         (raw (concat beg "reason [x]\n" array))
         (fenced (concat "```json\n" raw "\n```")))
    (should (equal (whispr-refine--parse-corrections raw)
                   (list (cons 1 inner))))
    (should (equal (whispr-refine--parse-corrections fenced)
                   (list (cons 1 inner))))))

(ert-deftest whispr-v5-test-json-tail-clean-paired-blocks ()
  "尾部清洗：空白 / 围栏 / 多个成对尾部思考块都放行；孤立闭合标签拒绝。

回归 R6：Emacs 的串首锚定与 `string-match' 的非零 START 无关，循环必须
用 `(substring s pos)' 逐段匹配才能越过第一段继续消费。"
  (let ((beg whispr-v5-test--think-beg)
        (end whispr-v5-test--think-end))
    ;; 空白 / 围栏
    (should (whispr-refine--json-tail-clean-p ""))
    (should (whispr-refine--json-tail-clean-p "  "))
    (should (whispr-refine--json-tail-clean-p "\n```\n"))
    ;; 空白 + 成对尾部思考块（pos 非 0 的第二轮）
    (should (whispr-refine--json-tail-clean-p
             (concat "  " beg "done" end " ")))
    ;; 多个成对尾部思考块
    (should (whispr-refine--json-tail-clean-p
             (concat beg "a" end beg "b" end)))
    ;; 围栏 + 尾部思考块
    (should (whispr-refine--json-tail-clean-p
             (concat "\n```\n" beg "ok" end)))
    ;; 孤立闭合标签 / 实义文字继续拒绝
    (should-not (whispr-refine--json-tail-clean-p
                 (concat " " end " ")))
    (should-not (whispr-refine--json-tail-clean-p " 尾巴"))
    (should-not (whispr-refine--json-tail-clean-p
                 (concat " " end " " beg "x" end)))
    (should-not (whispr-refine--json-tail-clean-p
                 (concat beg "unclosed")))))

(ert-deftest whispr-v5-test-think-only-draft-arrays-rejected ()
  "只有草稿数组的思考块（无正文）必须解析失败，绝不写回 buffer / SQLite。"
  (let* ((beg whispr-v5-test--think-beg)
         (end whispr-v5-test--think-end)
         (draft (concat beg "draft [{\"id\":1,\"text\":\"bad\"}]" end))
         (fenced (concat "```json\n" draft "\n```"))
         (numbers (concat beg "[1,2]" end))
         (numbers-fenced (concat "```json\n" numbers "\n```")))
    (dolist (content (list draft fenced numbers numbers-fenced))
      (let ((parsed (whispr-refine--parse-corrections* content)))
        (should-not (plist-get parsed :ok))
        (should-not (plist-get parsed :items))
        (should (stringp (plist-get parsed :error))))))
  ;; 经 apply-response：绝不修改 buffer、绝不写库、不虚计 :changed
  (whispr-v5-test--with-clean-state
   (let* ((buffer (whispr-v5-test--buffer 2 "草稿拦截"))
          (batch (whispr-refine--buffer-segments buffer))
          (storage-called nil))
     (unwind-protect
         (progn
           (with-current-buffer buffer
             (setq-local whispr-storage--session-id 51))
           (whispr-refine-reset-stats)
           (cl-letf (((symbol-function 'whispr-storage-update-segment-text)
                      (lambda (&rest _) (setq storage-called t) t)))
             (let ((result
                    (whispr-refine--apply-response
                     batch
                     (concat whispr-v5-test--think-beg "draft "
                             "[{\"id\":1,\"text\":\"bad\"}]"
                             whispr-v5-test--think-end))))
               (should-not (plist-get result :ok))
               (should (= (plist-get result :changed) 0))
               (should-not storage-called)
               (should (equal (whispr-refine--buffer-segment-text buffer 1)
                              "第1段旧词。"))
               (let ((stats (whispr-refine-stats)))
                 (should (= (plist-get stats :failed) 1))
                 (should (= (plist-get stats :changed) 0))))))
       (kill-buffer buffer))))
  ;; 正向确认：字符串内部标签 / 推理块括号都不影响真实数组
  (let* ((beg whispr-v5-test--think-beg)
         (end whispr-v5-test--think-end)
         (inner (concat "literal " end " keep"))
         (array (decode-coding-string
                 (json-serialize
                  (vector (list (cons 'id 1) (cons 'text inner))))
                 'utf-8))
         (ok-array (decode-coding-string
                    (json-serialize
                     (vector (list (cons 'id 2) (cons 'text "ok"))))
                    'utf-8)))
    (should (equal (whispr-refine--parse-corrections
                    (concat beg "reason\n" array))
                   (list (cons 1 inner))))
    (should (equal (whispr-refine--parse-corrections
                    (concat beg "reason [x] [1,2] " end ok-array))
                   (list (cons 2 "ok"))))
    ;; 数组之后：成对完整尾部思考块可接受；孤立闭合标签一律拒绝
    (should (whispr-refine--scan-json-array
             (concat ok-array " " beg "done" end)))
    (should-not (whispr-refine--scan-json-array
                 (concat ok-array " " end)))))

;;;; ============================== 6. qwen3 选项与 doctor ==============================

(defun whispr-v5-test--custom-choice-values (symbol)
  "返回 SYMBOL 的 Customize `choice' 枚举里的字符串取值列表。"
  (let* ((type (get symbol 'custom-type))
         (choices (and (listp type) (eq (car type) 'choice) (cdr type))))
    (delq nil (mapcar (lambda (entry)
                        (and (listp entry) (car (last entry))))
                      choices))))

(ert-deftest whispr-v5-test-qwen3-engine-option ()
  "`qwen3' 已进入 `whispr-engine' / `whispr-meeting-engine' 的 choice 枚举。"
  (should (member "qwen3" (whispr-v5-test--custom-choice-values 'whispr-engine)))
  (should (member "qwen3"
                  (whispr-v5-test--custom-choice-values 'whispr-meeting-engine)))
  ;; 原有选项一个都没丢
  (dolist (engine '("sensevoice" "whisper" "firered" "apple"))
    (should (member engine
                    (whispr-v5-test--custom-choice-values 'whispr-engine))))
  ;; doctor 的引擎名渲染也认识 qwen3
  (should (equal (whispr-doctor--engine-list '(:sensevoice nil :qwen3 t))
                 "qwen3")))

(ert-deftest whispr-v5-test-doctor-qwen3-ten-vad-and-refine-stats ()
  "doctor 展示 Qwen3-ASR / TEN-VAD 就绪状态与精修统计；未连接不谎报。"
  (whispr-v5-test--with-clean-state
   (let ((hello (list :ev "hello" :version "0.5.0" :proto 1
                      :engines '("sensevoice" "whisper" "firered" "apple"
                                 "qwen3")
                      :mic_mode "standard" :preferred_mic_mode "standard"
                      :farfield_agc t :realtime_safe_sink_node t
                      :apple_speech_ready t
                      :qwen3_ready t :ten_vad_ready t
                      :apple_speech (list :available t
                                          :installed_locales '("zh_CN")
                                          :zh_cn_status "installed"
                                          :requested_locale "zh_CN")))
         (whispr-refine--stats (list :requests 3 :succeeded 2 :failed 1
                                     :changed 5 :last-error "curl 退出码 7")))
     ;; 先看独立的 V5 段
     (let ((text (whispr-doctor--v5-section hello)))
       (should (string-match-p "V5 滑动上下文精修与 VAD" text))
       (should (string-match-p "Qwen3-ASR-0.6B-INT8" text))
       (should (string-match-p
                (regexp-quote "就绪 —— engine \"qwen3\" 已注册") text))
       (should (string-match-p "TEN-VAD" text))
       (should (string-match-p "精修统计" text))
       (should (string-match-p
                (regexp-quote "请求 3 / 成功 2 / 修正 5 / 失败 1") text))
       (should (string-match-p (regexp-quote "最近错误：curl 退出码 7") text))
       (should (string-match-p "全文精修参数" text)))
     ;; 完整报告里同样出现
     (cl-letf (((symbol-function 'whispr-doctor--helper-status)
                (lambda () (cons 'socket hello)))
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _) '(:ev "devices" :devices nil)))
               ((symbol-function 'whispr-ipc-connected-p) (lambda () nil)))
       (let ((report (whispr-doctor--report)))
         (should (string-match-p "V5 滑动上下文精修与 VAD" report))
         (should (string-match-p "Qwen3-ASR-0.6B-INT8" report))
         (should (string-match-p "TEN-VAD" report))
         (should (string-match-p "精修统计" report))
         (should (string-match-p
                  (regexp-quote "请求 3 / 成功 2 / 修正 5 / 失败 1") report))
         ;; 既有段落没有被挤掉
         (should (string-match-p "V2 流水线" report))
         (should (string-match-p "V3 内存控制" report))
         (should (string-match-p "V4 macOS 27.3 远场与 ANE" report))))
     ;; 未连接 Helper：如实标注「未连接」，不谎报就绪
     (let ((whispr-refine--stats (copy-sequence whispr-refine--stats-initial)))
       (cl-letf (((symbol-function 'whispr-doctor--helper-status)
                  (lambda () nil))
                 ((symbol-function 'whispr-ipc-connected-p) (lambda () nil)))
         (let ((report (whispr-doctor--report)))
           (should (string-match-p "Qwen3-ASR-0.6B-INT8" report))
           (should (string-match-p "未连接" report))
           (should-not (string-match-p
                        (regexp-quote "就绪 —— engine \"qwen3\" 已注册")
                        report))
           (should (string-match-p
                    (regexp-quote "请求 0 / 成功 0 / 修正 0 / 失败 0")
                    report))))))))

;;;; ============================== 7. V5-4b 智能 auto 场景 ==============================

(defmacro whispr-v5b-test--with-meeting-state (&rest body)
  "隔离会议会话 / 场景 / 自动探测的全局状态后执行 BODY。"
  (declare (indent 0) (debug t))
  `(let ((whispr--session nil)
         (whispr--idle-disconnect-timer nil)
         (whispr-meeting-default-scene 'auto)
         (whispr-meeting-system-audio t)
         (whispr-meeting-auto-detect-call-audio t)
         (whispr--meeting-auto-intent nil)
         (whispr--meeting-auto-state nil))
     ,@body))

(defmacro whispr-v5b-test--with-stub-start (scene-var &rest body)
  "把会议启动的副作用换成「把场景写进 SCENE-VAR」（不建缓冲区 / 不连 IPC）。"
  (declare (indent 1) (debug t))
  `(cl-letf (((symbol-function 'whispr-meeting-create)
              (lambda (&rest _) (get-buffer-create " *whispr-v5b-meeting*")))
             ((symbol-function 'pop-to-buffer) (lambda (&rest _) nil))
             ((symbol-function 'whispr--begin-session)
              (lambda (_mode _buffer _audio &optional scene)
                (setq ,scene-var scene)
                t)))
     ,@body))

(defmacro whispr-v5b-test--with-connected-ipc (replies &rest body)
  "把 IPC 伪装成已连通；REPLIES 是 (CMD . PLIST) 的 alist。"
  (declare (indent 1) (debug t))
  `(cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
             ((symbol-function 'whispr-ipc-call)
              (lambda (cmd &optional _params _timeout)
                (or (cdr (assoc cmd ,replies))
                    (list :ev "error" :code "unknown_command")))))
     ,@body))

(defmacro whispr-v5b-test--capturing-messages (&rest body)
  "执行 BODY，返回期间 `message' 收到的文本列表（按时间顺序）。"
  (declare (indent 0) (debug t))
  `(let ((messages nil))
     (cl-letf (((symbol-function 'message)
                (lambda (format-string &rest args)
                  (push (apply #'format format-string args) messages))))
       ,@body)
     (nreverse messages)))

;;; ----------------------- (a) resolve-scene 真值表 -----------------------

(ert-deftest whispr-v5b-test-resolve-scene-truth-table ()
  "三态 `active-call-audio' 全真值表：显式场景恒透传，`auto' 按探测结果切换。"
  ;; offline / online 恒透传，探测结果完全不影响
  (dolist (state '(nil unknown active inactive t :false))
    (let ((whispr-meeting-system-audio t))
      (should (eq (whispr-meeting--resolve-scene 'offline state) 'offline))
      (should (eq (whispr-meeting--resolve-scene 'online state) 'online)))
    (let ((whispr-meeting-system-audio nil))
      (should (eq (whispr-meeting--resolve-scene 'offline state) 'offline))
      (should (eq (whispr-meeting--resolve-scene 'online state) 'online))))
  ;; auto + system_audio 开：探测命中就按探测结果，未命中回退线上
  (let ((whispr-meeting-system-audio t))
    (should (eq (whispr-meeting--resolve-scene 'auto 'unknown) 'online))
    (should (eq (whispr-meeting--resolve-scene 'auto nil) 'online))
    (should (eq (whispr-meeting--resolve-scene 'auto 'active) 'online))
    (should (eq (whispr-meeting--resolve-scene 'auto t) 'online))
    (should (eq (whispr-meeting--resolve-scene 'auto 'inactive) 'offline))
    (should (eq (whispr-meeting--resolve-scene 'auto :false) 'offline)))
  ;; auto + system_audio 关：一律线下，探测结果不再参与（用户不要系统内录）
  (let ((whispr-meeting-system-audio nil))
    (dolist (state '(nil unknown active inactive t :false))
      (should (eq (whispr-meeting--resolve-scene 'auto state) 'offline))
      (should (eq (whispr-meeting--resolve-scene nil state) 'offline))
      (should (eq (whispr-meeting--resolve-scene 'whatever state) 'offline)))
    ;; 显式 online 依旧透传（这条由用户明说，不归 auto 管）
    (should (eq (whispr-meeting--resolve-scene 'online 'inactive) 'online)))
  ;; 未知的 scene 取值按 auto 处理
  (let ((whispr-meeting-system-audio t))
    (should (eq (whispr-meeting--resolve-scene 'whatever 'active) 'online))
    (should (eq (whispr-meeting--resolve-scene 'whatever 'inactive)
                'offline))
    (should (eq (whispr-meeting--resolve-scene 'whatever nil) 'online))))

;;; ----------------------- (b) 已连接时的自动探测 -----------------------

(ert-deftest whispr-v5b-test-probe-active-call-audio-tri-state ()
  "`whispr--probe-active-call-audio' 的三态与回退顺序。"
  (whispr-v5b-test--with-meeting-state
   ;; 关闭自动探测 / 未连通：一律 unknown
   (let ((whispr-meeting-auto-detect-call-audio nil))
     (whispr-v5b-test--with-connected-ipc
         '(("list_devices" . (:ev "devices" :active_call_audio t)))
       (should (eq (whispr--probe-active-call-audio) 'unknown))))
   (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () nil))
             ((symbol-function 'whispr-ipc-call)
              (lambda (&rest _) (error "不该发请求"))))
     (should (eq (whispr--probe-active-call-audio) 'unknown)))
   ;; list_devices 优先
   (whispr-v5b-test--with-connected-ipc
       '(("list_devices" . (:ev "devices" :active_call_audio t))
         ("hello" . (:ev "hello" :active_call_audio nil)))
     (should (eq (whispr--probe-active-call-audio) 'active)))
   (whispr-v5b-test--with-connected-ipc
       '(("list_devices" . (:ev "devices" :active_call_audio nil)))
     (should (eq (whispr--probe-active-call-audio) 'inactive)))
   (whispr-v5b-test--with-connected-ipc
       '(("list_devices" . (:ev "devices" :active_call_audio :false)))
     (should (eq (whispr--probe-active-call-audio) 'inactive)))
   ;; list_devices 没有该字段：回退现场 hello（不用陈旧缓存）
   (let ((hello-calls 0))
     (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
               ((symbol-function 'whispr-ipc-call)
                (lambda (cmd &optional _params _timeout)
                  (cond
                   ((equal cmd "list_devices")
                    (list :ev "devices" :devices nil))
                   ((equal cmd "hello")
                    (setq hello-calls (1+ hello-calls))
                    (list :ev "hello" :active_call_audio :false))
                   (t (list :ev "error" :code "unknown_command"))))))
       (should (eq (whispr--probe-active-call-audio) 'inactive))
       (should (eq (whispr--probe-active-call-audio) 'inactive))
       ;; 每次探测都重新问 hello：外放进程会随时来去，不拿陈旧回复下判断
       (should (= hello-calls 2))))
   ;; 旧版核心：两处都没有该字段 → unknown（回退 V4 语义）
   (whispr-v5b-test--with-connected-ipc
       '(("list_devices" . (:ev "devices" :devices nil))
         ("hello" . (:ev "hello" :version "0.4.0")))
     (should (eq (whispr--probe-active-call-audio) 'unknown)))))

(ert-deftest whispr-v5b-test-meeting-uses-active-call-audio-when-connected ()
  "已连通时 `M-x whispr-meeting' / `C-u' 按 `active_call_audio' 自动进场景。"
  ;; 无活跃外放：默认线下，C-u 翻转成线上
  (whispr-v5b-test--with-meeting-state
   (let (captured)
     (whispr-v5b-test--with-stub-start captured
       (whispr-v5b-test--with-connected-ipc
           '(("list_devices" . (:ev "devices" :active_call_audio :false)))
         (let ((messages (whispr-v5b-test--capturing-messages
                          (whispr-meeting))))
           (should (eq captured 'offline))
           ;; 提示写清探测依据，并保留 V4 的热键提示
           (should (string-match-p "线下圆桌（远场单麦，自动探测无活跃通话）"
                                   (car messages)))
           (should (string-match-p "C-c C-f 远场 / C-c C-a 场景"
                                   (car messages))))
         (setq captured nil)
         (whispr-meeting '(4))
         (should (eq captured 'online))))))
  ;; 有活跃外放：默认线上，C-u 翻转成线下
  (whispr-v5b-test--with-meeting-state
   (let (captured)
     (whispr-v5b-test--with-stub-start captured
       (whispr-v5b-test--with-connected-ipc
           '(("list_devices" . (:ev "devices" :active_call_audio t)))
         (let ((messages (whispr-v5b-test--capturing-messages
                          (whispr-meeting))))
           (should (eq captured 'online))
           (should (string-match-p "线上会议（自动探测到活跃通话音频）"
                                   (car messages))))
         (setq captured nil)
         (whispr-meeting '(4))
         (should (eq captured 'offline))))))
  ;; 系统内录关着：一律线下，且连探测请求都不发（结果本来就不影响场景）
  (whispr-v5b-test--with-meeting-state
   (let ((whispr-meeting-system-audio nil) captured)
     (whispr-v5b-test--with-stub-start captured
       (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
                 ((symbol-function 'whispr-ipc-call)
                  (lambda (&rest _)
                    (error "系统内录关着时不该发探测请求"))))
         (whispr-meeting)
         (should (eq captured 'offline))
         (setq captured nil)
         (whispr-meeting '(4))
         (should (eq captured 'online))))))
  ;; 关闭自动探测：完全回到 V4（跟随 system_audio，不碰 IPC）
  (whispr-v5b-test--with-meeting-state
   (let ((whispr-meeting-auto-detect-call-audio nil)
         (whispr-meeting-system-audio t)
         captured)
     (whispr-v5b-test--with-stub-start captured
       (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
                 ((symbol-function 'whispr-ipc-call)
                  (lambda (&rest _)
                    (error "关闭自动探测后不该发探测请求"))))
         (whispr-meeting)
         (should (eq captured 'online))
         (setq captured nil)
         (whispr-meeting '(4))
         (should (eq captured 'offline)))))))

;;; ----------------------- (c) 冷启动首次握手后探测 -----------------------

(ert-deftest whispr-v5b-test-cold-start-detects-after-connect ()
  "冷启动（起初未连接）在 `whispr--meeting-start' 里握手后精准切场。"
  ;; 核心回报无活跃外放：默认线下，C-u 翻转线上
  (whispr-v5b-test--with-meeting-state
   (let ((connected nil) (connect-calls 0) captured)
     (cl-letf (((symbol-function 'whispr-connect)
                (lambda (&optional _)
                  (setq connected t)
                  (setq connect-calls (1+ connect-calls))
                  t))
               ((symbol-function 'whispr-ipc-connected-p)
                (lambda () connected))
               ((symbol-function 'whispr-ipc-call)
                (lambda (cmd &optional _params _timeout)
                  (cond
                   ((equal cmd "list_devices")
                    (list :ev "devices" :active_call_audio :false))
                   ((equal cmd "hello")
                    (list :ev "hello" :active_call_audio :false))
                   (t (list :ev "error" :code "unknown_command"))))))
       (whispr-v5b-test--with-stub-start captured
         (let ((noninteractive nil))
           (let ((messages (whispr-v5b-test--capturing-messages
                            (whispr-meeting))))
             (should (eq captured 'offline))
             (should (= connect-calls 1))
             (should (string-match-p "自动探测无活跃通话" (car messages))))
           (setq captured nil connected nil connect-calls 0)
           (whispr-meeting '(4))
           (should (eq captured 'online))
           (should (= connect-calls 1)))))))
  ;; 核心回报有活跃外放（system_audio 开）：进线上，C-u 翻转线下
  (whispr-v5b-test--with-meeting-state
   (let ((connected nil) captured)
     (cl-letf (((symbol-function 'whispr-connect)
                (lambda (&optional _) (setq connected t) t))
               ((symbol-function 'whispr-ipc-connected-p)
                (lambda () connected))
               ((symbol-function 'whispr-ipc-call)
                (lambda (cmd &optional _params _timeout)
                  (if (equal cmd "list_devices")
                      (list :ev "devices" :active_call_audio t)
                    (list :ev "error" :code "unknown_command")))))
       (whispr-v5b-test--with-stub-start captured
         (let ((noninteractive nil))
           (let ((messages (whispr-v5b-test--capturing-messages
                            (whispr-meeting))))
             (should (eq captured 'online))
             (should (string-match-p "自动探测到活跃通话音频"
                                     (car messages))))
           (setq captured nil connected nil)
           (whispr-meeting '(4))
           (should (eq captured 'offline)))))))
  ;; 系统内录关着：即使冷启动探测到活跃外放也只进线下（不拉守护进程）
  (whispr-v5b-test--with-meeting-state
   (let ((whispr-meeting-system-audio nil) captured)
     (cl-letf (((symbol-function 'whispr-connect)
                (lambda (&optional _) (error "不该冷启动连接")))
               ((symbol-function 'whispr-ipc-connected-p) (lambda () nil))
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _) (error "不该发探测请求"))))
       (whispr-v5b-test--with-stub-start captured
         (let ((noninteractive nil))
           (whispr-meeting)
           (should (eq captured 'offline))
           (setq captured nil)
           (whispr-meeting '(4))
           (should (eq captured 'online)))))))
  ;; 探测未命中（旧版核心）：保持 V4 的 system_audio 语义
  (whispr-v5b-test--with-meeting-state
   (let ((whispr-meeting-system-audio t)
         (connected nil) captured)
     (cl-letf (((symbol-function 'whispr-connect)
                (lambda (&optional _) (setq connected t) t))
               ((symbol-function 'whispr-ipc-connected-p)
                (lambda () connected))
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _) (list :ev "devices" :devices nil))))
       (whispr-v5b-test--with-stub-start captured
         (let ((noninteractive nil))
           (whispr-meeting)
           (should (eq captured 'online)))))))
  ;; 冷启动握手失败：真走到 whispr-connect、不抛错，按 V4 语义进线上
  ;; （system_audio 开 → auto 未命中的回退就是线上；真实错误留给 begin-session）
  (whispr-v5b-test--with-meeting-state
   (let ((connected nil) (connect-calls 0) captured)
     (cl-letf (((symbol-function 'whispr-connect)
                (lambda (&optional _)
                  (setq connect-calls (1+ connect-calls))
                  (error "找不到 WhisperCore.app")))
               ((symbol-function 'whispr-ipc-connected-p)
                (lambda () connected))
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _) (list :ev "error" :code "disconnected"))))
       (whispr-v5b-test--with-stub-start captured
         (let ((noninteractive nil))
           (let ((messages (whispr-v5b-test--capturing-messages
                            (whispr-meeting))))
             (should (= connect-calls 1))
             (should (eq captured 'online))
             ;; 探测失败就不谎报“自动探测命中”
             (should-not (string-match-p "自动探测" (car messages))))))))))

(ert-deftest whispr-v5b-test-explicit-scene-commands-never-probed ()
  "`whispr-meeting-online' / `-offline' 绝不被自动探测覆写或拉起守护进程。"
  (whispr-v5b-test--with-meeting-state
   (let ((connected nil) (connect-calls 0) captured)
     (cl-letf (((symbol-function 'whispr-connect)
                (lambda (&optional _)
                  (setq connected t)
                  (setq connect-calls (1+ connect-calls))
                  t))
               ((symbol-function 'whispr-ipc-connected-p)
                (lambda () connected))
               ;; 探测若真的发生，会给出与显式场景相反的答案
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _)
                  (list :ev "devices" :active_call_audio t))))
       (whispr-v5b-test--with-stub-start captured
         (let ((noninteractive nil))
           (whispr-meeting-offline)
           (should (eq captured 'offline))
           (should (= connect-calls 0))
           (setq captured nil)
           (whispr-meeting-online)
           (should (eq captured 'online))
           (should (= connect-calls 0))))))))

;;; ------------- 命令级：nil / 未知默认场景同样是 auto 语义 -------------

(ert-deftest whispr-v5b-test-non-symbol-default-scene-still-probes ()
  "`whispr-meeting-default-scene' 为 nil 或未知值时同样按 auto 探测。

只认 `'auto' 字面符号会漏掉这些值（`whispr-meeting--resolve-scene' 把它
们当 auto），于是探测被跳过、静默误进线上模式。
  * 已连接 + 无活跃外放 → `offline'（不探测的话 system_audio 开就是线上）；
  * `C-u' 翻转 → `online'（证明 base 真是 offline）；
  * 冷启动（起初未连接）也会握手后按探测结果切场。"
  (dolist (config '(nil bogus whatever))
    (whispr-v5b-test--with-meeting-state
     (let ((whispr-meeting-default-scene config) captured)
       (whispr-v5b-test--with-stub-start captured
         (whispr-v5b-test--with-connected-ipc
             '(("list_devices" . (:ev "devices" :active_call_audio :false)))
           (whispr-meeting)
           (should (eq captured 'offline))
           (setq captured nil)
           (whispr-meeting '(4))
           (should (eq captured 'online))))))
    ;; 冷启动：intent 必须被种下，握手后按 :false 进 offline
    (whispr-v5b-test--with-meeting-state
     (let ((whispr-meeting-default-scene config)
           (connected nil) (connect-calls 0) captured)
       (cl-letf (((symbol-function 'whispr-connect)
                  (lambda (&optional _)
                    (setq connected t)
                    (setq connect-calls (1+ connect-calls))
                    t))
                 ((symbol-function 'whispr-ipc-connected-p)
                  (lambda () connected))
                 ((symbol-function 'whispr-ipc-call)
                  (lambda (cmd &optional _params _timeout)
                    (if (equal cmd "list_devices")
                        (list :ev "devices" :active_call_audio :false)
                      (list :ev "error" :code "unknown_command")))))
         (whispr-v5b-test--with-stub-start captured
           (let ((noninteractive nil))
             (whispr-meeting)
             (should (= connect-calls 1))
             (should (eq captured 'offline))
             (setq captured nil connected nil connect-calls 0)
             (whispr-meeting '(4))
             (should (eq captured 'online))
             (should (= connect-calls 1)))))))))

;;; ----------------------- (d) 原生 custom-type 与 doctor -----------------------

(ert-deftest whispr-v5b-test-engine-choice-is-native-and-doctor-reports ()
  "`whispr-meeting-engine' 原生含 qwen3（无临时补丁）且 doctor 展示探测依据。"
  ;; 原生 custom-type：两处定义一致，且不再有 V5-4a 的运行时补丁
  (should (member "qwen3"
                  (whispr-v5-test--custom-choice-values 'whispr-meeting-engine)))
  (should (member "qwen3"
                  (whispr-v5-test--custom-choice-values 'whispr-engine)))
  (should-not (fboundp 'whispr--extend-engine-choices))
  (should-not (boundp 'whispr--v5-qwen3-choice))
  (dolist (engine '("sensevoice" "whisper" "firered" "apple"))
    (should (member engine
                    (whispr-v5-test--custom-choice-values
                     'whispr-meeting-engine))))
  ;; doctor：有 / 无 / 旧版核心 / 未连接 / 关闭自动探测
  (whispr-v5b-test--with-meeting-state
   (let ((with-audio (list :ev "hello" :active_call_audio t))
         (without (list :ev "hello" :active_call_audio nil))
         (legacy (list :ev "hello" :version "0.4.0")))
     (let ((text (whispr-doctor--v5-section with-audio)))
       (should (string-match-p "活跃通话音频" text))
       (should (string-match-p "自动探测进线上会议" text))
       (should (string-match-p "自动场景 开" text)))
     (let ((text (whispr-doctor--v5-section without)))
       (should (string-match-p "自动探测进线下圆桌" text)))
     (let ((text (whispr-doctor--v5-section legacy)))
       (should (string-match-p "旧版核心未上报" text)))
     (let ((text (whispr-doctor--v5-section nil)))
       (should (string-match-p "未连接" text)))
     (let ((whispr-meeting-auto-detect-call-audio nil))
       (should (string-match-p
                "自动场景 关"
                (whispr-doctor--v5-section without))))
     ;; 完整报告里同样出现（既有 V5 段落不被挤掉）
     (cl-letf (((symbol-function 'whispr-doctor--helper-status)
                (lambda () (cons 'socket with-audio)))
               ((symbol-function 'whispr-ipc-call)
                (lambda (&rest _) '(:ev "devices" :devices nil)))
               ((symbol-function 'whispr-ipc-connected-p) (lambda () nil)))
       (let ((report (whispr-doctor--report)))
         (should (string-match-p "活跃通话音频" report))
         (should (string-match-p "自动探测进线上会议" report))
         (should (string-match-p "Qwen3-ASR-0.6B-INT8" report))
         (should (string-match-p "TEN-VAD" report)))))))


(ert-deftest whispr-v5b-test-doctor-active-call-audio-matched-to-dispatch ()
  "doctor 的「活跃通话音频」必须与真实调度前提一致，不自相矛盾。"
  (whispr-v5b-test--with-meeting-state
   (let ((active (list :ev "hello" :active_call_audio t))
         (idle (list :ev "hello" :active_call_audio nil)))
     ;; auto 生效：如实报自动探测落点
     (let ((text (whispr-doctor--active-call-audio-text active)))
       (should (string-match-p "有（自动探测进线上会议；自动场景 开）" text))
       (should-not (string-match-p "线下" text)))
     (let ((text (whispr-doctor--active-call-audio-text idle)))
       (should (string-match-p
                (regexp-quote "无（自动探测进线下圆桌（远场单麦）；自动场景 开）")
                text)))
     ;; 开关关：禁止再出现“自动探测进…”，说实话“实际按默认策略进…”
     (let ((whispr-meeting-auto-detect-call-audio nil))
       (let ((text (whispr-doctor--active-call-audio-text active)))
         (should (string-match-p "自动场景 关，实际按默认策略进线上会议" text))
         (should-not (string-match-p "自动探测" text)))
       (let ((text (whispr-doctor--active-call-audio-text idle)))
         (should (string-match-p "自动场景 关，实际按默认策略进线上会议" text))
         (should-not (string-match-p "自动探测" text))))
     ;; 系统内录关：实际进线下圆桌，并说明原因
     (let ((whispr-meeting-system-audio nil))
       (let ((text (whispr-doctor--active-call-audio-text active)))
         (should (string-match-p "系统内录关，实际进线下圆桌（远场单麦）" text))
         (should-not (string-match-p "自动探测" text))))
     ;; 默认场景被硬定为 offline / online：不走自动探测
     (let ((whispr-meeting-default-scene 'offline))
       (dolist (hello (list active idle))
         (let ((text (whispr-doctor--active-call-audio-text hello)))
           (should (string-match-p
                    "默认场景固定为线下圆桌（远场单麦），不走自动探测；实际进线下圆桌（远场单麦）"
                    text))
           (should-not (string-match-p "自动探测进" text)))))
     (let ((whispr-meeting-default-scene 'online))
       (dolist (hello (list active idle))
         (let ((text (whispr-doctor--active-call-audio-text hello)))
           (should (string-match-p
                    "默认场景固定为线上会议，不走自动探测；实际进线上会议" text))
           (should-not (string-match-p "自动探测进" text)))))
     ;; 未连接 / 旧版核心不谎报
     (should (equal (whispr-doctor--active-call-audio-text nil) "未连接"))
     (should (string-match-p
              "未知（旧版核心未上报）"
              (whispr-doctor--active-call-audio-text
               (list :ev "hello" :version "0.4.0")))))))

(provide 'test-whispr-v5)
;;; test-whispr-v5.el ends here
