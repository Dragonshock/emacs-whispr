;;; whispr-storage.el --- 本地历史库（Emacs 内置 sqlite3 + FTS5）  -*- lexical-binding: t; -*-

;;; Commentary:

;; M4-A：把每场会议落到本地 SQLite，重启 Emacs 也能全文找回并回听原声。
;;
;; 零外部依赖：只用 Emacs 29+ 编译时启用的原生 `sqlite3' 模块
;; （`sqlite-open' / `sqlite-execute' / `sqlite-select'），不拉起进程、
;; 不要 Python、不要 sqlite3 CLI。
;;
;;   (whispr-storage-create-session "会议 12-15" :engine "sensevoice")
;;   (whispr-storage-append-segment id "第一句。" :start 0.0 :end 3.2
;;                                  :speaker "me" :seq-id 1)
;;   (whispr-storage-search "重构方案")
;;   (whispr-storage-list-sessions)
;;   (whispr-storage-get-session id)
;;   (whispr-storage-delete-session id)
;;
;; 数据库默认在 `~/.whispr/whispr.db'，打开即启用 `journal_mode=WAL'
;; （崩溃安全、读写不互相阻塞）与 `foreign_keys=ON'（删会话自动级联删段落）。
;;
;; 表结构：
;;
;;   sessions (id, title, engine, language, audio_path, created_at,
;;             updated_at, duration_seconds, summary_meeting,
;;             summary_brief, summary_polish)
;;   segments (id, session_id, seq_id, start_seconds, end_seconds,
;;             speaker, text)
;;   segments_fts  : FTS5 虚拟表，rowid == segments.id
;;
;; `segments_fts' 优先用 `trigram' 分词器：中文没有空格，unicode61 会把
;; 一整句当成一个 token，只有 trigram 才能做子串检索。trigram 至少要 3 个
;; 字符才匹配，所以短查询（1–2 个汉字）以及 FTS5 不可用的环境一律走
;; `LIKE ... ESCAPE' 兜底 —— 功能优先，不因分词器差异丢搜索结果。
;;
;; 交互入口（都在会议模式里绑定了快捷键）：
;;
;;   M-x whispr-history  列出历史会议（RET 打开、e 导出、d 删除、s 搜索）
;;   M-x whispr-search   全文检索，RET 跳回命中的那一句并可直接 RET 回听原声
;;
;; 打开历史会话时段落文字带着 `whispr-start' / `whispr-end' /
;; `whispr-speaker' / `whispr-audio' 属性还原进 `whispr-meeting-mode'
;; 缓冲区，所以「回车回听原声」在历史记录里和实时会议里完全一样。

;;; Code:

