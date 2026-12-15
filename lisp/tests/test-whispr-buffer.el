;;; test-whispr-buffer.el --- whispr-buffer / whispr-meeting 的 ERT 回归  -*- lexical-binding: t; -*-

;;; Commentary:

;; M1-B 的验收点，全部是「用户真的会踩到」的行为：
;;
;;   1. 流式 partial 反复刷新不污染 `buffer-undo-list'，C-/ 只撤用户自己的编辑
;;   2. 会议模式的 final 准确落在 `* 转写正文' 下方、`* AI 会议纪要' 上方，
;;      且五个 text property（start/end/speaker/seg-id/audio）完整
;;   3. 用户在写入点（锚点）手打的字在后续 partial/final 中必须存活
;;      （旧实现会把它算进机器区然后删掉）
;;   4. 用户在第 1 行编辑时，后台持续写 partial/final 不移动光标
;;      （反过来：用户停在末尾时，写完必须跟着推进）
;;   5. 连续 3 秒 mic == 0.0 只提醒一次；静音/暂停时不提醒
;;   6. `whispr-transcribe-file' 通过 `--stdio' 端到端跑真实模型，
;;      把中英文识别结果写进 Emacs buffer（模型缺失时自动 skip）
;;   7. M2-B：会议默认原声路径、ffplay/afplay 回放命令构造、
;;      按 RET 回放 / 再次按键停止、双说话人（我 / 对方）渲染、
;;      双电平条与热静音 IPC 命令
;;
;; 运行：
;;   emacs --batch -L lisp -l ert -l lisp/tests/test-whispr-buffer.el \
;;         -f ert-run-tests-batch-and-exit

;;; Code:

