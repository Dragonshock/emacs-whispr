;;; whispr-buffer.el --- 转写文字的实时渲染与电平指示  -*- lexical-binding: t; -*-

;;; Commentary:

;; 本文件只做「往缓冲区里写字」这一件事，不认识 IPC 协议，也不管会话状态：
;;
;;   (whispr-buffer-setup POS)             ;; 在 POS 建立临时文字区
;;   (whispr-buffer-update-partial buf t)  ;; 灰字（overlay + shadow face）
;;   (whispr-buffer-append-final buf ev)   ;; 定稿段落（带时间戳/说话人属性）
;;   (whispr-buffer-note-level 0.42)       ;; 10 Hz 电平 + 静音看门狗
;;
;; 三条红线（蓝图 4.2 节）：
;;
;; 1. 流式刷新绝不能污染撤销历史。所有写入都绑定 `buffer-undo-list' 为 t，
;;    于是 partial 反复替换、final 追加都不会在 undo 栈里留下任何条目，
;;    C-/ 撤掉的仍然是用户自己的编辑。
;; 2. 后台写入绝不能抢光标。所有写入包在 `save-excursion' 里；只有当窗口
;;    的 window-point 本来就在写入点附近（默认就是写入点）时，写完才把
;;    window-point 推到新内容末尾。用户在上方翻看或改错字时界面绝不跳动。
;; 3. 后台写入绝不能吞掉用户的字。写入点就是用户可能正在打字的地方，所以
;;    每次改写临时文字前都用 `whispr-buffer--reclaim' 把「区域内容」和
;;    「我们上次写进去的字符串」比对：只删除确实由本包写入的那一段，用户
;;    在灰字前/后/中间打的字一律保留，并把写入点挪到用户文字的后面。
;;    只靠 marker 的 insertion-type 是不够的 —— 在边界处插入的文字会被
;;    算进机器区然后被下一次刷新删掉（M1-B R1 的数据丢失缺陷）。
;;
;; partial 的文字用 overlay + `whispr-partial-face'（继承 shadow）呈现，
;; 不往文本里塞任何属性，因此定稿时只要删掉区间即可，不会留下痕迹。
;; 机器区的两个 marker 只由我们自己的 `whispr-buffer--set-partial-region'
;; 移动（显式坐标管理），insertion-type 仅用来区分「用户插在灰字前还是后」。

;;; Code:

(require 'subr-x)
(require 'seq)

(defgroup whispr-buffer nil
  "转写缓冲区的实时渲染、电平条与静音提醒。"
  :group 'whispr
  :prefix "whispr-buffer-")

;;;; ------------------------------ 可调参数 ------------------------------

(defface whispr-partial-face
  '((t :inherit shadow))
  "尚未定稿的临时识别文字。"
  :group 'whispr-buffer)

(defcustom whispr-buffer-scroll-follow-distance 0
  "窗口 point 距写入点多少字符以内时，视为用户正在跟随新内容。

0 表示 window-point 必须正好落在写入点上（也就是用户停在末尾）。调大
这个值可以让停在末尾附近的窗口也跟随，但不会影响在上方编辑的用户：
写入点永远在正文末尾，离它几万字符之外的光标不会被抢走。"
  :type 'integer
  :group 'whispr-buffer)

(defcustom whispr-buffer-level-rate 10
  "核心推送 `level' 事件的频率（Hz），用于把秒数换算成事件个数。

必须与核心的 `level_hz' 一致（默认 10 Hz）。"
  :type 'integer
  :group 'whispr-buffer)

(defcustom whispr-mode-line-refresh-interval 0.25
  "电平条 mode-line 刷新最小间隔（秒），默认 0.25 秒即至多 4 Hz。

仅当渲染后的 mode-line 字符串实际变化且距上次刷新超过该间隔时才触发
`force-mode-line-update'；状态切换（开始/停止/暂停/静音）不受此限制，
总是立即强制刷新。"
  :type 'number
  :group 'whispr-buffer)

