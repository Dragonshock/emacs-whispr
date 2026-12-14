;;; whispr.el --- emacs-whispr 入口与实机诊断  -*- lexical-binding: t; -*-

;;; Commentary:

;; M0-B 阶段本文件只提供 `M-x whispr-doctor` —— 实机验收入口。
;; 它会（按需）拉起 WhisperCore.app，然后把 Emacs 能力、Helper 状态、
;; TCC 权限与真实 CoreAudio 输入设备（UID + 名称 + 传输类型）摆出来。
;;
;; 听写（whispr-dictate）与会议（whispr-meeting）在 M1 起加入本文件。

;;; Code:

(require 'whispr-ipc)
(require 'subr-x)

;;; ============================== 环境探测 ==============================

(defun whispr-doctor--json-capable-p ()
  "Emacs 内置 JSON 解析（Emacs 27+ 的 json-parse-string）是否可用。"
  (and (fboundp 'json-parse-string)
       (condition-case nil
           (progn (json-parse-string "{\"probe\":1}") t)
         (error nil))))

(defun whispr-doctor--sqlite-capable-p ()
  "内置 sqlite3 模块（M3 的历史库用）是否可用。"
  (and (fboundp 'sqlite-available-p)
       (ignore-errors (sqlite-available-p))))

(defun whispr-doctor--unix-socket-capable-p ()
  "`make-network-process :family \\='local` 是否真的能建 Unix Socket。

不靠 featurep 猜：在临时目录里实际 bind 一个 listener 再删掉。"
  (let ((path (make-temp-name (expand-file-name "whispr-probe-"
                                                temporary-file-directory))))
    (unwind-protect
        (condition-case nil
            (let ((proc (make-network-process :name "whispr-socket-probe"
                                              :family 'local
                                              :service path
                                              :server t
                                              :noquery t)))
              (delete-process proc)
              t)
          (error nil))
      (ignore-errors (delete-file path)))))

;;; ============================== Helper 会话 ==============================

(defun whispr-doctor--helper-status ()
  "尝试连接 Helper，成功返回 (MODE . HELLO-PLIST)，失败返回 (nil . 原因)。

优先 socket（正常使用路径）；没有安装/没有 GUI 会话时退回 `--stdio`
子进程，让 `emacs --batch` 也能把设备列出来。"
  (let ((errors nil)
        (result nil))
    (catch 'done
      (dolist (mode '(socket stdio))
        (if (and (eq mode 'socket)
                 noninteractive
                 (not (whispr-ipc-helper-running-p)))
            ;; batch 里没有 GUI 会话，open 拉起的 app 也没有地方
            ;; 弹 TCC 权限框：直接退回 stdio，别让用户干等超时。
            (push "socket: batch 模式下不自动拉起 Helper（当前未监听）"
                  errors)
          (condition-case err
              (progn
                (whispr-ipc-connect mode)
                (setq result (cons mode (whispr-ipc-call "hello")))
                (throw 'done result))
            (error
             (push (format "%s: %s" mode (error-message-string err))
                   errors)
             (ignore-errors (whispr-ipc-disconnect)))))))
    (or result
        (cons nil (mapconcat #'identity (nreverse errors) "；")))))

(defun whispr-doctor--device-section (devices)
  "把 `list_devices` 返回的设备列表渲染成只读报告片段。"
  (if (null devices)
      "麦克风输入设备（0 个）\n  没有发现任何 CoreAudio 输入设备。\n"
    (concat
     (format "麦克风输入设备（%d 个，* = 系统默认）\n" (length devices))
     (mapconcat
      (lambda (dev)
        (let* ((default (plist-get dev :is_default))
               (virtual (plist-get dev :is_virtual))
               (alive (plist-get dev :is_alive))
               (tags (delq nil
                           (list (and default "默认")
                                 (if virtual "虚拟" "物理")
                                 (unless alive "离线")))))
          (format "  %s %s%s\n       UID      : %s\n       传输     : %s\n       原生格式 : %d Hz / %d 声道\n"
                  (if default "*" "-")
                  (or (plist-get dev :name) "(未命名)")
                  (if tags (format "  [%s]" (string-join tags " / ")) "")
                  (or (plist-get dev :uid) "")
                  (or (plist-get dev :transport) "unknown")
                  (or (plist-get dev :sample_rate) 0)
                  (or (plist-get dev :channels) 0))))
      devices ""))))

;;; ============================== 报告 ==============================

(defun whispr-doctor--report ()
  "采集并返回完整的诊断报告字符串（不打印）。"
  (let* ((app-path (whispr-ipc--expand whispr-helper-app-path))
         (app-exe (whispr-ipc--app-executable))
         (session (whispr-doctor--helper-status))
         (transport (car session))
         (hello (cdr session))
         (devices nil)
         (device-error nil))
    (when (and transport (equal (plist-get hello :ev) "hello"))
      (let ((reply (whispr-ipc-call "list_devices")))
        (if (equal (plist-get reply :ev) "devices")
            (setq devices (plist-get reply :devices))
          (setq device-error (or (plist-get reply :message)
                                 (plist-get reply :code))))))

    (with-temp-buffer
      (insert (format "emacs-whispr doctor\n%s\n\n" (make-string 64 ?=)))

      (insert "Emacs 能力\n")
      (insert (format "  %-18s: %s\n" "版本" emacs-version))
      (insert (format "  %-18s: %s (%s)\n" "平台"
                      system-configuration system-type))
      (insert (format "  %-18s: %s\n" "运行方式"
                      (cond (noninteractive "batch（非交互）")
                            ((daemonp) "daemon")
                            ((display-graphic-p) "GUI")
                            (t "终端"))))
      (insert (format "  %-18s: %s\n" "json-parse-string"
                      (if (whispr-doctor--json-capable-p) "可用" "不可用")))
      (insert (format "  %-18s: %s\n" "sqlite3"
                      (if (whispr-doctor--sqlite-capable-p) "可用" "不可用")))
      (insert (format "  %-18s: %s\n" "Unix Socket"
                      (if (whispr-doctor--unix-socket-capable-p) "可用" "不可用")))
      (insert "\n")

      (insert "Helper\n")
      (insert (format "  %-18s: %s%s\n" "app bundle" app-path
                      (if (file-directory-p app-path) "" "（缺失）")))
      (insert (format "  %-18s: %s%s\n" "可执行文件" app-exe
                      (if (file-executable-p app-exe) "" "（缺失）")))
      (insert (format "  %-18s: %s（%s）\n" "socket"
                      (whispr-ipc--expand whispr-socket-path)
                      (cond ((whispr-ipc-helper-running-p) "监听中")
                            ((file-exists-p (whispr-ipc--expand whispr-socket-path))
                             "文件存在但连不上")
                            (t "未创建"))))
      (insert (format "  %-18s: %s\n" "连接方式"
                      (if transport
                          (if (eq transport 'socket) "socket" "stdio（回退）")
                        "未连接")))
      (if (null transport)
          (insert (format "  %-18s: %s\n" "错误" hello))
        (insert (format "  %-18s: %s / proto %s\n" "version"
                        (or (plist-get hello :version) "?")
                        (or (plist-get hello :proto) "?")))
        (insert (format "  %-18s: %s\n" "engines"
                        (string-join (or (plist-get hello :engines) nil) ", ")))
        (let ((permissions (plist-get hello :permissions)))
          (insert (format "  %-18s: %s\n" "麦克风权限"
                          (or (plist-get permissions :mic) "unknown")))
          (insert (format "  %-18s: %s\n" "系统音频权限"
                          (or (plist-get permissions :system) "unknown")))))
      (insert "\n")

      (if device-error
          (insert (format "麦克风输入设备\n  查询失败：%s\n\n" device-error))
        (insert (whispr-doctor--device-section devices))
        (insert "\n"))

      ;; 只在真的需要用户动手时才给提示
      (let ((permissions (and transport (plist-get hello :permissions))))
        (when (or (null transport)
                  (not (equal (plist-get permissions :mic) "authorized")))
          (insert "提示\n")
          (unless transport
            (insert "  Helper 未连上：先运行 scripts/install-helper.sh，")
            (insert "再在 GUI 会话里执行本命令。\n"))
          (when (and transport
                     (not (equal (plist-get permissions :mic) "authorized")))
            (insert "  麦克风未授权：到「系统设置 > 隐私与安全性 > 麦克风」")
            (insert "勾选 WhisperCore。\n"))
          (when (and noninteractive transport
                     (eq transport 'stdio))
            (insert "  当前为 --stdio 回退：TCC 权限属于终端进程，")
            (insert "真实授权状态请用 GUI Emacs 连 socket 查看。\n"))))

      (buffer-string))))

;;;###autoload
(defun whispr-doctor ()
  "诊断 emacs-whispr 运行环境。

展示 Emacs 能力、Helper 状态、麦克风/系统音频权限，以及全部 CoreAudio
输入设备的 UID、名称、传输类型与原生格式。

交互调用打开只读缓冲 `*whispr-doctor*`；`emacs --batch` 下直接输出到
stdout，方便脚本化验收。"
  (interactive)
  (let ((report (unwind-protect
                    (whispr-doctor--report)
                  (when (whispr-ipc-connected-p)
                    (whispr-ipc-disconnect)))))
    (if noninteractive
        (princ report)
      (let ((buffer (get-buffer-create "*whispr-doctor*")))
        (with-current-buffer buffer
          (let ((inhibit-read-only t))
            (erase-buffer)
            (insert report)
            (goto-char (point-min))
            (special-mode)))
        (pop-to-buffer buffer)
        (message "whispr-doctor：按 q 关闭")))))

(provide 'whispr)
;;; whispr.el ends here
