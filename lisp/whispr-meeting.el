;;; whispr-meeting.el --- 会议转写缓冲区（v1）  -*- lexical-binding: t; -*-

;;; Commentary:

;; 会议模式是「独立缓冲区 + 固定插入锚点」的组合：
;;
;;   *Whispr: 12-15 22:41*
;;   #+TITLE:  会议 12-15 22:41
;;   #+ENGINE: sensevoice
;;   #+AUDIO:  ~/.whispr/audio/20261215_224132.wav
;;   * 转写正文
;;   <—— 插入锚点永远停在这里：新内容写在锚点处，锚点随后向后推进
;;   * AI 会议纪要
;;
;; 锚点用 `whispr-buffer' 的 partial marker 对实现：文字一定落在
;; `* 转写正文' 下、`* AI 会议纪要' 上。
;;
;; M2-B 起原声回放是真实功能：在任意转写段落按 RET（或 C-c C-o）就从
;; 该句的起始秒数播放原声，再按一次停止。优先用 `ffplay -ss' 做秒级精准
;; 跳转；没有 ffplay 时退回 `afplay'（只能从头播，且会明确提示）。
;; 会议开始时默认分配 `~/.whispr/audio/YYYYMMDD_HHMMSS.wav' 并写进
;; `#+AUDIO:'，核心把最终混音实时落盘到那个路径。
;;
;; 本文件不启动采集、不连 IPC —— 那些是 `whispr.el' 的事，避免循环依赖。

;;; Code:

(require 'org)
(require 'cl-lib)
(require 'subr-x)
(require 'whispr-buffer)
(require 'whispr-ipc)

(declare-function whispr-storage-rename-speaker "whispr-storage"
                  (session-id old-speaker new-speaker))
(defvar whispr-storage--session-id)
(defvar whispr-language)
;; 定义在 whispr.el；本文件被它在运行时 require，编译时只需要声明
(defvar whispr-meeting-system-audio)
(defvar whispr-engine)

(defgroup whispr-meeting nil
  "会议实时转写缓冲区。"
  :group 'whispr
  :prefix "whispr-meeting-")

(defcustom whispr-meeting-engine "sensevoice"
  "会议模式默认使用的 ASR 引擎。"
  :type '(choice (const :tag "SenseVoice" "sensevoice")
                 (const :tag "Whisper" "whisper")
                 (const :tag "FireRedASR-2 + 480ms 流式预览（V2 推荐）" "firered")
                 (const :tag "Apple SpeechAnalyzer（ANE，macOS 26+，零模型）" "apple")
                 (const :tag "Qwen3-ASR-0.6B-INT8（V5 第 5 引擎）" "qwen3"))
  :group 'whispr-meeting)

(defcustom whispr-meeting-default-scene 'auto
  "`M-x whispr-meeting' 缺省的会议场景。

`offline' 线下圆桌远场（单麦直录、硬短路系统内录，无菜单栏紫点）；
`online' 线上会议（可选系统音频内录与双轨混音）；
`auto' V5 起先看核心回报的活跃外放通话音频（`active_call_audio'）：
有活跃通话 / 浏览器外放就进 `online'，没有就自动进 `offline' 线下圆桌
远场单麦（不再默认误进线上模式关掉远场增强）。探测不到（未连通核心、
关掉了 `whispr-meeting-auto-detect-call-audio'、或旧版核心没有这个字段）
时回退到 V4 语义：跟随 `whispr-meeting-system-audio'，开启则 `online'，
否则 `offline'。

代码默认值就是 `auto'（而不是蓝图里描述的 `offline'），因为这是 100%
向后兼容的选项：既有用户的 `whispr-meeting-system-audio' 配置与既有
单元测试的语义一字不变。想要默认线下开会，把它设为 `offline' 即可。"
  :type '(choice (const :tag "跟随系统内录开关（兼容 V3）" auto)
                 (const :tag "线下圆桌远场（单麦）" offline)
                 (const :tag "线上会议（可选系统内录）" online))
  :group 'whispr-meeting)

