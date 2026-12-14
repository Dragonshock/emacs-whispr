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
(require 'subr-x)
(require 'whispr-buffer)

(defgroup whispr-meeting nil
  "会议实时转写缓冲区。"
  :group 'whispr
  :prefix "whispr-meeting-")

(defcustom whispr-meeting-engine "sensevoice"
  "会议模式默认使用的 ASR 引擎。"
  :type '(choice (const :tag "SenseVoice" "sensevoice")
                 (const :tag "Whisper" "whisper"))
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

(defvar whispr-meeting-mode-map
  (let ((map (make-sparse-keymap)))
    (set-keymap-parent map org-mode-map)
    (define-key map (kbd "C-c C-p") 'whispr-pause-or-resume)
    (define-key map (kbd "C-c C-s") 'whispr-stop)
    (define-key map (kbd "C-c C-m") 'whispr-toggle-mute)
    (define-key map (kbd "C-c C-y") 'whispr-toggle-system-audio-mute)
    (define-key map (kbd "C-c C-o") 'whispr-meeting-play-at-point)
    (define-key map (kbd "RET") 'whispr-meeting-return)
    map)
  "`whispr-meeting-mode' 的按键映射。

C-c C-p 暂停/继续、C-c C-s 停止、C-c C-m 麦克风静音、C-c C-y 电脑系统
音频静音、RET / C-c C-o 回放光标所在句的原声（再按一次停止）。")

(declare-function whispr-pause-or-resume "whispr" ())
(declare-function whispr-stop "whispr" ())
(declare-function whispr-toggle-mute "whispr" ())
(declare-function whispr-toggle-system-audio-mute "whispr" ())

;;;###autoload
(define-derived-mode whispr-meeting-mode org-mode "Whispr-MTG"
  "会议实时转写主模式（派生自 `org-mode'）。

保留 org 的折叠、导出与属性能力，只是额外维护一个固定在
`* 转写正文' 下方的写入锚点，并把几个快捷键接到转写控制上。"
  (setq-local whispr--final-format 'meeting)
  (setq-local truncate-lines nil)
  (when (boundp 'org-hide-emphasis-markers)
    (setq-local org-hide-emphasis-markers nil)))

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

(defun whispr-meeting--insert-header (engine audio)
  "插入会议缓冲区头；返回插入锚点的位置。

ENGINE 与 AUDIO 写进 `#+ENGINE:' / `#+AUDIO:'。锚点落在
`* 转写正文' 换行之后、`* AI 会议纪要' 之前。"
  (let ((stamp (whispr-meeting--timestamp)))
    (insert (format "#+TITLE: %s\n" (format whispr-meeting-title-format stamp)))
    (insert (format "#+ENGINE: %s\n" (or engine whispr-meeting-engine)))
    (insert (format "#+AUDIO: %s\n" (or audio "")))
    (insert (format "#+DATE: %s\n" (whispr-meeting--iso-timestamp)))
    (insert "\n")
    (insert (concat whispr-meeting--transcript-heading "\n"))
    (let ((anchor (point)))
      (insert (concat whispr-meeting--summary-heading "\n\n"))
      anchor)))

;;;###autoload
(defun whispr-meeting-create (&optional engine audio)
  "创建并返回会议转写缓冲区（不启动采集）。

缓冲区名为 `*Whispr: MM-DD HH:MM*'，自带 `#+TITLE:' / `#+ENGINE:' /
`#+AUDIO:' / `#+DATE:' 元信息头、`* 转写正文' 与 `* AI 会议纪要'。
插入锚点固定在正文标题下方：后续 partial / final 都从那里开始写，
写多少都不会越过 `* AI 会议纪要'。"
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
                       audio)))
          ;; 锚点 = 正文标题换行之后、纪要标题之前
          (whispr-buffer-setup anchor)))
      (goto-char (point-min))
      (setq whispr-meeting--buffer buffer))
    buffer))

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

(provide 'whispr-meeting)
;;; whispr-meeting.el ends here