(require 'cl-lib)
(require 'subr-x)
(require 'tabulated-list)
(require 'whispr-buffer)
(require 'whispr-meeting)

(require 'sqlite nil t)

(defgroup whispr-storage nil
  "会议历史库：SQLite + FTS5 的落盘、检索与还原。"
  :group 'whispr
  :prefix "whispr-storage-")

;;;; ============================== 可调参数 ==============================

(defcustom whispr-db-path (expand-file-name "~/.whispr/whispr.db")
  "会议历史数据库路径。

目录不存在时自动创建。同一时间只使用一个数据库：改这个值之后下一次
调用会自动关掉旧连接、打开新路径。"
  :type 'file
  :group 'whispr-storage)

(defcustom whispr-history-limit 200
  "`M-x whispr-history' 最多列出多少场会话（按最近更新排序）。"
  :type 'integer
  :group 'whispr-storage)

(defcustom whispr-search-limit 100
  "`M-x whispr-search' 默认最多返回多少条命中片段。"
  :type 'integer
  :group 'whispr-storage)

;;;; ============================== 连接与表结构 ==============================

(defconst whispr-storage--schema-version 1
  "数据库结构版本（写在 `PRAGMA user_version' 里，供将来迁移使用）。")

(defconst whispr-storage--schema
  '("CREATE TABLE IF NOT EXISTS sessions (
       id INTEGER PRIMARY KEY AUTOINCREMENT,
       title TEXT NOT NULL DEFAULT '',
       engine TEXT,
       language TEXT,
       audio_path TEXT,
       created_at TEXT,
       updated_at TEXT,
       duration_seconds REAL NOT NULL DEFAULT 0,
       summary_meeting TEXT,
       summary_brief TEXT,
       summary_polish TEXT)"
    "CREATE TABLE IF NOT EXISTS segments (
       id INTEGER PRIMARY KEY AUTOINCREMENT,
       session_id INTEGER NOT NULL REFERENCES sessions(id) ON DELETE CASCADE,
       seq_id INTEGER NOT NULL,
       start_seconds REAL,
       end_seconds REAL,
       speaker TEXT,
       text TEXT NOT NULL DEFAULT '',
       UNIQUE (session_id, seq_id))"
    "CREATE INDEX IF NOT EXISTS segments_session_idx
       ON segments(session_id, seq_id)")
  "建库 SQL：会话表、段落表与段落索引。")

(defvar whispr-storage--db nil
  "当前打开的 SQLite 句柄；nil 表示还没打开。")

(defvar whispr-storage--db-file nil
  "`whispr-storage--db' 对应的展开后的文件路径。")

(defvar whispr-storage--fts nil
  "`segments_fts' 的分词模式：`trigram' / `unicode61' / nil（没有 FTS5）。")

(defvar-local whispr-storage--session-id nil
  "当前缓冲区对应的会话 id；nil 表示还没有入库。

由 `whispr-storage-ensure-session' / `whispr-storage-sync-buffer' 设置，
停止会议或生成纪要时据此更新同一行而不是每次插一条新会话。")

(defun whispr-storage-available-p ()
  "当前 Emacs 是否内置了可用的 sqlite3 模块。"
  (and (fboundp 'sqlite-available-p)
       (ignore-errors (sqlite-available-p))))

(defun whispr-storage--require-sqlite ()
  "没有 sqlite3 时给出可执行的中文提示。"
  (unless (whispr-storage-available-p)
    (user-error
     "whispr：当前 Emacs 没有内置 sqlite3（需要 Emacs 29+ 且编译时启用 --with-sqlite3）")))

(defun whispr-storage--now ()
  "写入数据库的时间戳（ISO 8601，含时区）。"
  (format-time-string "%Y-%m-%dT%H:%M:%S%z"))

(defun whispr-storage--db-alive-p (db)
  "DB 句柄是否还能用（被 `sqlite-close' 关掉后不能）。"
  (and db
       (condition-case nil
           (progn (sqlite-select db "SELECT 1") t)
         (error nil))))

(defun whispr-storage--init-fts (db)
  "建立（或识别）`segments_fts'，返回分词模式。

FTS5 本身不可用时返回 nil，所有检索退回 `LIKE' 兜底。"
  (cond
   ((sqlite-select db
                   "SELECT 1 FROM sqlite_master WHERE type='table' AND name='segments_fts'")
    (let ((sql (caar (sqlite-select
                      db "SELECT sql FROM sqlite_master WHERE name='segments_fts'"))))
      (if (and (stringp sql) (string-match-p "trigram" sql)) 'trigram 'unicode61)))
   ((condition-case nil
        (progn
          (sqlite-execute
           db "CREATE VIRTUAL TABLE segments_fts USING fts5(text, tokenize='trigram')")
          t)
      (error nil))
    'trigram)
   ((condition-case nil
        (progn (sqlite-execute db "CREATE VIRTUAL TABLE segments_fts USING fts5(text)")
               t)
      (error nil))
    'unicode61)
   (t nil)))

(defun whispr-storage--init (db)
  "打开后的一次性初始化：WAL、外键、表结构与 FTS。"
  (sqlite-execute db "PRAGMA journal_mode=WAL")
  (sqlite-execute db "PRAGMA foreign_keys=ON")
  (sqlite-execute db "PRAGMA synchronous=NORMAL")
  (dolist (sql whispr-storage--schema)
    (sqlite-execute db sql))
  (setq whispr-storage--fts (whispr-storage--init-fts db))
  (sqlite-execute db (format "PRAGMA user_version=%d" whispr-storage--schema-version))
  db)

(defun whispr-storage--checkpoint (db)
  "安全执行 `PRAGMA wal_checkpoint(TRUNCATE)'，忽略 busy 等错误。

WAL 在读写后可能膨胀到数 MB，定期截断可彻底防止 `whispr.db-wal' 常驻
占用磁盘。DB 不可用或 checkpoint busy 时静默忽略，绝不抛异常。"
  (when db
    (condition-case nil
        (sqlite-execute db "PRAGMA wal_checkpoint(TRUNCATE)")
      (error nil))))

(defun whispr-storage-close ()
  "关闭数据库连接（测试与切换 `whispr-db-path' 时用）。"
  (when whispr-storage--db
    (whispr-storage--checkpoint whispr-storage--db)
    (ignore-errors (sqlite-close whispr-storage--db)))
  (setq whispr-storage--db nil
        whispr-storage--db-file nil
        whispr-storage--fts nil))

(defun whispr-storage--db ()
  "返回当前数据库句柄，必要时打开并初始化。

路径来自 `whispr-db-path'；值一变就关掉旧连接重新打开。"
  (whispr-storage--require-sqlite)
  (let ((file (expand-file-name whispr-db-path)))
    (cond
     ((and whispr-storage--db
           (equal file whispr-storage--db-file)
           (whispr-storage--db-alive-p whispr-storage--db))
      whispr-storage--db)
     (t
      (whispr-storage-close)
      (let ((dir (file-name-directory file)))
        (when dir (make-directory dir t)))
      (let ((db (sqlite-open file)))
        (setq whispr-storage--db db
              whispr-storage--db-file file)
        (whispr-storage--init db))))))

(defun whispr-storage-pragma (name)
  "读取 PRAGMA NAME 的值（如 \"journal_mode\" / \"foreign_keys\"）。

仅供诊断与测试使用；返回第一个标量值。"
  (caar (sqlite-select (whispr-storage--db) (format "PRAGMA %s" name))))

;;;; ============================== FTS 同步 ==============================

(defun whispr-storage--fts-index (db segment-id text)
  "把 SEGMENT-ID 的 TEXT 写进 FTS 索引（没有 FTS5 时什么也不做）。"
  (when whispr-storage--fts
    (condition-case nil
        (if (sqlite-select db "SELECT rowid FROM segments_fts WHERE rowid = ?"
                           (list segment-id))
            (sqlite-execute db "UPDATE segments_fts SET text = ? WHERE rowid = ?"
                            (list (or text "") segment-id))
          (sqlite-execute db "INSERT INTO segments_fts (rowid, text) VALUES (?, ?)"
                          (list segment-id (or text ""))))
      (error nil))))

(defun whispr-storage--fts-delete (db segment-id)
  "从 FTS 索引里删掉 SEGMENT-ID。"
  (when whispr-storage--fts
    (condition-case nil
        (sqlite-execute db "DELETE FROM segments_fts WHERE rowid = ?"
                        (list segment-id))
      (error nil))))

;;;; ============================== 会话 CRUD ==============================

(defun whispr-storage--last-id (db)
  "上一条 INSERT 的 rowid。"
  (caar (sqlite-select db "SELECT last_insert_rowid()")))

(defun whispr-storage--session-exists-p (db session-id)
  "数据库里是否有 SESSION-ID。"
  (and (integerp session-id)
       (sqlite-select db "SELECT 1 FROM sessions WHERE id = ?" (list session-id))
       t))

(cl-defun whispr-storage-create-session
    (title &key engine language audio-path created-at duration)
  "新建一场会话，返回会话 id。

TITLE 是标题；ENGINE / LANGUAGE / AUDIO-PATH / CREATED-AT / DURATION
可选。CREATED-AT 默认当前时间，可用 `#+DATE:' 头覆盖。"
  (let* ((db (whispr-storage--db))
         (now (whispr-storage--now)))
    (sqlite-execute
     db
     (concat "INSERT INTO sessions"
             " (title, engine, language, audio_path, created_at, updated_at,"
             "  duration_seconds)"
             " VALUES (?, ?, ?, ?, ?, ?, ?)")
     (list (or title "")
           engine
           language
           audio-path
           (or created-at now)
           now
           (or duration 0.0)))
    (whispr-storage--last-id db)))

(defun whispr-storage--next-seq (db session-id)
  "SESSION-ID 下一个段落序号。"
  (let ((row (car (sqlite-select db
                                 "SELECT MAX(seq_id) FROM segments WHERE session_id = ?"
                                 (list session-id)))))
    (1+ (or (car row) 0))))

(defun whispr-storage--touch (db session-id duration)
  "更新会话的 `updated_at'（以及更长的 DURATION）。"
  (when (numberp duration)
    (sqlite-execute
     db
     "UPDATE sessions SET updated_at = ?, duration_seconds = MAX(duration_seconds, ?) WHERE id = ?"
     (list (whispr-storage--now) (float duration) session-id)))
  (unless (numberp duration)
    (sqlite-execute db "UPDATE sessions SET updated_at = ? WHERE id = ?"
                    (list (whispr-storage--now) session-id))))

(cl-defun whispr-storage-append-segment
    (session-id text &key seq-id start end speaker)
  "向 SESSION-ID 追加一段转写，返回段落 id。

TEXT 是正文；SEQ-ID 缺省自动递增（从 1 开始），START / END 是从音频
开头算起的秒数，SPEAKER 是核心上报的 `me' / `system' 等值。"
  (let* ((db (whispr-storage--db))
         (seq (or seq-id (whispr-storage--next-seq db session-id))))
    (sqlite-execute
     db
     (concat "INSERT INTO segments"
             " (session_id, seq_id, start_seconds, end_seconds, speaker, text)"
             " VALUES (?, ?, ?, ?, ?, ?)")
     (list session-id seq
           (and (numberp start) (float start))
           (and (numberp end) (float end))
           speaker
           (or text "")))
    (let ((id (whispr-storage--last-id db)))
      (whispr-storage--fts-index db id text)
      (whispr-storage--touch db session-id end)
      id)))

(cl-defun whispr-storage-update-segment
    (segment-id &key text start end speaker)
  "修改 SEGMENT-ID 的正文 / 时间 / 说话人，并同步 FTS 索引。

只更新传入的字段。返回 t（段落不存在时也返回 t，调用方无需分支）。"
  (let ((db (whispr-storage--db)))
    (when (stringp text)
      (sqlite-execute db "UPDATE segments SET text = ? WHERE id = ?"
                      (list text segment-id))
      (whispr-storage--fts-index db segment-id text))
    (when (numberp start)
      (sqlite-execute db "UPDATE segments SET start_seconds = ? WHERE id = ?"
                      (list (float start) segment-id)))
    (when (numberp end)
      (sqlite-execute db "UPDATE segments SET end_seconds = ? WHERE id = ?"
                      (list (float end) segment-id)))
    (when (stringp speaker)
      (sqlite-execute db "UPDATE segments SET speaker = ? WHERE id = ?"
                      (list speaker segment-id)))
    t))

(defun whispr-storage-rename-speaker (session-id old-speaker new-speaker)
  "把 SESSION-ID 下所有说话人为 OLD-SPEAKER 的段落改名为 NEW-SPEAKER。

同时刷新 `sessions.updated_at'，返回受影响的段落数（没有匹配时为 0）。"
  (let ((db (whispr-storage--db)))
    (if (and (stringp old-speaker)
             (not (string-empty-p old-speaker))
             (stringp new-speaker)
             (not (string-empty-p new-speaker))
             (not (equal old-speaker new-speaker)))
        (let ((changed (sqlite-execute
                        db
                        "UPDATE segments SET speaker = ? WHERE session_id = ? AND speaker = ?"
                        (list new-speaker session-id old-speaker))))
          (sqlite-execute db
                          "UPDATE sessions SET updated_at = ? WHERE id = ?"
                          (list (whispr-storage--now) session-id))
          changed)
      0)))

(defun whispr-storage-update-segment-text (session-id seq-id new-text)
  "按 SESSION-ID 与 SEQ-ID 更新段落正文为 NEW-TEXT，并同步维护 FTS 索引。

先删旧 rowid 的 FTS 行再按新正文重新插入，保证全文检索立即可查到纠错后
的新词；会话 `updated_at' 也一并刷新。找到并更新返回 t，找不到返回 nil。"
  (let* ((db (whispr-storage--db))
         (row (car (sqlite-select
                    db
                    "SELECT id FROM segments WHERE session_id = ? AND seq_id = ?"
                    (list session-id seq-id)))))
    (when row
      (let ((segment-id (car row))
            (text (or new-text "")))
        (sqlite-execute db "UPDATE segments SET text = ? WHERE id = ?"
                        (list text segment-id))
        (whispr-storage--fts-delete db segment-id)
        (whispr-storage--fts-index db segment-id text)
        (sqlite-execute db
                        "UPDATE sessions SET updated_at = ? WHERE id = ?"
                        (list (whispr-storage--now) session-id))
        t))))

(defconst whispr-storage--summary-columns
  '((meeting . "summary_meeting")
    (brief . "summary_brief")
    (polish . "summary_polish"))
  "纪要类型到数据库列的映射。")

(defun whispr-storage--kind (kind)
  "把 KIND（符号或中英文字符串）规范成 meeting / brief / polish。"
  (let ((name (cond ((symbolp kind) (symbol-name kind))
                    ((stringp kind) (string-trim kind))
                    (t ""))))
    (pcase name
      ((or "meeting" "会议纪要" "meeting_minutes") 'meeting)
      ((or "brief" "要点速览" "要点" "summary") 'brief)
      ((or "polish" "口语润色" "润色") 'polish)
      (_ (user-error "whispr：未知的纪要类型 %S（可选 meeting / brief / polish）" kind)))))

(defun whispr-storage-save-summary (session-id kind text)
  "把 SESSION-ID 的 KIND（meeting / brief / polish）纪要保存为 TEXT。

返回写入的列名。生成纪要时每流完一段就整篇覆盖保存，重复调用安全。"
  (let* ((db (whispr-storage--db))
         (symbol (whispr-storage--kind kind))
         (column (cdr (assq symbol whispr-storage--summary-columns))))
    (sqlite-execute db
                    (format "UPDATE sessions SET %s = ?, updated_at = ? WHERE id = ?"
                            column)
                    (list (or text "") (whispr-storage--now) session-id))
    column))

(defun whispr-storage-delete-session (session-id)
  "删除 SESSION-ID 及其全部段落与 FTS 索引。

段落本身有 `ON DELETE CASCADE'，这里仍显式删除 —— 旧库里可能没有外键，
而且 FTS 是独立表，必须自己清。"
  (let ((db (whispr-storage--db)))
    (dolist (row (sqlite-select db "SELECT id FROM segments WHERE session_id = ?"
                                (list session-id)))
      (whispr-storage--fts-delete db (car row)))
    (sqlite-execute db "DELETE FROM segments WHERE session_id = ?" (list session-id))
    (sqlite-execute db "DELETE FROM sessions WHERE id = ?" (list session-id))
    t))

;;;; ============================== 查询 ==============================

(defun whispr-storage--segment-plist (row)
  "把段落查询结果 ROW 转成 plist。"
  (list :id (nth 0 row)
        :seq-id (nth 1 row)
        :start (nth 2 row)
        :end (nth 3 row)
        :speaker (nth 4 row)
        :text (nth 5 row)))

(defun whispr-storage--session-summaries (row)
  "把会话行 ROW 里的三列纪要转成 ((KIND . TEXT) ...)，丢掉空值。

列顺序与 `whispr-storage--session-columns' 一致（8 / 9 / 10 列）。"
  (let ((texts (list (cons 'meeting (nth 8 row))
                     (cons 'brief (nth 9 row))
                     (cons 'polish (nth 10 row)))))
    (delq nil
          (mapcar (lambda (kind)
                    (let ((text (cdr (assq kind texts))))
                      (when (and (stringp text)
                                 (not (string-empty-p (string-trim text))))
                        (cons kind (string-trim text)))))
                  (mapcar #'car whispr-meeting-summary-labels)))))

(defun whispr-storage--session-row->plist (row)
  "把会话查询结果 ROW 转成 plist（不含段落）。"
  (list :id (nth 0 row)
        :title (nth 1 row)
        :engine (nth 2 row)
        :language (nth 3 row)
        :audio-path (nth 4 row)
        :created-at (nth 5 row)
        :updated-at (nth 6 row)
        :duration (or (nth 7 row) 0.0)
        :summary-meeting (nth 8 row)
        :summary-brief (nth 9 row)
        :summary-polish (nth 10 row)
        :summaries (whispr-storage--session-summaries row)))

(defconst whispr-storage--session-columns
  (concat "id, title, engine, language, audio_path, created_at, updated_at,"
          " duration_seconds, summary_meeting, summary_brief, summary_polish")
  "会话查询的列顺序，必须与 `whispr-storage--session-row->plist' 一致。")

(defun whispr-storage-list-sessions (&optional limit)
  "按最近更新时间倒序返回会话 plist 列表。

每项含 `:id :title :engine :audio-path :created-at :updated-at :duration'
与 `:segment-count'。"
  (let* ((db (whispr-storage--db))
         (limit (or limit whispr-history-limit))
         (rows (sqlite-select
                db
                (concat "SELECT " whispr-storage--session-columns
                        ", (SELECT COUNT(*) FROM segments WHERE session_id = sessions.id)"
                        " FROM sessions"
                        " ORDER BY updated_at DESC, id DESC LIMIT ?")
                (list limit))))
    (mapcar (lambda (row)
              (append (whispr-storage--session-row->plist row)
                      (list :segment-count (or (nth 11 row) 0))))
            rows)))

(defun whispr-storage-get-session (session-id)
  "返回 SESSION-ID 的完整会话 plist（含 `:segments'）；不存在时 nil。"
  (let* ((db (whispr-storage--db))
         (row (car (sqlite-select
                    db
                    (concat "SELECT " whispr-storage--session-columns
                            " FROM sessions WHERE id = ?")
                    (list session-id)))))
    (when row
      (let ((segments (mapcar
                       #'whispr-storage--segment-plist
                       (sqlite-select
                        db
                        (concat "SELECT id, seq_id, start_seconds, end_seconds,"
                                " speaker, text FROM segments"
                                " WHERE session_id = ? ORDER BY seq_id")
                        (list session-id)))))
        (append (whispr-storage--session-row->plist row)
                (list :segments segments))))))

(defun whispr-storage--escape-like (string)
  "转义 LIKE 模式里的 `\\' / `%' / `_'。"
  (replace-regexp-in-string
   "[\\\\%_]"
   (lambda (match) (concat "\\" match))
   string t t))

(defun whispr-storage--search-columns ()
  "检索结果的 SELECT 列。"
  (concat "s.id, s.session_id, s.seq_id, s.start_seconds, s.end_seconds,"
          " s.speaker, s.text, ss.title, ss.audio_path, ss.created_at"))

(defun whispr-storage--search-row->plist (row)
  "把检索结果 ROW 转成 plist。"
  (list :segment-id (nth 0 row)
        :session-id (nth 1 row)
        :seq-id (nth 2 row)
        :start (nth 3 row)
        :end (nth 4 row)
        :speaker (nth 5 row)
        :text (nth 6 row)
        :title (nth 7 row)
        :audio-path (nth 8 row)
        :created-at (nth 9 row)))

(defun whispr-storage--search-fts (query limit)
  "用 FTS5 检索 QUERY（整段短语匹配），返回命中 plist 列表。"
  (let* ((db (whispr-storage--db))
         (match (concat "\"" (replace-regexp-in-string "\"" "\"\"" query t t) "\"")))
    (mapcar
     #'whispr-storage--search-row->plist
     (sqlite-select
      db
      (concat "SELECT " (whispr-storage--search-columns)
              " FROM segments_fts"
              " JOIN segments s ON s.id = segments_fts.rowid"
              " JOIN sessions ss ON ss.id = s.session_id"
              " WHERE segments_fts MATCH ?"
              " ORDER BY ss.updated_at DESC, s.start_seconds ASC"
              " LIMIT ?")
      (list match limit)))))

(defun whispr-storage--search-like (query limit)
  "用 `LIKE ... ESCAPE' 检索 QUERY，返回命中 plist 列表。

没有 FTS5、或 FTS5 的 trigram 分词器对 1–2 个汉字的短查询无能为力时
走这条路：功能优先，绝不因为分词器差异让用户搜不到东西。"
  (let* ((db (whispr-storage--db))
         (pattern (concat "%" (whispr-storage--escape-like query) "%")))
    (mapcar
     #'whispr-storage--search-row->plist
     (sqlite-select
      db
      (concat "SELECT " (whispr-storage--search-columns)
              " FROM segments s"
              " JOIN sessions ss ON ss.id = s.session_id"
              " WHERE s.text LIKE ? ESCAPE '\\'"
              " ORDER BY ss.updated_at DESC, s.start_seconds ASC"
              " LIMIT ?")
      (list pattern limit)))))

(defun whispr-storage-search (query &optional limit)
  "全文检索 QUERY，返回命中的段落 plist 列表。

每个命中含 `:segment-id :session-id :title :start :end :speaker :text
:audio-path :created-at'，可按 RET 跳到该句继续回听原声。

优先 FTS5（trigram，支持中文子串）；以下情况自动退回 `LIKE'：
查询短于 3 个字符（trigram 的下限）、FTS5 不可用、或 FTS 没有命中。
结果按会话最近更新倒序、句内时间正序。"
  (let* ((query (string-trim (or query "")))
         (limit (or limit whispr-search-limit)))
    (when (string-empty-p query)
      (user-error "whispr：搜索关键词不能为空"))
    (let ((fts (when (and whispr-storage--fts (>= (length query) 3))
                 (condition-case nil
                     (whispr-storage--search-fts query limit)
                   (error nil)))))
      (or (and fts (not (null fts)) fts)
          (whispr-storage--search-like query limit)))))

;;;; ============================== 缓冲区 <-> 数据库 ==============================

(defun whispr-storage--segment-duration (segments)
  "段落列表里最大的结束秒数。"
  (let (max-end)
    (dolist (segment segments)
      (let ((end (or (plist-get segment :end) (plist-get segment :start))))
        (when (and (numberp end) (or (null max-end) (> end max-end)))
          (setq max-end end))))
    (float (or max-end 0.0))))

(defun whispr-storage--delete-segment (db segment-id)
  "删除单个段落（并清掉它的 FTS 行）。"
  (whispr-storage--fts-delete db segment-id)
  (sqlite-execute db "DELETE FROM segments WHERE id = ?" (list segment-id)))

(defun whispr-storage--sync-segments (db session-id segments)
  "把 SEGMENTS 同步进 SESSION-ID：有则更新、无则插入、多余则删除。

按 `:seq-id' 对齐，所以重复调用（停止会议、生成纪要、导出前）不会
产生重复段落，也不会丢掉已记的段落 id。已存在段落的
start/end/speaker/text 与目标完全一致时直接跳过 UPDATE 与 FTS 重建，
避免会议结束等场景产生冗余磁盘写入。"
  (let ((existing
         (mapcar (lambda (row)
                   (list (nth 1 row)
                         (nth 0 row)
                         (let ((value (nth 2 row)))
                           (and (numberp value) (float value)))
                         (let ((value (nth 3 row)))
                           (and (numberp value) (float value)))
                         (nth 4 row)
                         (or (nth 5 row) "")))
                 (sqlite-select
                  db
                  (concat "SELECT id, seq_id, start_seconds, end_seconds,"
                          " speaker, text FROM segments WHERE session_id = ?")
                  (list session-id)))))
    (dolist (segment segments)
      (let* ((seq (plist-get segment :seq-id))
             (row (assq seq existing))
             (row-id (nth 1 row))
             (text (or (plist-get segment :text) ""))
             (start (let ((value (plist-get segment :start)))
                      (and (numberp value) (float value))))
             (end (let ((value (plist-get segment :end)))
                    (and (numberp value) (float value))))
             (speaker (plist-get segment :speaker)))
        (if row-id
            (progn
              (unless (and (equal (nth 2 row) start)
                           (equal (nth 3 row) end)
                           (equal (nth 4 row) speaker)
                           (equal (nth 5 row) text))
                (sqlite-execute
                 db
                 (concat "UPDATE segments SET start_seconds = ?, end_seconds = ?,"
                         " speaker = ?, text = ? WHERE id = ?")
                 (list start end speaker text row-id))
                (whispr-storage--fts-index db row-id text))
              (setq existing (assq-delete-all seq existing)))
          (whispr-storage-append-segment session-id text
                                         :seq-id seq :start start :end end
                                         :speaker speaker))))
    ;; 缓冲区里已经删掉的行，数据库也跟着删
    (dolist (pair existing)
      (whispr-storage--delete-segment db (nth 1 pair)))))

(cl-defun whispr-storage-sync-buffer (&optional buffer)
  "把会议 BUFFER（默认当前）整体写入数据库，返回会话 id。

会新建会话（第一次）或更新已有会话（`whispr-storage--session-id'），
段落按 seq_id 增量对齐，AI 纪要三列也一并覆盖为缓冲区里的内容。"
  (with-current-buffer (or buffer (current-buffer))
    (let* ((session (whispr-meeting-buffer-session))
           (segments (plist-get session :segments))
           (db (whispr-storage--db))
           (existing whispr-storage--session-id)
           (duration (whispr-storage--segment-duration segments))
           (id (if (whispr-storage--session-exists-p db existing)
                   existing
                 (setq whispr-storage--session-id
                       (whispr-storage-create-session
                        (or (plist-get session :title) (buffer-name))
                        :engine (plist-get session :engine)
                        :language (plist-get session :language)
                        :audio-path (plist-get session :audio-path)
                        :created-at (plist-get session :created-at)
                        :duration duration)))))
      (setq whispr-storage--session-id id)
      (sqlite-execute
       db
       (concat "UPDATE sessions SET title = ?, engine = ?,"
               " language = COALESCE(?, language),"
               " audio_path = COALESCE(?, audio_path),"
               " created_at = COALESCE(?, created_at),"
               " updated_at = ?, duration_seconds = ?"
               " WHERE id = ?")
       (list (or (plist-get session :title) (buffer-name))
             (plist-get session :engine)
             (plist-get session :language)
             (plist-get session :audio-path)
             (plist-get session :created-at)
             (whispr-storage--now)
             duration
             id))
      (whispr-storage--sync-segments db id segments)
      (dolist (pair (whispr-meeting-session-summaries session))
        (whispr-storage-save-summary id (car pair) (cdr pair)))
      (whispr-storage--checkpoint db)
      id)))

(defun whispr-storage-ensure-session (&optional buffer)
  "确保 BUFFER（默认当前）已入库，返回会话 id。

第一次调用会顺带把缓冲区里已有的段落与纪要同步进去；之后直接返回
已记录的 id，不再重复扫描（除非会话行已被删掉）。"
  (with-current-buffer (or buffer (current-buffer))
    (let ((id whispr-storage--session-id))
      (if (whispr-storage--session-exists-p (whispr-storage--db) id)
          id
        (whispr-storage-sync-buffer (current-buffer))))))

;;;; ============================== 还原成会议缓冲区 ==============================

(defun whispr-storage--segment-line (segment audio)
  "把段落 SEGMENT 还原成带时间戳属性的一行文字。

属性与实时会议完全一致：`whispr-start' / `whispr-end' / `whispr-speaker'
/ `whispr-seg-id' / `whispr-audio'，因此 RET 回听原声不需要任何特殊分支。"
  (let ((label (whispr-buffer-speaker-label (plist-get segment :speaker)))
        (start (or (plist-get segment :start) 0.0)))
    (propertize
     (format "- [%s]%s %s\n"
             (whispr-buffer-format-timestamp start)
             (if label (format " [%s]" label) "")
             (or (plist-get segment :text) ""))
     'whispr-start start
     'whispr-end (plist-get segment :end)
     'whispr-speaker (plist-get segment :speaker)
     'whispr-seg-id (plist-get segment :id)
     'whispr-seq-id (plist-get segment :seq-id)
     'whispr-audio audio)))

(defun whispr-storage--session-buffer (session)
  "把会话 SESSION 还原成一个 `whispr-meeting-mode' 缓冲区并返回它。

缓冲区名 `*Whispr 历史: TITLE*'，元信息头、`* 转写正文' 与
`* AI 会议纪要' 的排版与实时会议一致，只是不再有活的采集会话。"
  (let* ((title (or (plist-get session :title) "会议"))
         (audio (plist-get session :audio-path))
         (buffer (generate-new-buffer (format "*Whispr 历史: %s*" title))))
    (with-current-buffer buffer
      (whispr-meeting-mode)
      (setq-local whispr-storage--session-id (plist-get session :id)
                  whispr--audio-path audio
                  whispr--final-format 'meeting)
      (let ((inhibit-read-only t)
            (buffer-undo-list t))
        (insert (format "#+TITLE: %s\n" title)
                (format "#+DATE: %s\n" (or (plist-get session :created-at) ""))
                (format "#+ENGINE: %s\n" (or (plist-get session :engine) ""))
                (format "#+AUDIO: %s\n" (or audio ""))
                (format "#+SESSION: %s\n" (plist-get session :id))
                "\n"
                whispr-meeting--transcript-heading "\n")
        (dolist (segment (plist-get session :segments))
          (insert (whispr-storage--segment-line segment audio)))
        (insert whispr-meeting--summary-heading "\n")
        (dolist (pair (whispr-meeting-session-summaries session))
          (insert (format "\n** %s\n\n%s\n"
                          (whispr-meeting--summary-label (car pair))
                          (cdr pair)))))
      (goto-char (point-min)))
    buffer))

(defun whispr-storage-open-session (session-id)
  "把历史会话 SESSION-ID 还原成新的会议缓冲区并返回它。"
  (let ((session (whispr-storage-get-session session-id)))
    (unless session
      (user-error "whispr：找不到会话 %s" session-id))
    (whispr-storage--session-buffer session)))

;;;; ============================== 历史列表 ==============================

(defun whispr-storage--display-time (timestamp)
  "把 ISO 时间戳变成 `YYYY-MM-DD HH:MM'；解析失败时原样返回。"
  (if (and (stringp timestamp) (not (string-empty-p timestamp)))
      (condition-case nil
          (format-time-string "%Y-%m-%d %H:%M" (date-to-time timestamp))
        (error timestamp))
    ""))

(defun whispr-storage--display-duration (seconds)
  "把秒数变成 `H:MM:SS' / `M:SS'。"
  (let* ((total (max 0 (floor (or seconds 0))))
         (h (/ total 3600))
         (m (/ (% total 3600) 60))
         (s (% total 60)))
    (if (> h 0)
        (format "%d:%02d:%02d" h m s)
      (format "%d:%02d" m s))))

(defun whispr-history--entries ()
  "`tabulated-list-mode' 用的历史会话条目。"
  (mapcar (lambda (session)
            (list (plist-get session :id)
                  (vector (number-to-string (plist-get session :id))
                          (whispr-storage--display-time
                           (plist-get session :created-at))
                          (number-to-string (or (plist-get session :segment-count) 0))
                          (whispr-storage--display-duration
                           (plist-get session :duration))
                          (or (plist-get session :title) ""))))
          (whispr-storage-list-sessions)))

(defun whispr-history--revert ()
  "刷新历史列表的数据（`g' 与 `tabulated-list-revert' 用）。"
  (setq tabulated-list-entries (whispr-history--entries)))

(define-derived-mode whispr-history-mode tabulated-list-mode "Whispr-History"
  "会议历史列表主模式。

RET 打开还原、e 导出、d 删除、s 全文检索、g 刷新、q 关闭。"
  (setq tabulated-list-format
        [("ID" 5 t)
         ("时间" 18 t)
         ("段落" 6 t)
         ("时长" 9 t)
         ("标题" 0 t)])
  (setq tabulated-list-padding 2)
  (setq tabulated-list-sort-key nil)
  (add-hook 'tabulated-list-revert-hook #'whispr-history--revert nil t)
  (tabulated-list-init-header))

(declare-function whispr-export "whispr" (&optional format output session))

(defun whispr-history--session-id-at-point ()
  "当前行对应的会话 id。"
  (or (tabulated-list-get-id)
      (user-error "whispr：这一行没有对应的会话")))

(defun whispr-history-open ()
  "打开当前行的历史会话（还原成 `whispr-meeting-mode' 缓冲区）。"
  (interactive)
  (let ((id (whispr-history--session-id-at-point)))
    (pop-to-buffer (whispr-storage-open-session id))))

(defun whispr-history-export ()
  "导出当前行的历史会话（交互选择格式与路径）。"
  (interactive)
  (let ((id (whispr-history--session-id-at-point)))
    (whispr-export nil nil (whispr-storage-get-session id))))

(defun whispr-history-delete ()
  "删除当前行的会话（需确认）。"
  (interactive)
  (let* ((id (whispr-history--session-id-at-point))
         (session (whispr-storage-get-session id))
         (title (or (and session (plist-get session :title)) "该会话")))
    (unless (yes-or-no-p (format "删除会话「%s」及其全部段落？" title))
      (user-error "whispr：已取消"))
    (whispr-storage-delete-session id)
    (tabulated-list-revert)
    (message "whispr：已删除会话「%s」" title)))

;;;###autoload
(defun whispr-history ()
  "列出历史会议（`*whispr-history*'）。

RET 打开还原成 `whispr-meeting-mode' 缓冲区，其中的每一句都保留时间戳
属性，按 RET 仍可直接回听原声；e 导出、d 删除、s 全文检索、g 刷新。"
  (interactive)
  (let ((buffer (get-buffer-create "*whispr-history*")))
    (with-current-buffer buffer
      (whispr-history-mode)
      (setq tabulated-list-entries (whispr-history--entries))
      (tabulated-list-print t))
    (pop-to-buffer buffer)
    (message "whispr：%d 场历史会议（RET 打开 / e 导出 / d 删除 / s 搜索）"
             (length tabulated-list-entries))))

;;;; ============================== 全文检索 ==============================

(defvar-local whispr-search--query nil
  "当前搜索结果缓冲区对应的查询词。")

(defun whispr-search--entries (results)
  "把检索结果 RESULTS 变成 `tabulated-list-mode' 条目。

条目 id 是 (SESSION-ID . SEGMENT-ID)，RET 据此定位到具体那一句。"
  (mapcar (lambda (result)
            (let ((speaker (whispr-buffer-speaker-label (plist-get result :speaker))))
              (list (cons (plist-get result :session-id)
                          (plist-get result :segment-id))
                    (vector (whispr-buffer-format-timestamp (plist-get result :start))
                            (if speaker speaker "")
                            (or (plist-get result :title) "")
                            (or (plist-get result :text) "")))))
          results))

(defun whispr-search--revert ()
  "根据 `whispr-search--query' 重新检索。"
  (setq tabulated-list-entries
        (whispr-search--entries (whispr-storage-search whispr-search--query))))

(define-derived-mode whispr-search-mode tabulated-list-mode "Whispr-Search"
  "全文检索结果列表主模式。

RET 打开命中的会话并跳到那一句（之后 RET / C-c C-o 可回听原声），
g 重新检索，q 关闭。"
  (setq tabulated-list-format
        [("时间" 10 t)
         ("说话人" 8 t)
         ("会话" 24 t)
         ("片段" 0 t)])
  (setq tabulated-list-padding 2)
  (setq tabulated-list-sort-key nil)
  (add-hook 'tabulated-list-revert-hook #'whispr-search--revert nil t)
  (tabulated-list-init-header))

(defun whispr-search--goto-segment (segment-id)
  "在当前缓冲区里把光标移到 `whispr-seg-id' 为 SEGMENT-ID 的那一行。"
  (goto-char (point-min))
  (let ((found nil))
    (while (and (not found) (not (eobp)))
      (if (equal (get-text-property (line-beginning-position) 'whispr-seg-id)
                 segment-id)
          (setq found (line-beginning-position))
        (forward-line 1)))
    (when found
      (goto-char found)
      (recenter))
    found))

(defun whispr-search-open ()
  "打开当前命中片段所在的会话，并把光标定位到那一句。"
  (interactive)
  (let ((id (or (tabulated-list-get-id)
                (user-error "whispr：这一行没有对应的命中片段"))))
    (pop-to-buffer (whispr-storage-open-session (car id)))
    (unless (whispr-search--goto-segment (cdr id))
      (message "whispr：会话里没有找到这一句（可能已被编辑）"))))

;;;###autoload
(defun whispr-search (query &optional limit)
  "全库检索 QUERY，把命中片段列在 `*whispr-search*' 里。

RET 打开该会话并跳到命中的那一句，之后按 RET（或 C-c C-o）即可从
那一句的时间戳回听原声。limit 默认 `whispr-search-limit'。"
  (interactive (list (read-string "whispr 全文检索: ")))
  (let* ((query (string-trim (or query "")))
         (results (if (string-empty-p query)
                      (user-error "whispr：搜索关键词不能为空")
                    (whispr-storage-search query limit)))
         (buffer (get-buffer-create "*whispr-search*")))
    (with-current-buffer buffer
      (whispr-search-mode)
      (setq whispr-search--query query)
      (setq tabulated-list-entries (whispr-search--entries results))
      (setq header-line-format (format "whispr 搜索「%s」：%d 条命中（RET 跳转 / g 重搜）"
                                       query (length results)))
      (tabulated-list-print t))
    (pop-to-buffer buffer)
    (if results
        (message "whispr：命中 %d 条（RET 跳到该句）" (length results))
      (message "whispr：没有找到「%s」" query))))

;;;; ------------------------------ 快捷键装配 ------------------------------

;; 放在文件末尾：所有被绑定的命令此时都已定义，字节编译不会告警
;; “the function is not known to be defined”。

(define-key whispr-history-mode-map (kbd "RET") #'whispr-history-open)
(define-key whispr-history-mode-map (kbd "o") #'whispr-history-open)
(define-key whispr-history-mode-map (kbd "e") #'whispr-history-export)
(define-key whispr-history-mode-map (kbd "d") #'whispr-history-delete)
(define-key whispr-history-mode-map (kbd "s") #'whispr-search)
(define-key whispr-history-mode-map (kbd "g") #'tabulated-list-revert)

(define-key whispr-search-mode-map (kbd "RET") #'whispr-search-open)
(define-key whispr-search-mode-map (kbd "o") #'whispr-search-open)
(define-key whispr-search-mode-map (kbd "g") #'tabulated-list-revert)

(provide 'whispr-storage)
;;; whispr-storage.el ends here