(defcustom whispr-meeting-audio-directory (expand-file-name "~/.whispr/audio")
  "会议原声 WAV 的默认目录。

文件名是 `YYYYMMDD_HHMMSS.wav'（冒号在 macOS 文件名里合法但不友好，
所以用下划线）。目录不存在时自动创建。"
  :type 'directory
  :group 'whispr-meeting)

(defcustom whispr-meeting-audio nil
  "强制指定的会议原声 WAV 路径；nil 表示按时间戳自动分配。

非 nil 时 `whispr.el' 启动会议会优先用它（调试/重录场景）；否则用
`whispr-meeting-audio-directory' 下的 `YYYYMMDD_HHMMSS.wav'。"
  :type '(choice (const :tag "自动分配" nil) file)
  :group 'whispr-meeting)

(defcustom whispr-meeting-title-format "会议 %s"
  "`#+TITLE:' 的格式，%s 会被替换成 `MM-DD HH:MM'。"
  :type 'string
  :group 'whispr-meeting)

(defvar whispr-meeting-playback-function nil
  "覆盖默认原声回放行为的函数。

非 nil 时 `whispr-meeting-play-at-point' 会调用它，参数为
\(AUDIO START END)：AUDIO 是原声文件路径，START / END 是从文件开头
算起的秒数。nil（默认）走 ffplay/afplay 子进程。测试用它捕获参数。")

(defvar whispr-meeting--playback nil
  "当前正在运行的回放子进程；nil 表示没有在回放。")

(defvar whispr-meeting--buffer nil
  "最近一次创建的会议缓冲区。")

(defconst whispr-meeting--transcript-heading "* 转写正文")
(defconst whispr-meeting--summary-heading "* AI 会议纪要")

(defconst whispr-meeting-summary-labels
  '((meeting . "会议纪要")
    (brief . "要点速览")
    (polish . "口语润色"))
  "AI 纪要的三种类型到中文小标题的映射。

顺序即导出顺序；`whispr-summary' 生成、`whispr-storage' 还原与导出渲染
共用这一份定义，避免三处各写一套中文名。")

(defconst whispr-meeting-export-formats '(org md txt srt)
  "`whispr-export' 支持的导出格式。")

(defvar whispr-meeting-mode-map
  (let ((map (make-sparse-keymap)))
    (set-keymap-parent map org-mode-map)
    (define-key map (kbd "C-c C-p") 'whispr-pause-or-resume)
    (define-key map (kbd "C-c C-s") 'whispr-stop)
    (define-key map (kbd "C-c C-m") 'whispr-toggle-mute)
    (define-key map (kbd "C-c C-y") 'whispr-toggle-system-audio-mute)
    (define-key map (kbd "C-c C-o") 'whispr-meeting-play-at-point)
    (define-key map (kbd "C-c C-r") 'whispr-meeting-rename-speaker)
    ;; V4：会中热开关
    (define-key map (kbd "C-c C-f") 'whispr-toggle-farfield)
    (define-key map (kbd "C-c C-a") 'whispr-meeting-switch-scene)
    (define-key map (kbd "C-c C-g") 'whispr-summary-generate)
    (define-key map (kbd "C-c C-k") 'whispr-summary-abort)
    (define-key map (kbd "C-c C-e") 'whispr-export)
    (define-key map (kbd "C-c C-h") 'whispr-history)
    (define-key map (kbd "RET") 'whispr-meeting-return)
    map)
  "`whispr-meeting-mode' 的按键映射。

C-c C-p 暂停/继续、C-c C-s 停止、C-c C-m 麦克风静音、C-c C-y 电脑系统
音频静音、C-c C-r 给说话人改名并可选注册声纹、C-c C-g 生成 AI 会议纪要、
C-c C-k 中断流式生成、C-c C-e 导出、C-c C-h 打开历史库、RET / C-c C-o
回放光标所在句的原声（再按一次停止）、C-c C-f 热切远场增强（set_options，
0 ms 生效不重启设备）、C-c C-a 在线下圆桌 / 线上会议之间切换。")

(declare-function whispr-pause-or-resume "whispr" ())
(declare-function whispr-stop "whispr" ())
(declare-function whispr-toggle-mute "whispr" ())
(declare-function whispr-toggle-system-audio-mute "whispr" ())
(declare-function whispr-toggle-farfield "whispr" (&optional state))
(declare-function whispr-meeting-switch-scene "whispr" (&optional scene))
(declare-function whispr--meeting-start "whispr" (&optional scene))
(declare-function whispr-summary-generate "whispr-summary" (&optional kind))
(declare-function whispr-summary-abort "whispr-summary" ())
(declare-function whispr-export "whispr" (&optional format output session))
(declare-function whispr-history "whispr-storage" ())

;;;###autoload
(define-derived-mode whispr-meeting-mode org-mode "Whispr-MTG"
  "会议实时转写主模式（派生自 `org-mode'）。

保留 org 的折叠、导出与属性能力，只是额外维护一个固定在
`* 转写正文' 下方的写入锚点，并把几个快捷键接到转写控制上。"
  (setq-local whispr--final-format 'meeting)
  (setq-local truncate-lines nil)
  (when (boundp 'org-hide-emphasis-markers)
    (setq-local org-hide-emphasis-markers nil)))

;;;; ------------------------------ 会议场景 ------------------------------

(defun whispr-meeting--resolve-scene (scene &optional active-call-audio)
  "把 SCENE（`auto' / `offline' / `online'）解析成实际场景。

返回 `offline' 或 `online'。`offline' / `online' 恒透传。

`auto'（以及任何未知值）在 V5 起参考 ACTIVE-CALL-AUDIO —— 核心回报的
活跃外放通话探测结果（三态）：
  * `whispr-meeting-system-audio' 为 nil —— 用户不要系统内录，一律
    `offline'（探测结果不再参与）；
  * `active' / t         —— 检测到活跃通话 / 浏览器外放音频，进 `online'；
  * `inactive' / `:false' —— 没有活跃外放进程，进 `offline' 线下圆桌
    远场单麦（自动关掉系统内录，不再误进线上模式）；
  * nil / `unknown'      —— 未探测（未连通守护进程、关掉了自动探测、或
    旧版核心没有这个字段），回退到线上 —— 这就是 V3 / V4 行为（系统
    内录开着就是线上），所以把默认值设为 `auto' 既不会改变现有用户的
    行为，也不改动既有 V4 单测的语义。"
  (pcase scene
    ('offline 'offline)
    ('online 'online)
    (_ (cond
        ;; 用户关了系统内录：不论探测结果如何都是线下（远场单麦）
        ((not whispr-meeting-system-audio) 'offline)
        ((or (eq active-call-audio 'inactive)
             (eq active-call-audio :false))
         'offline)
        (t 'online)))))

(defun whispr-meeting--start-with-autoload (scene)
  "调用 whispr.el 里的会议启动器；被 autoload 单独加载时先 require。"
  (unless (fboundp 'whispr--meeting-start)
    (require 'whispr))
  (whispr--meeting-start scene))

;;;###autoload
(defun whispr-meeting-offline ()
  "零提问开一场线下圆桌会议（远场单麦，硬短路系统内录）。

不等价于把 `whispr-meeting-default-scene' 改成 `offline'：本条只影响
本次会话，下一次 `M-x whispr-meeting' 仍按用户配置。"
  (interactive)
  (whispr-meeting--start-with-autoload 'offline))

;;;###autoload
(defun whispr-meeting-online ()
  "零提问开一场线上会议（按 `whispr-meeting-system-audio' 请求系统内录）。"
  (interactive)
  (whispr-meeting--start-with-autoload 'online))

;;;; ------------------------------ 元信息头 ------------------------------

(defun whispr-meeting--timestamp ()
  "当前时间的 `MM-DD HH:MM'。"
  (format-time-string "%m-%d %H:%M"))

(defun whispr-meeting--iso-timestamp ()
  "当前时间的 ISO 8601 形式（写进 `#+DATE:'）。"
  (format-time-string "%Y-%m-%dT%H:%M:%S%z"))

;;;###autoload
(defun whispr-meeting-next-audio-path (&optional time)
  "返回本次会议默认的原声路径 `.../YYYYMMDD_HHMMSS.wav'。

TIME 是 `format-time-string' 能接受的时间值（测试用它固定时间）；
nil 表示当前时间。目录不存在时自动创建。"
  (let ((dir (expand-file-name whispr-meeting-audio-directory)))
    (make-directory dir t)
    (expand-file-name (format "%s.wav"
                              (format-time-string "%Y%m%d_%H%M%S" time))
                      dir)))

(defun whispr-meeting--default-language (&optional language)
  "确定写入 `#+LANGUAGE:' 的语言：LANGUAGE > `whispr-language' > \"zh\"。"
  (let ((lang (or language
                  (and (boundp 'whispr-language)
                       (symbol-value 'whispr-language))
                  "zh")))
    (if (and (stringp lang) (not (string-empty-p (string-trim lang))))
        (string-trim lang)
      "zh")))

(defun whispr-meeting--insert-header (engine audio &optional language)
  "插入会议缓冲区头；返回插入锚点的位置。

ENGINE、AUDIO 与 LANGUAGE 分别写进 `#+ENGINE:' / `#+AUDIO:' /
`#+LANGUAGE:'（LANGUAGE 缺省取 `whispr-language' 或 \"zh\"）。锚点落在
`* 转写正文' 换行之后、`* AI 会议纪要' 之前。"
  (let ((stamp (whispr-meeting--timestamp)))
    (insert (format "#+TITLE: %s\n" (format whispr-meeting-title-format stamp)))
    (insert (format "#+ENGINE: %s\n" (or engine whispr-meeting-engine)))
    (insert (format "#+LANGUAGE: %s\n" (whispr-meeting--default-language language)))
    (insert (format "#+AUDIO: %s\n" (or audio "")))
    (insert (format "#+DATE: %s\n" (whispr-meeting--iso-timestamp)))
    (insert "\n")
    (insert (concat whispr-meeting--transcript-heading "\n"))
    (let ((anchor (point)))
      (insert (concat whispr-meeting--summary-heading "\n\n"))
      anchor)))

;;;###autoload
(defun whispr-meeting-create (&optional engine audio language)
  "创建并返回会议转写缓冲区（不启动采集）。

缓冲区名为 `*Whispr: MM-DD HH:MM*'，自带 `#+TITLE:' / `#+ENGINE:' /
`#+LANGUAGE:' / `#+AUDIO:' / `#+DATE:' 元信息头、`* 转写正文' 与
`* AI 会议纪要'。插入锚点固定在正文标题下方：后续 partial / final 都从
那里开始写，写多少都不会越过 `* AI 会议纪要'。"
  (let ((buffer (generate-new-buffer
                 (format "*Whispr: %s*" (whispr-meeting--timestamp)))))
    (with-current-buffer buffer
      (let ((inhibit-read-only t)
            (buffer-undo-list t)
            (audio (or audio whispr-meeting-audio)))
        (whispr-meeting-mode)
        (setq-local whispr--audio-path audio)
        (let ((anchor (whispr-meeting--insert-header
                       (or engine whispr-meeting-engine)
                       audio language)))
          ;; 锚点 = 正文标题换行之后、纪要标题之前
          (whispr-buffer-setup anchor)))
      (goto-char (point-min))
      (setq whispr-meeting--buffer buffer))
    buffer))

;;;; ------------------------------ 说话人改名与声纹注册 ------------------------------

(defun whispr-meeting--buffer-speakers (&optional buffer)
  "返回 BUFFER（默认当前）里出现过的说话人原始值列表（去重保序）。"
  (with-current-buffer (or buffer (current-buffer))
    (let ((speakers nil))
      (save-excursion
        (goto-char (point-min))
        (while (not (eobp))
          (let ((speaker (get-text-property (line-beginning-position)
                                            'whispr-speaker)))
            (when (and (stringp speaker)
                       (not (string-empty-p speaker)))
              (cl-pushnew speaker speakers :test #'equal)))
          (forward-line 1)))
      (nreverse speakers))))

(defun whispr-meeting--read-speaker-at-point ()
  "交互读取要改名的说话人：优先光标处属性，否则从已有说话人中补全。"
  (let ((speaker (get-text-property (point) 'whispr-speaker)))
    (if (and (stringp speaker) (not (string-empty-p speaker)))
        speaker
      (let ((speakers (whispr-meeting--buffer-speakers)))
        (unless speakers
          (user-error "whispr：当前缓冲区里还没有带说话人的转写段落"))
        (completing-read "要改名的说话人: " speakers nil t nil nil
                         (car speakers))))))

;;;###autoload
(defun whispr-meeting-rename-speaker (old-speaker new-speaker &optional enroll)
  "把当前会议里的说话人 OLD-SPEAKER 改名为 NEW-SPEAKER。

交互（C-c C-r）自动取光标处 `whispr-speaker' 或从已有说话人补全，读取新
名字并询问是否同时注册声纹。程序调用可传 `(OLD NEW &optional ENROLL)'。

依次完成：① 刷新当前缓冲区的标签与 `whispr-speaker' 属性；② 若当前缓冲
区已关联 SQLite 会话则同步更新数据库；③ 若 IPC 已连接则发送
`rename_speaker`；④ 若用户确认或 ENROLL 非 nil，再发送 `enroll_speaker'
把声纹保存到 `~/.whispr/voiceprints/'。返回缓冲区内更新的段落数。"
  (interactive
   (let* ((old (whispr-meeting--read-speaker-at-point))
          (label (or (whispr-buffer-speaker-label old) old))
          (new (string-trim
                (read-string (format "把「%s」改名为: " label)))))
     (unless (not (string-empty-p new))
       (user-error "whispr：新说话人名不能为空"))
     (list old new
           (yes-or-no-p (format "同时把「%s」的声纹保存到 ~/.whispr/voiceprints/？"
                                new)))))
  (let* ((old (and (stringp old-speaker) (string-trim old-speaker)))
         (new (and (stringp new-speaker) (string-trim new-speaker)))
         (buffer (current-buffer))
         (session-id (and (boundp 'whispr-storage--session-id)
                          whispr-storage--session-id))
         (renamed 0)
         (db-renamed 0))
    (unless (and old (not (string-empty-p old)))
      (user-error "whispr：要改名的说话人不能为空"))
    (unless (and new (not (string-empty-p new)))
      (user-error "whispr：新说话人名不能为空"))
    (unless (equal old new)
      (setq renamed (whispr-buffer-rename-speaker buffer old new))
      (when (and session-id (fboundp 'whispr-storage-rename-speaker))
        (setq db-renamed (whispr-storage-rename-speaker session-id old new)))
      (when (whispr-ipc-connected-p)
        (whispr-ipc-call "rename_speaker"
                         (list :from old :to new))))
    (when enroll
      (when (whispr-ipc-connected-p)
        (whispr-ipc-call "enroll_speaker"
                         (list :speaker new :name new))))
    (message "whispr：已将「%s」改名为「%s」（缓冲区 %d 段%s%s）"
             old new renamed
             (if session-id (format "，数据库 %s 段" db-renamed) "")
             (if enroll "，已加上声纹注册" ""))
    renamed))

;;;; ------------------------------ 原声回放 ------------------------------

(defun whispr-meeting-segment-at (pos)
  "返回 POS 所在转写段落的 (AUDIO START END)；不是转写段落则返回 nil。

AUDIO 来自文字的 `whispr-audio' 属性（可能为 nil，由调用方回退到
buffer 级 `whispr--audio-path' 或 `#+AUDIO:' 头）。"
  (let ((start (get-text-property pos 'whispr-start))
        (end (get-text-property pos 'whispr-end))
        (audio (get-text-property pos 'whispr-audio)))
    (when (numberp start)
      (list audio start end))))

(defun whispr-meeting--header-audio ()
  "读取当前缓冲区 `#+AUDIO:' 头里的路径；空/不存在时返回 nil。"
  (save-excursion
    (goto-char (point-min))
    (when (re-search-forward "^#\\+AUDIO:[ \t]*\\(.*?\\)[ \t]*$" nil t)
      (let ((path (string-trim (match-string-no-properties 1))))
        (unless (string-empty-p path) path)))))

(defun whispr-meeting-playback-command (audio start &optional end)
  "构造从 START 秒开始播放 AUDIO 的命令列表；无法精准跳转时返回 nil。

优先 `ffplay -ss START -nodisp -autoexit'（精准秒级跳转，END 存在时
用 `-t' 限制到这一段）。没有 ffplay 时退回 `afplay'：它不能 seek，所以
只有 START 几乎为 0 时才可用。返回值的第一个元素是程序，其余是参数；
测试据此断言命令构造，不会真的拉起播放器。"
  (let* ((file (expand-file-name audio))
         (start (max 0.0 (float start)))
         (duration (when (and (numberp end) (> end start))
                     (max 0.2 (- (float end) start))))
         (ffplay (executable-find "ffplay"))
         (afplay (executable-find "afplay")))
    (cond
     (ffplay
      (append (list ffplay "-hide_banner" "-loglevel" "error"
                    "-nodisp" "-autoexit"
                    "-ss" (format "%.3f" start))
              (when duration (list "-t" (format "%.3f" duration)))
              (list file)))
     ((and afplay (< start 0.05))
      (append (list afplay)
              (when duration (list "-t" (format "%.3f" duration)))
              (list file)))
     (t nil))))

(defun whispr-meeting--playback-active-p ()
  "当前是否有一个还在运行的回放子进程。"
  (and (processp whispr-meeting--playback)
       (process-live-p whispr-meeting--playback)))

(defun whispr-meeting--playback-sentinel (process _event)
  "回放进程结束时清掉全局引用，释放按键为下一次回放。"
  (when (eq process whispr-meeting--playback)
    (setq whispr-meeting--playback nil)))

(defun whispr-meeting-stop-playback ()
  "停止正在进行的原声回放；没有在回放时什么也不做。"
  (interactive)
  (let ((process whispr-meeting--playback))
    (setq whispr-meeting--playback nil)
    (when (process-live-p process)
      (delete-process process)))
  (message "whispr：已停止回放"))

(defun whispr-meeting--start-playback (audio start end)
  "用外部播放器从 START 秒开始播放 AUDIO（到 END 秒）。"
  (let ((command (whispr-meeting-playback-command audio start end)))
    (cond
     ((null command)
      (message "whispr：需要 ffplay（ffmpeg）才能从 %.1f 秒精准回放原声"
               start))
     (t
      (let ((process (apply #'start-process "whispr-playback" nil command)))
        (setq whispr-meeting--playback process)
        (set-process-sentinel process #'whispr-meeting--playback-sentinel)
        (message "whispr：回放原声 %.1f–%.1f 秒（再按 RET / C-c C-o 停止）"
                 start (if (numberp end) end start)))))))

;;;###autoload
(defun whispr-meeting-play-at-point ()
  "回放光标所在转写段落对应的原声；正在回放时再按一次停止。

AUDIO 的优先级：文字上的 `whispr-audio' 属性 > buffer 级
`whispr--audio-path' > `#+AUDIO:' 头。三者都没有时只提示、不报错。"
  (interactive)
  (cond
   ((whispr-meeting--playback-active-p)
    (whispr-meeting-stop-playback))
   (t
    (let ((segment (whispr-meeting-segment-at (line-beginning-position))))
      (cond
       ((null segment)
        (message "whispr：这一行没有时间戳，不是可回放的转写段落"))
       ((and whispr-meeting-playback-function
             (nth 0 segment))
        (apply whispr-meeting-playback-function segment))
       (t
        (let* ((audio (or (nth 0 segment)
                          whispr--audio-path
                          (whispr-meeting--header-audio)))
               (start (nth 1 segment))
               (end (nth 2 segment)))
          (cond
           ((null audio)
            (message "whispr：这段没有原声文件（#+AUDIO: 为空）"))
           ((not (file-readable-p (expand-file-name audio)))
            (message "whispr：找不到原声文件 %s" audio))
           (whispr-meeting-playback-function
            (funcall whispr-meeting-playback-function audio start end))
           (t
            (whispr-meeting--start-playback audio start end))))))))))

;;;###autoload
(defun whispr-meeting-return ()
  "转写段落上回放该句原声；普通段落仍然执行 `org-return'。

这是 RET 的统一入口：看到 `whispr-start' 就走 `whispr-meeting-play-at-point'，
否则保留 org 的换行行为，用户不会因为“回放”而失去正常编辑手感。"
  (interactive)
  (if (whispr-meeting-segment-at (line-beginning-position))
      (whispr-meeting-play-at-point)
    (org-return)))

;;;; ------------------------------ 从缓冲区读回结构 ------------------------------

(defun whispr-meeting--header-value (name &optional buffer)
  "读出 BUFFER 头部的 `#+NAME:' 值；不存在或为空时返回 nil。

只在第一个顶层标题之前查找，避免正文里恰好出现的 `#+TITLE:' 文字
被当成元信息。"
  (with-current-buffer (or buffer (current-buffer))
    (save-excursion
      (goto-char (point-min))
      (let ((case-fold-search t)
            (limit (if (re-search-forward "^\\* " nil t)
                       (line-beginning-position)
                     (point-max))))
        (goto-char (point-min))
        (when (re-search-forward
               (concat "^" (regexp-quote (concat "#+" name ":"))
                       "[ \t]*\\(.*?\\)[ \t]*$")
               limit t)
          (let ((value (string-trim (match-string-no-properties 1))))
            (unless (string-empty-p value) value)))))))

(defun whispr-meeting--section (heading)
  "返回当前缓冲区里 HEADING 标题下方的正文区间 (BEG . END)；没有该标题返回 nil。

END 停在下一个顶层标题（`* ' 开头）之前；`** ' 子标题不算顶层。"
  (save-excursion
    (goto-char (point-min))
    (when (re-search-forward (concat "^" (regexp-quote heading) "[ \t]*$") nil t)
      (let ((beg (min (point-max) (1+ (line-end-position)))))
        (goto-char beg)
        (cons beg (if (re-search-forward "^\\* " nil t)
                      (line-beginning-position)
                    (point-max)))))))

(defconst whispr-meeting--segment-regexp
  "^- \\[\\([0-9]+\\):\\([0-9]+\\):\\([0-9]+\\)\\]\\(?: \\[\\([^]]+\\)\\]\\)? \\(.*\\)$"
  "从 `- [HH:MM:SS] [我] 文本' 行里取出时分秒、说话人与正文。")

(defun whispr-meeting--speaker-from-label (label)
  "把显示标签（我 / 对方）翻回核心的 speaker 值；未知标签原样返回。

导出、入库、还原三者要能来回走，所以不能只存中文标签。"
  (cond
   ((or (null label) (string-empty-p label)) nil)
   ((string= label "我") "me")
   ((string= label "对方") "system")
   (t label)))

(defun whispr-meeting--parse-segments (beg end)
  "解析 [BEG, END) 里的转写行，返回段落 plist 列表。

时间优先用文字上的 `whispr-start' / `whispr-end' 属性（精确到小数秒），
没有属性时才从 `HH:MM:SS' 标签反推（历史数据 / 手工编辑过的行）。

段落序号优先保留文字上的 `whispr-seq-id' 属性 —— 核心的 final `:id'
从 0 起且会在噪声/幻觉被丢弃时跳号，缓冲区与 SQLite 必须使用同一序号，
否则微批纠错回写会错位。属性缺失、非法或与前面的段落重复时，再分配一个
不与任何已保留序号冲突的正整数。"
  (let ((raw nil))
    (save-excursion
      (goto-char beg)
      (let ((case-fold-search nil))
        (while (and (< (point) end) (not (eobp)))
          (let ((line-beg (point)))
            (when (looking-at whispr-meeting--segment-regexp)
              (let* ((h (string-to-number (match-string 1)))
                     (m (string-to-number (match-string 2)))
                     (s (string-to-number (match-string 3)))
                     (label (match-string 4))
                     (prop-start (get-text-property line-beg 'whispr-start))
                     (prop-end (get-text-property line-beg 'whispr-end))
                     (prop-speaker (get-text-property line-beg 'whispr-speaker))
                     (prop-seq (get-text-property line-beg 'whispr-seq-id))
                     (text (string-trim
                            (replace-regexp-in-string
                             "[ \t\n\r]+" " "
                             (substring-no-properties (match-string 5))))))
                (unless (string-empty-p text)
                  (push (list (and (integerp prop-seq)
                                   (>= prop-seq 0)
                                   prop-seq)
                              (list :start (if (numberp prop-start)
                                               (float prop-start)
                                             (float (+ (* h 3600) (* m 60) s)))
                                    :end (and (numberp prop-end) (float prop-end))
                                    :speaker (or (and (stringp prop-speaker)
                                                      prop-speaker)
                                                 (whispr-meeting--speaker-from-label
                                                  label))
                                    :text text))
                        raw)))))
          (forward-line 1))))
    (let* ((raw (nreverse raw))
           (reserved (make-hash-table :test #'eql))
           (used (make-hash-table :test #'eql))
           (fallback 0)
           (segments nil))
      ;; 先登记所有合法显式序号，保证自动分配的兜底序号不会抢占它们。
      (dolist (entry raw)
        (when (car entry)
          (puthash (car entry) t reserved)))
      (dolist (entry raw)
        (let* ((requested (car entry))
               (seq (if (and requested (not (gethash requested used)))
                        requested
                      (progn
                        (while (or (gethash (1+ fallback) used)
                                   (gethash (1+ fallback) reserved))
                          (setq fallback (1+ fallback)))
                        (setq fallback (1+ fallback))))))
          (puthash seq t used)
          (push (append (list :seq-id seq) (cadr entry)) segments)))
      (nreverse segments))))

(defun whispr-meeting--summary-kind (label)
  "把 `** 会议纪要' 这类小标题翻成类型符号；不认识的标题返回 nil。"
  (car (rassoc label whispr-meeting-summary-labels)))

(defun whispr-meeting--parse-summaries (beg end)
  "解析 [BEG, END) 里的 AI 纪要小标题，返回有序的 ((KIND . TEXT) ...)。

没有小标题时整段算 `meeting'（兼容用户手写的纪要）。"
  (let ((result nil)
        (kind 'meeting)
        (lines nil))
    (cl-flet ((flush ()
                     (let ((text (string-trim
                                  (mapconcat #'identity (nreverse lines) "\n"))))
                       (unless (string-empty-p text)
                         (setq result (append result (list (cons kind text))))))
                     (setq lines nil)))
      (save-excursion
        (goto-char beg)
        (while (and (< (point) end) (not (eobp)))
          (let* ((line (buffer-substring-no-properties (line-beginning-position)
                                                       (line-end-position)))
                 (label (when (string-match "^\\*\\*[ \t]+\\(.+\\)[ \t]*$" line)
                          (string-trim (match-string 1 line))))
                 (found (and label (whispr-meeting--summary-kind label))))
            (if found
                (progn (flush) (setq kind found))
              (push line lines)))
          (forward-line 1))
        (flush)))
    ;; 按固定顺序（会议纪要 / 要点速览 / 口语润色）排好，导出时不必再排。
    (delq nil (mapcar (lambda (kind)
                        (when-let* ((pair (assoc kind result)))
                          (cons kind (cdr pair))))
                      (mapcar #'car whispr-meeting-summary-labels)))))

(defun whispr-meeting-buffer-session (&optional buffer)
  "把 BUFFER（默认当前）解析成 `whispr-storage' 的规范会话 plist。

返回：

  (:title :engine :language :audio-path :created-at :duration
   :segments ((:seq-id :start :end :speaker :text) ...)
   :summaries ((KIND . TEXT) ...))

实时会议缓冲区、从 SQLite 还原的缓冲区、离线转写缓冲区都适用。"
  (with-current-buffer (or buffer (current-buffer))
    (save-excursion
      (let* ((title (or (whispr-meeting--header-value "TITLE") (buffer-name)))
             (engine (whispr-meeting--header-value "ENGINE"))
             (audio (whispr-meeting--header-value "AUDIO"))
             (created (whispr-meeting--header-value "DATE"))
             (body (whispr-meeting--section whispr-meeting--transcript-heading))
             (summary (whispr-meeting--section whispr-meeting--summary-heading))
             (segments (if body
                           (whispr-meeting--parse-segments (car body) (cdr body))
                         nil))
             (summaries (if summary
                            (whispr-meeting--parse-summaries (car summary) (cdr summary))
                          nil))
             (last-seg (car (last segments))))
        (list :title title
              :engine engine
              :language (whispr-meeting--header-value "LANGUAGE")
              :audio-path audio
              :created-at created
              :duration (float (or (and last-seg (plist-get last-seg :end))
                                   (and last-seg (plist-get last-seg :start))
                                   0.0))
              :segments segments
              :summaries summaries)))))

(defun whispr-meeting-session-summaries (session)
  "取出 SESSION 里非空的纪要，保持 `whispr-meeting-summary-labels' 的顺序。"
  (delq nil
        (mapcar (lambda (kind)
                  (let ((text (cdr (assoc kind (plist-get session :summaries)))))
                    (when (and (stringp text) (not (string-empty-p (string-trim text))))
                      (cons kind (string-trim text)))))
                (mapcar #'car whispr-meeting-summary-labels))))

;;;; ------------------------------ 多格式导出 ------------------------------

(defun whispr-meeting--summary-label (kind)
  "纪要类型 KIND 的中文小标题。"
  (or (cdr (assq kind whispr-meeting-summary-labels))
      (format "%s" kind)))

(defun whispr-meeting-normalize-format (format)
  "把 FORMAT（符号或字符串）规范成 `whispr-meeting-export-formats' 之一。

不支持的格式返回 nil，由调用方报错 —— 不静默降级成 org。"
  (let* ((name (cond ((symbolp format) (symbol-name format))
                     ((stringp format) (string-trim format))
                     (t "")))
         (sym (and (not (string-empty-p name)) (intern (downcase name)))))
    (and (memq sym whispr-meeting-export-formats) sym)))

(defun whispr-meeting-format-timestamp-ms (seconds)
  "把秒数 SECONDS 格式化成 SRT 时间戳 `HH:MM:SS,mmm'。"
  (let* ((total (max 0 (round (* 1000.0 (float (or seconds 0))))))
         (ms (% total 1000))
         (secs (/ total 1000)))
    (format "%02d:%02d:%02d,%03d"
            (/ secs 3600)
            (/ (% secs 3600) 60)
            (% secs 60)
            ms)))

(defun whispr-meeting--segment-text (segment)
  "段落正文（去掉多余换行，导出成单行）。"
  (let ((text (or (plist-get segment :text) "")))
    (string-trim (replace-regexp-in-string "[ \t\n\r]+" " " text))))

(defun whispr-meeting--segment-label (segment)
  "段落的说话人显示标签（我 / 对方）；没有则 nil。"
  (whispr-buffer-speaker-label (plist-get segment :speaker)))

(defun whispr-meeting--segment-time (segment)
  "段落的 `HH:MM:SS' 时间标签。"
  (whispr-buffer-format-timestamp (plist-get segment :start)))

(defun whispr-meeting--segment-end (segment)
  "段落结束秒数，保证严格大于开始秒数（SRT 要求）。"
  (let ((start (float (or (plist-get segment :start) 0)))
        (end (plist-get segment :end)))
    (if (and (numberp end) (> end start))
        (float end)
      (+ start 2.0))))

(defun whispr-meeting--render-org-segment (segment)
  "单段转写的 org 行：`- [HH:MM:SS] [我] 文本'。"
  (let ((label (whispr-meeting--segment-label segment)))
    (format "- [%s]%s %s\n"
            (whispr-meeting--segment-time segment)
            (if label (format " [%s]" label) "")
            (whispr-meeting--segment-text segment))))

(defun whispr-meeting--render-summaries (session &optional style)
  "渲染 SESSION 的 AI 纪要；STYLE 为 `org' / `md' / 其他（纯文本）。"
  (mapconcat (lambda (pair)
               (let ((label (whispr-meeting--summary-label (car pair)))
                     (text (cdr pair)))
                 (pcase style
                   ('org (format "\n** %s\n\n%s\n" label text))
                   ('md (format "### %s\n\n%s\n\n" label text))
                   (_ (format "\n【%s】\n%s\n" label text)))))
             (whispr-meeting-session-summaries session)
             ""))

(defun whispr-meeting--render-org (session)
  "Org 导出：标题 / 元信息 + 转写正文 + AI 纪要，与会议缓冲区同构。"
  (concat
   (format "#+TITLE: %s\n" (or (plist-get session :title) ""))
   (format "#+DATE: %s\n" (or (plist-get session :created-at) ""))
   (format "#+ENGINE: %s\n" (or (plist-get session :engine) ""))
   (format "#+AUDIO: %s\n" (or (plist-get session :audio-path) ""))
   "\n"
   whispr-meeting--transcript-heading "\n"
   (mapconcat #'whispr-meeting--render-org-segment
              (plist-get session :segments) "")
   whispr-meeting--summary-heading "\n"
   (whispr-meeting--render-summaries session 'org)))

(defun whispr-meeting--render-md (session)
  "Markdown 导出。"
  (let* ((segments (plist-get session :segments))
         (body (mapconcat (lambda (segment)
                            (let ((label (whispr-meeting--segment-label segment)))
                              (format "- **[%s]%s**：%s\n"
                                      (whispr-meeting--segment-time segment)
                                      (if label (format " %s" label) "")
                                      (whispr-meeting--segment-text segment))))
                          segments ""))
         (summaries (whispr-meeting--render-summaries session 'md)))
    (concat
     (format "# %s\n\n" (or (plist-get session :title) ""))
     (format "- 日期：%s\n" (or (plist-get session :created-at) ""))
     (format "- 引擎：%s\n" (or (plist-get session :engine) ""))
     (format "- 原声：%s\n\n" (or (plist-get session :audio-path) ""))
     "## 转写正文\n\n"
     (if (string-empty-p body) "" (concat body "\n"))
     "## AI 会议纪要\n"
     (if (string-empty-p summaries) "" (concat "\n" summaries)))))

(defun whispr-meeting--render-txt (session)
  "纯文本导出。"
  (let* ((segments (plist-get session :segments))
         (body (mapconcat (lambda (segment)
                            (let ((label (whispr-meeting--segment-label segment)))
                              (format "[%s]%s%s\n"
                                      (whispr-meeting--segment-time segment)
                                      (if label (format " %s：" label) " ")
                                      (whispr-meeting--segment-text segment))))
                          segments ""))
         (summaries (whispr-meeting--render-summaries session 'txt)))
    (concat
     (format "%s\n" (or (plist-get session :title) ""))
     (format "%s\n\n" (or (plist-get session :created-at) ""))
     "== 转写正文 ==\n"
     body
     (if (string-empty-p body) "" "\n")
     "== AI 会议纪要 ==\n"
     (if (string-empty-p summaries) "" (concat summaries "\n")))))

(defun whispr-meeting--render-srt (session)
  "SRT 字幕导出：序号 + `HH:MM:SS,mmm --> HH:MM:SS,mmm' + 文本。"
  (let ((segments (plist-get session :segments))
        (index 0)
        (blocks nil))
    (dolist (segment segments)
      (setq index (1+ index))
      (let* ((label (whispr-meeting--segment-label segment))
             (text (whispr-meeting--segment-text segment))
             (line (if label (format "%s：%s" label text) text)))
        (push (format "%d\n%s --> %s\n%s\n\n"
                      index
                      (whispr-meeting-format-timestamp-ms (plist-get segment :start))
                      (whispr-meeting-format-timestamp-ms (whispr-meeting--segment-end segment))
                      line)
              blocks)))
    (mapconcat #'identity (nreverse blocks) "")))

(defun whispr-meeting-render (session format)
  "把规范会话 SESSION 渲染成 FORMAT（`org' / `md' / `txt' / `srt'）字符串。

输出统一以单个换行结尾；没有内容时返回空串。"
  (let ((text (pcase (whispr-meeting-normalize-format format)
                ('org (whispr-meeting--render-org session))
                ('md (whispr-meeting--render-md session))
                ('txt (whispr-meeting--render-txt session))
                ('srt (whispr-meeting--render-srt session))
                (_ (user-error "whispr：不支持的导出格式 %S（可选 org / md / txt / srt）"
                               format)))))
    (if (string-empty-p text) text (concat (string-trim-right text) "\n"))))

(provide 'whispr-meeting)
;;; whispr-meeting.el ends here