(require 'ert)
(require 'cl-lib)
(require 'whispr)
(require 'whispr-buffer)
(require 'whispr-meeting)

;;; ============================== 小工具 ==============================

(defmacro whispr-buffer-test--with-window (buffer &rest body)
  "把 BUFFER 显示在选中的窗口里执行 BODY，结束后恢复原窗口内容。

批量模式下没有真正的 redisplay，但窗口对象、window-point 与 buffer point
的联动都是真的，足以验证「不抢光标 / 跟随末尾」这两条路径。"
  (declare (indent 1))
  `(let ((whispr-buffer-test--previous-window-buffer
          (window-buffer (selected-window))))
     (unwind-protect
         (progn
           (set-window-buffer (selected-window) ,buffer)
           ,@body)
       (when (buffer-live-p whispr-buffer-test--previous-window-buffer)
         (set-window-buffer (selected-window)
                            whispr-buffer-test--previous-window-buffer)))))

(defmacro whispr-buffer-test--capture-messages (&rest body)
  "在 BODY 执行期间收集 `message' 的文本，返回字符串列表。"
  (declare (indent 0))
  `(let ((whispr-buffer-test--messages nil))
     (cl-letf (((symbol-function 'message)
                (lambda (format-string &rest args)
                  (push (apply #'format format-string args)
                        whispr-buffer-test--messages)
                  nil)))
       ,@body)
     (nreverse whispr-buffer-test--messages)))

(defun whispr-buffer-test--region-of (regexp buffer)
  "返回 BUFFER 中第一次匹配 REGEXP 的 (BEG . END)。"
  (with-current-buffer buffer
    (save-excursion
      (goto-char (point-min))
      (unless (re-search-forward regexp nil t)
        (error "测试缓冲区里找不到 %s" regexp))
      (cons (match-beginning 0) (match-end 0)))))

;;; ============================== 1. undo 不被污染 ==============================

(ert-deftest whispr-buffer-test-partial-does-not-pollute-undo ()
  "反复刷新 partial、再追加 final，`buffer-undo-list' 必须保持为空。"
  (with-temp-buffer
    (insert "第一行：用户写的正文\n")
    (whispr-buffer-setup (point-max))
    (setq buffer-undo-list nil)
    (dotimes (i 8)
      (whispr-buffer-update-partial (current-buffer) (format "临时识别结果 %d" i)))
    (should (null buffer-undo-list))
    (should (equal (buffer-string) "第一行：用户写的正文\n临时识别结果 7"))
    (whispr-buffer-append-final (current-buffer)
                                (list :text "定稿的一句话。" :start 1.5 :end 3.25
                                      :speaker "me" :id 7))
    (should (null buffer-undo-list))
    ;; final 落地后临时文字必须消失，正文只多出定稿的那一句
    (should (equal (buffer-string) "第一行：用户写的正文\n定稿的一句话。"))
    ;; 用户自己的编辑仍然进 undo 栈：证明我们没有把 buffer-undo-list 永久关掉
    (goto-char (point-max))
    (insert "用户手动补的字")
    (should (consp buffer-undo-list))))

(ert-deftest whispr-buffer-test-partial-replaces-instead-of-appending ()
  "连续 partial 是「替换同一段灰字」，不是不断追加。"
  (with-temp-buffer
    (insert "开头\n")
    (whispr-buffer-setup (point-max))
    (whispr-buffer-update-partial (current-buffer) "我们")
    (whispr-buffer-update-partial (current-buffer) "我们今天")
    (whispr-buffer-update-partial (current-buffer) "我们今天讨论")
    (should (equal (buffer-string) "开头\n我们今天讨论"))
    ;; overlay 覆盖的正是这段临时文字
    (should (overlayp whispr--partial-ov))
    (should (= (overlay-start whispr--partial-ov) 4))
    (should (= (overlay-end whispr--partial-ov) (point-max)))
    (should (eq (overlay-get whispr--partial-ov 'face) 'whispr-partial-face))
    ;; partial 文字本身不带任何 text property（face 只来自 overlay）
    (should (null (text-properties-at 4)))))

;;; ============================== 2. 会议模式锚点与属性 ==============================

(ert-deftest whispr-buffer-test-meeting-header-and-mode ()
  "`whispr-meeting-create' 的元信息头、主模式与快捷键。"
  (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-meeting-test.wav")))
    (unwind-protect
        (with-current-buffer buffer
          (should (eq major-mode 'whispr-meeting-mode))
          (should (derived-mode-p 'org-mode))
          (should (string-prefix-p "*Whispr: " (buffer-name)))
          (should (string-suffix-p "*" (buffer-name)))
          (let ((text (buffer-string)))
            (should (string-match-p (regexp-quote "#+TITLE:") text))
            (should (string-match-p (regexp-quote "#+ENGINE: sensevoice") text))
            (should (string-match-p
                     (regexp-quote "#+AUDIO: /tmp/whispr-meeting-test.wav") text))
            (should (string-match-p (regexp-quote "#+DATE:") text))
            (should (string-match-p (regexp-quote "* 转写正文") text))
            (should (string-match-p (regexp-quote "* AI 会议纪要") text)))
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-p"))
                      'whispr-pause-or-resume))
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-s"))
                      'whispr-stop))
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-m"))
                      'whispr-toggle-mute))
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-y"))
                      'whispr-toggle-system-audio-mute))
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "C-c C-o"))
                      'whispr-meeting-play-at-point))
          (should (eq (lookup-key whispr-meeting-mode-map (kbd "RET"))
                      'whispr-meeting-return)))
      (kill-buffer buffer))))

(ert-deftest whispr-buffer-test-meeting-final-placement-and-properties ()
  "final 精确落在两个标题之间，且属性完整；partial 不会漏进纪要区。"
  (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-meeting-test.wav")))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-update-partial buffer "早上九点")
          (whispr-buffer-append-final
           buffer (list :text "早上九点至下午五点。" :start 65.0 :end 70.5
                        :speaker "me" :id 3))
          (whispr-buffer-update-partial buffer "OK")
          (whispr-buffer-append-final
           buffer (list :text "OK, let's ship it." :start 70.5 :end 75.0
                        :speaker "other" :id 4))
          (whispr-buffer-append-final
           buffer (list :text "没有说话人标签的句子。" :start 75.0 :end 76.0
                        :id 5))
          (let* ((body-beg (cdr (whispr-buffer-test--region-of
                                 (concat (regexp-quote "* 转写正文") "\n") buffer)))
                 (body-end (car (whispr-buffer-test--region-of
                                 (regexp-quote "* AI 会议纪要") buffer)))
                 (body (buffer-substring-no-properties body-beg body-end)))
            (should (< body-beg body-end))
            (should (equal body
                           (concat "- [00:01:05] [我] 早上九点至下午五点。\n"
                                   "- [00:01:10] [对方] OK, let's ship it.\n"
                                   "- [00:01:15] 没有说话人标签的句子。\n")))
            ;; 五个属性都在
            (should (= (get-text-property body-beg 'whispr-start) 65.0))
            (should (= (get-text-property body-beg 'whispr-end) 70.5))
            (should (equal (get-text-property body-beg 'whispr-speaker) "me"))
            (should (= (get-text-property body-beg 'whispr-seg-id) 3))
            (should (equal (get-text-property body-beg 'whispr-audio)
                           "/tmp/whispr-meeting-test.wav"))
            ;; 第二段是对方
            (let ((second (+ body-beg (length "- [00:01:05] [我] 早上九点至下午五点。\n"))))
              (should (equal (get-text-property second 'whispr-speaker) "other"))
              (should (= (get-text-property second 'whispr-seg-id) 4)))
            ;; 纪要区本身没被写脏
            (should (equal (buffer-substring-no-properties
                            body-end (point-max))
                           "* AI 会议纪要\n\n")))
          ;; 写完这些之后，用户按 RET 能拿到本句的原声参数
          (let ((captured nil))
            (let ((whispr-meeting-playback-function
                   (lambda (audio start end) (setq captured (list audio start end)))))
              (goto-char (cdr (whispr-buffer-test--region-of
                               (concat (regexp-quote "* 转写正文") "\n") buffer)))
              (whispr-meeting-return))
            (should (equal captured
                           '("/tmp/whispr-meeting-test.wav" 65.0 70.5)))))
      (kill-buffer buffer))))

(ert-deftest whispr-buffer-test-meeting-props-survive-partial-updates ()
  "partial 灰字不会把已经定稿的段落挤走，也不会沾到下一个标题。"
  (let ((buffer (whispr-meeting-create "sensevoice" nil)))
    (unwind-protect
        (with-current-buffer buffer
          (let ((body-beg (cdr (whispr-buffer-test--region-of
                                (concat (regexp-quote "* 转写正文") "\n") buffer))))
            (whispr-buffer-append-final
             buffer (list :text "第一句。" :start 0.0 :end 1.0 :speaker "me" :id 0))
            (whispr-buffer-update-partial buffer "还没说完的")
            (whispr-buffer-update-partial buffer "还没说完的一句话")
            (should (string-match-p "第一句。" (buffer-string)))
            (should (string-match-p "还没说完的一句话" (buffer-string)))
            ;; 灰字与纪要标题之间必须有换行，不能粘成一行
            (should (string-match-p
                     (concat "还没说完的一句话\n" (regexp-quote "* AI 会议纪要"))
                     (buffer-string)))
            ;; 锚点仍然夹在正文区和纪要区之间（标题位置会被写入推后，现算）
            (let ((summary-beg (car (whispr-buffer-test--region-of
                                     (regexp-quote "* AI 会议纪要") buffer))))
              (should (>= whispr--partial-beg body-beg))
              (should (<= whispr--partial-end summary-beg)))
            (whispr-buffer-append-final
             buffer (list :text "第二句。" :start 1.0 :end 2.0 :speaker "me" :id 1))
            (should (null (whispr-meeting-segment-at (point-min))))
            (should (string-match-p "第一句。\n- \\[00:00:01\\] \\[我\\] 第二句。"
                                    (buffer-string)))))
      (kill-buffer buffer))))

;;; ============================== 3. 用户在写入点打字不被吞 ==============================

(ert-deftest whispr-buffer-test-user-typing-at-anchor-survives-partial ()
  "用户在写入点（句间停顿处）手打的字不能被下一条 partial 删掉。

这是 M1-B R1 的数据丢失缺陷：听写时锚点就是用户停手的位置，旧实现把
这里插入的文字算进机器区，下一次刷新就把它删了。"
  (with-temp-buffer
    (insert "前文。\n")
    (setq-local whispr--final-format 'dictation)
    (whispr-buffer-setup (point-max))
    ;; 句间停顿：用户直接在锚点手打一段（此时没有任何灰字）
    (goto-char (point-max))
    (insert "用户手打的字")
    (should (equal (buffer-string) "前文。\n用户手打的字"))
    (setq buffer-undo-list nil)            ; 用户的手打已经结束，之后只测机器写入
    (whispr-buffer-update-partial (current-buffer) "下一句识别中")
    (should (string-match-p "用户手打的字" (buffer-string)))
    (whispr-buffer-append-final (current-buffer)
                                (list :text "定稿。" :start 0.0 :end 1.0
                                      :speaker "me" :id 0))
    ;; 用户的字一个字不少，并且识别结果接在它后面（不是插到它前面）
    (should (equal (buffer-string) "前文。\n用户手打的字定稿。"))
    (should (null buffer-undo-list))))

(ert-deftest whispr-buffer-test-user-typing-after-partial-survives ()
  "用户在灰字末尾继续打的字不能被下一次 partial/final 删掉。

听写跟随光标时用户正好停在灰字后面，这是最自然的打断位置。"
  (with-temp-buffer
    (insert "前文。\n")
    (setq-local whispr--final-format 'dictation)
    (whispr-buffer-setup (point-max))
    (whispr-buffer-update-partial (current-buffer) "灰字原文")
    (goto-char (point-max))
    (insert "用户补充")
    (setq buffer-undo-list nil)            ; 只测机器写入的撤销污染
    ;; 下一条 partial：用户补充必须还在，旧灰字被替换
    (whispr-buffer-update-partial (current-buffer) "灰字新")
    (should (equal (buffer-string) "前文。\n用户补充灰字新"))
    (goto-char (point-max))
    (insert "！")
    (setq buffer-undo-list nil)
    (whispr-buffer-append-final (current-buffer)
                                (list :text "定稿。" :start 0.0 :end 1.0
                                      :speaker "me" :id 0))
    (should (equal (buffer-string) "前文。\n用户补充！定稿。"))
    (should (null buffer-undo-list))))

(ert-deftest whispr-buffer-test-user-typing-before-partial-survives ()
  "用户在灰字前面打的字也不能被删掉，写入点要跟着后移。"
  (with-temp-buffer
    (insert "前文。\n")
    (setq-local whispr--final-format 'dictation)
    (whispr-buffer-setup (point-max))
    (whispr-buffer-update-partial (current-buffer) "灰字")
    (goto-char whispr--partial-beg)
    (insert "前置")
    (setq buffer-undo-list nil)
    (whispr-buffer-append-final (current-buffer)
                                (list :text "定稿。" :start 0.0 :end 1.0
                                      :speaker "me" :id 0))
    (should (equal (buffer-string) "前文。\n前置定稿。"))
    (should (null buffer-undo-list))))

(ert-deftest whispr-buffer-test-user-edit-inside-partial-survives ()
  "用户直接改灰字时，宁可留下旧灰字也不能丢他的修改。"
  (with-temp-buffer
    (insert "前文。\n")
    (setq-local whispr--final-format 'dictation)
    (whispr-buffer-setup (point-max))
    (whispr-buffer-update-partial (current-buffer) "原文")
    (goto-char (1+ whispr--partial-beg))
    (insert "改")
    (setq buffer-undo-list nil)
    (whispr-buffer-append-final (current-buffer)
                                (list :text "定稿。" :start 0.0 :end 1.0
                                      :speaker "me" :id 0))
    (should (equal (buffer-string) "前文。\n原改文定稿。"))
    (should (null buffer-undo-list))))

(ert-deftest whispr-buffer-test-clear-partial-keeps-user-text ()
  "收尾（`whispr-buffer-clear-partial'）只删机器写的灰字。"
  (with-temp-buffer
    (insert "正文。\n")
    (setq-local whispr--final-format 'dictation)
    (whispr-buffer-setup (point-max))
    (whispr-buffer-update-partial (current-buffer) "没定稿的灰字")
    (goto-char (point-max))
    (insert "用户打的字")
    (whispr-buffer-clear-partial (current-buffer))
    (should (equal (buffer-string) "正文。\n用户打的字"))))

(ert-deftest whispr-buffer-test-dictate-anchors-at-cursor ()
  "`whispr-dictate' 从光标处听写，而不是追加到文件末尾（R1 蓝图偏差）。"
  (let* ((buffer (generate-new-buffer " *whispr-dictate-anchor*"))
         (whispr--session nil)
         (whispr-dictation-save-audio nil)
         (whispr-ipc-transport 'stdio))
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (insert "开头。结尾。")
            (goto-char 4))              ; 光标落在「开头。」之后
          (cl-letf (((symbol-function 'whispr-connect) (lambda (&optional _) t))
                    ((symbol-function 'whispr-ipc-connected-p) (lambda () t))
                    ((symbol-function 'whispr-ipc-call)
                     (lambda (&rest _) (list :ev "status" :state "started"))))
            (with-current-buffer buffer (whispr-dictate))
            (should (eq (whispr--sget :mode) 'dictation))
            ;; `whispr--partial-beg' 是 buffer-local，必须在它自己的缓冲区里读
            (with-current-buffer buffer
              (should (= (marker-position whispr--partial-beg) 4)))
            (whispr--handle-event (list :ev "partial" :text "语音"))
            (with-current-buffer buffer
              (should (equal (buffer-string) "开头。语音结尾。")))
            (whispr--handle-event (list :ev "final" :text "语音定稿。"
                                        :start 0.0 :end 1.0
                                        :speaker "me" :id 0))
            (with-current-buffer buffer
              (should (equal (buffer-string) "开头。语音定稿。结尾。"))
              ;; 用户在锚点继续手打，再来一条识别结果也不能删掉它
              ;; （锚点 = 写入点，听写跟随光标时用户就停在这里）
              (goto-char whispr--partial-beg)
              (insert "（手打）")
              (whispr--handle-event (list :ev "final" :text "第二句。"
                                          :start 1.0 :end 2.0
                                          :speaker "me" :id 1))
              (should (equal (buffer-string)
                             "开头。语音定稿。（手打）第二句。结尾。")))
            (whispr--end-session)))
      (setq whispr--session nil)
      (when (buffer-live-p buffer) (kill-buffer buffer)))))

;;; ============================== 4. 光标不被抢走 ==============================

(ert-deftest whispr-buffer-test-user-cursor-stays-at-top ()
  "用户在第 1 行编辑时，后台持续写 partial/final 不能移动光标。"
  (let ((buffer (generate-new-buffer " *whispr-cursor-test*")))
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (insert "第一行：用户正在这里改错字\n第二行：别动我\n")
            (setq-local whispr--final-format 'dictation)
            (whispr-buffer-setup (point-max)))
          (whispr-buffer-test--with-window buffer
            (with-current-buffer buffer
              (goto-char (point-min))
              (forward-char 5)
              (set-window-point (selected-window) (point))
              (let ((user-point (point)))
                (dotimes (i 6)
                  (whispr-buffer-update-partial buffer (format "临时 %d" i))
                  (whispr-buffer-append-final
                   buffer (list :text (format "定稿 %d。" i)
                                :start i :end (1+ i) :speaker "me" :id i)))
                (should (= (point) user-point))
                (should (= (window-point (selected-window)) user-point))
                ;; 用户在上面编辑的那一行原样保留
                (should (string-prefix-p "第一行：用户正在这里改错字\n"
                                        (buffer-string)))
                ;; 后台内容确实写进来了
                (should (string-match-p "定稿 5。" (buffer-string)))
                ;; 临时文字已经被最后一次 final 清空
                (should (= whispr--partial-beg whispr--partial-end))))))
      (kill-buffer buffer))))

(ert-deftest whispr-buffer-test-window-at-end-follows ()
  "用户停在末尾时，写完要把 window-point 推到新内容之后。"
  (let ((buffer (generate-new-buffer " *whispr-follow-test*")))
    (unwind-protect
        (progn
          (with-current-buffer buffer
            (insert "只有这一行\n")
            (setq-local whispr--final-format 'dictation)
            (whispr-buffer-setup (point-max)))
          (whispr-buffer-test--with-window buffer
            (with-current-buffer buffer
              (set-window-point (selected-window) (point-max))
              (whispr-buffer-append-final
               buffer (list :text "新写的一句。" :start 0.0 :end 1.0
                            :speaker "me" :id 0))
              (should (= (point) (point-max)))
              (should (= (window-point (selected-window)) (point-max)))
              (whispr-buffer-update-partial buffer "灰字尾巴")
              (should (= (point) (point-max)))
              (should (= (window-point (selected-window)) (point-max))))))
      (kill-buffer buffer))))

;;; ============================== 5. 静音看门狗与电平条 ==============================

(ert-deftest whispr-buffer-test-level-blocks ()
  "电平条使用 ▁▂▃▄▅▆▇█ 八级块字符。"
  (should (eq (whispr-buffer-level-char 0.0) ?▁))
  (should (eq (whispr-buffer-level-char 0.999) ?█))
  (should (eq (whispr-buffer-level-char 9.0) ?█))
  (should (eq (whispr-buffer-level-char -1.0) ?▁))
  (let ((whispr-level-bar-width 4))
    (whispr-buffer-reset-level)
    (dotimes (i 4) (whispr-buffer-note-level (/ (float i) 4)))
    (should (= (length (whispr-buffer-level-string)) 4))
    (should (string-match-p "\\`[▁▂▃▄▅▆▇█]+\\'" (whispr-buffer-level-string)))))

(ert-deftest whispr-buffer-test-silence-warning-once-per-session ()
  "连续 3 秒 mic == 0.0 只提醒一次，之后不再刷屏。"
  ;; 29 个事件（2.9 秒）还不该出声
  (should (null (whispr-buffer-test--capture-messages
                  (whispr-buffer-reset-level t nil nil)
                  (dotimes (_ 29) (whispr-buffer-note-level 0.0)))))
  ;; 第 30 个事件 = 3 秒：提醒一次
  (let ((messages (whispr-buffer-test--capture-messages
                    (whispr-buffer-note-level 0.0))))
    (should (= 1 (length messages)))
    (should (string-match-p "3.0" (car messages))))
  ;; 再喂 20 秒静音也不能刷屏
  (should (null (whispr-buffer-test--capture-messages
                  (dotimes (_ 200) (whispr-buffer-note-level 0.0)))))
  ;; 中间有声音也不重置「本会话已提醒过」
  (should (null (whispr-buffer-test--capture-messages
                  (whispr-buffer-note-level 0.6)
                  (dotimes (_ 100) (whispr-buffer-note-level 0.0))))))

(ert-deftest whispr-buffer-test-silence-suppressed-when-muted-or-paused ()
  "手动静音或暂停时不提醒；取消后重新开始计数并只提醒一次。"
  ;; 静音：喂 10 秒静音也不该说话
  (should (null (whispr-buffer-test--capture-messages
                  (whispr-buffer-reset-level t t nil)
                  (dotimes (_ 100) (whispr-buffer-note-level 0.0)))))
  ;; 取消静音后重新计数，3 秒时提醒一次
  (let ((messages (whispr-buffer-test--capture-messages
                    (whispr-buffer-set-state t nil nil)
                    (dotimes (_ 30) (whispr-buffer-note-level 0.0)))))
    (should (= 1 (length messages))))
  ;; 暂停同样压制（新会话）
  (should (null (whispr-buffer-test--capture-messages
                  (whispr-buffer-reset-level t nil t)
                  (dotimes (_ 100) (whispr-buffer-note-level 0.0))))))

(ert-deftest whispr-buffer-test-silence-suppressed-by-system-audio ()
  "对方（系统音频）一直在说、我沉默时，不该报“没有声音”。"
  (whispr-buffer-reset-level t nil nil)
  (should (null (whispr-buffer-test--capture-messages
                  (dotimes (_ 120) (whispr-buffer-note-level 0.0 0.4)))))
  (whispr-buffer-reset-level))

(ert-deftest whispr-buffer-test-mode-line-string ()
  "mode-line 片段随状态变化，且未录音时不显示电平。"
  (whispr-buffer-reset-level)
  (should (string-empty-p (whispr-buffer-mode-line-string)))
  (whispr-buffer-set-state t nil nil)
  ;; 双电平条：[REC 🎤▅▃▂▁ 🔊▂▁▁▁]
  (should (string-match-p "\\` \\[REC 🎤[▁▂▃▄▅▆▇█]+ 🔊[▁▂▃▄▅▆▇█]+\\]\\'"
                          (progn (whispr-buffer-note-level 0.7 0.2)
                                 (whispr-buffer-mode-line-string))))
  (should (string-match-p "🎤" (whispr-buffer-mode-line-string)))
  (should (string-match-p "🔊" (whispr-buffer-mode-line-string)))
  (whispr-buffer-set-state t t nil)
  (should (string-match-p "静音" (whispr-buffer-mode-line-string)))
  (whispr-buffer-set-state t nil t)
  (should (string-match-p "暂停" (whispr-buffer-mode-line-string)))
  (whispr-buffer-reset-level))

(ert-deftest whispr-buffer-test-teardown-restores-mode-line ()
  "teardown 必须把 `mode-line-format' 原样还原，不能把电平原件留在用户缓冲区里。"
  (with-temp-buffer
    (let ((original mode-line-format))
      (should-not (local-variable-p 'mode-line-format))
      (whispr-buffer-setup (point-max))
      (should (local-variable-p 'mode-line-format))
      (should (eq (car mode-line-format) whispr-buffer--mode-line-element))
      (whispr-buffer-teardown)
      (should (equal mode-line-format original))
      (should-not (local-variable-p 'mode-line-format))
      (should-not (memq (current-buffer) whispr-buffer--active-buffers)))))

;;; ============================== 6. M2-B 原声回放与双说话人 ==============================

(ert-deftest whispr-buffer-test-meeting-default-audio-path ()
  "会议默认在原声目录下分配 `YYYYMMDD_HHMMSS.wav' 并写进 `#+AUDIO:'。"
  (let* ((dir (make-temp-file "whispr-audio-test-" t))
         (whispr-meeting-audio-directory dir)
         (whispr-meeting-audio nil)
         ;; 2026-12-15 22:32:00
         (path (whispr-meeting-next-audio-path
                (encode-time (list 0 32 22 15 12 2026 nil nil nil)))))
    (unwind-protect
        (progn
          (should (equal (file-name-nondirectory path) "20261215_223200.wav"))
          (should (equal (file-name-directory path)
                         (file-name-as-directory dir)))
          (let ((buffer (whispr-meeting-create "sensevoice" path)))
            (unwind-protect
                (with-current-buffer buffer
                  (should (string-match-p
                           (regexp-quote (concat "#+AUDIO: " path))
                           (buffer-string)))
                  (should (equal whispr--audio-path path)))
              (kill-buffer buffer))))
      (delete-directory dir t))))

(ert-deftest whispr-buffer-test-playback-command-construction ()
  "优先 ffplay 做秒级跳转；只有 afplay 时只能在开头回放；都没有返回 nil。"
  (cl-letf (((symbol-function 'executable-find)
             (lambda (program)
               (pcase program
                 ("ffplay" "/opt/ffplay")
                 ("afplay" "/usr/bin/afplay")
                 (_ nil)))))
    (let* ((command (whispr-meeting-playback-command "/tmp/orig.wav" 65.0 70.5))
           (ss (cl-position "-ss" command :test #'equal))
           (limit (cl-position "-t" command :test #'equal)))
      (should (equal (car command) "/opt/ffplay"))
      (should ss)
      (should (equal (nth (1+ ss) command) "65.000"))
      (should limit)
      (should (equal (nth (1+ limit) command) "5.500"))
      (should (equal (car (last command)) "/tmp/orig.wav"))
      (should (member "-nodisp" command))
      (should (member "-autoexit" command))))
  (cl-letf (((symbol-function 'executable-find)
             (lambda (program) (when (equal program "afplay") "/usr/bin/afplay"))))
    (let ((command (whispr-meeting-playback-command "/tmp/orig.wav" 0.0 2.0)))
      (should (equal (car command) "/usr/bin/afplay"))
      (should (member "-t" command)))
    ;; afplay 不能 seek：从 12 秒开始必须明确拒绝，而不是从头误播
    (should-not (whispr-meeting-playback-command "/tmp/orig.wav" 12.0 13.0)))
  (cl-letf (((symbol-function 'executable-find) (lambda (_program) nil)))
    (should-not (whispr-meeting-playback-command "/tmp/orig.wav" 0.0 1.0))))

(ert-deftest whispr-buffer-test-meeting-play-at-point ()
  "光标在转写段落上时，回放函数收到该句的 (AUDIO START END)。"
  (let* ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-orig.wav"))
         (captured nil))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "要回放的句子。" :start 12.5 :end 15.25
                        :speaker "me" :id 1))
          (goto-char (cdr (whispr-buffer-test--region-of
                           (concat (regexp-quote "* 转写正文") "\n") buffer)))
          (let ((whispr-meeting-playback-function
                 (lambda (audio start end)
                   (setq captured (list audio start end)))))
            (whispr-meeting-play-at-point))
          (should (equal captured '("/tmp/whispr-orig.wav" 12.5 15.25)))
          ;; 普通行没有 whispr-start：不触发回放
          (goto-char (point-min))
          (let ((whispr-meeting-playback-function
                 (lambda (&rest _) (ert-fail "普通行不该回放"))))
            (whispr-meeting-play-at-point)))
      (kill-buffer buffer))))

(ert-deftest whispr-buffer-test-meeting-playback-toggle-stop ()
  "正在回放时再按一次回放键 = 停止回放。"
  (let* ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-orig.wav"))
         (process (make-process :name "whispr-test-playback"
                                :command '("sleep" "30")
                                :noquery t)))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "句子。" :start 1.0 :end 2.0 :speaker "me" :id 1))
          (goto-char (cdr (whispr-buffer-test--region-of
                           (concat (regexp-quote "* 转写正文") "\n") buffer)))
          (let ((whispr-meeting--playback process))
            (whispr-meeting-play-at-point)
            (should-not whispr-meeting--playback)
            (should-not (process-live-p process))))
      (when (process-live-p process)
        (delete-process process))
      (kill-buffer buffer))))

(ert-deftest whispr-buffer-test-level-event-updates-both-bars ()
  "`level' 事件同时驱动麦克风与系统音频两条电平条。"
  (whispr-buffer-reset-level t nil nil)
  (whispr--handle-event (list :ev "level" :mic 0.8 :sys 0.2))
  (should (= whispr-buffer--level 0.8))
  (should (= whispr-buffer--sys-level 0.2))
  (should (= (car (last whispr-buffer-level-history)) 0.8))
  (should (= (car (last whispr-buffer-sys-level-history)) 0.2))
  (whispr-buffer-reset-level))

(ert-deftest whispr-buffer-test-dual-speaker-rendering ()
  "核心的 me / system 渲染成 [我] / [对方]，空说话人不加标签。"
  (let ((buffer (whispr-meeting-create "sensevoice" "/tmp/whispr-orig.wav")))
    (unwind-protect
        (with-current-buffer buffer
          (whispr-buffer-append-final
           buffer (list :text "我这一句。" :start 1.0 :end 2.0
                        :speaker "me" :id 0))
          (whispr-buffer-append-final
           buffer (list :text "对方那一句。" :start 2.0 :end 3.0
                        :speaker "system" :id 1))
          (should (string-match-p "\\[我\\] 我这一句。" (buffer-string)))
          (should (string-match-p "\\[对方\\] 对方那一句。" (buffer-string)))
          (should (equal (whispr-buffer-speaker-label "system") "对方"))
          (should (equal (whispr-buffer-speaker-label "me") "我"))
          (should-not (whispr-buffer-speaker-label "")))
      (kill-buffer buffer))))

(ert-deftest whispr-buffer-test-toggle-mute-sends-command ()
  "C-c C-m / C-c C-y 走核心的 `mute' 命令（不再用 pause 冒充静音）。"
  (let ((whispr--session (list :mode 'meeting :state 'running :paused nil
                               :core-paused nil :mic-muted nil :sys-muted nil))
        (calls nil))
    (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
              ((symbol-function 'whispr-ipc-call)
               (lambda (cmd params &optional _timeout)
                 (push (cons cmd params) calls)
                 (list :ev "status" :state "muted"
                       :mic (plist-get params :mic)
                       :sys (plist-get params :sys)))))
      (whispr-toggle-mute)
      (should (equal (car calls) '("mute" :mic t)))
      (should (whispr--sget :mic-muted))
      (whispr-toggle-system-audio-mute)
      (should (equal (car calls) '("mute" :sys t)))
      (should (whispr--sget :sys-muted)))
    ;; 回复失败时回滚本地状态，UI 不能与核心分叉
    (whispr--sput :mic-muted nil)
    (cl-letf (((symbol-function 'whispr-ipc-connected-p) (lambda () t))
              ((symbol-function 'whispr-ipc-call)
               (lambda (&rest _) (list :ev "error" :code "timeout"))))
      (whispr-toggle-mute)
      (should-not (whispr--sget :mic-muted)))))

(ert-deftest whispr-buffer-test-start-params-system-audio ()
  "start 请求显式带 system_audio：会议按配置请求，听写永远关掉。"
  (let ((whispr-meeting-system-audio t))
    (should (eq (plist-get (whispr--start-params "/tmp/a.wav" 'meeting)
                           :system_audio)
                t)))
  (let ((whispr-meeting-system-audio nil))
    (should (eq (plist-get (whispr--start-params nil 'meeting) :system_audio)
                :false)))
  (should (eq (plist-get (whispr--start-params nil 'dictation) :system_audio)
              :false)))

;;; ============================== 7. 端到端离线转写 ==============================

(defun whispr-buffer-test--fixture (name)
  "返回 FireRedASR-2 模型自带的测试音频 NAME，不存在时返回 nil。"
  (let ((path (expand-file-name
               (format "~/.whispr/models/firered-asr2/test_wavs/%s" name))))
    (and (file-readable-p path) path)))

(ert-deftest whispr-buffer-test-transcribe-file-writes-real-text ()
  "通过 `--stdio' 真实跑中英文音频，结果写进 Emacs buffer 且属性完整。"
  (skip-unless (file-executable-p (whispr-ipc-executable)))
  (let ((zh (whispr-buffer-test--fixture "0.wav"))
        (en (whispr-buffer-test--fixture "1.wav")))
    (skip-unless (and zh en))
    (let ((whispr-ipc-transport 'stdio)
          (whispr-engine "firered")
          (whispr-language "zh")
          (zh-buffer nil)
          (en-buffer nil))
      (unwind-protect
          (progn
            (whispr-ipc-connect 'stdio)
            (setq zh-buffer (whispr-transcribe-file zh))
            (setq en-buffer (whispr-transcribe-file en))

            ;; --- 中文 ---
            (with-current-buffer zh-buffer
              (let ((text (buffer-string)))
                (should (> (length text) 2))
                (should (string-match-p "[^[:ascii:]]" text))   ; 中文
                (should (string-match-p "\\`- \\[00:" text))    ; 带时间戳的段落
                ;; V2：核心可输出 me / spk1…；显示为 [我] 或 [发言人 N]
                (should (string-match-p
                         "\\[\\(?:我\\|对方\\|发言人 [0-9]+\\|spk[0-9]+\\)\\]"
                         text)))
              (goto-char (point-min))
              (let ((start (get-text-property (point) 'whispr-start)))
                (should (numberp start))
                (should (>= start 0.0)))
              (should (numberp (get-text-property (point) 'whispr-end)))
              (let ((speaker (get-text-property (point) 'whispr-speaker)))
                (should (and (stringp speaker)
                             (not (string-empty-p speaker)))))
              (should (integerp (get-text-property (point) 'whispr-seg-id)))
              (should (equal (get-text-property (point) 'whispr-audio) zh)))

            ;; --- 英文 ---
            (with-current-buffer en-buffer
              (let ((text (buffer-string)))
                (should (string-match-p "[A-Za-z]" text))
                (should (string-match-p "\\`- \\[00:" text))))
            (should-not (eq zh-buffer en-buffer)))
        (when (buffer-live-p zh-buffer) (kill-buffer zh-buffer))
        (when (buffer-live-p en-buffer) (kill-buffer en-buffer))
        (whispr-ipc-disconnect)))))

(provide 'test-whispr-buffer)
;;; test-whispr-buffer.el ends here
