;;; whispr-meeting.el --- 会议转写缓冲区（v1）  -*- lexical-binding: t; -*-

;;; Commentary:

;; 会议模式是「独立缓冲区 + 固定插入锚点」的组合：
;;
;;   *Whispr: 12-15 22:41*
;;   #+TITLE:  会议 12-15 22:41
;;   #+ENGINE: sensevoice
;;   #+AUDIO:  ~/.whispr/recordings/2026-12-15-224132.wav
;;   * 转写正文
;;   <—— 插入锚点永远停在这里：新内容写在锚点处，锚点随后向后推进
;;   * AI 会议纪要
;;
;; 锚点用 `whispr-buffer' 的 partial marker 对实现，V1 的目标是「文字一定
;; 落在 `* 转写正文' 下、`* AI 会议纪要' 上」，同时把 M2 的回放钩子
;; （RET / C-c C-p / C-c C-s / C-c C-m）先接好键位。
;;
;; 本文件不启动采集、不连 IPC —— 那些是 `whispr.el' 的事，避免循环依赖。

;;; Code:

(require 'org)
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

(defcustom whispr-meeting-audio nil
  "会议原声 WAV 的路径；nil 表示 `#+AUDIO:' 留空（M2 起填写）。

由 `whispr.el' 在启动会议时传入，这里只负责写进元信息头。"
  :type '(choice (const :tag "不保存" nil) file)
  :group 'whispr-meeting)

(defcustom whispr-meeting-title-format "会议 %s"
  "`#+TITLE:' 的格式，%s 会被替换成 `MM-DD HH:MM'。"
  :type 'string
  :group 'whispr-meeting)

(defvar whispr-meeting-playback-function nil
  "在转写段落按 RET 时调用的原声回放函数。

M1 预留接口；M2 由音频层设置。函数收到三个参数：(AUDIO START END)，
其中 START / END 是从原声文件开头的秒数。")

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
    (define-key map (kbd "RET") 'whispr-meeting-return)
    map)
  "`whispr-meeting-mode' 的按键映射。

C-c C-p 暂停/继续、C-c C-s 停止、C-c C-m 静音切换、RET 回放（M2）。")

(declare-function whispr-pause-or-resume "whispr" ())
(declare-function whispr-stop "whispr" ())
(declare-function whispr-toggle-mute "whispr" ())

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
            (buffer-undo-list t))
        (whispr-meeting-mode)
        (setq-local whispr--audio-path audio)
        (let ((anchor (whispr-meeting--insert-header
                       (or engine whispr-meeting-engine)
                       (or audio whispr-meeting-audio))))
          ;; 锚点 = 正文标题换行之后、纪要标题之前
          (whispr-buffer-setup anchor)))
      (goto-char (point-min))
      (setq whispr-meeting--buffer buffer))
    buffer))

;;;; ------------------------------ 回放钩子 ------------------------------

(defun whispr-meeting-segment-at (pos)
  "返回 POS 所在转写段落的 (AUDIO START END)；不是转写段落则返回 nil。"
  (let ((start (get-text-property pos 'whispr-start))
        (end (get-text-property pos 'whispr-end))
        (audio (get-text-property pos 'whispr-audio)))
    (when (numberp start)
      (list audio start end))))

;;;###autoload
(defun whispr-meeting-return ()
  "在转写段落上回放该句原声；普通段落仍然执行 `org-return'。

M1 只把钩子接好：`whispr-meeting-playback-function' 为 nil 时给出一条
提示（并显示本句的起止秒数），M2 由音频层设置该函数。"
  (interactive)
  (let ((segment (whispr-meeting-segment-at (line-beginning-position))))
    (cond
     ((null segment) (org-return))
     (whispr-meeting-playback-function
      (apply whispr-meeting-playback-function segment))
     (t
      (message "whispr：这句在 %.1f–%.1f 秒；原声回放将在 M2 提供"
               (nth 1 segment) (or (nth 2 segment) (nth 1 segment)))))))

(provide 'whispr-meeting)
;;; whispr-meeting.el ends here