(defcustom whispr-silence-warning-seconds 3.0
  "录音中麦克风电平连续为 0 多少秒后提醒一次。"
  :type 'number
  :group 'whispr-buffer)

(defcustom whispr-silence-threshold 0.0
  "电平低于等于该值即视为静音（0.0 就是「恰好没声音」）。"
  :type 'number
  :group 'whispr-buffer)

(defcustom whispr-level-bar-width 4
  "mode-line 电平条用几个块字符。"
  :type 'integer
  :group 'whispr-buffer)

;;;; ------------------------------ 变量与常量 ------------------------------

(defconst whispr-buffer-level-blocks
  (vector ?▁ ?▂ ?▃ ?▄ ?▅ ?▆ ?▇ ?█)
  "电平条的 8 级 Unicode 块字符（从最低到最高）。")

(defconst whispr-buffer-speaker-labels
  '(("me" . "我")
    ("myself" . "我")
    ("system" . "对方")
    ("other" . "对方")
    ("others" . "对方")
    ("them" . "对方"))
  "核心上报的 speaker 标识到中文标签的映射。

M2-B 起核心用 `me' / `system' 区分本机麦克风与电脑系统音频；`other' /
`them' 等旧值继续兼容。V2 的 `spk1' / `spk2' … 在
`whispr-buffer-speaker-label' 里动态映射为「发言人 N」，其余自定义人名
（如「张总」「Alice」）原样显示。")

;; ---- 每个转写缓冲区的局部状态 ----

(defvar-local whispr--partial-beg nil
  "尚未定稿文字的起点 marker。

insertion-type 为 nil：用户正好在灰字开头打字时，它停在用户文字之前，
于是那段用户文字落在机器区外面（`whispr-buffer--reclaim' 还会再比对
一次内容，双保险）。")

(defvar-local whispr--partial-end nil
  "尚未定稿文字的终点 marker（insertion-type 为 t）。

insertion-type 为 t 只为一件事：用户在灰字末尾继续打字时（听写时最自然
的位置），终点会跟着用户文字一起前移，`whispr-buffer--reclaim' 才能
认出「这是我们写的 + 用户写的」，从而只删掉前一半。")

(defvar-local whispr--partial-ov nil
  "覆盖未定稿文字的 overlay，face 为 `whispr-partial-face'。")

(defvar-local whispr--partial-written nil
  "上一次真正插进缓冲区的临时文字（原样字符串，nil 表示没有）。

它是区分「机器写的灰字」与「用户打的字」的唯一依据：改写前用
`buffer-substring-no-properties' 取出机器区的内容和它比对，只删除确实
属于我们的部分。")

(defvar-local whispr--partial-anchor nil
  "当前机器区回收后的写入点位置（供调试/测试观察，nil 表示没算过）。")

(defvar-local whispr--final-format 'dictation
  "定稿段落的排版方式：`dictation' 直接插入文本，`meeting' 加时间戳与说话人。")

(defvar-local whispr--audio-path nil
  "本缓冲区对应的原声文件路径（nil 表示没有），写进 `whispr-audio' 属性。")

(defvar-local whispr--mode-line-installed nil
  "mode-line 电平指示是否已经装进本缓冲区。")

(defvar-local whispr--mode-line-saved nil
  "安装电平指示之前的 `mode-line-format'。")

(defvar-local whispr--mode-line-was-local nil
  "安装之前 `mode-line-format' 是否已经是 buffer-local。")

;; ---- 全局会话状态（同时只有一个会话） ----

(defvar whispr-buffer--active-buffers nil
  "正在显示电平指示的缓冲区列表。")

(defvar whispr-buffer--level 0.0
  "最近一次收到的麦克风电平（0.0–1.0）。")

(defvar whispr-buffer--sys-level 0.0
  "最近一次收到的系统音频电平（0.0–1.0，M1 由核心留空）。")

(defvar whispr-buffer-level-history nil
  "最近若干个麦克风电平值（最新的在末尾），用于画电平条。")

(defvar whispr-buffer-sys-level-history nil
  "最近若干个系统音频电平值（最新的在末尾），用于画 🔊 电平条。")

(defvar whispr-buffer--recording nil
  "当前是否有正在采集的会话。")

(defvar whispr-buffer--muted nil
  "用户是否手动静音（静音时不参与无声提醒）。")

(defvar whispr-buffer--paused nil
  "采集是否被暂停（暂停时也不提醒）。")

(defvar whispr-buffer--silent-samples 0
  "连续收到多少个静音电平事件。")

(defvar whispr-buffer--silence-warned nil
  "本次会话是否已经提醒过无声。")

;;;; ---- V4 边沿硬件告警（合盖断麦 / 全零断流 / 语音突显）----

(defconst whispr-buffer-warning-labels
  '(("clamshell_mic_cut"       . "合盖断麦")
    ("hardware_zero_stream"    . "麦克风断流")
    ("voice_isolation_active"  . "语音突显"))
  "告警码到 mode-line 徽标的映射（顺序即渲染顺序）。

`mic_stream_recovered' 不在这里：它只会恢复（`active' 为 nil），永远不占
mode-line 位置。")

(defconst whispr-buffer-warning-help
  '(("clamshell_mic_cut"
     . "内置麦克风被合上的上盖遮住，正在录到的只是机身结构声与噪声。\
打开上盖，或在 whispr-mic-uid 里指定外接麦克风。")
    ("hardware_zero_stream"
     . "连续 2 秒收到全零音频：麦克风被静音、被其他 App 独占或设备已掉线。\
检查输入设备（M-x whispr-doctor）与 macOS 控制中心的输入选择。")
    ("voice_isolation_active"
     . "系统麦克风模式是「语音突显」，它在开会时会录入附近的噪声。\
改成「标准」即可：系统设置 > 声音 > 输入 > 麦克风模式（或控制中心 > 麦克风）。"))
  "告警码到 help-echo 排障指引的映射。")

(defconst whispr-buffer--warning-order
  '("clamshell_mic_cut" "hardware_zero_stream" "voice_isolation_active")
  "mode-line 上告警的固定渲染顺序（与到达顺序无关，避免徽标跳行）。")

(defvar whispr-buffer--warnings nil
  "当前活跃的硬件告警码列表（已去重）。nil 表示无活跃告警。")

(defvar whispr-buffer--last-mode-line nil
  "上一次真正刷新到 mode-line 的渲染字符串。")

(defvar whispr-buffer--last-mode-line-time nil
  "上一次真正刷新 mode-line 的时间（`float-time'）。")

(defconst whispr-buffer--mode-line-element
  '(:eval (whispr-buffer-mode-line-string))
  "插进 `mode-line-format' 的电平条元素。")

(defun whispr-buffer--default-anchor ()
  "没有显式指定时的默认写入点。

听写模式就是当前光标：`whispr-dictate' 承诺「在光标处听写」。会议模式
是缓冲区末尾（调用方通常直接传锚点，这里只是兜底）。"
  (if (eq whispr--final-format 'meeting)
      (point-max)
    (point)))

;;;; ------------------------------ 标记与 overlay ------------------------------

(defun whispr-buffer--position-valid-p ()
  "当前缓冲区的 partial 标记是否可用。"
  (and (markerp whispr--partial-beg)
       (marker-position whispr--partial-beg)
       (eq (marker-buffer whispr--partial-beg) (current-buffer))
       (markerp whispr--partial-end)
       (marker-position whispr--partial-end)
       (eq (marker-buffer whispr--partial-end) (current-buffer))))

;;;###autoload
(defun whispr-buffer-setup (&optional position)
  "在 POSITION（默认见 `whispr-buffer--default-anchor'）处建立临时文字区。

POSITION 就是「写入点」：partial 与 final 都从这里开始写，随着内容增加
自动向后推进。听写默认取光标（光标处听写），会议模式默认取 `point-max'。
返回 POSITION。"
  (let ((pos (or position (whispr-buffer--default-anchor))))
    (when (whispr-buffer--position-valid-p)
      (whispr-buffer-teardown (current-buffer)))
    (setq whispr--partial-beg (copy-marker pos)
          whispr--partial-end (copy-marker pos t)
          whispr--partial-written nil
          whispr--partial-anchor pos
          whispr--partial-ov (make-overlay pos pos (current-buffer) t t))
    (overlay-put whispr--partial-ov 'face 'whispr-partial-face)
    (add-to-list 'whispr-buffer--active-buffers (current-buffer))
    (whispr-buffer-mode-line-enable)
    pos))

(defun whispr-buffer-teardown (&optional buffer)
  "移除 BUFFER（默认当前缓冲区）里的 overlay、标记与电平指示。"
  (with-current-buffer (or buffer (current-buffer))
    (when (overlayp whispr--partial-ov)
      (delete-overlay whispr--partial-ov))
    (setq whispr--partial-ov nil
          whispr--partial-beg nil
          whispr--partial-end nil
          whispr--partial-written nil
          whispr--partial-anchor nil)
    (setq whispr-buffer--active-buffers
          (delq (current-buffer) whispr-buffer--active-buffers))
    ;; 会话结束：告警随会话一起消失（下一次会话不会带旧徽标）
    (when (null whispr-buffer--active-buffers)
      (whispr-buffer-clear-warnings))
    (whispr-buffer-mode-line-disable)))

(defun whispr-buffer--set-partial-region (beg end)
  "把机器区设成 [BEG, END)，并让 overlay 覆盖它（或收成一点）。

机器区的两个 marker 只由本函数移动：`insertion-type' 不参与「已写入多少
文字」的判断，真正的依据是 `whispr--partial-written'。"
  (when (markerp whispr--partial-beg)
    (move-marker whispr--partial-beg beg))
  (when (markerp whispr--partial-end)
    (move-marker whispr--partial-end end))
  (setq whispr--partial-anchor beg)
  (when (overlayp whispr--partial-ov)
    (move-overlay whispr--partial-ov beg end)))

(defun whispr-buffer--reclaim ()
  "回收机器区并返回下一次机器写入的位置。

只删除「确实由本包写入的那段文字」，用户的输入一个字都不能少：

* 机器区内容与 `whispr--partial-written' 完全相同 —— 整段删掉，写入点
  回到原处；
* 内容是我们写的 + 用户接在后面打的 —— 只删掉我们那段，写入点挪到用户
  文字的后面（下一步识别结果接在用户打的字之后，而不是插到它前面）；
* 内容 = 用户文字 + 我们写的（用户插在灰字前面）—— 同样只删我们那段；
* 用户在灰字中间改过 —— 什么都别删，整段算用户的（宁可留下一句旧灰字，
  也不能丢用户的字），写入点挪到这一段之后。

调用者必须已经绑定 `inhibit-read-only' 与 `buffer-undo-list'，并且已经
用 `save-excursion' 保护光标。"
  (if (not (whispr-buffer--position-valid-p))
      (whispr-buffer--default-anchor)
    (let* ((beg (marker-position whispr--partial-beg))
           (end (marker-position whispr--partial-end))
           (written (or whispr--partial-written ""))
           (wlen (length written))
           (content (if (< beg end)
                        (buffer-substring-no-properties beg end)
                      ""))
           (clen (length content)))
      (cond
       ((equal content written)
        (unless (or (string-empty-p content) (= beg end))
          (delete-region beg end))
        (whispr-buffer--set-partial-region beg beg)
        (setq whispr--partial-written nil)
        beg)
       ((and (> wlen 0) (string-prefix-p written content))
        ;; 用户接在灰字后面打字：删掉我们那段，用户文字顶上它的位置。
        (delete-region beg (+ beg wlen))
        (let ((pos (+ beg (- clen wlen))))
          (whispr-buffer--set-partial-region pos pos)
          (setq whispr--partial-written nil)
          pos))
       ((and (> wlen 0) (string-suffix-p written content))
        ;; 用户写在灰字前面：删掉末尾那段，写入点落在用户文字之后。
        (delete-region (- end wlen) end)
        (let ((pos (+ beg (- clen wlen))))
          (whispr-buffer--set-partial-region pos pos)
          (setq whispr--partial-written nil)
          pos))
       (t
        ;; 用户在灰字中间改过：整段交还用户，我们另找写入点。
        (whispr-buffer--set-partial-region end end)
        (setq whispr--partial-written nil)
        end)))))

(defun whispr-buffer-clear-partial (&optional buffer)
  "清空 BUFFER（默认当前缓冲区）里的未定稿文字。

只删机器写的那段：用户在写入点手打的字会原样保留。"
  (with-current-buffer (or buffer (current-buffer))
    (when (whispr-buffer--position-valid-p)
      (save-excursion
        (let ((inhibit-read-only t)
              (buffer-undo-list t))
          (whispr-buffer--reclaim))))))

;;;; ------------------------------ 够不够得着、跟不跟 ------------------------------

(defun whispr-buffer--following-p (pos)
  "窗口的 window-point 是否在 POS 附近（也就是用户正停在写入点）。"
  (when-let* ((win (get-buffer-window (current-buffer) t)))
    (let ((wpt (window-point win)))
      (and (<= wpt (point-max))
           (>= wpt (- pos (max 0 whispr-buffer-scroll-follow-distance)))))))

(defun whispr-buffer--maybe-follow (follow pos)
  "当 FOLLOW 非 nil 时，把显示本缓冲区的窗口的 point 推到 POS。

必须放在 `save-excursion' 外面调用：选中的窗口里 window-point 就是
buffer point，`save-excursion' 退出时会把光标还原，所以跟随要等它还原后
再设置。不跟随的时候这里什么都不做，用户的光标与滚动位置完全不动。"
  (when (and follow (integer-or-marker-p pos))
    (when-let* ((win (get-buffer-window (current-buffer) t)))
      (set-window-point win pos))))

;;;; ------------------------------ 定稿文字的排版 ------------------------------

(defun whispr-buffer-speaker-label (speaker)
  "把核心的 SPEAKER（me / spk1 / 张总 / ...）翻成显示标签。

`me' -> 我，`system' / `other' -> 对方，`spk1' / `spk2' … -> 发言人 1 /
发言人 2 …；任意自定义人名（如「张总」「Alice」）原样返回。"
  (cond
   ((null speaker) nil)
   ((and (stringp speaker) (string-empty-p speaker)) nil)
   ((assoc speaker whispr-buffer-speaker-labels)
    (cdr (assoc speaker whispr-buffer-speaker-labels)))
   ((and (stringp speaker)
         (string-match "\\`spk\\([0-9]+\\)\\'" speaker))
    (format "发言人 %s" (match-string 1 speaker)))
   ((stringp speaker) speaker)
   (t nil)))

(defun whispr-buffer-format-timestamp (seconds)
  "把从音频开头的秒数 SECONDS 格式化成 HH:MM:SS。"
  (let ((total (max 0 (floor (or seconds 0)))))
    (format "%02d:%02d:%02d"
            (/ total 3600)
            (/ (% total 3600) 60)
            (% total 60))))

(defun whispr-buffer--final-text (event)
  "把 EVENT 渲染成要插入缓冲区的字符串。

`dictation' 模式直接给文本（无缝接在光标流里）；`meeting' 模式给
`- [HH:MM:SS] [我/对方] 文本' 一行，没有 speaker 时省掉说话人标签。"
  (let ((text (or (plist-get event :text) ""))
        (speaker (whispr-buffer-speaker-label (plist-get event :speaker))))
    (if (eq whispr--final-format 'meeting)
        (format "- [%s]%s %s\n"
                (whispr-buffer-format-timestamp (plist-get event :start))
                (if speaker (format " [%s]" speaker) "")
                text)
      text)))

;;;; ------------------------------ 写入接口 ------------------------------

(defun whispr-buffer--partial-text (text)
  "把未定稿的 TEXT 变成要插入缓冲区的字符串。

会议模式下临时文字后面必须跟一个换行：写入锚点在 `* AI 会议纪要' 之前，
没有换行的话灰字会直接粘到下一个标题上。"
  (cond
   ((or (null text) (string-empty-p text)) "")
   ((eq whispr--final-format 'meeting) (concat text "\n"))
   (t text)))

(defun whispr-buffer-update-partial (buffer text)
  "在 BUFFER 的写入点显示未定稿的 TEXT（灰字 overlay）。

TEXT 为空表示清掉临时文字。整个过程不记录 undo，也不移动用户光标；
用户恰好停在写入点上打的字会被保留（见 `whispr-buffer--reclaim'）。"
  (with-current-buffer buffer
    (unless (whispr-buffer--position-valid-p)
      (whispr-buffer-setup))
    (let ((follow (whispr-buffer--following-p
                   (marker-position whispr--partial-end)))
          (end nil))
      (save-excursion
        ;; 必须用 `let*'：`whispr-buffer--reclaim' 会在初始化表达式里
        ;; 调 `delete-region'，普通 `let' 的并行绑定此时还没生效，删除会
        ;; 被记进撤销栈（`buffer-undo-list'）。
        (let* ((inhibit-read-only t)
               (buffer-undo-list t)
               (anchor (whispr-buffer--reclaim))
               (payload (whispr-buffer--partial-text text)))
          (goto-char anchor)
          (insert payload)
          (whispr-buffer--set-partial-region anchor (point))
          (setq whispr--partial-written
                (unless (string-empty-p payload) payload)
                end (point))))
      (whispr-buffer--maybe-follow follow end))
    nil))

(defun whispr-buffer-append-final (buffer event)
  "把已定稿的 EVENT 写入 BUFFER 的写入点，并推进写入点。

EVENT 是 `whispr-ipc' 的 final 事件 plist（:text :start :end :speaker :id）。
写入的文本带上 `whispr-start'、`whispr-end'、`whispr-speaker'、
`whispr-seg-id'、`whispr-audio' 五个属性，供会议模式按 RET 回放原声。"
  (with-current-buffer buffer
    (unless (whispr-buffer--position-valid-p)
      (whispr-buffer-setup))
    (let ((follow (whispr-buffer--following-p
                   (marker-position whispr--partial-end)))
          (end nil))
      (save-excursion
        ;; `let*' 是必需的：回收（`delete-region'）发生在初始化表达式里，
        ;; 必须已经在 `inhibit-read-only' 与 `buffer-undo-list' 的绑定之下。
        (let* ((inhibit-read-only t)
               (buffer-undo-list t)
               ;; 定稿前先回收灰字：两者渲染的是同一句话，不能并存。
               ;; 回收只看内容，用户此刻打的字不会被当成灰字删掉。
               (begin (whispr-buffer--reclaim))
              (text (whispr-buffer--final-text event))
              (audio (or (plist-get event :audio) whispr--audio-path)))
          (goto-char begin)
          (insert (propertize text
                              'whispr-start (plist-get event :start)
                              'whispr-end (plist-get event :end)
                              'whispr-speaker (plist-get event :speaker)
                              'whispr-seg-id (plist-get event :id)
                              'whispr-seq-id (or (plist-get event :id)
                                                 (plist-get event :seq))
                              'whispr-audio audio))
          ;; 写入点推进到刚写下的文字之后。
          (whispr-buffer--set-partial-region (point) (point))
          (setq whispr--partial-written nil
                end (point))))
      (whispr-buffer--maybe-follow follow end))
    nil))

;;;; ------------------------------ 原地改名 / 正文替换 ------------------------------

(defun whispr-buffer--window-points (buffer)
  "记录显示 BUFFER 的窗口及其 window-point，供后台写入后原样恢复。"
  (mapcar (lambda (win) (cons win (window-point win)))
          (get-buffer-window-list buffer nil t)))

(defun whispr-buffer--restore-window-points (points)
  "恢复 `whispr-buffer--window-points' 记下的窗口光标。"
  (dolist (pair points)
    (let ((win (car pair))
          (pos (cdr pair)))
      (when (and (window-live-p win) (integer-or-marker-p pos))
        (set-window-point
         win
         (with-current-buffer (window-buffer win)
           (min (if (markerp pos) (marker-position pos) pos)
                (point-max))))))))

(defun whispr-buffer-rename-speaker (buffer old-speaker new-speaker)
  "把 BUFFER 中所有说话人为 OLD-SPEAKER 的段落改名为 NEW-SPEAKER。

批量替换段落前缀 `[...]' 标签并同步更新 `whispr-speaker' 属性，返回更新
的段落数。严格遵守三条红线：不污染撤销栈（`buffer-undo-list' 为 t）、
不抢光标（`save-excursion' + 恢复 window-point）、保留所有文本属性
（`inhibit-read-only' 为 t，只改标签文字与 `whispr-speaker' 属性）。"
  (let ((renamed 0))
    (when (and (buffer-live-p buffer)
               (stringp old-speaker)
               (not (string-empty-p old-speaker))
               (stringp new-speaker)
               (not (string-empty-p new-speaker))
               (not (equal old-speaker new-speaker)))
      (with-current-buffer buffer
        (let ((window-points (whispr-buffer--window-points buffer))
              (original-point (point))
              (new-label (or (whispr-buffer-speaker-label new-speaker)
                             new-speaker)))
          (save-excursion
            (let ((inhibit-read-only t)
                  (buffer-undo-list t))
              (goto-char (point-min))
              (while (< (point) (point-max))
                (let ((line-beg (line-beginning-position)))
                  (when (equal (get-text-property line-beg 'whispr-speaker)
                               old-speaker)
                    (save-excursion
                      (goto-char line-beg)
                      (when (looking-at
                             "^- \\[[0-9]+:[0-9]+:[0-9]+\\] \\(\\[[^]\n]+\\]\\) ")
                        (let ((label-beg (match-beginning 1))
                              (label-end (match-end 1))
                              (props (text-properties-at (match-beginning 1))))
                          (goto-char label-beg)
                          (delete-region label-beg label-end)
                          (insert (apply #'propertize
                                         (concat "[" new-label "]")
                                         props)))))
                    (goto-char line-beg)
                    (put-text-property
                     line-beg (min (point-max) (1+ (line-end-position)))
                     'whispr-speaker new-speaker)
                    (setq renamed (1+ renamed)))
                  (goto-char line-beg)
                  (forward-line 1)))))
          (goto-char (min original-point (point-max)))
          (whispr-buffer--restore-window-points window-points))))
    renamed))

(defun whispr-buffer-replace-segment-text (buffer seq-id new-text)
  "按 `whispr-seq-id' 在 BUFFER 中定位 SEQ-ID 的段落并原地替换为 NEW-TEXT。

从缓冲区末尾反向按 `previous-single-property-change' 查找 `whispr-seq-id'，
刚定稿待纠错的段落通常都在尾部，长会议中定位接近 O(1)。保留
`- [MM:SS] [说话人] ' 前缀与尾部换行，保留所有文本属性；返回 t，找不到
或参数非法返回 nil。不污染撤销栈、不抢光标。"
  (when (and (buffer-live-p buffer)
             seq-id
             (stringp new-text))
    (with-current-buffer buffer
      (let ((window-points (whispr-buffer--window-points buffer))
            (original-point (point))
            (found nil)
            (pos (point-max)))
        (save-excursion
          (let ((inhibit-read-only t)
                (buffer-undo-list t))
            (while (and (not found) (> pos (point-min)))
              (let ((run-beg (previous-single-property-change
                              pos 'whispr-seq-id nil (point-min))))
                (when (and run-beg (< run-beg pos))
                  (save-excursion
                    (goto-char run-beg)
                    (let* ((line-beg (line-beginning-position))
                           (line-end (line-end-position)))
                      (when (equal (get-text-property line-beg 'whispr-seq-id)
                                   seq-id)
                        (goto-char line-beg)
                        (when (looking-at
                               "^- \\[[0-9]+:[0-9]+:[0-9]+\\]\\(?: \\[[^]\n]+\\]\\)? ")
                          (let* ((body-beg (match-end 0))
                                 (body-end line-end)
                                 (props (if (< body-beg body-end)
                                            (text-properties-at body-beg)
                                          (text-properties-at line-beg))))
                            (delete-region body-beg body-end)
                            (goto-char body-beg)
                            (insert (apply #'propertize new-text props))
                            (put-text-property line-beg (line-end-position)
                                               'whispr-seq-id seq-id)
                            (setq found t)))))))
                (setq pos (if (and run-beg (< run-beg pos))
                              run-beg
                            (max (point-min) (1- pos))))))))
        (goto-char (min original-point (point-max)))
        (whispr-buffer--restore-window-points window-points)
        found))))


;;;; ------------------------------ mode-line 电平条 ------------------------------

(defun whispr-buffer-level-char (level)
  "把 0.0–1.0 的 LEVEL 映射成 8 级块字符之一。"
  (aref whispr-buffer-level-blocks
        (min 7 (max 0 (floor (* 8 (max 0.0 (min 1.0 (or level 0.0)))))))))

(defun whispr-buffer-level-string (&optional history)
  "把电平历史 HISTORY（默认 `whispr-buffer-level-history'）画成电平条。"
  (let* ((width (max 1 whispr-level-bar-width))
         (values (or history whispr-buffer-level-history))
         (chars (append (make-list (max 0 (- width (length values)))
                                   (aref whispr-buffer-level-blocks 0))
                        (mapcar #'whispr-buffer-level-char values))))
    (apply #'string (last chars width))))

(defun whispr-buffer--push-level (level)
  "把 LEVEL 推进电平历史，只保留电平条需要的长度。"
  (let* ((width (max 1 whispr-level-bar-width))
         (history (append (last whispr-buffer-level-history (1- width))
                          (list level))))
    (setq whispr-buffer-level-history history)))

(defun whispr-buffer--push-sys-level (level)
  "把系统音频 LEVEL 推进它自己的电平历史。"
  (let* ((width (max 1 whispr-level-bar-width))
         (history (append (last whispr-buffer-sys-level-history (1- width))
                          (list level))))
    (setq whispr-buffer-sys-level-history history)))

(defun whispr-buffer-mode-line-string ()
  "mode-line 上显示的双电平片段，例如 `[REC 🎤▅▃▂▁ 🔊▂▁▁▁]'。

V4：有活跃硬件告警时，在电平条后面追加醒目的徽标，例如
`[REC ⚠️ 合盖断麦]'（带 help-echo 排障指引，鼠标悬停可看修改路径）；
**没有告警时输出与 V3 逐字节一致** —— 既有的 mode-line 渲染契约不变。"
  (let ((base
         (cond
          (whispr-buffer--muted " [REC 🔇 静音]")
          (whispr-buffer--paused " [REC ⏸ 暂停]")
          (whispr-buffer--recording
           (concat " [REC 🎤"
                   (whispr-buffer-level-string whispr-buffer-level-history)
                   " 🔊"
                   (whispr-buffer-level-string whispr-buffer-sys-level-history)
                   "]"))
          (t ""))))
    ;; 告警只在会话期间有意义（告警事件只能来自正在采集的核心）。
    (if (or (null whispr-buffer--warnings)
            (string-empty-p base))
        base
      (concat base (whispr-buffer--warning-badges)))))

(defun whispr-buffer--warning-badges ()
  "把活跃告警渲染成 ` [REC ⚠️ …]' 串（每条告警一段，带自己的 help-echo）。"
  (mapconcat
   (lambda (code)
     (propertize (concat " [REC ⚠️ " (or (cdr (assoc code
                                                   whispr-buffer-warning-labels))
                                         code)
                         "]")
                 'face 'error
                 'help-echo (or (cdr (assoc code whispr-buffer-warning-help))
                                "whispr：硬件告警（M-x whispr-doctor 查看详情）")))
   (whispr-buffer-sorted-warnings) ""))

(defun whispr-buffer-sorted-warnings (&optional codes)
  "按固定顺序返回活跃告警码，未知码附在尾部。

CODES 缺省为 `whispr-buffer--warnings'。固定顺序让 mode-line 不会因为
事件到达先后而跳行。"
  (let* ((all (or codes whispr-buffer--warnings))
         ;; 告警码是字符串：必须用 `member'（equal）比较。用 `memq'（eq）时
         ;; 不同事件里的同名码不是同一个 Lisp 对象，排序会静默失效、徽标顺序
         ;; 退化成到达顺序（R1 的真实缺陷）。
         (known (seq-filter (lambda (c) (member c all))
                            whispr-buffer--warning-order))
         (other (seq-filter (lambda (c) (not (member c whispr-buffer--warning-order)))
                            all)))
    (append known other)))

(defun whispr-buffer-active-warnings ()
  "返回当前活跃告警码列表（给测试/doctor/调试用）。"
  (whispr-buffer-sorted-warnings whispr-buffer--warnings))

(defun whispr-buffer-clear-warnings (&optional _reason)
  "清空告警表并立刻恢复正常电平条（停录/拆缓冲区时调用）。"
  (when whispr-buffer--warnings
    (setq whispr-buffer--warnings nil)
    (whispr-buffer-refresh-mode-line t)))

;;;###autoload
(defun whispr-buffer-note-warning (event)
  "处理核心的 `warning' 边沿事件 EVENT（V4）。

行为：
 * `active' 为真：同一个告警码只记一次（**去重**），立即上 mode-line，
   并在 Echo Area 提示一次（不重复剧屏）；
 * `active' 为假：即刻从表里移除恢复；`mic_stream_recovered' 还会
   一并清掉 `clamshell_mic_cut' / `hardware_zero_stream'（核心的
   `clears' 字段也会被尊重），防止“已经恢复但徽标还在”；
 * 有硬件告警时不弹泛化的“3 秒没声音”看门狗提示（见
   `whispr-buffer--check-silence'）。

返回当前活跃告警码列表。"
  (let* ((code (plist-get event :code))
         (active (plist-get event :active))
         (msg (plist-get event :msg))
         (clears (plist-get event :clears))
         (label (cdr (assoc code whispr-buffer-warning-labels))))
    (when (stringp code)
      ;; 1) 恢复事件带来的 clears（可能清掉多条）
      (when (listp clears)
        (setq whispr-buffer--warnings (seq-difference whispr-buffer--warnings
                                                      clears)))
      ;; 2) 本条自己的边沿
      (cond
       (active
        (unless (member code whispr-buffer--warnings)
          (setq whispr-buffer--warnings
                (append whispr-buffer--warnings (list code)))
          ;; **只提示一次**：同一告警码重复上报不再剧 Echo Area
          (message "whispr：%s%s"
                   (or label code)
                   (if (and (stringp msg) (not (string-empty-p msg)))
                       (concat " —— " msg)
                     ""))))
       (t
        ;; 用 `delete'（equal）而不是 `delq'（eq）：告警码是字符串，
        ;; 不同事件里的同名码未必是同一个 Lisp 对象。
        (setq whispr-buffer--warnings (delete code whispr-buffer--warnings))
        ;; “音频流恢复”语义上同时意味着两条断流告警结束
        (when (equal code "mic_stream_recovered")
          (setq whispr-buffer--warnings
                (seq-difference whispr-buffer--warnings
                                '("clamshell_mic_cut"
                                  "hardware_zero_stream"))))))
      (whispr-buffer-refresh-mode-line t))
    (whispr-buffer-sorted-warnings whispr-buffer--warnings)))

(defun whispr-buffer-mode-line-enable ()
  "在 mode-line 最前面装上实时电平指示。"
  (unless whispr--mode-line-installed
    (setq whispr--mode-line-was-local (local-variable-p 'mode-line-format)
          whispr--mode-line-saved mode-line-format
          mode-line-format (cons whispr-buffer--mode-line-element mode-line-format)
          whispr--mode-line-installed t)
    (force-mode-line-update)))

(defun whispr-buffer-mode-line-disable ()
  "把 mode-line 恢复成安装之前的样子。"
  (when whispr--mode-line-installed
    (setq mode-line-format whispr--mode-line-saved)
    (unless whispr--mode-line-was-local
      (kill-local-variable 'mode-line-format))
    (setq whispr--mode-line-saved nil
          whispr--mode-line-was-local nil
          whispr--mode-line-installed nil)
    (force-mode-line-update)))

(defun whispr-buffer-refresh-mode-line (&optional force)
  "刷新所有正在转写的缓冲区的 mode-line。

可选 FORCE 非 nil 时无条件立即刷新（状态切换用），并更新缓存。
FORCE 为 nil 时只有渲染后的字符串与上次不同、且距上次刷新已过
`whispr-mode-line-refresh-interval' 才刷新，避免无谓的 GUI 重绘。
顺手扔掉已经被 kill 的缓冲区，避免列表无限增长。"
  (setq whispr-buffer--active-buffers
        (delq nil (mapcar (lambda (buf) (and (buffer-live-p buf) buf))
                          whispr-buffer--active-buffers)))
  (let* ((now (float-time))
         (rendered (whispr-buffer-mode-line-string))
         (changed (not (equal rendered whispr-buffer--last-mode-line)))
         (elapsed (if (numberp whispr-buffer--last-mode-line-time)
                      (- now whispr-buffer--last-mode-line-time)
                    whispr-mode-line-refresh-interval)))
    (when (and (or force
                   (and changed
                        (>= elapsed
                            (max 0.0 (float whispr-mode-line-refresh-interval)))))
               whispr-buffer--active-buffers)
      (setq whispr-buffer--last-mode-line rendered
            whispr-buffer--last-mode-line-time now)
      (dolist (buf whispr-buffer--active-buffers)
        (with-current-buffer buf
          (force-mode-line-update))))
    (when force
      (setq whispr-buffer--last-mode-line rendered
            whispr-buffer--last-mode-line-time now))))

;;;; ------------------------------ 电平与静音看门狗 ------------------------------

(defun whispr-buffer--silence-samples ()
  "连续静音多少个 level 事件才算「连续 N 秒没声音」。"
  (max 1 (round (* whispr-silence-warning-seconds
                   (max 1 whispr-buffer-level-rate)))))

(defun whispr-buffer--check-silence (level &optional sys)
  "根据 LEVEL（可选系统音频电平 SYS）维护静音计数；本次会话第一次
超阈值时提醒一次。

只要两路中有一路有声音就不算静音 —— 会议里对方一直在说、我沉默，
不该弹“麦克风没电平”。"
  (cond
   ((or (not whispr-buffer--recording)
        whispr-buffer--muted
        whispr-buffer--paused)
    (setq whispr-buffer--silent-samples 0))
   ((and (<= (or level 0.0) whispr-silence-threshold)
         (<= (or sys 0.0) whispr-silence-threshold))
    (setq whispr-buffer--silent-samples (1+ whispr-buffer--silent-samples))
    (when (and (not whispr-buffer--silence-warned)
               (>= whispr-buffer--silent-samples (whispr-buffer--silence-samples)))
      ;; V4：已经有具体硬件告警时，不再弹泛化的“没声音”提示 —— 告警徽标已经
      ;; 在 mode-line 上给出真正原因（合盖断麦 / 全零断流）。
      ;; **压制时不能标记为“已提示过”**：否则告警恢复后这条安全网（V3 的
      ;; 无声看门狗）就整场哑了，而它正是“告警系统本身没看到问题”时的兜底。
      (unless whispr-buffer--warnings
        (setq whispr-buffer--silence-warned t)
        (message "whispr：已连续 %.1f 秒没有任何声音 —— 检查输入设备（M-x whispr-doctor）或系统静音键"
                 whispr-silence-warning-seconds))))
   (t
    (setq whispr-buffer--silent-samples 0))))

(defun whispr-buffer-note-level (mic &optional sys)
  "记录一次 10 Hz 的麦克风电平 MIC（可选系统音频电平 SYS）。

同时更新 mode-line 双电平条与静音看门狗。返回 MIC。"
  (setq whispr-buffer--level (or mic 0.0)
        whispr-buffer--sys-level (or sys 0.0))
  (whispr-buffer--push-level whispr-buffer--level)
  (whispr-buffer--push-sys-level whispr-buffer--sys-level)
  (whispr-buffer--check-silence whispr-buffer--level whispr-buffer--sys-level)
  (whispr-buffer-refresh-mode-line nil)
  whispr-buffer--level)

(defun whispr-buffer-set-state (&optional recording muted paused)
  "更新电平指示与看门狗用到的会话状态。

RECORDING 表示正在采集；MUTED 是用户手动静音；PAUSED 表示采集已暂停。
静音或暂停时电平不会再来，也就不会触发无声提醒。"
  (setq whispr-buffer--recording (and recording t)
        whispr-buffer--muted (and muted t)
        whispr-buffer--paused (and paused t))
  (unless whispr-buffer--recording
    (setq whispr-buffer--silent-samples 0))
  (whispr-buffer-refresh-mode-line t))

(defun whispr-buffer-reset-level (&optional recording muted paused)
  "为一次新会话重置电平、电平历史与静音看门狗，并设置初始状态。"
  (setq whispr-buffer--level 0.0
        whispr-buffer--sys-level 0.0
        whispr-buffer-level-history nil
        whispr-buffer-sys-level-history nil
        whispr-buffer--silent-samples 0
        whispr-buffer--silence-warned nil)
  (whispr-buffer-set-state recording muted paused))

(provide 'whispr-buffer)
;;; whispr-buffer.el ends here
