#define _POSIX_C_SOURCE 200809L

#ifndef BI_H
#define BI_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <ctype.h>
#include <regex.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <signal.h>   /* signal, sigaction, SIGINT 等 */
#include <unistd.h>   /* ftruncate, close 等           */
#include <errno.h>    /* fopen 失敗理由(ENOENT/EISDIR/EACCES等)の区別用 */
#include <sys/stat.h> /* fstat, S_ISDIR: ディレクトリ誤指定の検出用 */
#include <math.h>     /* isfinite: 浮動小数点表示の非有限値判定用       */
#include <time.h>     /* SIGINT緊急保存でのタイムスタンプ生成用 */
/* ========================================================================
 * 定数
 * ======================================================================== */

#define MAX_UNDO_LEVELS 100
/* 1操作あたりの undo 差分記録に使ってよいメモリ量の上限。
 *
 * memory_set() は1バイト書き換えるごとに DiffEntry を1つ積むため、
 * 記録量はファイルサイズの数十倍に膨らむ(実測 bi.c で約81倍)。
 * 上限が無いと 0,$ ^ ff のようなファイル全体への操作が、数十MBの
 * ファイルでも数GBを確保して OOM killer に落とされ、-w 指定時は
 * ファイルが無変更のまま何の表示も出ないまま終了していた。
 *
 * 超過した時点でその操作の差分は破棄し(メモリは即座に返す)、
 * 操作自体は最後まで実行して "This operation can not undo." を出す。
 * 目安: 領域単位の差分(DIFF_OVW_REGION/INS/DEL)なら約128MB分、
 * 1バイト単位の差分(DIFF_OVW)なら約320万バイト分の編集まで記録できる。 */
#define MAX_UNDO_BYTES  (256ULL * 1024 * 1024) /* 256 MiB */
/* 差分1エントリあたりの概算コスト。実体は bi.c で sizeof(DiffEntry)=80、
 * bi.py で5要素タプル+リストスロット≒96 と近い。両実装が同じファイル・
 * 同じ操作で必ず同じ位置で上限に当たるよう、見積り式
 *   cost = UNDO_ENTRY_COST + data_bytes * 2
 * を bi.py と共通で使う(bi.py 側 UNDO_ENTRY_COST と必ず一致させること)。 */
#define UNDO_ENTRY_COST 96
#define UNKNOWN         UINT64_MAX
/* 文字列/正規表現パターン用の作業バッファサイズ。parser_get_restr() の
 * 呼び出し元バッファ、Search.remem、正規表現コンパイルキャッシュの
 * 3箇所で共通して使う（remem/キャッシュがこれより小さいと、ここで
 * 切り詰めた分だけ正規表現が短くなり誤マッチする — Bug: remem-truncation 参照）。 */
#define LINE_MAX_SIZE 4096
/* ゼロ埋めでの自動拡張(memory_overwrite/memory_insertの1バイトずつの
 * growループ)に許す最大ギャップ。範囲指定コマンドの上限と同じ1GiB。
 * ここより大きい隙間を無条件に許すと、桁の多いアドレスを1つ打つだけで
 * ループが事実上終わらなくなる(下記 Bug: address-gap-hang 参照)。 */
#define MAX_FILL_SIZE   0x40000000ULL /* 1 GiB */

/* ========================================================================
 * readline
 * ======================================================================== */

#ifdef HAVE_READLINE
#  include <readline/readline.h>
#  include <readline/history.h>
#else
char* readline(const char *prompt);
void  add_history(const char *line);
void  clear_history(void);
#endif

/* ========================================================================
 * 前方宣言
 * ======================================================================== */

typedef struct BiEditor BiEditor;

/* ========================================================================
 * ByteArray — 動的バイト配列
 * ======================================================================== */

typedef struct {
    uint8_t *data;
    size_t   size;
    size_t   capacity;
} ByteArray;

void      bytearray_init(ByteArray *arr);
void      bytearray_push(ByteArray *arr, uint8_t val);
void      bytearray_insert(ByteArray *arr, size_t pos, const uint8_t *data, size_t len);
void      bytearray_delete(ByteArray *arr, size_t start, size_t end);
void      bytearray_free(ByteArray *arr);
ByteArray bytearray_copy(const ByteArray *src);

/* ========================================================================
 * MatchArray — 検索ヒット配列
 * ======================================================================== */

typedef struct {
    size_t pos;
    size_t len;
} Match;

typedef struct {
    Match  *data;
    size_t  size;
    size_t  capacity;
} MatchArray;

void matcharray_init(MatchArray *arr);
void matcharray_push(MatchArray *arr, Match match);
void matcharray_clear(MatchArray *arr);
void matcharray_free(MatchArray *arr);

/* ========================================================================
 * 差分 Undo/Redo — 型定義
 * ======================================================================== */

typedef enum {
    DIFF_OVW,         /* memory_set: 1バイト上書き               */
    DIFF_OVW_REGION,  /* memory_overwrite: 複数バイト上書き       */
    DIFF_INS,         /* memory_insert: 挿入                     */
    DIFF_DEL          /* memory_delete: 削除                     */
} DiffOp;

typedef struct {
    DiffOp    op;
    size_t    pos;          /* 操作開始アドレス                   */
    size_t    orig_mem_len; /* 操作前の mem.size (OVW系の縮小復元用) */
    uint8_t   old_byte;     /* DIFF_OVW: 変更前の値               */
    uint8_t   new_byte;     /* DIFF_OVW: 変更後の値               */
    ByteArray old_data;     /* DIFF_DEL / DIFF_OVW_REGION: 変更前バイト列 */
    ByteArray new_data;     /* DIFF_INS / DIFF_OVW_REGION: 変更後バイト列 */
} DiffEntry;

typedef struct {
    DiffEntry *entries;
    size_t     size;
    size_t     capacity;
    size_t     bytes;     /* 記録済み差分の概算メモリ使用量               */
    bool       overflow;  /* MAX_UNDO_BYTES 超過で記録を放棄した           */
} DiffLog;

typedef struct {
    DiffLog  log;
    size_t   mark_before[26];
    size_t   mark_after[26];
    bool     modified_before;
    bool     lastchange_before;
    size_t   cursor_before;   /* 操作前のカーソル位置 */
    size_t   cursor_after;    /* 操作後のカーソル位置 */
    /* MAX_UNDO_BYTES 超過で記録を破棄した操作の目印。log は常に空。
     * editor_undo() はこれが undo_stack の先頭に来た時点でこれより
     * 古い履歴は逆適用できない(記録の無い変更がその上に乗っているため)
     * と判断し、pop せずに諦める。以前はこの状況全体を undo_stack ごと
     * 消去していたが、それより前の(まだ有効な)履歴まで失われていた。 */
    bool     is_barrier;
} DiffState;

typedef struct {
    DiffState *data;
    size_t     size;
    size_t     capacity;

} DiffStack;

void difflog_init(DiffLog *log);
bool difflog_reserve(DiffLog *log, size_t data_bytes);
void difflog_push(DiffLog *log, const DiffEntry *e);
void difflog_free(DiffLog *log);

void diffstack_init(DiffStack *stack);
void diffstack_push(DiffStack *stack, DiffState *state);
DiffState* diffstack_pop(DiffStack *stack);
void diffstack_free(DiffStack *stack);

/* ========================================================================
 * Terminal
 * ======================================================================== */

typedef struct {
    char      termcol[32];
    int       coltab[8];
    int       bcoltab[8];
    BiEditor *editor;
    bool      force_color;  /* true のときスクリプト中でもカラー系エスケープのみ
                               出力を許可する（f コマンドの -c 色付き出力用） */
} Terminal;

void terminal_init(Terminal *term, const char *termcol, BiEditor *editor);
bool terminal_scripting(Terminal *term);
void terminal_nocursor(Terminal *term);
void terminal_dispcursor(Terminal *term);
void terminal_locate(Terminal *term, int x, int y);
void terminal_clear(Terminal *term);
void terminal_clrline(Terminal *term);
void terminal_color(Terminal *term, int col1, int col2);
void terminal_resetcolor(Terminal *term);
void terminal_highlight_color(Terminal *term);
int  terminal_getch(void);

/* ========================================================================
 * MemoryBuffer
 * ======================================================================== */

typedef struct {
    ByteArray  mem;
    ByteArray  yank;
    size_t     mark[26];
    bool       modified;
    bool       lastchange;
    DiffLog   *current_diff; /* 記録中の差分ログ (NULL=非記録中) */
} MemoryBuffer;

void    memory_init(MemoryBuffer *mem);
uint8_t memory_read(MemoryBuffer *mem, size_t addr);
void    memory_set(MemoryBuffer *mem, size_t addr, uint8_t data);
void    memory_insert(MemoryBuffer *mem, size_t start, const uint8_t *data, size_t len);
bool    memory_delete(MemoryBuffer *mem, size_t start, size_t end, bool yf,
                      size_t (*yank_func)(MemoryBuffer*, size_t, size_t));
size_t  memory_yank(MemoryBuffer *mem, size_t start, size_t end);
void    memory_overwrite(MemoryBuffer *mem, size_t start, const uint8_t *data, size_t len);
void    memory_free(MemoryBuffer *mem);

/* ========================================================================
 * SearchEngine
 * ======================================================================== */

/* Display の前方宣言 (循環参照を避けるため) */
typedef struct Display Display;

typedef struct {
    MemoryBuffer *memory;
    void         *display;   /* Display* (循環参照回避のため void* ) */
    BiEditor     *editor;
    ByteArray     smem;
    bool          regexp;
    /* [Bug: remem-truncation 修正] 従来128バイトだったため、127バイトを
     * 超える検索/正規表現パターンが無警告で切り詰められ、bi.py（無制限長の
     * Python str）と異なる（誤った）マッチ結果になっていた。
     * parser_get_restr() 呼び出し元バッファと同じ LINE_MAX_SIZE に統一。 */
    char          remem[LINE_MAX_SIZE];
    size_t        span;
    bool          nff;
    /* 正規表現の全マッチ位置キャッシュ。search_begin_scan() で無効化し、
     * search_hitre() が最初に呼ばれたときバッファ全体を一度だけ走査して
     * 構築する（詳細は search_hitre() のコメント参照）。 */
    MatchArray    regex_cache;
    bool          regex_cache_valid;
    bool          regex_cache_error;
} SearchEngine;

void   search_init(SearchEngine *search, MemoryBuffer *mem, Display *disp, BiEditor *editor);
void   search_begin_scan(SearchEngine *search);
int    search_hit(SearchEngine *search, size_t addr);
int    search_hitre(SearchEngine *search, size_t addr);
size_t search_next(SearchEngine *search, size_t fp, size_t mem_len);
size_t search_last(SearchEngine *search, size_t fp, size_t mem_len);
void   search_all(SearchEngine *search, size_t mem_len, MatchArray *matches);
void   search_free(SearchEngine *search);

/* ========================================================================
 * Display
 * ======================================================================== */

struct Display {
    Terminal     *term;
    MemoryBuffer *memory;
    size_t        homeaddr;
    int           curx;
    int           cury;
    bool          utf8;
    bool          insmod;
    int           repsw;
    MatchArray    highlight_ranges;
    bool          error_occurred;  /* display_stderr() を経由したエラーが一度でも出たか
                                       (-s/-c 非対話実行時の終了コード判定に使う) */
};

void   display_init(Display *disp, Terminal *term, MemoryBuffer *mem);
size_t display_fpos(Display *disp);
void   display_jump(Display *disp, size_t addr);
bool   display_is_highlighted(Display *disp, size_t addr);
int    display_printchar(Display *disp, size_t a);
void   display_repaint(Display *disp, const char *filename);
void   display_printdata(Display *disp);
void   display_clrmm(Display *disp);
void   display_stdmm(Display *disp, const char *msg, bool scripting, bool verbose);
void   display_stdmm_wait(Display *disp, const char *msg, bool scripting, bool verbose);
void   display_stderr(Display *disp, const char *msg, bool scripting, bool verbose);
void   display_free(Display *disp);

/* ========================================================================
 * Parser
 * ======================================================================== */

typedef struct {
    MemoryBuffer *memory;
    Display      *display;
    /* {} 式が拒否された印。UNKNOWN だけでは「アドレスの省略」と区別できず、
     * カレント位置へ黙って書き込んでしまうため、別に覚えておく。
     * editor_commandline_single() が文ごとに消し、editor_expr_rejected()
     * が調べる (bi.py の Parser.expr_error と同じ)。 */
    bool          expr_error;
} Parser;

void     parser_init(Parser *parser, MemoryBuffer *mem, Display *disp);
size_t   parser_skipspc(const char *s, size_t idx);
uint64_t parser_get_value(Parser *parser, const char *s, size_t *idx);
uint64_t parser_expression(Parser *parser, const char *s, size_t *idx);
size_t   parser_get_restr(const char *s, size_t idx, char *result);
size_t   parser_get_hexs(Parser *parser, const char *s, size_t idx, ByteArray *result);
char*    parser_comment(const char *s);

/* ========================================================================
 * HistoryManager
 *
 * [重大な欠陥の修正] 以前はコマンド履歴(`:`)と検索履歴(`/`)を readline の
 * 単一の履歴リストで共有しており、bi.py の HistoryManager
 * (self.histories = {'command': [], 'search': []} で完全分離)とパリティが
 * 崩れていた(`:`をいくつか打った後に`/`で↑キーを押すとコマンド履歴が
 * 混ざって出てくる)。分離管理を行う実装(HistoryManagerEx、コメント
 * 「Python版から移植」)は既に書かれていたが、どこからも呼ばれていない
 * デッドコードだった。型をここへ引き上げ、BiEditor がこちらを使うよう
 * 配線する。
 * ======================================================================== */

#define HISTORY_MODE_COMMAND 0
#define HISTORY_MODE_SEARCH  1

typedef struct {
    char **entries;      /* 履歴エントリ配列 */
    size_t count;        /* 現在の履歴数 */
    size_t capacity;     /* 配列の容量 */
    size_t max_size;     /* 最大履歴数 */
} HistoryStore;

typedef struct {
    HistoryStore command_hist;  /* コマンド履歴 */
    HistoryStore search_hist;   /* 検索履歴 */
    int current_mode;           /* 現在 readline に積んである方 */
} HistoryManager;

void  history_init(HistoryManager *hist);
char* history_getln(HistoryManager *hist, const char *prompt, int mode);
void  history_free(HistoryManager *hist);

/* ========================================================================
 * FileManager
 * ======================================================================== */

typedef struct {
    MemoryBuffer *memory;
    char          filename[4096];
    bool          newfile;
} FileManager;

void filemgr_init(FileManager *fmgr, MemoryBuffer *mem);
bool filemgr_readfile(FileManager *fmgr, const char *filename, char *msg, size_t msg_size);
bool filemgr_writefile(FileManager *fmgr, const char *filename, char *msg, size_t msg_size);
bool filemgr_readfile_partial(FileManager *fmgr, const char *filename,
                               size_t offset, size_t length,
                               char *msg, size_t msg_size);
bool filemgr_writefile_partial(FileManager *fmgr, const char *filename,
                                char *msg, size_t msg_size);

/* ========================================================================
 * BiEditor — メインエディタ
 * ======================================================================== */

struct BiEditor {
    bool          scriptingflag;
    bool          verbose;
    Terminal      term;
    MemoryBuffer  memory;
    Display       display;
    Parser        parser;
    HistoryManager history;
    SearchEngine  search;
    FileManager   filemgr;

    /* 差分 undo/redo スタック */
    DiffStack     undo_stack;
    DiffStack     redo_stack;
    
    size_t        diff_cursor_snapshot; 

    /* 差分記録状態 (save_undo_state / commit_undo の間だけ有効) */
    bool          diff_active;
    size_t        diff_mark_snapshot[26];
    bool          diff_modified_snapshot;
    bool          diff_lastchange_snapshot;

    int           cp;
    
};

void  editor_init(BiEditor *editor, const char *termcol);
void  editor_save_undo_state(BiEditor *editor);   /* 差分記録開始 */
void  editor_commit_undo(BiEditor *editor);        /* 差分記録確定 */
bool  editor_dec_undo(BiEditor *editor);           /* 記録キャンセル */
bool  editor_undo(BiEditor *editor);
bool  editor_redo(BiEditor *editor);
void  editor_fedit(BiEditor *editor);
void  editor_free(BiEditor *editor);
int   editor_commandline(BiEditor *editor, const char *line);
int   editor_scripting(BiEditor *editor, const char *scriptfile);

void     editor_opeand(BiEditor *editor, uint64_t x, uint64_t x2, uint64_t x3);
void     editor_opeor(BiEditor *editor, uint64_t x, uint64_t x2, uint64_t x3);
void     editor_opexor(BiEditor *editor, uint64_t x, uint64_t x2, uint64_t x3);
void     editor_openot(BiEditor *editor, uint64_t x, uint64_t x2);
uint64_t editor_movmem(BiEditor *editor, uint64_t start, uint64_t end, uint64_t dest);
void     editor_shift_rotate(BiEditor *editor, uint64_t x, uint64_t x2,
                              int times, int bit, bool multibyte, char direction);
size_t   editor_searchnextnoloop(BiEditor *editor, size_t fp);
int      editor_scommand(BiEditor *editor, uint64_t start, uint64_t end,
                          bool xf, bool xf2, const char *line, size_t idx);

#endif /* BI_H */

/* ========================================================================
 * パーシャル編集の状態管理
 * ======================================================================== */

typedef struct {
    bool   active;        /* パーシャルモード有効フラグ */
    size_t offset;        /* ファイル内の開始オフセット */
    size_t length;        /* 読み込んだバイト数（実際の値） */
    size_t init_offset;   /* 起動時コマンドラインで指定したオフセット */
    size_t init_length;   /* 起動時コマンドラインで指定した長さ（0=EOFまで） */
} PartialState;

static PartialState g_partial = {false, 0, 0, 0, 0};

/* 数字列 src を4桁ごとに空白で区切って dst へ書く。
 * bi.py printvalue() の ' '.join(x[i:i+4] ...) と同じ結果になる。
 * dst が足りない場合は切り詰める(呼び出し側で十分な長さを渡すこと)。 */
static void group4(const char *src, char *dst, size_t dstsz) {
    size_t n = strlen(src), o = 0;
    for (size_t i = 0; i < n; i++) {
        if (i && i % 4 == 0 && o + 1 < dstsz) dst[o++] = ' ';
        if (o + 1 < dstsz) dst[o++] = src[i];
    }
    if (dstsz) dst[o] = '\0';
}

/* ========================================================================
 * 画面サイズの動的計算
 *   BOTTOMLN  = データ行の直後にあるメッセージ行の行番号 (0-origin)
 *   LENONSCR  = 画面に表示できるバイト数
 *   レイアウト:
 *     0,1   : タイトル2行
 *     2     : ヘッダー行
 *     3..BOTTOMLN-1 : データ行
 *     BOTTOMLN      : メッセージ行
 *     BOTTOMLN+1    : カーソル情報行
 *     BOTTOMLN+2    : PARTIAL ステータス行 (パーシャルモードかつ25行以上の場合のみ)
 * ======================================================================== */
#define _HEADER_ROWS  3   /* タイトル2行 + ヘッダー1行 */
#define _FOOTER_ROWS  2   /* メッセージ行 + カーソル情報行 */
#define _MIN_DATA_ROWS 3  /* データ行の最小数 */

/* 1行に表示するバイト数。端末が 16 バイト表示に必要な 78 桁
 * (アドレス13 + hex 48 + ASCII 16 + 余白1) に満たない場合は 8 に落とす。 */
#define NARROW_COLS 78
static int g_bpl = 16;
/* 直近に検出した端末の桁数 (タイトル行の折り返し防止に使う) */
static int g_scr_cols = 80;

/* 端末幅から 1 行あたりの表示バイト数 (g_bpl) を決め直す。
 * 端末サイズが取れない場合 (パイプ出力など) は 16 のままにする。 */
static void update_bpl(void) {
    struct winsize ws;
    int cols = NARROW_COLS;   /* フォールバック: 通常幅として扱う */
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        cols = (int)ws.ws_col;
    }
    g_scr_cols = cols;
    g_bpl = (cols >= NARROW_COLS) ? 16 : 8;
}

static int g_bottomln = 22;
static int g_lenonscr = (22 - 3) * 16;
/* パーシャルモード中かつ25行以上のときにカーソル詳細行とPARTIAL行を独立させるフラグ */
static int g_has_partial_row = 0;

static void update_screen_size(void) {
    update_bpl();   /* 幅の変化にも追従させる */
    struct winsize ws;
    int rows = 24;   /* フォールバック */
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) {
        rows = (int)ws.ws_row;
    }
    /* パーシャルモード中かつ25行以上のときだけPARTIAL行を独立させる
     * それ以外はフッター2行のみ使い、BOTTOMLN+1が画面最下部になる */
    g_has_partial_row = (rows >= 25) && g_partial.active;
    int footer = _FOOTER_ROWS + (g_has_partial_row ? 1 : 0);
    int data_rows = rows - _HEADER_ROWS - footer;
    if (data_rows < _MIN_DATA_ROWS) data_rows = _MIN_DATA_ROWS;
    g_bottomln = _HEADER_ROWS + data_rows;
    g_lenonscr = data_rows * g_bpl;
}

/* マクロ互換エイリアス (コード中で BOTTOMLN / LENONSCR のまま参照できるようにする) */
#define BOTTOMLN  g_bottomln
#define LENONSCR  g_lenonscr

/* エンディアン設定: false=リトルエンディアン(デフォルト), true=ビッグエンディアン */
static bool g_big_endian = false;

/* -c での単発コマンド実行中フラグ。
 * true のとき x/?/f 等の表示系コマンドは -v 非依存で標準出力へ出す。 */
static bool g_cmdmode = false;

/* q! が実行された印。-c の自動書き込みを取りやめる判定に使う。
 * t/T で呼んだスクリプト内の q! はそのスクリプトを終えるだけなので、
 * t/T の処理が戻るときに消す。 */
static bool g_quit_discard = false;

/* ========================================================================
 * readline代替実装（readlineライブラリがない環境用）
 * ======================================================================== */

#ifndef HAVE_READLINE
char* readline(const char *prompt) {
    if (prompt) {
        printf("%s", prompt);
        fflush(stdout);
    }
    
    char *line = malloc(4096);
    if (!line) {
        fprintf(stderr, "Fatal error: Memory allocation failed in readline\n");
        return NULL;
    }
    
    if (fgets(line, 4096, stdin) == NULL) {
        free(line);
        return NULL;
    }
    
    // 改行削除
    size_t len = strlen(line);
    if (len > 0 && line[len-1] == '\n') {
        line[len-1] = '\0';
    }
    
    return line;
}

void add_history(const char *line) {
    (void)line;  // 未使用警告を抑制
}

void clear_history(void) {
    // 何もしない
}
#endif

/* ========================================================================
 * 動的配列の実装
 * ======================================================================== */

void bytearray_init(ByteArray *arr) {
    arr->data = NULL;
    arr->size = 0;
    arr->capacity = 0;
}

void bytearray_push(ByteArray *arr, uint8_t val) {
    if (arr->size >= arr->capacity) {
        size_t new_cap = arr->capacity == 0 ? 16 : arr->capacity * 2;
        uint8_t *new_data = realloc(arr->data, new_cap);
        if (!new_data) {
            fprintf(stderr, "Fatal error: Memory allocation failed in bytearray_push\n");
            exit(1);
        }
        arr->data = new_data;
        arr->capacity = new_cap;
    }
    arr->data[arr->size++] = val;
}

void bytearray_insert(ByteArray *arr, size_t pos, const uint8_t *data, size_t len) {
    if (len == 0) return;

    /* 挿入位置が末尾を超える場合は、間を 0 で埋めてから末尾にデータを置く。
     * Python 版 insmem と同一の挙動。これにより 0,ff C 300 のような末尾外への
     * Copy(挿入) が c(上書き) と同じ結果になり、pos>size での領域外書き込み
     * （ヒープ破壊）も防がれる。 */
    size_t gap = (pos > arr->size) ? (pos - arr->size) : 0;
    size_t new_size = arr->size + gap + len;
    if (new_size > arr->capacity) {
        size_t new_cap = arr->capacity == 0 ? 16 : arr->capacity;
        while (new_cap < new_size) new_cap *= 2;
        uint8_t *new_data = realloc(arr->data, new_cap);
        if (!new_data) {
            fprintf(stderr, "Fatal error: Memory allocation failed in bytearray_insert\n");
            exit(1);
        }
        arr->data = new_data;
        arr->capacity = new_cap;
    }

    if (pos < arr->size) {
        memmove(arr->data + pos + len, arr->data + pos, arr->size - pos);
        memcpy(arr->data + pos, data, len);
    } else {
        if (gap > 0) {
            memset(arr->data + arr->size, 0, gap);
        }
        memcpy(arr->data + arr->size + gap, data, len);
    }
    arr->size = new_size;
}

void bytearray_delete(ByteArray *arr, size_t start, size_t end) {
    if (start >= arr->size || end >= arr->size || start > end) return;
    
    size_t len = end - start + 1;
    if (end + 1 < arr->size) {
        memmove(arr->data + start, arr->data + end + 1, arr->size - end - 1);
    }
    arr->size -= len;
}

void bytearray_free(ByteArray *arr) {
    if (arr->data) {
        free(arr->data);
        arr->data = NULL;
    }
    arr->size = 0;
    arr->capacity = 0;
}

ByteArray bytearray_copy(const ByteArray *src) {
    ByteArray dst;
    bytearray_init(&dst);
    if (src->size > 0) {
        dst.data = malloc(src->size);
        if (!dst.data) {
            fprintf(stderr, "Fatal error: Memory allocation failed in bytearray_copy\n");
            exit(1);
        }
        memcpy(dst.data, src->data, src->size);
        dst.size = src->size;
        dst.capacity = src->size;
    }
    return dst;
}

void matcharray_init(MatchArray *arr) {
    arr->data = NULL;
    arr->size = 0;
    arr->capacity = 0;
}

void matcharray_push(MatchArray *arr, Match match) {
    if (arr->size >= arr->capacity) {
        size_t new_cap = arr->capacity == 0 ? 16 : arr->capacity * 2;
        Match *new_data = realloc(arr->data, new_cap * sizeof(Match));
        if (!new_data) {
            fprintf(stderr, "Fatal error: Memory allocation failed in matcharray_push\n");
            exit(1);
        }
        arr->data = new_data;
        arr->capacity = new_cap;
    }
    arr->data[arr->size++] = match;
}

void matcharray_clear(MatchArray *arr) {
    arr->size = 0;
}

void matcharray_free(MatchArray *arr) {
    if (arr->data) {
        free(arr->data);
        arr->data = NULL;
    }
    arr->size = 0;
    arr->capacity = 0;
}

/* ========================================================================
 * 差分 Undo/Redo インフラ実装
 * ======================================================================== */

/* --- DiffLog --- */

void difflog_init(DiffLog *log) {
    log->entries  = NULL;
    log->size     = 0;
    log->capacity = 0;
    log->bytes    = 0;
    log->overflow = false;
}

static void diffentry_free(DiffEntry *e) {
    bytearray_free(&e->old_data);
    bytearray_free(&e->new_data);
}

/* --------------------------------------------------------------------
 * difflog_reserve — これから data_bytes バイト分の差分を積んでよいか
 *
 * 記録site(memory_set/insert/delete/overwrite)が ByteArray を組み立てる
 * *前* に呼ぶ。予算を超える場合はここで既存の記録をすべて解放して
 * overflow を立て false を返すので、呼び出し側は差分を組み立てずに
 * 本来の書き換えだけを行う。
 *
 * ByteArray は倍々で伸びるので実使用量は data_bytes の最大2倍になる。
 * 見積りもその安全側(2倍)で取る。
 * -------------------------------------------------------------------- */
bool difflog_reserve(DiffLog *log, size_t data_bytes) {
    if (!log || log->overflow) return false;

    size_t cost = UNDO_ENTRY_COST + data_bytes * 2;
    if (cost > MAX_UNDO_BYTES || log->bytes > MAX_UNDO_BYTES - cost) {
        /* 予算超過: これまでの記録を捨ててメモリを返し、以降このログには
         * 何も積まない。overflow は difflog_free で false に戻るので
         * 解放の後に立てる。 */
        difflog_free(log);
        log->overflow = true;
        return false;
    }
    return true;
}

void difflog_push(DiffLog *log, const DiffEntry *e) {
    if (log->overflow) {
        /* reserve を通さない経路から来た場合の保険。エントリの ByteArray は
         * 呼び出し側が確保済みなのでここで解放してから捨てる。 */
        DiffEntry tmp = *e;
        diffentry_free(&tmp);
        return;
    }
    /* reserve と同じ見積り式で加算する(capacity ではなく size を使う。
     * capacity は倍々成長で予約時の見積りとずれるため)。 */
    log->bytes += UNDO_ENTRY_COST
                + (e->old_data.size + e->new_data.size) * 2;
    if (log->size >= log->capacity) {
        size_t new_cap = log->capacity == 0 ? 8 : log->capacity * 2;
        DiffEntry *p = realloc(log->entries, new_cap * sizeof(DiffEntry));
        if (!p) {
            fprintf(stderr, "Fatal error: Memory allocation failed in difflog_push\n");
            exit(1);
        }
        log->entries  = p;
        log->capacity = new_cap;
    }
    log->entries[log->size++] = *e;
}

void difflog_free(DiffLog *log) {
    for (size_t i = 0; i < log->size; i++) diffentry_free(&log->entries[i]);
    free(log->entries);
    log->entries  = NULL;
    log->size     = 0;
    log->capacity = 0;
    log->bytes    = 0;
    log->overflow = false;
}

/* --- DiffStack --- */

void diffstack_init(DiffStack *stack) {
    stack->data     = NULL;
    stack->size     = 0;
    stack->capacity = 0;
}

void diffstack_push(DiffStack *stack, DiffState *state) {
    if (stack->size >= stack->capacity) {
        size_t new_cap = stack->capacity == 0 ? 16 : stack->capacity * 2;
        DiffState *p = realloc(stack->data, new_cap * sizeof(DiffState));
        if (!p) {
            fprintf(stderr, "Fatal error: Memory allocation failed in diffstack_push\n");
            exit(1);
        }
        stack->data     = p;
        stack->capacity = new_cap;
    }
    stack->data[stack->size++] = *state;
}

DiffState* diffstack_pop(DiffStack *stack) {
    if (stack->size == 0) return NULL;
    return &stack->data[--stack->size];
}

void diffstack_free(DiffStack *stack) {
    for (size_t i = 0; i < stack->size; i++) difflog_free(&stack->data[i].log);
    free(stack->data);
    stack->data     = NULL;
    stack->size     = 0;
    stack->capacity = 0;
}

/* --- 差分適用 --- */

/* diff_log を逆順に逆適用する (undo 用) */
static void apply_diff_inverse(MemoryBuffer *mem, DiffLog *log) {
    for (int i = (int)log->size - 1; i >= 0; i--) {
        DiffEntry *e = &log->entries[i];
        switch (e->op) {
            case DIFF_OVW:
                while (e->pos >= mem->mem.size) bytearray_push(&mem->mem, 0);
                mem->mem.data[e->pos] = e->old_byte;
                /* 操作によって mem が拡張されていた場合は縮める */
                if (e->orig_mem_len < mem->mem.size)
                    mem->mem.size = e->orig_mem_len;
                break;
            case DIFF_OVW_REGION:
                for (size_t j = 0; j < e->old_data.size; j++) {
                    if (e->pos + j < mem->mem.size)
                        mem->mem.data[e->pos + j] = e->old_data.data[j];
                }
                if (e->orig_mem_len < mem->mem.size)
                    mem->mem.size = e->orig_mem_len;
                break;
            case DIFF_INS:
                /* 挿入の逆 = 削除 */
                if (e->new_data.size > 0 &&
                    e->pos < mem->mem.size &&
                    e->pos + e->new_data.size - 1 < mem->mem.size)
                    bytearray_delete(&mem->mem, e->pos,
                                     e->pos + e->new_data.size - 1);
                break;
            case DIFF_DEL:
                /* 削除の逆 = 挿入 */
                bytearray_insert(&mem->mem, e->pos,
                                 e->old_data.data, e->old_data.size);
                break;
        }
    }
}

/* diff_log を順方向に適用する (redo 用) */
static void apply_diff_forward(MemoryBuffer *mem, DiffLog *log) {
    for (size_t i = 0; i < log->size; i++) {
        DiffEntry *e = &log->entries[i];
        switch (e->op) {
            case DIFF_OVW:
                while (e->pos >= mem->mem.size) bytearray_push(&mem->mem, 0);
                mem->mem.data[e->pos] = e->new_byte;
                break;
            case DIFF_OVW_REGION:
                while (e->pos + e->new_data.size > mem->mem.size)
                    bytearray_push(&mem->mem, 0);
                memcpy(mem->mem.data + e->pos,
                       e->new_data.data, e->new_data.size);
                break;
            case DIFF_INS:
                bytearray_insert(&mem->mem, e->pos,
                                 e->new_data.data, e->new_data.size);
                break;
            case DIFF_DEL:
                if (e->old_data.size > 0 &&
                    e->pos < mem->mem.size &&
                    e->pos + e->old_data.size - 1 < mem->mem.size)
                    bytearray_delete(&mem->mem, e->pos,
                                     e->pos + e->old_data.size - 1);
                break;
        }
    }
}



/* ========================================================================
 * Terminal実装
 * ======================================================================== */

void terminal_init(Terminal *term, const char *termcol, BiEditor *editor) {
    strncpy(term->termcol, termcol, sizeof(term->termcol) - 1);
    term->termcol[sizeof(term->termcol) - 1] = '\0';
    int coltab[] = {30, 91, 94, 95, 92, 96, 93, 97};
    int bcoltab[] = {40, 101, 104, 105, 102, 106, 103, 107};
    memcpy(term->coltab, coltab, sizeof(coltab));
    memcpy(term->bcoltab, bcoltab, sizeof(bcoltab));
    term->editor = editor;
    term->force_color = false;
}

bool terminal_scripting(Terminal *term) {
    return term->editor != NULL && term->editor->scriptingflag;
}

void terminal_nocursor(Terminal *term) {
    if (terminal_scripting(term)) return;
    printf("\x1b[?25l");
    fflush(stdout);
}

void terminal_dispcursor(Terminal *term) {
    if (terminal_scripting(term)) return;
    printf("\x1b[?25h");
    fflush(stdout);
}

void terminal_locate(Terminal *term, int x, int y) {
    if (terminal_scripting(term)) return;
    printf("\x1b[%d;%dH", y + 1, x + 1);
    fflush(stdout);
}

void terminal_clear(Terminal *term) {
    if (terminal_scripting(term)) return;
    if (strcmp(term->termcol, "black") == 0)
        printf("\x1b[40m");
    else if (strcmp(term->termcol, "white") == 0)
        printf("\x1b[47m");
    else if (strcmp(term->termcol, "color") == 0)
        printf("\x1b[40m");

    printf("\x1b[2J");
    fflush(stdout);
    terminal_locate(term, 0, 0);
}

/* カーソル位置から行末までを消すエスケープ。表示幅が狭くなった直後に、
 * 前の広い表示の残骸が行末に居座るのを防ぐ。 */
static const char *terminal_eol(Terminal *term) {
    return terminal_scripting(term) ? "" : "\x1b[K";
}

void terminal_clrline(Terminal *term) {
    if (terminal_scripting(term)) return;
    printf("\x1b[2K");
    fflush(stdout);
}

void terminal_rev(Terminal *term) {
    if (terminal_scripting(term) && !term->force_color) return;
    printf("\x1b[7m");
    fflush(stdout);
}

void terminal_revreset(Terminal *term) {
    if (terminal_scripting(term) && !term->force_color) return;
    printf("\x1b[27m");
    fflush(stdout);
}

void terminal_color(Terminal *term, int col1, int col2) {
    if (terminal_scripting(term) && !term->force_color) return;
    if (strcmp(term->termcol, "color") == 0) {
        /* coltab フルカラーモード（UI要素ごとに色が変わる・従来の挙動） */
        printf("\x1b[%d;%dm", term->coltab[col1], term->bcoltab[col2]);
    } else if (strcmp(term->termcol, "black") == 0) {
        /* 黒地に白: fg=白(37), bg=黒(40) 固定 */
        printf("\x1b[37m\x1b[40m");
    } else if (strcmp(term->termcol, "white") == 0) {
        /* 白地に黒: fg=黒(30), bg=白(47) 固定 */
        printf("\x1b[30m\x1b[47m");
    } else {}
        /* else: -t default → カラーエスケープを出力しない（端末本来の色を維持） */
    fflush(stdout);
}

void terminal_resetcolor(Terminal *term) {
    if (terminal_scripting(term) && !term->force_color) return;
    printf("\x1b[0m");
}

void terminal_highlight_color(Terminal *term) {
    if (terminal_scripting(term) && !term->force_color) return;
    printf("\x1b[1;96;44m");
    fflush(stdout);
}

/* [Bug9修正] ターミナルをrawモードに変更中にシグナル(SIGINT等)が来ると
 * tcsetattr(復元)が呼ばれずターミナルがrawモードのままハングする。
 * g_saved_termios に旧設定をコピーしておき、シグナルハンドラで復元する。
 * また tcgetattr の戻り値を確認し、stdin が tty でない場合は raw 変更をスキップする。 */

static struct termios g_saved_termios;
static bool           g_termios_saved = false;

/* [重大な欠陥の修正] bi.py の main() は SIGINT を KeyboardInterrupt として
 * 捕まえ、editor.memory.lastchange が立っていれば <file>.save へ退避保存
 * してから終了する(SIGTERM/SIGHUPはPython側もOSのデフォルト動作＝
 * 保存せず終了なので、そこはC版と元々一致している)。C版はSIGINTでも
 * termios を復元するだけで即座にプロセスを終了しており、未保存の変更が
 * 無条件に失われていた。
 *
 * シグナルハンドラの中では fopen/fwrite 等 async-signal-safe でない処理を
 * 呼んではならないため、ハンドラ自体はフラグを立てるだけにする
 * (CPythonがSIGINTを「バイトコード命令の合間」という安全な地点まで遅らせて
 * からKeyboardInterruptを送出するのと同じ考え方)。実際の退避保存は、
 * ブロッキング呼び出し(getchar/readline/getline)から制御が戻った直後の
 * 安全な地点で editor_check_sigint_emergency_save() を呼んで行う。 */
static volatile sig_atomic_t g_sigint_pending = 0;

/* main() で一度だけ設定する。シグナル到来時に退避保存する対象。 */
static BiEditor  *g_signal_editor   = NULL;
static const char *g_signal_filename = NULL;

static void terminal_restore_on_signal(int sig) {
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_termios);
        g_termios_saved = false;
    }
    if (sig == SIGINT && g_signal_editor != NULL) {
        /* 退避保存が必要かもしれないので、ここでは終了せずフラグだけ立てて
         * 戻る。ブロッキング呼び出しは EINTR で中断されて戻ってくるので、
         * その直後でフラグを確認して安全に保存する。 */
        g_sigint_pending = 1;
        return;
    }
    /* SIGTERM/SIGHUP、または保存対象が未設定の間のSIGINTは、
     * bi.py 側もOSデフォルト動作(保存せず終了)なので揃えて即終了する。 */
    signal(sig, SIG_DFL);
    raise(sig);
}

/* ブロッキング呼び出し(getchar/readline/getline)から戻った直後に呼ぶ。
 * 本体は BiEditor の完全な定義が見えるファイル後方(main関数の直前)に置く。
 * SIGINT保留中なら、変更があれば <file>.save へ退避保存してメッセージを
 * 出し、bi.py の except KeyboardInterrupt と同じ終了コード130で終了する。 */
static void editor_check_sigint_emergency_save(void);

/* main() から一度だけ呼ぶ初期化関数 */
static void terminal_setup_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = terminal_restore_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP,  &sa, NULL);
}

int terminal_getch(void) {
    struct termios new_settings;
    int ch;

    if (tcgetattr(STDIN_FILENO, &g_saved_termios) != 0) {
        /* stdin が tty でない（スクリプトモード等）: rawモード変更をスキップ */
        int c = getchar();
        editor_check_sigint_emergency_save();
        return c;
    }
    g_termios_saved = true;

    /* [重大な欠陥の修正] 従来は ICANON|ECHO だけを落としており、ISIG/IXON/
     * ICRNL 等が有効なままだった。bi.py 側は tty.setraw() を使っており、
     * これは BRKINT/ICRNL/INPCK/ISTRIP/IXON(入力)、OPOST(出力)、
     * CSIZE|PARENB を落として CS8 を立て(制御)、ECHO/ICANON/IEXTEN/ISIG
     * (ローカル)を落とす、という広範な設定変更を行う。この差により:
     *   - ISIG が生きたままだったCは、fedit のキー入力待ち中に Ctrl-C を
     *     押すと SIGINT でプロセスごと終了していた(Pythonは raw な1バイト
     *     0x03 として getch() が返すだけで、キー処理側の判断に委ねられる)。
     *   - IXON が生きたままだったCは、Ctrl-S でソフトウェアフロー制御が
     *     掛かり、Ctrl-Q を押すまで端末がフリーズしたように見えていた。
     *   - ICRNL が生きたままだったCは、端末が送るCR(0x0D)をLF(0x0A)へ
     *     変換してしまい、Pythonが受け取る生のバイトと食い違っていた。
     * tty.setraw() と同じ設定に揃える。 */
    new_settings = g_saved_termios;
    new_settings.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    new_settings.c_oflag &= ~(OPOST);
    new_settings.c_cflag &= ~(CSIZE | PARENB);
    new_settings.c_cflag |= CS8;
    new_settings.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    new_settings.c_cc[VMIN]  = 1;
    new_settings.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &new_settings);

    ch = getchar();

    /* bi.py の getch() は termios.TCSADRAIN で復元する。TCSANOWとの実質的な
     * 差は「未送出の出力を書き切ってから戻すか」だけで、稀な条件でしか
     * 表面化しないが、揃えておく。 */
    tcsetattr(STDIN_FILENO, TCSADRAIN, &g_saved_termios);
    g_termios_saved = false;
    editor_check_sigint_emergency_save();
    return ch;
}

/* ========================================================================
 * MemoryBuffer実装
 * ======================================================================== */

void memory_init(MemoryBuffer *mem) {
    bytearray_init(&mem->mem);
    bytearray_init(&mem->yank);
    for (int i = 0; i < 26; i++) {
        mem->mark[i] = UNKNOWN;
    }
    mem->modified     = false;
    mem->lastchange   = false;
    mem->current_diff = NULL;
}

uint8_t memory_read(MemoryBuffer *mem, size_t addr) {
    if (addr >= mem->mem.size) return 0;
    return mem->mem.data[addr];
}

void memory_set(MemoryBuffer *mem, size_t addr, uint8_t data) {
    /* address-gap-hang 対策: addr がバッファ末尾よりはるか先だと、1バイト
     * ずつ push するこの while ループが事実上終わらない(例: ユーザーが
     * 桁を打ち間違えて2^62相当のアドレスを指定した場合、ハングする)。
     * MAX_FILL_SIZE を超える一括拡張は行わず、安全側に倒して何もしない
     * (bi.py が MemoryError を捕まえて "Memory overflow." で即座に
     * 拒否するのと同じ意図。呼び出し側にエラー文字列を返す経路が
     * 無いため、ここでは無警告の安全な no-op とする)。 */
    if (addr >= mem->mem.size &&
        addr - mem->mem.size > MAX_FILL_SIZE) {
        return;
    }
    size_t orig_len = mem->mem.size;
    while (addr >= mem->mem.size) {
        bytearray_push(&mem->mem, 0);
    }
    if (mem->current_diff && difflog_reserve(mem->current_diff, 0)) {
        DiffEntry e;
        memset(&e, 0, sizeof(e));
        e.op           = DIFF_OVW;
        e.pos          = addr;
        e.orig_mem_len = orig_len;
        e.old_byte     = mem->mem.data[addr];
        e.new_byte     = data & 0xFF;
        bytearray_init(&e.old_data);
        bytearray_init(&e.new_data);
        difflog_push(mem->current_diff, &e);
    }
    mem->mem.data[addr] = data & 0xFF;
    mem->modified     = true;
    mem->lastchange   = true;
}

void memory_insert(MemoryBuffer *mem, size_t start, const uint8_t *data, size_t len) {
    /* address-gap-hang 対策(memory_set と同じ理由)。この関数は diff ログの
     * 0埋め記録と bytearray_insert 内部の0埋めで、ギャップ分だけ1バイト
     * ずつ push するループを二重に持つため、巨大な start では両方が
     * ハングし得る。呼び出し前に安全側の no-op へ倒す。 */
    if (start > mem->mem.size &&
        start - mem->mem.size > MAX_FILL_SIZE) {
        return;
    }
    /* 末尾を超える挿入では 0埋めギャップ分も new_data に積むので、
     * 予算の見積りにもギャップを含める。 */
    size_t ins_rec = len + (start > mem->mem.size ? start - mem->mem.size : 0);
    if (mem->current_diff && len > 0 &&
        difflog_reserve(mem->current_diff, ins_rec)) {
        DiffEntry e;
        memset(&e, 0, sizeof(e));
        e.op           = DIFF_INS;
        e.orig_mem_len = mem->mem.size;
        bytearray_init(&e.old_data);
        bytearray_init(&e.new_data);
        if (start > mem->mem.size) {
            /* 末尾を超える挿入: bytearray_insert が N..start-1 を 0 埋めする。
             * 差分には「0埋め分 + data」を旧末尾 (mem.size) から記録しないと、
             * apply_diff_inverse の DIFF_INS(=区間削除) で 0埋め分が残り、
             * undo が完全に元へ戻らない。bi.py insmem と同一の対応。 */
            size_t gap = start - mem->mem.size;
            e.pos = mem->mem.size;
            for (size_t i = 0; i < gap; i++) bytearray_push(&e.new_data, 0);
            for (size_t i = 0; i < len; i++) bytearray_push(&e.new_data, data[i]);
        } else {
            e.pos = start;
            for (size_t i = 0; i < len; i++) bytearray_push(&e.new_data, data[i]);
        }
        difflog_push(mem->current_diff, &e);
    }
    bytearray_insert(&mem->mem, start, data, len);
    mem->modified   = true;
    mem->lastchange = true;
}

bool memory_delete(MemoryBuffer *mem, size_t start, size_t end, bool yf,
                   size_t (*yank_func)(MemoryBuffer*, size_t, size_t)) {
    size_t length = end - start + 1;
    /* Fix: mem.size==0 のとき mem.size-1 が size_t アンダーフローする */
    if (length == 0 || mem->mem.size == 0 || start >= mem->mem.size || end >= mem->mem.size) return false;
    
    if (mem->current_diff && difflog_reserve(mem->current_diff, length)) {
        DiffEntry e;
        memset(&e, 0, sizeof(e));
        e.op           = DIFF_DEL;
        e.pos          = start;
        e.orig_mem_len = mem->mem.size;
        bytearray_init(&e.old_data);
        bytearray_init(&e.new_data);
        for (size_t i = start; i <= end && i < mem->mem.size; i++)
            bytearray_push(&e.old_data, mem->mem.data[i]);
        difflog_push(mem->current_diff, &e);
    }

    if (yf && yank_func) {
        yank_func(mem, start, end);
    }
    
    bytearray_delete(&mem->mem, start, end);
    mem->lastchange = true;
    mem->modified   = true;
    return true;
}

size_t memory_yank(MemoryBuffer *mem, size_t start, size_t end) {
    size_t length = end - start + 1;
    if (length == 0 || start >= mem->mem.size) return 0;
    
    bytearray_free(&mem->yank);
    bytearray_init(&mem->yank);
    
    size_t cnt = 0;
    for (size_t j = start; j <= end && j < mem->mem.size; j++) {
        bytearray_push(&mem->yank, mem->mem.data[j]);
        cnt++;
    }
    return cnt;
}

void memory_overwrite(MemoryBuffer *mem, size_t start, const uint8_t *data, size_t len) {
    if (len == 0) return;
    /* address-gap-hang 対策(memory_set/memory_insert と同じ理由)。
     * start が SIZE_MAX 近傍の巨大値だと "start + len" が size_t で
     * 回り込み、以下のガードも末尾の memcpy も間違った(小さな)値で
     * 判定・実行してしまい、生の巨大な start へワイルドポインタ書き込み
     * が発生する。加算前に start 単体でまずギャップ超過を判定し、
     * 続けてオーバーフローそのものも検出してから初めて start + len を
     * 計算する。 */
    if (start > mem->mem.size &&
        start - mem->mem.size > MAX_FILL_SIZE) {
        return;
    }
    if (len > SIZE_MAX - start) {
        return;
    }
    if (start + len > mem->mem.size &&
        (start + len) - mem->mem.size > MAX_FILL_SIZE) {
        return;
    }
    
    /* OVW_REGION は old_data と new_data の両方を持つので len の2倍。 */
    if (mem->current_diff && difflog_reserve(mem->current_diff, len * 2)) {
        DiffEntry e;
        memset(&e, 0, sizeof(e));
        e.op           = DIFF_OVW_REGION;
        e.pos          = start;
        e.orig_mem_len = mem->mem.size;
        bytearray_init(&e.old_data);
        bytearray_init(&e.new_data);
        /* 変更前領域を保存 (拡張予定分は 0 で補完) */
        for (size_t i = 0; i < len; i++) {
            uint8_t old = (start + i < mem->mem.size) ? mem->mem.data[start + i] : 0;
            bytearray_push(&e.old_data, old);
        }
        for (size_t i = 0; i < len; i++)
            bytearray_push(&e.new_data, data[i]);
        difflog_push(mem->current_diff, &e);
    }

    while (start + len > mem->mem.size) {
        bytearray_push(&mem->mem, 0);
    }
    
    memcpy(mem->mem.data + start, data, len);
    mem->lastchange = true;
    mem->modified   = true;
}

void memory_free(MemoryBuffer *mem) {
    bytearray_free(&mem->mem);
    bytearray_free(&mem->yank);
}

/* ========================================================================
 * SearchEngine実装
 * ======================================================================== */

void search_init(SearchEngine *search, MemoryBuffer *mem, Display *disp, BiEditor *editor) {
    search->memory = mem;
    search->display = disp;
    search->editor = editor;
    bytearray_init(&search->smem);
    search->regexp = false;
    search->remem[0] = '\0';
    search->span = 0;
    search->nff = true;
    matcharray_init(&search->regex_cache);
    search->regex_cache_valid = false;
    search->regex_cache_error = false;
}

/* 新しい検索操作の開始時に呼ぶ: search_hitre() の全マッチキャッシュを無効化する。
 * search_next/search_last/search_all はどれもバッファ内の各位置に対して
 * search_hitre(addr) を1バイトずつ呼び出す構造になっているため、これを呼ばずに
 * 放置するとバッファ編集後も古いキャッシュを参照してしまう。 */
void search_begin_scan(SearchEngine *search) {
    search->regex_cache_valid = false;
    search->regex_cache_error = false;
    matcharray_clear(&search->regex_cache);
}

int search_hit(SearchEngine *search, size_t addr) {
    for (size_t i = 0; i < search->smem.size; i++) {
        if (addr + i < search->memory->mem.size &&
            search->memory->mem.data[addr + i] == search->smem.data[i]) {
            continue;
        } else {
            return 0;
        }
    }
    return 1;
}

/* バッファ全体を対象に一度だけマッチ位置を走査してキャッシュする。
 *
 * [破綻点修正] 旧実装は search_hitre(addr) が呼ばれるたびに addr から
 * RELEN(=128)バイトだけを切り出して regexec() を試みていた。
 * search_next/search_last/search_all はこれをバッファの全アドレスに対して
 * 1バイトずつ呼び出すため、パターンの後半に必要な文字が128バイトより先に
 * ある場合（例: "A+END" で A が129個以上続く場合）は絶対にマッチできず、
 * 128バイトを超えて検索することが構造的に不可能だった。
 *
 * 修正: GNU拡張の REG_STARTEND を使い、バッファ全体（NUL終端を必要としない
 * ため埋め込みNULバイトも安全に扱える）に対して regexec() を1回だけ走査し、
 * 見つかった全マッチの開始位置と長さを regex_cache に記録する。
 * search_hitre() はこのキャッシュを二分探索で参照するだけになるため、
 * 長さの制限なく正しくマッチでき、かつ旧実装より高速になる。 */
static void search_build_regex_cache(SearchEngine *search) {
    matcharray_clear(&search->regex_cache);
    search->regex_cache_error = false;

    if (search->remem[0] == '\0') return;

    /* [Bug8修正] 継承: regcomp/regfree の呼び出しごとの再コンパイルを避ける
     * static キャッシュ。パターンが変化したときのみ再コンパイルする。 */
    /* [Bug: remem-truncation 修正] remem と同じ LINE_MAX_SIZE に統一
     * （旧512バイトのままだと remem 側を直しても本関数側で再度切り詰められる）。 */
    static char    s_cached_pattern[LINE_MAX_SIZE] = "";
    static regex_t s_cached_regex;
    static bool    s_regex_valid = false;

    if (!s_regex_valid || strcmp(s_cached_pattern, search->remem) != 0) {
        if (s_regex_valid) {
            regfree(&s_cached_regex);
            s_regex_valid = false;
        }
        if (regcomp(&s_cached_regex, search->remem, REG_EXTENDED) != 0) {
            search->regex_cache_error = true;
            return;
        }
        strncpy(s_cached_pattern, search->remem, sizeof(s_cached_pattern) - 1);
        s_cached_pattern[sizeof(s_cached_pattern) - 1] = '\0';
        s_regex_valid = true;
    }

    size_t mem_len = search->memory->mem.size;
    if (mem_len == 0) return;

    /* [修正] REG_STARTEND はNUL終端を要求しないが、glibcのregexec実装は
     * rm_eo ちょうどより何バイトか先まで読みに行くことがある（AddressSanitizer
     * でheap-buffer-overflowとして実証済み。ファイルサイズや実行経路によらず
     * 常に再現した）。一方 search->memory->mem.data はbytearray_pushで確保
     * されており、末尾に安全な余白が保証されているとは限らない。そこで
     * 余白が無いときだけ十分な余白を持つ一時バッファのコピーを作る。 */
    #define REGEXEC_SAFETY_PAD 64
    /* [高速化] bytearray_push/insert は容量を倍々(最低16、以後2倍)で
     * 確保するため、ちょうど容量境界に当たった直後を除けば capacity は
     * size よりかなり大きく、末尾に REGEXEC_SAFETY_PAD 分の余白が既に
     * ある場合がほとんど。この関数は n/N のたびや編集のたびにキャッシュ
     * ごと呼ばれるため、数百MB級のファイルでは呼び出しごとの全体
     * malloc+memcpy が無視できないコストになっていた。余白が既にある
     * ときはライブバッファをそのまま regexec に渡してコピーを省き、
     * 余白が足りない(size==capacity ぎりぎり)ときだけ従来どおり安全な
     * 余白付きの一時コピーを作る。どちらの経路でもライブバッファの
     * size 未満の中身は一切書き換えない。 */
    char *base_buf = NULL;   /* 一時コピーを使った場合のみ非NULL(解放用) */
    const char *base;
    if (search->memory->mem.capacity - mem_len >= REGEXEC_SAFETY_PAD) {
        base = (const char *)search->memory->mem.data;
    } else {
        base_buf = malloc(mem_len + REGEXEC_SAFETY_PAD);
        if (!base_buf) {
            search->regex_cache_error = true;
            return;
        }
        memcpy(base_buf, search->memory->mem.data, mem_len);
        memset(base_buf + mem_len, 0, REGEXEC_SAFETY_PAD);
        base = base_buf;
    }

    size_t pos = 0;
    while (pos <= mem_len) {
        regmatch_t m;
        m.rm_so = (regoff_t)pos;
        m.rm_eo = (regoff_t)mem_len;
        if (regexec(&s_cached_regex, base, 1, &m, REG_STARTEND) != 0) {
            break;  /* これ以上マッチなし */
        }
        size_t match_start = (size_t)m.rm_so;
        size_t match_len   = (size_t)(m.rm_eo - m.rm_so);
        Match rec;
        rec.pos = match_start;
        rec.len = match_len;
        matcharray_push(&search->regex_cache, rec);
        /* 次の探索開始位置。ゼロ幅マッチ(例: "a*")で無限ループしないよう
         * 最低でも1バイトは進める。 */
        pos = match_start + (match_len > 0 ? match_len : 1);
    }
    free(base_buf);
    #undef REGEXEC_SAFETY_PAD
}

int search_hitre(SearchEngine *search, size_t addr) {
    if (search->remem[0] == '\0') return -1;

    if (!search->regex_cache_valid) {
        search_build_regex_cache(search);
        search->regex_cache_valid = true;
    }
    if (search->regex_cache_error) return -1;
    /* [重大な欠陥の修正] addr がバッファ範囲外なら即 -1(検索失敗として中断)
     * を返していたが、bi.py の hitre() は範囲外の addr でも単に
     * self._regex_matches.get(addr) が None になり 0(不一致・継続)を返す
     * だけで、呼び出し元のラップアラウンドに任せる。この差により、
     * search_next(fp=display_fpos()+1, ...) がカーソルをファイル末尾に
     * 置いた状態で呼ばれた場合(fp==mem_len、範囲外)、C版だけが即座に
     * 検索失敗として中断し、以前にマッチがあってもラップアラウンドせずに
     * "Not found" になっていた。範囲外の addr は cache 中のどの pos とも
     * 一致しないため、下の二分探索は自然に 0 を返す。専用チェックは不要。 */

    /* regex_cache は pos 昇順で構築されるため二分探索できる */
    MatchArray *cache = &search->regex_cache;
    size_t lo = 0, hi = cache->size;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cache->data[mid].pos < addr) lo = mid + 1;
        else hi = mid;
    }
    if (lo < cache->size && cache->data[lo].pos == addr) {
        search->span = cache->data[lo].len;
        return 1;
    }
    return 0;
}

size_t search_next(SearchEngine *search, size_t fp, size_t mem_len) {
    /* Fix: Python版と同様、空ファイルでは即座に返す。
     * mem_len==0 のまま処理を続けると fp+1=1 が start となり、
     * wrap後の curpos=0 が start と一致せず無限ループまたは
     * search_hitre 内の size_t アンダーフローでセグフォが起きる。 */
    if (mem_len == 0) {
        display_clrmm(search->display);
        return (size_t)-1;
    }
    search_begin_scan(search);
    size_t curpos = fp;
    size_t start = fp;
    bool wrapped = false;

    if (!search->regexp && search->smem.size == 0) {
        return (size_t)-1;
    }

    // Wait.メッセージを表示
    display_stdmm_wait(search->display, "Wait.", search->editor->scriptingflag, search->editor->verbose);
    
    while (true) {
        int f = search->regexp ? search_hitre(search, curpos) : search_hit(search, curpos);
        
        if (f == 1) {
            if (wrapped==false)
                display_clrmm(search->display);
            return curpos;
        } else if (f < 0) {
            if (wrapped==false)
                display_clrmm(search->display);
            return (size_t)-1;
        }
        
        curpos++;
        
        if (curpos >= mem_len) {
            if (search->nff) {
                if (!wrapped) {
                    // 最初のwrap around
                    display_stdmm_wait(search->display, 
                        "Search reached BOTTOM, wrap around to TOP.",
                        search->editor->scriptingflag,
                        search->editor->verbose);
                    wrapped = true;
                }
                curpos = 0;
            } else {
                display_clrmm(search->display);
                return (size_t)-1;
            }
        }
        
        if (curpos == start) {
            //display_clrmm(search->display);
            return (size_t)-1;
        }
    }
}

size_t search_last(SearchEngine *search, size_t fp, size_t mem_len) {
    bool wrapped = false;
    /* fp が mem_len 以上（size_t アンダーフローで巨大値になった場合を含む）のとき、
     * 末尾バイトから検索を開始する。これにより呼び出し側で 0-1 のアンダーフローが
     * 起きても正しく末尾折り返し検索になる。 */
    if (mem_len == 0) return (size_t)-1;
    if (!search->regexp && search->smem.size == 0) return (size_t)-1;
    search_begin_scan(search);
    /* bi.py の searchlast() (`if fp < 0: fp = mem_len - 1`) と同じく、
     * 開始位置の補正だけでは wrapped を立てない。ここで立てると「Wait.」
     * 表示が抑制され、ヒットしても display_clrmm が呼ばれなくなり、
     * 実際に検索をやり直して一周した場合と見分けが付かなくなる。 */
    if (fp >= mem_len) {
        fp = mem_len - 1;
    }

    size_t curpos = fp;
    size_t start = fp;
    
    // Wait.メッセージを表示
    if (!wrapped) {
        display_stdmm_wait(search->display, "Wait.", search->editor->scriptingflag, search->editor->verbose);
    }
    
    while (true) {
        int f = search->regexp ? search_hitre(search, curpos) : search_hit(search, curpos);
        
        if (f == 1) {
            if (wrapped==false)
                display_clrmm(search->display);
            return curpos;
        } else if (f < 0) {
            if (wrapped==false)
                display_clrmm(search->display);
            return (size_t)-1;
        }
        
        if (curpos == 0) {
            display_stdmm_wait(search->display, 
                "Search reached TOP, wrap around to BOTTOM.",
                search->editor->scriptingflag,
                search->editor->verbose);
            wrapped=true;
            curpos = mem_len > 0 ? mem_len - 1 : 0;
        } else {
            curpos--;
        }
        
        if (curpos == start) {
            //display_clrmm(search->display);
            return (size_t)-1;
        }
    }
}

void search_all(SearchEngine *search, size_t mem_len, MatchArray *matches) {
    matcharray_clear(matches);

    if (!search->regexp && search->smem.size == 0) {
        return;
    }
    search_begin_scan(search);

    // Wait.メッセージを表示
    display_stdmm_wait(search->display, "Wait.", search->editor->scriptingflag, search->editor->verbose);
    
    size_t curpos = 0;
    size_t max_results = 10000;
    
    while (curpos < mem_len && matches->size < max_results) {
        int f = search->regexp ? search_hitre(search, curpos) : search_hit(search, curpos);
        
        if (f == 1) {
            Match m;
            m.pos = curpos;
            m.len = search->regexp ? search->span : search->smem.size;
            matcharray_push(matches, m);
            curpos += (m.len > 0) ? m.len : 1;
        } else if (f < 0) {
            break;
        } else {
            curpos++;
        }
    }
    
    display_clrmm(search->display);
}

void search_free(SearchEngine *search) {
    bytearray_free(&search->smem);
    matcharray_free(&search->regex_cache);
}

/* ========================================================================
 * Display実装
 * ======================================================================== */

void display_init(Display *disp, Terminal *term, MemoryBuffer *mem) {
    disp->term = term;
    disp->memory = mem;
    disp->homeaddr = 0;
    disp->curx = 0;
    disp->cury = 0;
    disp->utf8 = false;
    disp->repsw = 0;
    disp->insmod = false;
    disp->error_occurred = false;
    matcharray_init(&disp->highlight_ranges);
}

size_t display_fpos(Display *disp) {
    return disp->homeaddr + disp->curx / 2 + disp->cury * g_bpl;
}

void display_jump(Display *disp, size_t addr) {
    if (addr < disp->homeaddr || addr >= disp->homeaddr + LENONSCR) {
        disp->homeaddr = addr - (addr % (size_t)(g_bpl * 16));
    }
    size_t i = addr - disp->homeaddr;
    disp->curx = (int)(i % (size_t)g_bpl) * 2;
    disp->cury = (int)(i / (size_t)g_bpl);
}

bool display_is_highlighted(Display *disp, size_t addr) {
    for (size_t i = 0; i < disp->highlight_ranges.size; i++) {
        Match *m = &disp->highlight_ranges.data[i];
        if (addr >= m->pos && addr < m->pos + m->len) {
            return true;
        }
    }
    return false;
}

int display_printchar(Display *disp, size_t a) {
    if (a >= disp->memory->mem.size) {
        printf("~");
        return 1;
    }
    
    uint8_t byte = disp->memory->mem.data[a];
    
    if (disp->utf8) {
        // UTF-8モード
        if (byte < 0x80 || (byte >= 0x80 && byte <= 0xBF) || byte >= 0xF8) {
            // ASCII or continuation byte or invalid
            printf("%c", (byte >= 0x20 && byte <= 0x7E) ? byte : '.');
            return 1;
        } else if (byte >= 0xC0 && byte <= 0xDF) {
            // 2-byte UTF-8
            if (a + 1 < disp->memory->mem.size) {
                uint8_t bytes[2] = {disp->memory->mem.data[a], disp->memory->mem.data[a + 1]};
                // UTF-8として妥当かチェック
                if ((bytes[1] & 0xC0) == 0x80) {
                    // 妥当なUTF-8
                    char utf8str[3] = {bytes[0], bytes[1], 0};
                    /* [#7b修正] 2バイト=2桁ぶんに揃えるため末尾空白1つ(3/4バイト分岐と同様の整列) */
                    printf("%s ", utf8str);
                    return 2;
                }
            }
            printf(".");
            return 1;
        } else if (byte >= 0xE0 && byte <= 0xEF) {
            // 3-byte UTF-8
            if (a + 2 < disp->memory->mem.size) {
                uint8_t bytes[3] = {
                    disp->memory->mem.data[a],
                    disp->memory->mem.data[a + 1],
                    disp->memory->mem.data[a + 2]
                };
                if ((bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80) {
                    char utf8str[4] = {bytes[0], bytes[1], bytes[2], 0};
                    printf("%s ", utf8str);
                    return 3;
                }
            }
            printf(".");
            return 1;
        } else if (byte >= 0xF0 && byte <= 0xF7) {
            // 4-byte UTF-8
            if (a + 3 < disp->memory->mem.size) {
                uint8_t bytes[4] = {
                    disp->memory->mem.data[a],
                    disp->memory->mem.data[a + 1],
                    disp->memory->mem.data[a + 2],
                    disp->memory->mem.data[a + 3]
                };
                if ((bytes[1] & 0xC0) == 0x80 && (bytes[2] & 0xC0) == 0x80 && (bytes[3] & 0xC0) == 0x80) {
                    char utf8str[5] = {bytes[0], bytes[1], bytes[2], bytes[3], 0};
                    printf("%s  ", utf8str);
                    return 4;
                }
            }
            printf(".");
            return 1;
        }
    }
    
    // 非UTF-8モードまたはUTF-8として無効
    printf("%c", (byte >= 0x20 && byte <= 0x7E) ? byte : '.');
    return 1;
}

/* row 行目の先頭へ移動し、端末幅で切り詰めてから行末まで消して描く。
 * 改行に頼って行を送ると、行が折り返したときに以降の行が1行ずつ
 * 押し下げられて表示が重なるため、必ず絶対位置で描く。 */
static void display_putline(Display *disp, int row, const char *text) {
    terminal_locate(disp->term, 0, row);
    printf("%.*s%s", g_scr_cols, text, terminal_eol(disp->term));
}

void display_repaint(Display *disp, const char *filename) {
    update_screen_size();   /* リサイズに追従 */
    // Print title
    terminal_locate(disp->term, 0, 0);
    terminal_color(disp->term, 6, 0);
    if (g_bpl == 8) {
        /* 幅が狭いので 1 文字フラグに圧縮し、ヘッダー行の ASCII 欄
         * "01234567" の "6"/"7" の桁 (13 + 3*8 + 6 = 43 / 44) の
         * 真上に来るよう配置する。
         *   1行目: utf8 = u/a ("6" の桁)  モード = o/i ("7" の桁)
         *   2行目: modified = m/n ("7" の桁) */
        char t8[128];
        snprintf(t8, sizeof(t8), "%-43s%c%c", "bi C 3.5.4 by Taisuke Maekawa",
                 disp->utf8 ? 'u' : 'a', disp->insmod ? 'i' : 'o');
        display_putline(disp, 0, t8);
        terminal_color(disp->term, 5, 0);
        char fn8[31];
        strncpy(fn8, filename, 30);
        fn8[30] = '\0';
        snprintf(t8, sizeof(t8), "%-30s%12zu  %c", fn8, disp->memory->mem.size,
                 disp->memory->modified ? 'm' : 'n');
        display_putline(disp, 1, t8);
    } else {
    char tw[160];
    snprintf(tw, sizeof(tw),
             "bi C version 3.5.4 by Taisuke Maekawa           utf8mode:%s     %s",
             disp->utf8 ? "on " : "off",
             disp->insmod ? "insert   " : "overwrite");
    display_putline(disp, 0, tw);
    
    terminal_color(disp->term, 5, 0);
    char fn[36];
    strncpy(fn, filename, 35);
    fn[35] = '\0';
    snprintf(tw, sizeof(tw), "file:[%-35s] length:%zu bytes [%smodified]",
             fn, disp->memory->mem.size, disp->memory->modified ? "" : "not ");
    display_putline(disp, 1, tw);
    }
    
    // Print header
    terminal_nocursor(disp->term);
    terminal_locate(disp->term, 0, 2);
    terminal_color(disp->term, 4, 0);
    char hdr[128];
    size_t hl = (size_t)snprintf(hdr, sizeof(hdr), "OFFSET       ");
    for (int i = 0; i < g_bpl && hl + 4 < sizeof(hdr); i++)
        hl += (size_t)snprintf(hdr + hl, sizeof(hdr) - hl, "+%X ", i);
    for (int i = 0; i < g_bpl && hl + 2 < sizeof(hdr); i++)
        hl += (size_t)snprintf(hdr + hl, sizeof(hdr) - hl, "%X", i);
    display_putline(disp, 2, hdr);
    
    // Print hex dump
    terminal_color(disp->term, 7, 0);
    for (int y = 0; y < LENONSCR / g_bpl; y++) {
        terminal_color(disp->term, 5, 0);
        terminal_locate(disp->term, 0, 3 + y);
        printf("%012zX ", disp->homeaddr + (size_t)y * g_bpl + g_partial.offset);
        
        // Hex part
        for (int i = 0; i < g_bpl; i++) {
            size_t a = (size_t)y * g_bpl + i + disp->homeaddr;
            bool in_hl = disp->highlight_ranges.size > 0 && display_is_highlighted(disp, a);
            
            if (in_hl) {
                terminal_highlight_color(disp->term);
                if (a >= disp->memory->mem.size) {
                    printf("~~");
                } else {
                    printf("%02X", disp->memory->mem.data[a]);
                }
                terminal_resetcolor(disp->term);
                terminal_color(disp->term, 7, 0);
                printf(" ");
            } else {
                terminal_color(disp->term, 7, 0);
                if (a >= disp->memory->mem.size) {
                    printf("~~ ");
                } else {
                    printf("%02X ", disp->memory->mem.data[a]);
                }
            }
        }
        
        // ASCII/UTF-8 part - 黄色に変更
        terminal_color(disp->term, 6, 0);  // 黄色（coltab[6]=3）
        if (disp->utf8) {
            // UTF-8モード
            int col = 0;
            for (int i = 0; i < g_bpl && col < g_bpl; ) {
                size_t a = (size_t)y * g_bpl + i + disp->homeaddr;
                bool in_hl = disp->highlight_ranges.size > 0 && display_is_highlighted(disp, a);
                
                if (in_hl) {
                    terminal_highlight_color(disp->term);
                }
                
                int len = display_printchar(disp, a);
                
                if (in_hl) {
                    terminal_resetcolor(disp->term);
                    terminal_color(disp->term, 6, 0);
                }
                
                i += len;
                col++;
            }
            // 残りを空白で埋める
            while (col < g_bpl) {
                printf(" ");
                col++;
            }
        } else {
            // 通常モード
            for (int i = 0; i < g_bpl; i++) {
                size_t a = (size_t)y * g_bpl + i + disp->homeaddr;
                bool in_hl = disp->highlight_ranges.size > 0 && display_is_highlighted(disp, a);
                
                if (in_hl) {
                    terminal_highlight_color(disp->term);
                }
                
                display_printchar(disp, a);
                
                if (in_hl) {
                    terminal_resetcolor(disp->term);
                    terminal_color(disp->term, 6, 0);
                }
            }
        }
        printf("%s", terminal_eol(disp->term));
    }
}

void display_printdata(Display *disp) {
    size_t addr = display_fpos(disp);
    size_t file_addr = addr + g_partial.offset;  /* 実ファイル上のアドレス */
    uint8_t a = memory_read(disp->memory, addr);
    
    /* ---- 行: カーソル位置のバイト詳細 ---- */
    terminal_color(disp->term, 6, 0);
    char s[4] = ".";
    if (a < 0x20) {
        snprintf(s, sizeof(s), "^%c", a + '@');
    } else if (a > 0x7E) {
        strcpy(s, ".");
    } else {
        snprintf(s, sizeof(s), "'%c'", a);
    }
    
    /* 末尾をスペースで埋めたり幅を超えたりすると、最下行で折り返して
     * 画面がスクロールし、上のタイトル行がずれて重なって見える。
     * display_putline() で端末幅に切り詰め、余りは行末消去で片付ける。 */
    char det[128];
    if (addr < disp->memory->mem.size) {
        char bits[9];
        for (int i = 0; i < 8; i++) bits[i] = (char)('0' + ((a >> (7 - i)) & 1));
        bits[8] = '\0';
        snprintf(det, sizeof(det), "%012zX : 0x%02X 0b%s 0o%03o %d %s",
                 file_addr, a, bits, a, a, s);
    } else {
        snprintf(det, sizeof(det), "%012zX : ~~", file_addr);
    }
    display_putline(disp, BOTTOMLN + 1, det);

    /* PARTIALステータス: 25行以上のとき BOTTOMLN+2 に独立表示、それ以外は BOTTOMLN+1 に上書き */
    int partial_row = g_has_partial_row ? BOTTOMLN + 2 : BOTTOMLN + 1;
    if (g_partial.active) {
        terminal_color(disp->term, 6, 0);
        /* g_partial.length は元の読込長(writefile_partial のtail算出に使う)なので
         * 変更せず、表示は編集後の現在のバッファ長を見せる。 */
        size_t cur_len = disp->memory->mem.size;
        char pst[160];
        /* 狭幅時は見出しを詰め、末尾の単位も省いて 1 行に収める */
        bool narrow = (g_bpl == 8);
        snprintf(pst, sizeof(pst),
                 " %s%s0x%012zX  %s0x%zX(%zu)%s",
                 narrow ? "PART " : "PARTIAL  ",
                 narrow ? "ofs:" : "file_offset:",
                 g_partial.offset,
                 narrow ? "len:" : "length:",
                 cur_len, cur_len,
                 narrow ? "" : " bytes");
        display_putline(disp, partial_row, pst);
    } else if (g_has_partial_row) {
        terminal_locate(disp->term, 0, partial_row);
        terminal_clrline(disp->term);
    }

    fflush(stdout);
}

void display_clrmm(Display *disp) {
    terminal_locate(disp->term, 0, BOTTOMLN);
    terminal_color(disp->term, 6, 0);
    terminal_clrline(disp->term);
}

void display_stdmm(Display *disp, const char *msg, bool scripting, bool verbose) {
    if (scripting) {
        if (verbose) {
            printf("%s\n", msg);
        }
    } else {
        display_clrmm(disp);
        terminal_color(disp->term, 4, 0);
        terminal_locate(disp->term, 0, BOTTOMLN);
        printf(" %s", msg);
        fflush(stdout);
    }
}

void display_stdmm_wait(Display *disp, const char *msg, bool scripting, bool verbose) {
    if (scripting && !verbose) {
        return;  // スクリプト中で非verboseの場合は表示しない
    }
    if (scripting && verbose) {
        printf("%s\n", msg);
    } else {
        display_clrmm(disp);
        terminal_color(disp->term, 4, 0);
        terminal_locate(disp->term, 0, BOTTOMLN);
        printf(" %s", msg);
        fflush(stdout);
    }
}

/* --------------------------------------------------------------------
 * display_warnmm — 操作は成功しているが必ず伝えるべき事柄を出す
 *
 * display_stdmm はスクリプト中 -v 無しだと沈黙するので、undo 履歴の
 * 破棄のような「黙って起きると困る」通知には使えない。
 * display_stderr は error_occurred を立ててスクリプトやマルチ
 * ステートメントを打ち切ってしまうので、これも使えない。
 * その中間として、常に出すが処理は止めない経路を用意する。
 * -------------------------------------------------------------------- */
void display_warnmm(Display *disp, const char *msg, bool scripting, bool verbose) {
    (void)verbose;   /* -v の有無によらず常に出す */
    if (scripting) {
        /* stdout はパイプ時ブロックバッファなので、先に流しておかないと
         * この警告が直前の通常メッセージより前に現れて順序が狂う
         * (bi.py 側と出力順を揃えるため)。 */
        fflush(stdout);
        fprintf(stderr, "%s\n", msg);
    } else {
        display_clrmm(disp);
        terminal_color(disp->term, 3, 0);
        terminal_locate(disp->term, 0, BOTTOMLN);
        printf(" %s", msg);
        fflush(stdout);
    }
}

void display_stderr(Display *disp, const char *msg, bool scripting, bool verbose) {
    disp->error_occurred = true;
    if (scripting) {
        fprintf(stderr, "%s\n", msg);
    } else {
        display_clrmm(disp);
        terminal_color(disp->term, 3, 0);  // マゼンタ色でエラー表示
        terminal_locate(disp->term, 0, BOTTOMLN);
        printf(" %s", msg);
        fflush(stdout);
    }
}

void display_free(Display *disp) {
    matcharray_free(&disp->highlight_ranges);
}

/* ========================================================================
 * Parser実装
 * ======================================================================== */

void parser_init(Parser *parser, MemoryBuffer *mem, Display *disp) {
    parser->memory = mem;
    parser->display = disp;
    parser->expr_error = false;
}

size_t parser_skipspc(const char *s, size_t idx) {
    while (s[idx] && s[idx] == ' ') {
        idx++;
    }
    return idx;
}

/* 内部のバッファ相対アドレスをファイル絶対アドレスへ変換する。
 *
 * コマンドラインのアドレスはファイル絶対値で与える仕様であり、
 * parse_range_command が一律に g_partial.offset を引いてバッファ相対へ
 * 戻す。ところが '$' / '.' / マークはもともとバッファ相対の内部値を
 * 返していたため、パーシャル編集中に offset が二重に引かれて範囲が
 * 先頭 1 バイトへ潰れていた。ここで絶対値へ揃え、引き算を 1 回だけに
 * する。(bi.py の Parser.to_abs と同一仕様) */
static uint64_t parser_to_abs(uint64_t v) {
    if (g_partial.active && g_partial.offset > 0) {
        return v + g_partial.offset;
    }
    return v;
}

uint64_t parser_get_value(Parser *parser, const char *s, size_t *idx) {
    if (!s[*idx]) return UNKNOWN;
    
    *idx = parser_skipspc(s, *idx);
    char ch = s[*idx];
    uint64_t v = 0;
    
    if (ch == '$') {
        (*idx)++;
        v = parser->memory->mem.size > 0 ? parser->memory->mem.size - 1 : 0;
        v = parser_to_abs(v);
    } else if (ch == '{') {
        // {} 構文 - Pythonのeval()を使用
        /* 評価に成功したときだけ元へ戻す (途中の return は全て拒否扱い) */
        bool prev_error = parser->expr_error;
        parser->expr_error = true;
        (*idx)++;
        char expr[1024];
        size_t expr_idx = 0;
        
        while (s[*idx] && s[*idx] != '}' && expr_idx < sizeof(expr) - 1) {
            expr[expr_idx++] = s[(*idx)++];
        }
        expr[expr_idx] = '\0';
        
        if (s[*idx] != '}') {
            // 構文エラー: 閉じ括弧がない
            return UNKNOWN;
        }
        (*idx)++;
        
        if (expr_idx == 0) {
            // 構文エラー: 空の式
            return UNKNOWN;
        }
        
        // Pythonで評価
        /* [Bug7修正] 旧実装は固定パス /tmp/bi_eval_tmp.py に expr を直接書き込み
         * popen で実行していたため、以下の攻撃が可能だった:
         *  ① コマンドインジェクション: {__import__('os').system('rm -rf /')} 等
         *  ② TOCTOU / シンボリックリンク攻撃 (固定パスへの先回り)
         * 修正:
         *  a) mkstemp() で安全な一時ファイルを作成 (TOCTOU 排除)
         *  b) 式をホワイトリスト（数値・演算子・括弧のみ）で事前検証
         *     違反があれば Python を呼ばず即 UNKNOWN を返す */

        /* ホワイトリスト検証: 数字・16進文字・演算子・スペースのみ許可 */
        static const char *allowed = "0123456789abcdefABCDEFxX+-*/%()& |^~<>! \t";
        for (size_t k = 0; k < expr_idx; k++) {
            if (!strchr(allowed, (unsigned char)expr[k])) {
                return UNKNOWN;   /* 不正文字 → 評価しない */
            }
        }

        /* mkstemp は POSIX 標準。python3 は拡張子なしでも実行できる。 */
        char tmp_path[] = "/tmp/bi_eval_XXXXXX";
        int  tmp_fd = mkstemp(tmp_path);
        if (tmp_fd < 0) return UNKNOWN;

        FILE *tmp = fdopen(tmp_fd, "w");
        if (!tmp) { close(tmp_fd); unlink(tmp_path); return UNKNOWN; }
        fprintf(tmp, "print(int(%s))\n", expr);
        fclose(tmp);   /* tmp_fd も close される */

        char cmd[sizeof(tmp_path) + 32];
        snprintf(cmd, sizeof(cmd), "python3 %s 2>/dev/null", tmp_path);
        FILE *pipe = popen(cmd, "r");
        if (pipe) {
            char result[64];
            if (fgets(result, sizeof(result), pipe)) {
                v = strtoull(result, NULL, 10);
                /* {} 式は Python の int(eval(...)) を経由するため、
                 * "{-5}" のように結果が負になり得る。strtoull はその
                 * 文字列 "-5" を符号なしの巨大値へラップして返すので
                 * ここで符号ビットを見て 0 に丸める(bi.py の
                 * "if v < 0: v = 0" と同じ意図)。
                 * 以前はこのクランプを関数末尾で全ブランチ共通に
                 * 掛けていたため、16進/'%'10進で 2^63 以上の"符号ビット
                 * が立っているだけの正当な巨大アドレス"まで誤って 0
                 * (オフセット0)に化けてしまっていた
                 * (例: "%9223372036854775808 i 65" が無警告でオフセット0
                 * を書き換える)。{} 式だけの局所処理に変更する。 */
                if ((int64_t)v < 0) v = 0;
                pclose(pipe);
            } else {
                pclose(pipe);
                unlink(tmp_path);
                return UNKNOWN;
            }
        } else {
            unlink(tmp_path);
            return UNKNOWN;
        }
        unlink(tmp_path);
        parser->expr_error = prev_error;
    } else if (ch == '^') {
        /* '^' はファイル先頭を表す値 (bi.doc 記載の仕様)。
         *
         * ただし行頭の '^' は XOR コマンド '[start,end]^<data>' の範囲
         * 省略形 ('^ff' = カレント位置を 0xff と XOR) と衝突する。行頭
         * では、次の非空白が ',' '+' '-' か行末のときだけ値として扱う。
         * XOR のデータは16進バイト列なので、これらが続く形は XOR コマンド
         * としては元々成立せず、既存の使い方は壊れない。
         * bi.py の parser get_value() と同一の規則。 */
        size_t j = parser_skipspc(s, *idx + 1);
        bool at_head = true;
        for (size_t k = 0; k < *idx; k++) {
            if (s[k] != ' ' && s[k] != '\t') { at_head = false; break; }
        }
        if (at_head && !(s[j] == '\0' || s[j] == ',' || s[j] == '+' || s[j] == '-')) {
            return UNKNOWN;          /* 行頭の '^ff' 等は XOR コマンド */
        }
        (*idx)++;
        v = parser_to_abs(0);
    } else if (ch == '.') {
        (*idx)++;
        v = parser_to_abs(display_fpos(parser->display));
    } else if (ch == '\'' && s[*idx + 1] >= 'a' && s[*idx + 1] <= 'z') {
        (*idx)++;
        v = parser->memory->mark[s[*idx] - 'a'];
        if (v == UNKNOWN) {
            (*idx)--;
            return UNKNOWN;
        }
        v = parser_to_abs(v);
        (*idx)++;
    } else if (ch == '\'' && s[*idx + 1]) {
        // 構文エラー: 無効なマーク文字
        return UNKNOWN;
    } else if (isxdigit((unsigned char)ch)) {
        /* *n(繰り返し回数)と同じ理由でオーバーフロー対策が必要。
         * 以前は素の "v = 16*v + digit" だったため、17桁以上の16進
         * アドレス(例 "FFFFFFFFFFFFFFFF3")を与えると uint64_t が
         * 黙って折り返り、小さな別アドレスに化けてしまっていた。
         * bi.py は多倍長整数なので折り返らず、この非対称のせいで
         * 例えば "FFFFFFFFFFFFFFFF3 i 65" が C 版だけオフセット0を
         * 無警告で書き換える、というサイレントな誤書き込みが起きて
         * いた。ここも *n と同じく飽和させ、UNKNOWN(UINT64_MAX)とは
         * 衝突しない値に留める。 */
        while (isxdigit((unsigned char)s[*idx])) {
            unsigned d = (unsigned)(isdigit((unsigned char)s[*idx]) ?
                         s[*idx] - '0' :
                         tolower((unsigned char)s[*idx]) - 'a' + 10);
            if (v > (UINT64_MAX - 1 - d) / 16)
                v = UINT64_MAX - 1;   /* 飽和(UNKNOWN と衝突させない) */
            else
                v = 16 * v + d;
            (*idx)++;
        }
    } else if (ch == '%') {
        (*idx)++;
        if (!isdigit((unsigned char)s[*idx])) {
            // 構文エラー: %の後に数字がない
            return UNKNOWN;
        }
        /* 上と同じ理由。"%18446744073709551619"(=2^64+3)のような
         * 10進アドレスが折り返ってオフセット3に化ける問題への対策。 */
        while (isdigit((unsigned char)s[*idx])) {
            unsigned d = (unsigned)(s[*idx] - '0');
            if (v > (UINT64_MAX - 1 - d) / 10)
                v = UINT64_MAX - 1;   /* 飽和(UNKNOWN と衝突させない) */
            else
                v = 10 * v + d;
            (*idx)++;
        }
    } else {
        // 構文エラー: 不正な文字
        return UNKNOWN;
    }
    
    return v;
}

uint64_t parser_expression(Parser *parser, const char *s, size_t *idx) {
    uint64_t x = parser_get_value(parser, s, idx);
    
    if (x == UNKNOWN) {
        return UNKNOWN;
    }
    
    *idx = parser_skipspc(s, *idx);
    
    if (s[*idx] == '+') {
        *idx = parser_skipspc(s, *idx + 1);
        uint64_t y = parser_get_value(parser, s, idx);
        if (y == UNKNOWN) {
            // 構文エラー: +の後に有効な値がない
            return UNKNOWN;
        }
        x = x + y;
    } else if (s[*idx] == '-') {
        *idx = parser_skipspc(s, *idx + 1);
        uint64_t y = parser_get_value(parser, s, idx);
        if (y == UNKNOWN) {
            // 構文エラー: -の後に有効な値がない
            return UNKNOWN;
        }
        if (x < y) {
            x = 0;
        } else {
            x = x - y;
        }
    }
    
    return x;
}

/* [Bug2修正] BOF 対策。
 * bi.h は3引数で宣言しているためシグネチャを変更できない。
 * 代わりに内部で j を LINE_MAX_SIZE-1 でキャップする。
 * 呼び出し元バッファは4096バイトに拡大してあるので実用上オーバーフローしない。
 * (LINE_MAX_SIZE の定義はファイル冒頭の定数セクションに移動済み) */
size_t parser_get_restr(const char *s, size_t idx, char *result) {
    size_t j = 0;
    while (s[idx]) {
        if (s[idx] == '/') {
            break;
        }
        if (s[idx] == '\\' && s[idx + 1] == '\\') {
            if (j + 2 < LINE_MAX_SIZE) { result[j++] = '\\'; result[j++] = '\\'; }
            idx += 2;
        } else if (s[idx] == '\\' && s[idx + 1] == '/') {
            if (j + 1 < LINE_MAX_SIZE) result[j++] = '/';
            idx += 2;
        } else if (s[idx] == '\\' && !s[idx + 1]) {
            idx++;
            break;
        } else {
            if (j + 1 < LINE_MAX_SIZE) result[j++] = s[idx];
            idx++;
        }
    }
    result[j] = '\0';
    return idx;
}

size_t parser_get_hexs(Parser *parser, const char *s, size_t idx, ByteArray *result) {
    bytearray_init(result);
    idx = parser_skipspc(s, idx);

    if (idx+1<strlen(s) && s[idx]=='/' && s[idx+1]=='/') {
        idx+=2;
        }
    idx = parser_skipspc(s, idx);
    
    size_t start_idx = idx;
    while (s[idx]) {
        uint64_t v = parser_expression(parser, s, &idx);
        if (v == UNKNOWN) {
            // 構文エラー: 無効な値を検出
            if (idx == start_idx) {
                // 何も読み取れなかった場合
                break;
            }
            // 値の途中で失敗した場合は構文エラー
            bytearray_free(result);
            bytearray_init(result);
            break;
        }
        bytearray_push(result, v & 0xFF);
        start_idx = idx;
    }
    return idx;
}

char* parser_comment(const char *s) {
    /* 破綻点修正: 従来は static char result[4096] の固定バッファを使って
     * おり、4095バイトを超える行は末尾が切り捨てられていた。
     * editor_scripting を getline() 化して1行の長さ上限を撤廃しても、
     * コメント除去を担うこの関数が同じ4096バイトの壁を持っていたため、
     * 結局ここで同じ問題(長い行の後半が失われる)が再発していた。
     * bi.py 側の comment() は Python の str に長さ上限が無いため、
     * この問題は発生しない。固定バッファをやめ、入力長に応じて
     * realloc で伸長する static バッファに置き換えて揃える。 */
    static char *result = NULL;
    static size_t result_cap = 0;
    size_t idx = 0, j = 0;
    size_t need = strlen(s) + 1;  /* エスケープ無し全文字コピーでも足りる上限 */

    if (need > result_cap) {
        char *newbuf = realloc(result, need);
        if (newbuf) {
            result = newbuf;
            result_cap = need;
        } else if (!result) {
            /* 初回確保に失敗: 呼び出し側は文字列ポインタを即使うため、
             * NULL ではなく安全な空文字列を返す。 */
            static char empty[1] = "";
            return empty;
        }
        /* 再確保に失敗しても、既存の result_cap の範囲内でそのまま
         * 継続する(以下の while ループが result_cap で打ち切るため安全)。 */
    }

    while (s[idx] && j < result_cap - 1) {
        if (s[idx] == '#') {
            break;
        }
        if (s[idx] == '\\' && s[idx + 1] == '#') {
            result[j++] = '#';
            idx += 2;
        } else if (s[idx] == '\\' && s[idx + 1] == 'n') {
            result[j++] = '\n';
            idx += 2;
        } else {
            result[j++] = s[idx++];
        }
    }
    result[j] = '\0';
    return result;
}

/* ========================================================================
 * HistoryManager実装
 *
 * Python版の HistoryManager (self.histories = {'command': [], 'search': []},
 * getln(s, mode) でモードを切り替えて入力) と同じく、コマンド履歴と検索履歴を
 * HistoryStore 2本で完全に分離管理する。readline のネイティブな履歴は、
 * どちらのモードで入力を取るかに応じて中身を積み替えて使う。
 * ======================================================================== */

void history_store_init(HistoryStore *store, size_t max_size) {
    store->entries = NULL;
    store->count = 0;
    store->capacity = 0;
    store->max_size = max_size;
}

void history_store_add(HistoryStore *store, const char *entry) {
    if (!entry || entry[0] == '\0') return;
    
    /* 容量チェックと拡張 */
    if (store->count >= store->capacity) {
        size_t new_cap = store->capacity == 0 ? 16 : store->capacity * 2;
        char **new_entries = realloc(store->entries, new_cap * sizeof(char*));
        if (!new_entries) return;
        store->entries = new_entries;
        store->capacity = new_cap;
    }
    
    /* 最大サイズチェック */
    if (store->count >= store->max_size) {
        /* 最古のエントリを削除 */
        free(store->entries[0]);
        memmove(store->entries, store->entries + 1, 
                (store->count - 1) * sizeof(char*));
        store->count--;
    }
    
    /* エントリ追加 */
    store->entries[store->count] = strdup(entry);
    if (store->entries[store->count]) {
        store->count++;
    }
}

void history_store_free(HistoryStore *store) {
    for (size_t i = 0; i < store->count; i++) {
        free(store->entries[i]);
    }
    free(store->entries);
    store->entries = NULL;
    store->count = 0;
    store->capacity = 0;
}

void history_init(HistoryManager *hist) {
    history_store_init(&hist->command_hist, 1000);
    history_store_init(&hist->search_hist, 1000);
    hist->current_mode = HISTORY_MODE_COMMAND;
}

void history_free(HistoryManager *hist) {
    history_store_free(&hist->command_hist);
    history_store_free(&hist->search_hist);
    clear_history();
}

static void history_add(HistoryManager *hist, const char *entry, int mode) {
    /* Python版の histories[mode].append(entry) 相当 */
    if (mode == HISTORY_MODE_SEARCH) {
        history_store_add(&hist->search_hist, entry);
    } else {
        history_store_add(&hist->command_hist, entry);
    }
}

static void history_switch_mode(HistoryManager *hist, int mode) {
    /* Python版の set_history_list(mode) 相当。readline のネイティブな
     * 履歴を、これから使う方のモードの中身に積み替える。 */
    hist->current_mode = mode;
    clear_history();
    HistoryStore *store = (mode == HISTORY_MODE_SEARCH)
                        ? &hist->search_hist : &hist->command_hist;
    for (size_t i = 0; i < store->count; i++) {
        add_history(store->entries[i]);
    }
}

char* history_getln(HistoryManager *hist, const char *prompt, int mode) {
    /* Python版の getln(s, mode) 相当 */
    static char buffer[4096];

    if (mode != hist->current_mode) {
        history_switch_mode(hist, mode);
    }

    char *line = readline(prompt);
    editor_check_sigint_emergency_save();
    if (!line) {
        buffer[0] = '\0';
        return buffer;
    }

    if (line[0]) {
        add_history(line);
        history_add(hist, line, mode);
    }

    strncpy(buffer, line, sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';
    free(line);

    return buffer;
}

/* ========================================================================
 * FileManager実装
 * ======================================================================== */

void filemgr_init(FileManager *fmgr, MemoryBuffer *mem) {
    fmgr->memory = mem;
    fmgr->filename[0] = '\0';
    fmgr->newfile = false;
}

/* fopen 失敗理由の分類。ENOENT/EISDIR/EACCES/その他 の判定ロジックそのものは
 * filemgr_readfile/filemgr_writefile/filemgr_readfile_partial/
 * filemgr_writefile_partial のr+bフォールバック/'w'範囲書き込みハンドラ/
 * 'r','R'読み込みハンドラの6箇所で共通に必要になる。メッセージの文言・
 * 大文字小文字・接頭辞(「Cannot open」「Cannot write」「File read error」)は
 * 呼び出し文脈ごとに異なるためここでは統一しないが、「このerrnoはどの
 * カテゴリか」という分類だけを1箇所にまとめることで、将来カテゴリ判定を
 * 変更(例: errnoの追加)したときに一部の呼び出し箇所だけ直し忘れる事故を防ぐ。 */
typedef enum {
    FS_OPEN_ERR_NOENT,   /* ENOENT: 存在しない(新規ファイル扱いにできる) */
    FS_OPEN_ERR_ISDIR,   /* EISDIR: ディレクトリを指定した */
    FS_OPEN_ERR_ACCES,   /* EACCES: 権限が無い */
    FS_OPEN_ERR_OTHER,   /* それ以外の errno (strerror で報告) */
    FS_OPEN_ERR_UNKNOWN, /* errno が 0 のまま fopen が失敗した(原因不明) */
} FileOpenErrClass;

static FileOpenErrClass filemgr_classify_open_errno(int err) {
    if (err == ENOENT) return FS_OPEN_ERR_NOENT;
    if (err == EISDIR) return FS_OPEN_ERR_ISDIR;
    if (err == EACCES) return FS_OPEN_ERR_ACCES;
    if (err != 0)       return FS_OPEN_ERR_OTHER;
    return FS_OPEN_ERR_UNKNOWN;
}

/* fopen(dir, "rb") は Linux/glibc では成功し得るため、開いた後にも
 * fstat+S_ISDIR で明示的にディレクトリ判定を行う必要がある
 * (filemgr_readfile/filemgr_readfile_partial/'r','R'読み込みハンドラの
 * 3箇所で共通)。 */
static bool filemgr_fd_is_directory(FILE *f) {
    struct stat st;
    return fstat(fileno(f), &st) == 0 && S_ISDIR(st.st_mode);
}

bool filemgr_readfile(FileManager *fmgr, const char *filename, char *msg, size_t msg_size) {
    /* 破綻点修正: 従来は fopen の失敗理由を一切区別せず、ENOENT(未存在)も
     * EISDIR(ディレクトリを指定)もEACCES(権限無し)も等しく「新規ファイル」
     * として空バッファで開いていた。bi.py 側の readfile() は
     * FileNotFoundError だけを新規扱いにし、IsADirectoryError/
     * PermissionError/その他の OSError は "Cannot open '<fn>': ..." と
     * 明確に拒否する。さらに Linux/glibc では fopen(dir, "rb") 自体は
     * 成功することがあり、その場合に続く ftell() がディレクトリに対して
     * 負でない巨大な値(環境依存、LONG_MAX 相当など)を返すことがあるため、
     * 直後の "fsize < 0" チェックをすり抜けて巨大な malloc を試みてしまう
     * (ASan環境ではハードabort、通常ビルドでもmalloc失敗により実態とは
     * 異なる "Memory overflow." という誤解を招くメッセージで終了していた)。
     * fopen 失敗時は errno で理由を区別し、fopen 成功後も fstat で明示的に
     * ディレクトリ判定を行うことで、Python 側と同じ理由分けでエラーを
     * 返すよう修正する。 */
    errno = 0;
    FILE *f = fopen(filename, "rb");
    if (!f) {
        FileOpenErrClass ec = filemgr_classify_open_errno(errno);
        if (ec == FS_OPEN_ERR_NOENT) {
            fmgr->newfile = true;
            bytearray_init(&fmgr->memory->mem);
            if (msg) snprintf(msg, msg_size, "<new file>");
            return true;
        }
        if (msg) {
            if (ec == FS_OPEN_ERR_ISDIR) {
                snprintf(msg, msg_size, "Cannot open '%s': is a directory.", filename);
            } else if (ec == FS_OPEN_ERR_ACCES) {
                snprintf(msg, msg_size, "Cannot open '%s': permission denied.", filename);
            } else {
                snprintf(msg, msg_size, "Cannot open '%s': %s.", filename, strerror(errno));
            }
        }
        return false;
    }

    /* fopen(dir, "rb") は Linux/glibc では成功しうるため、ここでも
     * 明示的にディレクトリ判定を行う。 */
    if (filemgr_fd_is_directory(f)) {
        fclose(f);
        if (msg) snprintf(msg, msg_size, "Cannot open '%s': is a directory.", filename);
        return false;
    }

    fmgr->newfile = false;

    // ファイルサイズ取得
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (fsize < 0) {
        fclose(f);
        if (msg) snprintf(msg, msg_size, "File read error.");
        return false;
    }
    
    // メモリ確保と読み込み
    /* Fix: 既存データを free してから初期化（二度目の :r でのリーク防止） */
    bytearray_free(&fmgr->memory->mem);
    bytearray_init(&fmgr->memory->mem);
    if (fsize > 0) {
        uint8_t *buffer = malloc(fsize);
        if (!buffer) {
            fclose(f);
            if (msg) snprintf(msg, msg_size, "Memory overflow.");
            return false;
        }
        
        size_t read_size = fread(buffer, 1, fsize, f);
        for (size_t i = 0; i < read_size; i++) {
            bytearray_push(&fmgr->memory->mem, buffer[i]);
        }
        free(buffer);
    }
    
    fclose(f);
    if (msg) msg[0] = '\0';
    return true;
}

bool filemgr_writefile(FileManager *fmgr, const char *filename, char *msg, size_t msg_size) {
    /* 破綻点修正: 従来はfopen失敗理由を一切区別せず常に "Permission denied."
     * と報告していたため、ディレクトリを指定した場合など実際の原因と異なる
     * 誤解を招くメッセージになっていた(filemgr_readfileで見つかったのと
     * 同種の問題)。bi.py側のwritefile()は既にOSErrorのstrerrorを使って
     * 正確な理由を報告しており("Cannot write '/tmp': Is a directory.")、
     * これに合わせてerrnoベースの理由分けを追加する。 */
    errno = 0;
    FILE *f = fopen(filename, "wb");
    if (!f) {
        if (msg) {
            switch (filemgr_classify_open_errno(errno)) {
                case FS_OPEN_ERR_ISDIR:
                    snprintf(msg, msg_size, "Cannot write '%s': is a directory.", filename);
                    break;
                case FS_OPEN_ERR_ACCES:
                    snprintf(msg, msg_size, "Cannot write '%s': permission denied.", filename);
                    break;
                case FS_OPEN_ERR_NOENT:
                case FS_OPEN_ERR_OTHER:
                    snprintf(msg, msg_size, "Cannot write '%s': %s.", filename, strerror(errno));
                    break;
                default:
                    snprintf(msg, msg_size, "Permission denied.");
                    break;
            }
        }
        return false;
    }

    /* [破綻点修正] fwrite() の戻り値(実際に書けたバイト数)を確認していなかった
     * ため、ディスクフル等で書き込みが失敗・途中で止まっても "File written."
     * と成功報告してしまい、データ消失に気づけなかった(/dev/full で実証)。
     * fwrite() の戻り値と ferror() を確認し、失敗時は false を返す。 */
    bool write_ok = true;
    if (fmgr->memory->mem.size > 0) {
        size_t written = fwrite(fmgr->memory->mem.data, 1, fmgr->memory->mem.size, f);
        if (written != fmgr->memory->mem.size || ferror(f)) {
            write_ok = false;
        }
    }

    int close_rc = fclose(f);
    if (!write_ok || close_rc != 0) {
        if (msg) snprintf(msg, msg_size, "Write error: '%s' (disk full or I/O error).", filename);
        return false;
    }
    if (msg) snprintf(msg, msg_size, "File written.");
    return true;
}

/* パーシャルリード: ファイルの offset から max_len バイト（0なら末尾まで）を読む */
bool filemgr_readfile_partial(FileManager *fmgr, const char *filename,
                               size_t offset, size_t max_len,
                               char *msg, size_t msg_size) {
    /* 破綻点修正: filemgr_readfile と同じ理由(fopen失敗理由の未区別、
     * ディレクトリ指定時のftell巨大値によるmalloc問題)がここにも
     * 存在するため、同じ形で修正する。 */
    errno = 0;
    FILE *f = fopen(filename, "rb");
    if (!f) {
        FileOpenErrClass ec = filemgr_classify_open_errno(errno);
        if (ec == FS_OPEN_ERR_NOENT) {
            fmgr->newfile = true;
            bytearray_init(&fmgr->memory->mem);
            g_partial.active = true;
            g_partial.offset = offset;
            g_partial.length = 0;
            if (msg) snprintf(msg, msg_size, "<new file>");
            return true;
        }
        if (msg) {
            if (ec == FS_OPEN_ERR_ISDIR) {
                snprintf(msg, msg_size, "Cannot open '%s': is a directory.", filename);
            } else if (ec == FS_OPEN_ERR_ACCES) {
                snprintf(msg, msg_size, "Cannot open '%s': permission denied.", filename);
            } else {
                snprintf(msg, msg_size, "Cannot open '%s': %s.", filename, strerror(errno));
            }
        }
        return false;
    }

    if (filemgr_fd_is_directory(f)) {
        fclose(f);
        if (msg) snprintf(msg, msg_size, "Cannot open '%s': is a directory.", filename);
        return false;
    }

    /* ファイルサイズ取得 */
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    if (fsize < 0 || (size_t)fsize <= offset) {
        fclose(f);
        if (msg) snprintf(msg, msg_size,
                          "Partial read error: offset 0x%zX exceeds file size (0x%zX).",
                          offset, (size_t)fsize);
        return false;
    }

    /* 読み込む実際のバイト数を決定 */
    size_t available = (size_t)fsize - offset;
    size_t read_len  = (max_len == 0 || max_len > available) ? available : max_len;

    fseek(f, (long)offset, SEEK_SET);

    bytearray_free(&fmgr->memory->mem);
    bytearray_init(&fmgr->memory->mem);

    uint8_t *buffer = malloc(read_len);
    if (!buffer) {
        fclose(f);
        if (msg) snprintf(msg, msg_size, "Memory overflow.");
        return false;
    }

    size_t actually_read = fread(buffer, 1, read_len, f);
    fclose(f);

    for (size_t i = 0; i < actually_read; i++) {
        bytearray_push(&fmgr->memory->mem, buffer[i]);
    }
    free(buffer);

    g_partial.active = true;
    g_partial.offset = offset;
    g_partial.length = actually_read;

    fmgr->newfile = false;
    fmgr->memory->modified  = false;
    fmgr->memory->lastchange = false;

    if (msg) {
        snprintf(msg, msg_size,
                 "Partial load: offset=0x%zX, %zu bytes read.",
                 offset, actually_read);
    }
    return true;
}

/* パーシャルライト: 元のファイルの g_partial.offset から上書き */
bool filemgr_writefile_partial(FileManager *fmgr, const char *filename,
                                char *msg, size_t msg_size) {
    if (!g_partial.active) {
        /* パーシャルモードでなければ通常書き込み */
        return filemgr_writefile(fmgr, filename, msg, msg_size);
    }

    /* 破綻点修正: 従来はr+bのfopen失敗理由を一切区別せず、常に
     * 「ファイルが存在しない→新規作成」のフォールバックへ進んでいた。
     * ディレクトリを指定した場合など、ENOENT(未存在)以外の理由でも
     * このフォールバックに入ってしまい、続くwbのfopenも同じ理由で
     * 失敗して "Permission denied." という実態と異なるメッセージに
     * なっていた。ENOENT以外はここで理由を確定させて中断する。 */
    errno = 0;
    FILE *f = fopen(filename, "r+b");
    if (!f && errno != ENOENT) {
        if (msg) {
            FileOpenErrClass ec = filemgr_classify_open_errno(errno);
            if (ec == FS_OPEN_ERR_ISDIR) {
                snprintf(msg, msg_size, "Cannot open '%s': is a directory.", filename);
            } else if (ec == FS_OPEN_ERR_ACCES) {
                snprintf(msg, msg_size, "Cannot open '%s': permission denied.", filename);
            } else {
                snprintf(msg, msg_size, "Cannot open '%s': %s.", filename, strerror(errno));
            }
        }
        return false;
    }
    if (!f) {
        /* ファイルが存在しない場合は新規作成 */
        f = fopen(filename, "wb");
        if (!f) {
            if (msg) snprintf(msg, msg_size, "Permission denied.");
            return false;
        }
        /* 新規の場合は offset バイト分ゼロ埋め */
        /* [破綻点修正] fwrite() の戻り値を確認していなかったため、
         * ディスクフル等で失敗しても成功報告していた(filemgr_writefile と同種)。 */
        bool write_ok = true;
        if (g_partial.offset > 0) {
            uint8_t zero = 0;
            for (size_t i = 0; i < g_partial.offset; i++) {
                if (fwrite(&zero, 1, 1, f) != 1) { write_ok = false; break; }
            }
        }
        if (write_ok && fmgr->memory->mem.size > 0) {
            size_t written = fwrite(fmgr->memory->mem.data, 1, fmgr->memory->mem.size, f);
            if (written != fmgr->memory->mem.size) write_ok = false;
        }
        if (write_ok && ferror(f)) write_ok = false;
        int close_rc = fclose(f);
        if (!write_ok || close_rc != 0) {
            if (msg) snprintf(msg, msg_size,
                              "Partial write error: disk full or I/O error writing '%s'.", filename);
            return false;
        }
        if (msg) snprintf(msg, msg_size,
                          "Partial write: offset=0x%zX, %zu bytes written (new file).",
                          g_partial.offset, fmgr->memory->mem.size);
        return true;
    }

    /* ---------------------------------------------------------------
     * テール保護付きパーシャルライト
     *
     * ファイル構造:
     *   [ヘッダ: 0..offset-1]
     *   [パーシャル領域(旧): offset..offset+g_partial.length-1]
     *   [テール: offset+g_partial.length..EOF]
     *
     * 旧実装の問題:
     *   offset に新データを書くだけでテールを保護しなかった。
     *   ・新データが旧領域より短い → テール前に旧データが残留して破損
     *   ・新データが旧領域より長い → テールを上書きして破損
     *   (以前の Bug3 修正は ftruncate(offset+written) を追加したが、
     *    これはテールごと削除するためやはり破損する)
     *
     * 修正方針:
     *   ① テール (offset+g_partial.length 以降) を読み退ける
     *   ② offset に新データを書く
     *   ③ テールをその直後に書く
     *   ④ ftruncate して余剰バイトを除去
     *
     * 長さが変わらないときはテールが動かないので、①③④を省いてその場で
     * 上書きする。巨大なファイルの一部だけを直すときに、後続データを
     * 全部メモリへ読み込まずに済む。
     * --------------------------------------------------------------- */

    /* ① テールを読み退ける */
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); if (msg) snprintf(msg, msg_size, "Seek error."); return false; }
    long file_size = ftell(f);
    if (file_size < 0) { fclose(f); if (msg) snprintf(msg, msg_size, "Seek error."); return false; }

    size_t tail_start = g_partial.offset + g_partial.length;
    uint8_t *tail_buf = NULL;
    size_t   tail_len = 0;
    bool     same_length = (fmgr->memory->mem.size == g_partial.length);

    if (!same_length && tail_start < (size_t)file_size) {
        tail_len = (size_t)file_size - tail_start;
        tail_buf = malloc(tail_len);
        if (!tail_buf) {
            fclose(f);
            if (msg) snprintf(msg, msg_size, "Partial write error: out of memory for tail.");
            return false;
        }
        if (fseek(f, (long)tail_start, SEEK_SET) != 0 ||
            fread(tail_buf, 1, tail_len, f) != tail_len) {
            free(tail_buf);
            fclose(f);
            if (msg) snprintf(msg, msg_size, "Partial write error: cannot read tail.");
            return false;
        }
    }

    /* ② offset に新データを書く */
    if (fseek(f, (long)g_partial.offset, SEEK_SET) != 0) {
        free(tail_buf);
        fclose(f);
        if (msg) snprintf(msg, msg_size, "Seek error.");
        return false;
    }

    size_t written = 0;
    if (fmgr->memory->mem.size > 0) {
        written = fwrite(fmgr->memory->mem.data, 1, fmgr->memory->mem.size, f);
        if (written != fmgr->memory->mem.size) {
            free(tail_buf);
            fclose(f);
            if (msg) snprintf(msg, msg_size, "Partial write error: write failed.");
            return false;
        }
    }

    /* ③ テールを書き戻す */
    if (tail_buf && tail_len > 0) {
        if (fwrite(tail_buf, 1, tail_len, f) != tail_len) {
            free(tail_buf);
            fclose(f);
            if (msg) snprintf(msg, msg_size, "Partial write error: tail write failed.");
            return false;
        }
    }
    free(tail_buf);

    /* ④ 余剰バイトを除去 */
    long new_size = (long)(g_partial.offset + written + tail_len);
    if (!same_length && ftruncate(fileno(f), (off_t)new_size) != 0) {
        fclose(f);
        if (msg) snprintf(msg, msg_size, "Partial write error: truncate failed.");
        return false;
    }
    /* 小さい書き込みは fclose() で初めてディスクへ出るので、ここも確かめる */
    if (fclose(f) != 0) {
        if (msg) snprintf(msg, msg_size, "Partial write error: write failed.");
        return false;
    }

    if (msg) {
        snprintf(msg, msg_size,
                 "Partial write: offset=0x%zX, %zu bytes written.",
                 g_partial.offset, written);
    }
    return true;
}

/* ========================================================================
 * BiEditor実装
 * ======================================================================== */

void editor_init(BiEditor *editor, const char *termcol) {
    editor->scriptingflag = false;
    editor->verbose = false;
    
    terminal_init(&editor->term, termcol, editor);
    memory_init(&editor->memory);
    display_init(&editor->display, &editor->term, &editor->memory);
    parser_init(&editor->parser, &editor->memory, &editor->display);
    history_init(&editor->history);
    search_init(&editor->search, &editor->memory, &editor->display, editor);
    filemgr_init(&editor->filemgr, &editor->memory);
    
    diffstack_init(&editor->undo_stack);
    diffstack_init(&editor->redo_stack);
    editor->diff_active             = false;
    editor->diff_modified_snapshot  = false;
    editor->diff_lastchange_snapshot = false;
    editor->cp = 0;
}

/* --------------------------------------------------------------------
 * editor_save_undo_state  — 差分記録を開始する
 *   操作の直前に呼ぶ。スクリプト実行中はスキップ。
 *   前回の記録が確定されていない場合は先に確定する。
 * -------------------------------------------------------------------- */
void editor_save_undo_state(BiEditor *editor) {
    /* [変更] 従来はここで scriptingflag をチェックして即 return し、
     * -s/-c(スクリプト・単発コマンド)実行中は undo/redo の差分記録を
     * 一切行わない仕様だった(パフォーマンス配慮による意図的な設計)。
     * 依頼により、スクリプト実行中も対話モードと同じ経路で差分記録を
     * 行うよう変更する(scriptingflag による早期returnを撤去)。 */

    /* 前回の記録が未確定なら先に確定 */
    if (editor->diff_active) {
        editor_commit_undo(editor);
    }

    /* mark / modified / カーソル位置 スナップショットを保存 */
    memcpy(editor->diff_mark_snapshot, editor->memory.mark,
           sizeof(editor->diff_mark_snapshot));
    editor->diff_modified_snapshot  = editor->memory.modified;
    editor->diff_lastchange_snapshot = editor->memory.lastchange;
    editor->diff_cursor_snapshot = display_fpos(&editor->display);  /* 操作前のカーソル位置 */
    editor->diff_active = true;

    /* DiffLog を新規割り当てして MemoryBuffer に設定 */
    DiffLog *log = malloc(sizeof(DiffLog));
    if (!log) {
        fprintf(stderr, "Fatal error: Memory allocation failed in editor_save_undo_state\n");
        exit(1);
    }
    difflog_init(log);
    editor->memory.current_diff = log;
}

/* --------------------------------------------------------------------
 * editor_commit_undo  — 差分記録を確定してスタックに積む
 *   操作の直後に呼ぶ。差分がなければ何もしない。
 * -------------------------------------------------------------------- */
void editor_commit_undo(BiEditor *editor) {
    if (!editor->diff_active || editor->memory.current_diff == NULL) return;

    DiffLog *log = editor->memory.current_diff;
    editor->memory.current_diff = NULL;
    editor->diff_active = false;

    if (log->overflow) {
        /* 記録量が MAX_UNDO_BYTES を超えたためこの操作の差分は残っていない。
         * 操作自体は完了しているので、バッファは「記録の無い変更」を
         * 被った状態にある。このまま古い undo エントリを undo_stack の
         * 先頭に残しておくと、それを pop して逆適用したときに今回の
         * (記録の無い)変更の上に別の時点の内容を書き戻してデータを破壊
         * する。
         *
         * [修正] 以前はこれを避けるため undo_stack/redo_stack を丸ごと
         * 消去していたが、それより前の(まだ安全に戻せる)履歴まで一緒に
         * 失っていた。ここでは記録の無い変更があった位置に「バリア」を
         * 1つ積むだけにする。editor_undo() はバリアを検出したら pop
         * せずに諦めるので、バリアより古い履歴が誤って逆適用されることは
         * なく、かつバリアが積まれるまでの履歴は保持される。
         * redo_stack はこの操作の直前の状態を前提にしているため、今回の
         * 記録の無い変更で前提が崩れる。安全に破棄する。 */
        difflog_free(log);
        free(log);
        diffstack_free(&editor->redo_stack);
        diffstack_init(&editor->redo_stack);

        DiffState barrier;
        memset(&barrier, 0, sizeof(barrier));
        difflog_init(&barrier.log);
        barrier.is_barrier = true;
        diffstack_push(&editor->undo_stack, &barrier);
        if (editor->undo_stack.size > MAX_UNDO_LEVELS) {
            difflog_free(&editor->undo_stack.data[0].log);
            memmove(editor->undo_stack.data, editor->undo_stack.data + 1,
                    (editor->undo_stack.size - 1) * sizeof(DiffState));
            editor->undo_stack.size--;
        }

        /* 操作は成功しているので display_stderr は使えない(error_occurred を
         * 立ててスクリプト/マルチステートメントを打ち切ってしまう)。
         * かといって display_stdmm では -v 無しのスクリプト実行時に沈黙し、
         * undo 履歴が消えたことが伝わらない。常に出して処理は止めない
         * display_warnmm を使う。 */
        display_warnmm(&editor->display, "This operation can not undo.",
                       editor->scriptingflag, editor->verbose);
        return;
    }

    if (log->size == 0) {
        /* 変更なし: ログを破棄するだけ */
        difflog_free(log);
        free(log);
        return;
    }

    DiffState state;
    state.log = *log;          /* ログ本体を移譲 */
    free(log);                 /* シェルだけ解放 */
    state.is_barrier = false;  /* 正常に記録できた操作(バリアではない) */

    memcpy(state.mark_before, editor->diff_mark_snapshot,
           sizeof(state.mark_before));
    memcpy(state.mark_after, editor->memory.mark,
           sizeof(state.mark_after));
    state.modified_before  = editor->diff_modified_snapshot;
    state.lastchange_before = editor->diff_lastchange_snapshot;
    state.cursor_before = editor->diff_cursor_snapshot;         /* 操作前のカーソル位置 */
    state.cursor_after  = display_fpos(&editor->display);       /* 操作後のカーソル位置 */

    diffstack_push(&editor->undo_stack, &state);

    /* スタックサイズ制限 */
    if (editor->undo_stack.size > MAX_UNDO_LEVELS) {
        difflog_free(&editor->undo_stack.data[0].log);
        memmove(editor->undo_stack.data, editor->undo_stack.data + 1,
                (editor->undo_stack.size - 1) * sizeof(DiffState));
        editor->undo_stack.size--;
    }

    /* 新規編集なので redo スタックをクリア */
    diffstack_free(&editor->redo_stack);
    diffstack_init(&editor->redo_stack);
}

/* --------------------------------------------------------------------
 * editor_dec_undo  — 操作が失敗したとき記録をキャンセルする
 * -------------------------------------------------------------------- */
bool editor_dec_undo(BiEditor *editor) {
    if (!editor->diff_active) return false;

    DiffLog *log = editor->memory.current_diff;
    editor->memory.current_diff = NULL;
    editor->diff_active = false;

    if (log) {
        difflog_free(log);
        free(log);
    }
    return true;
}

/* --------------------------------------------------------------------
 * editor_undo  — 差分を逆適用して元の状態に戻す
 * -------------------------------------------------------------------- */
bool editor_undo(BiEditor *editor) {
    if (editor->undo_stack.size == 0) {
        display_stdmm(&editor->display, "No more undo.",
                      editor->scriptingflag, editor->verbose);
        return false;
    }

    if (editor->undo_stack.data[editor->undo_stack.size - 1].is_barrier) {
        /* この先(スタックの下)は記録の無い変更より前の履歴で、今の
         * バッファに対して逆適用すると壊れるため安全に辿れない。
         * バリアは pop せずに残す(何度 undo を試みても同じ位置で
         * 止まる)。 */
        display_warnmm(&editor->display, "This operation can not undo.",
                       editor->scriptingflag, editor->verbose);
        return false;
    }

    DiffState *state = diffstack_pop(&editor->undo_stack);

    /* undo を押した瞬間の現在位置を cursor_after に上書き保存する。
     * こうすることで、次に redo したとき「undo を押す直前の場所」に戻れる。 */
    state->cursor_after = display_fpos(&editor->display);

    /* 同じ DiffState を redo スタックへ (forward diff を保持) */
    diffstack_push(&editor->redo_stack, state);

    /* 差分を逆適用 */
    apply_diff_inverse(&editor->memory, &editor->redo_stack.data[
        editor->redo_stack.size - 1].log);
    memcpy(editor->memory.mark, state->mark_before,
           sizeof(editor->memory.mark));
    editor->memory.modified  = state->modified_before;
    editor->memory.lastchange = state->lastchange_before;

    /* カーソル位置は変えず、範囲外の場合のみクランプする */
    {
        size_t mem_len = editor->memory.mem.size;
        size_t cur     = display_fpos(&editor->display);
        if (mem_len == 0)
            display_jump(&editor->display, 0);
        else if (cur >= mem_len)
            display_jump(&editor->display, mem_len - 1);
    }

    char msg[256];
    snprintf(msg, sizeof(msg), "Undo. (%zu more)", editor->undo_stack.size);
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
    return true;
}

/* --------------------------------------------------------------------
 * editor_redo  — 差分を順適用してやり直す
 * -------------------------------------------------------------------- */
bool editor_redo(BiEditor *editor) {
    if (editor->redo_stack.size == 0) {
        display_stdmm(&editor->display, "No more redo.",
                      editor->scriptingflag, editor->verbose);
        return false;
    }

    DiffState *state = diffstack_pop(&editor->redo_stack);

    /* redo を押した瞬間の現在位置を cursor_before に上書き保存する。
     * こうすることで、次に undo したとき「redo を押す直前の場所」に戻れる。 */
    state->cursor_before = display_fpos(&editor->display);

    /* 同じ DiffState を undo スタックへ */
    diffstack_push(&editor->undo_stack, state);

    /* 差分を順適用 */
    apply_diff_forward(&editor->memory, &editor->undo_stack.data[
        editor->undo_stack.size - 1].log);
    memcpy(editor->memory.mark, state->mark_after,
           sizeof(editor->memory.mark));
    /* Fix: redo後はファイルが変更済み状態になる。Python版と同様 true を設定する。 */
    editor->memory.modified  = true;
    editor->memory.lastchange = true;

    /* カーソル位置は変えず、範囲外の場合のみクランプする */
    {
        size_t mem_len = editor->memory.mem.size;
        size_t cur     = display_fpos(&editor->display);
        if (mem_len == 0)
            display_jump(&editor->display, 0);
        else if (cur >= mem_len)
            display_jump(&editor->display, mem_len - 1);
    }

    char msg[256];
    snprintf(msg, sizeof(msg), "Redo. (%zu more)", editor->redo_stack.size);
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
    return true;
}


void disp_curpos(BiEditor *editor) {
    if (!editor->scriptingflag) {
        terminal_locate(&editor->term, editor->display.curx/2*3+12,editor->display.cury+3);
        terminal_color(&editor->term, 4, 0);
        printf("[");
        terminal_locate(&editor->term, editor->display.curx/2*3+15,editor->display.cury+3);
        printf("]");
        terminal_color(&editor->term, 7, 0);
        terminal_locate(&editor->term, 0,BOTTOMLN);
    }
}
    
void erase_curpos(BiEditor *editor) {
    if (!editor->scriptingflag) {
        terminal_locate(&editor->term, editor->display.curx/2*3+12,editor->display.cury+3);
        terminal_color(&editor->term, 4, 0);
        printf(" ");
        terminal_locate(&editor->term, editor->display.curx/2*3+15,editor->display.cury+3);
        printf(" ");
        terminal_locate(&editor->term, 0,BOTTOMLN);
    }
}
    
/* ========================================================================
 * [#4修正] '/' 検索の正規表現を事前検証する。
 *   妥当なら true。不正なら false を返し errbuf に regerror メッセージを格納する。
 *   これにより「正規表現が不正」を「Not found」と取り違えない。
 *   search_hitre は別途キャッシュ済み regex を使うため、ここでの検証用コンパイルは
 *   検索開始時の1回のみで、1バイト毎のコストにはならない。
 * ======================================================================== */
static bool editor_regex_valid(const char *pattern, char *errbuf, size_t errsz) {
    regex_t re;
    int rc = regcomp(&re, pattern, REG_EXTENDED);
    if (rc != 0) {
        if (errbuf && errsz) regerror(rc, &re, errbuf, errsz);
        /* regcomp 失敗時は preg が未定義のため regfree しない */
        return false;
    }
    regfree(&re);
    return true;
}

/* [破綻点] 標準入力がEOFに達した場合の緊急保存先パスを決める。
 * 既存ファイルは絶対に上書きしない（衝突時は連番を付ける）。 */
static void fedit_emergency_save_path(const char *orig, char *out, size_t outsz) {
    char base[4096+8];
    if (orig && orig[0])
        snprintf(base, sizeof(base), "%s.save", orig);
    else
        snprintf(base, sizeof(base), "bi.save");
    if (access(base, F_OK) != 0) {
        snprintf(out, outsz, "%s", base);
        return;
    }
    for (int n = 1; n < 10000; n++) {
        char cand[4096+24];
        snprintf(cand, sizeof(cand), "%s.%d", base, n);
        if (access(cand, F_OK) != 0) {
            snprintf(out, outsz, "%s", cand);
            return;
        }
    }
    snprintf(out, outsz, "%s.fallback", base);
}

/* ========================================================================
 * Editor fedit - フルスクリーンエディタモード
 * ======================================================================== */

/* 直前の解析で {} 式が拒否されていればエラーを出して true を返す。
 * (bi.py の BiEditor._expr_rejected と同じ) */
static bool editor_expr_rejected(BiEditor *editor) {
    if (!editor->parser.expr_error) return false;
    editor->parser.expr_error = false;
    display_stderr(&editor->display, "Invalid expression.",
                   editor->scriptingflag, editor->verbose);
    return true;
}

void editor_fedit(BiEditor *editor) {
    bool stroke = false;
    int ch = 0;
    editor->display.repsw = 0;

    while (true) {
        editor->cp = display_fpos(&editor->display);
        display_repaint(&editor->display, editor->filemgr.filename);
        display_printdata(&editor->display);

        // カーソル位置
        terminal_locate(&editor->term,
                       editor->display.curx / 2 * 3 + 13 + (editor->display.curx & 1),
                       editor->display.cury + 3);
        terminal_dispcursor(&editor->term);
        fflush(stdout);

        ch = terminal_getch();

        /* [破綻点修正] 標準入力がEOFに達すると(端末/SSH切断等)、
         * terminal_getch()はgetchar()経由で以後ずっとEOF(-1)を返し続ける。
         * どの分岐にも一致しないため、このままではループが画面再描画だけを
         * 猛烈な速度で繰り返すCPU100%のビジーループになる
         * (実測: 1.5秒で12MB超の端末出力)。
         * ここでEOFを検出し、未保存の変更があれば退避保存してから
         * 終了する。 */
        if (ch == EOF) {
            terminal_color(&editor->term, 7, 0);
            terminal_locate(&editor->term, 0, BOTTOMLN);
            if (editor->memory.lastchange) {
                char savepath[4096+32];
                char msg[256];
                fedit_emergency_save_path(editor->filemgr.filename, savepath, sizeof(savepath));
                if (filemgr_writefile(&editor->filemgr, savepath, msg, sizeof(msg))) {
                    fprintf(stderr, "\nstdin reached EOF. memory saved to %s.\n", savepath);
                } else {
                    fprintf(stderr, "\nstdin reached EOF. emergency save failed: %s\n", msg);
                }
            } else {
                fprintf(stderr, "\nstdin reached EOF.\n");
            }
            return;
        }

        display_clrmm(&editor->display);
        editor->search.nff = true;
        
        // ESCシーケンス処理
        if (ch == 27) {
            int c2 = terminal_getch();
            if (c2 == '[') {
                int c3 = terminal_getch();
                if (c3 == 'A') ch = 'k';
                else if (c3 == 'B') ch = 'j';
                else if (c3 == 'C') ch = 'l';
                else if (c3 == 'D') ch = 'h';
                else if (c3 == '2') {
                    /* [Bug6修正] \x1b[2~ (Insert) は5バイトシーケンス。
                     * c3=='2' の次の '~' を読み捨てないと次のコマンド文字として
                     * 誤処理される。 */
                    terminal_getch();   /* trailing '~' を消費 */
                    ch = 'i';
                } else if (c3 >= '1' && c3 <= '9') {
                    /* Home/Delete/End/PgUp/PgDn 等の ~終端シーケンス
                     * （現バージョンでは未割り当てだが誤処理防止のため消費する） */
                    terminal_getch();   /* trailing '~' を消費 */
                    ch = 0;            /* 未割り当て: 無視 */
                }
            } else {
                // ESC単独 - ハイライトクリア
                matcharray_clear(&editor->display.highlight_ranges);
                continue;
            }
        }
        
        // 検索コマンド
        /* [破綻点修正] search_next/search_last は「パターン未設定」も
         * 「検索したが見つからない」も同じ (size_t)-1 で返すため区別できず、
         * ここは常に "Not found." を出していた。スクリプトモード側
         * (parsed_line[0]=='n'/'N' の分岐)は事前に regexp/smem 未設定を
         * 検知して "No data to search." を出しており、bi.py側もインタラ
         * クティブモードの同種バグ修正でこのメッセージに揃えたため、
         * こちらも呼び出し前にガードを追加して揃える。 */
        if (ch == 'n') {
            if (!editor->search.regexp && editor->search.smem.size == 0) {
                display_stderr(&editor->display, "No data to search.",
                               editor->scriptingflag, editor->verbose);
                continue;
            }
            size_t pos = search_next(&editor->search, display_fpos(&editor->display) + 1,
                                    editor->memory.mem.size);
            if (pos != (size_t)-1) {
                if (editor->display.highlight_ranges.size == 0) {
                    search_all(&editor->search, editor->memory.mem.size,
                             &editor->display.highlight_ranges);
                }
                display_jump(&editor->display, pos);
            } else {
                display_stderr(&editor->display, "Not found.", editor->scriptingflag, editor->verbose);
            }
            continue;
        } else if (ch == 'N') {
            if (!editor->search.regexp && editor->search.smem.size == 0) {
                display_stderr(&editor->display, "No data to search.",
                               editor->scriptingflag, editor->verbose);
                continue;
            }
            /* cur==0 のとき cur-1 は size_t アンダーフローするが、
             * search_last 内でクランプされるので呼び出し側はそのまま渡してよい。 */
            size_t pos = search_last(&editor->search, display_fpos(&editor->display) - 1,
                                    editor->memory.mem.size);
            if (pos != (size_t)-1) {
                if (editor->display.highlight_ranges.size == 0) {
                    search_all(&editor->search, editor->memory.mem.size,
                             &editor->display.highlight_ranges);
                }
                display_jump(&editor->display, pos);
            } else {
                display_stderr(&editor->display, "Not found.", editor->scriptingflag, editor->verbose);
            }
            continue;
        }
        
        // Undo/Redo
        else if (ch == 'u') {
            editor_undo(editor);
            continue;
        } else if (ch == 18||ch=='U') {  // Ctrl+R or 'U'
            editor_redo(editor);
            continue;
        }
        
        // スクロール
        else if (ch == 2) {  // Ctrl+B
            if (editor->display.homeaddr >= 256) {
                editor->display.homeaddr -= 256;
            } else {
                editor->display.homeaddr = 0;
            }
            continue;
        } else if (ch == 12) {  // Ctrl+L
            terminal_clear(&editor->term);
            display_repaint(&editor->display, editor->filemgr.filename);
            continue;
        } else if (ch == 6) {  // Ctrl+F
            editor->display.homeaddr += 256;
            continue;
        } else if (ch == 21) {  // Ctrl+U
            if (editor->display.homeaddr >= 128) {
                editor->display.homeaddr -= 128;
            } else {
                editor->display.homeaddr = 0;
            }
            continue;
        } else if (ch == 4) {  // Ctrl+D
            editor->display.homeaddr += 128;
            continue;
        }
        
        // カーソル移動
        else if (ch == '^') {
            editor->display.curx = 0;
            continue;
        } else if (ch == '$') {
            editor->display.curx = g_bpl * 2 - 2;
            continue;
        } else if (ch == 'j') {
            editor_commit_undo(editor);  /* [#2修正] 入力途中のニブルを破棄せず確定し、移動でバイト境界をリセット */
            stroke = false;
            if (editor->display.cury < LENONSCR / g_bpl - 1) {
                editor->display.cury++;
            } else {
                editor->display.homeaddr += (size_t)g_bpl;
            }
            continue;
        } else if (ch == 'k') {
            editor_commit_undo(editor);  /* [#2修正] 入力途中のニブルを破棄せず確定し、移動でバイト境界をリセット */
            stroke = false;
            if (editor->display.cury > 0) {
                editor->display.cury--;
            } else if (editor->display.homeaddr >= (size_t)g_bpl) {
                editor->display.homeaddr -= (size_t)g_bpl;
            }
            continue;
        } else if (ch == 'h') {
            editor_commit_undo(editor);  /* [#2修正] 入力途中のニブルを破棄せず確定し、移動でバイト境界をリセット */
            stroke = false;
            if (editor->display.curx > 0) {
                editor->display.curx--;
            } else if (display_fpos(&editor->display) != 0) {
                editor->display.curx = g_bpl * 2 - 1;
                if (editor->display.cury > 0) {
                    editor->display.cury--;
                } else if (editor->display.homeaddr >= (size_t)g_bpl) {
                    editor->display.homeaddr -= (size_t)g_bpl;
                }
            }
            continue;
        } else if (ch == 'l') {
            editor_commit_undo(editor);  /* [#2修正] 入力途中のニブルを破棄せず確定し、移動でバイト境界をリセット */
            stroke = false;
            if (editor->display.curx < g_bpl * 2 - 1) {
                editor->display.curx++;
            } else {
                editor->display.curx = 0;
                if (editor->display.cury < LENONSCR / g_bpl - 1) {
                    editor->display.cury++;
                } else {
                    editor->display.homeaddr += (size_t)g_bpl;
                }
            }
            continue;
        }
        
        // 検索開始
        else if (ch == '/') {
            terminal_locate(&editor->term, 0, BOTTOMLN);
            terminal_color(&editor->term, 7, 0);
            char *input = history_getln(&editor->history, "/", HISTORY_MODE_SEARCH);
            
            if (input && input[0]) {
                // 入力の先頭に / を追加してパースする
                char line[4097];  // バッファサイズを1バイト増やす
                snprintf(line, sizeof(line), "/%s", input);
                line[sizeof(line) - 1] = '\0';  // 念のため
                
                // 検索処理
                if (strlen(line) > 2 && line[0] == '/' && line[1] == '/') {
                    // Hex検索 (//で始まる)
                    ByteArray sm;
                    editor->parser.expr_error = false;
                    parser_get_hexs(&editor->parser, line, 2, &sm);
                    if (editor_expr_rejected(editor)) {
                        bytearray_free(&sm);
                    } else if (sm.size > 0) {
                        bytearray_free(&editor->search.smem);
                        editor->search.smem = sm;
                        editor->search.regexp = false;
                        editor->search.remem[0] = '\0';
                        
                        matcharray_clear(&editor->display.highlight_ranges);
                        search_all(&editor->search, editor->memory.mem.size,
                                  &editor->display.highlight_ranges);
                        
                        if (editor->display.highlight_ranges.size > 0) {
                            display_jump(&editor->display, editor->display.highlight_ranges.data[0].pos);
                            char msg[256];
                            snprintf(msg, sizeof(msg), "Found %zu match(es)",
                                    editor->display.highlight_ranges.size);
                            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                        } else {
                            display_stderr(&editor->display, "Not found", editor->scriptingflag, editor->verbose);
                        }
                    }
                } else if (strlen(line) > 1 && line[0] == '/') {
                    // 正規表現検索
                    // 末尾の / を削除
                    char pattern[LINE_MAX_SIZE];
                    strncpy(pattern, line + 1, LINE_MAX_SIZE - 1);
                    pattern[sizeof(pattern) - 1] = '\0';
                    
                    // 末尾の / を探して削除
                    size_t len = strlen(pattern);
                    if (len > 0 && pattern[len - 1] == '/') {
                        pattern[len - 1] = '\0';
                    }
                    
                    if (pattern[0]) {
                        char rerr_[128];
                        if (!editor_regex_valid(pattern, rerr_, sizeof(rerr_))) {
                            char emsg_[256];
                            snprintf(emsg_, sizeof(emsg_),
                                     "Invalid regular expression: %s", rerr_);
                            display_stderr(&editor->display, emsg_,
                                          editor->scriptingflag, editor->verbose);
                        } else {
                        strncpy(editor->search.remem, pattern, sizeof(editor->search.remem) - 1);
                        editor->search.remem[sizeof(editor->search.remem) - 1] = '\0';
                        editor->search.regexp = true;
                        bytearray_free(&editor->search.smem);
                        bytearray_init(&editor->search.smem);
                        
                        matcharray_clear(&editor->display.highlight_ranges);
                        search_all(&editor->search, editor->memory.mem.size,
                                  &editor->display.highlight_ranges);
                        
                        if (editor->display.highlight_ranges.size > 0) {
                            display_jump(&editor->display, editor->display.highlight_ranges.data[0].pos);
                            char msg[256];
                            snprintf(msg, sizeof(msg), "Found %zu match(es)",
                                    editor->display.highlight_ranges.size);
                            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                        } else {
                            display_stderr(&editor->display, "Not found", editor->scriptingflag, editor->verbose);
                        }
                        }
                    }
                }
            }
            continue;
        }
        
        // 表示モード
        else if (ch == 25) {  // Ctrl+Y
            editor->display.utf8 = !editor->display.utf8;
            editor->display.repsw = !editor->display.repsw;  // repswも切り替え
            terminal_clear(&editor->term);
            display_repaint(&editor->display, editor->filemgr.filename);
            continue;
        }
        
        // ファイル操作 (Z command - 保存して終了)
        else if (ch == 'Z') {
            char msg[256];
            bool success;
            if (g_partial.active) {
                success = filemgr_writefile_partial(&editor->filemgr,
                              editor->filemgr.filename, msg, sizeof(msg));
            } else {
                success = filemgr_writefile(&editor->filemgr,
                              editor->filemgr.filename, msg, sizeof(msg));
            }
            editor->memory.lastchange = false;
            if (!success) {
                display_stderr(&editor->display, msg,
                               editor->scriptingflag, editor->verbose);
            }
            return;
        }
        
        // 終了 (q command)
        else if (ch == 'q') {
            if (editor->memory.lastchange) {
                display_stdmm(&editor->display, "No write since last change. To overriding quit, use 'q!'.",
                             editor->scriptingflag, editor->verbose);
            } else {
                return;
            }
            continue;
        }
        
        // マーク表示 (M command)
        else if (ch == 'M') {
            terminal_locate(&editor->term, 0, BOTTOMLN);
            terminal_color(&editor->term, 7, 0);
            
            for (int i = 0; i < 26; i++) {
                char mark_char = 'a' + i;
                uint64_t mark_val = editor->memory.mark[i];
                
                if (mark_val == UNKNOWN) {
                    printf("%c = unknown         ", mark_char);
                } else {
                    printf("%c = %012llX    ", mark_char, (unsigned long long)mark_val);
                }
                
                if ((i + 1) % 3 == 0) {
                    printf("\n");
                }
            }
            
            terminal_color(&editor->term, 4, 0);
            printf("[ hit any key ]");
            fflush(stdout);
            terminal_getch();
            terminal_clear(&editor->term);
            display_repaint(&editor->display, editor->filemgr.filename);
            continue;
        }
        
        // マーク設定 (m command)
        else if (ch == 'm') {
            int ch2 = terminal_getch();
            if (ch2 >= 'a' && ch2 <= 'z') {
                editor->memory.mark[ch2 - 'a'] = display_fpos(&editor->display);
                char msg[256];
                snprintf(msg, sizeof(msg), "Mark '%c' set at %zX", ch2, display_fpos(&editor->display));
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            }
            continue;
        }
        
        // マークへジャンプ (' command)
        else if (ch == '\'') {
            int ch2 = terminal_getch();
            if (ch2 >= 'a' && ch2 <= 'z') {
                uint64_t mark_pos = editor->memory.mark[ch2 - 'a'];
                if (mark_pos != UNKNOWN) {
                    display_jump(&editor->display, mark_pos);
                } else {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "Mark '%c' not set", ch2);
                    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                }
            }
            continue;
        }
        
        // ヤンク・ペースト
        else if (ch == 'p') {
            if (editor->memory.yank.size > 0) {
                editor_save_undo_state(editor);
                memory_overwrite(&editor->memory, display_fpos(&editor->display),
                               editor->memory.yank.data, editor->memory.yank.size);
                editor_commit_undo(editor);
                char msg[256];
                snprintf(msg, sizeof(msg), "%llu bytes pasted.", (unsigned long long)editor->memory.yank.size);
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                display_jump(&editor->display, display_fpos(&editor->display) + editor->memory.yank.size);
            }
            continue;
        } else if (ch == 'P') {
            if (editor->memory.yank.size > 0) {
                editor_save_undo_state(editor);
                matcharray_clear(&editor->display.highlight_ranges);
                memory_insert(&editor->memory, display_fpos(&editor->display),
                            editor->memory.yank.data, editor->memory.yank.size);
                editor_commit_undo(editor);
                char msg[256];
                snprintf(msg, sizeof(msg), "%llu bytes pasted (insert).", (unsigned long long)editor->memory.yank.size);
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                display_jump(&editor->display, display_fpos(&editor->display) + editor->memory.yank.size);
            }
            continue;
        }
        
        // 編集モード
        if (ch == 'i') {
            editor->display.insmod = !editor->display.insmod;
            stroke = false;
        } else if (isxdigit(ch)) {
            size_t addr = display_fpos(&editor->display);
            int c = isdigit(ch) ? ch - '0' : tolower(ch) - 'a' + 10;
            int sh = (editor->display.curx & 1) ? 0 : 4;
            int mask = (editor->display.curx & 1) ? 0xF0 : 0x0F;
            
            if (editor->display.insmod) {
                if (!stroke && addr < editor->memory.mem.size) {
                    editor_save_undo_state(editor);
                    matcharray_clear(&editor->display.highlight_ranges);
                    uint8_t byte = c << sh;
                    memory_insert(&editor->memory, addr, &byte, 1);
                } else {
                    if (!stroke) editor_save_undo_state(editor);
                    memory_set(&editor->memory, addr, (memory_read(&editor->memory, addr) & mask) | (c << sh));
                }
                stroke = (editor->display.curx & 1) ? false : !stroke;
                if (!stroke) editor_commit_undo(editor); /* 1バイト完了でコミット */
            } else {
                if (!editor->diff_active) {   /* [#2修正] 記録中の差分が無ければ開始(移動でcurxが奇数のまま戻っても確実に再武装) */
                    editor_save_undo_state(editor);
                }
                memory_set(&editor->memory, addr, (memory_read(&editor->memory, addr) & mask) | (c << sh));
                if ((editor->display.curx & 1) == 1) editor_commit_undo(editor); /* 下位ニブル完了でコミット */
            }
            
            // カーソル移動
            if (editor->display.curx < g_bpl * 2 - 1) {
                editor->display.curx++;
            } else {
                editor->display.curx = 0;
                if (editor->display.cury < LENONSCR / g_bpl - 1) {
                    editor->display.cury++;
                } else {
                    editor->display.homeaddr += (size_t)g_bpl;
                }
            }
        } else if (ch == 'x') {
            editor_save_undo_state(editor);
            if (memory_delete(&editor->memory, display_fpos(&editor->display),
                            display_fpos(&editor->display), false, memory_yank)) {
                editor_commit_undo(editor);
                matcharray_clear(&editor->display.highlight_ranges);
            } else {
                display_stderr(&editor->display, "Invalid range.", editor->scriptingflag,editor->verbose);
                editor_dec_undo(editor);
            }
        } else if (ch == ':') {
            // コマンドモード
            size_t before_len = editor->memory.mem.size;
            disp_curpos(editor);
            char *line = history_getln(&editor->history, ":", HISTORY_MODE_COMMAND);
            int f = editor_commandline(editor, line);
            if (editor->memory.mem.size != before_len) {
                matcharray_clear(&editor->display.highlight_ranges);
            }
            erase_curpos(editor);
            if (f == 1) return;
            else if (f == 0) return;
        }
    }
}

void editor_free(BiEditor *editor) {
    /* 記録中の diff があればキャンセル */
    if (editor->diff_active && editor->memory.current_diff) {
        difflog_free(editor->memory.current_diff);
        free(editor->memory.current_diff);
        editor->memory.current_diff = NULL;
        editor->diff_active = false;
    }
    memory_free(&editor->memory);
    search_free(&editor->search);
    display_free(&editor->display);
    history_free(&editor->history);
    diffstack_free(&editor->undo_stack);
    diffstack_free(&editor->redo_stack);
}

/* ========================================================================
 * コマンドライン処理
 * ======================================================================== */

// 前方宣言
int execute_command(BiEditor *editor, const char *line, size_t idx, 
                    uint64_t x, uint64_t x2, bool xf, bool xf2);

/* --------------------------------------------------------------------
 * 浮動小数点の表示書式
 *
 * 「読み戻すと元のビットパターンに戻る最短の10進表現」を作る。
 * バイナリエディタでは表示された数値から格納バイト列を復元できることが
 * 必要なので、桁数を固定した書式は使えない。
 *
 *   従来 bi.c : float32 に "%g"(6桁) を使っていたため 3.14159 のように
 *               情報が落ち、表示から元の4バイトを復元できなかった。
 *   従来 bi.py: repr() は float32 でも double として最短化するため
 *               3.1415927410125732 と、float32 には存在しない精度まで
 *               ノイズとして出ていた。
 *
 * float32 は float として、float64 は double として往復判定する。
 * bi.py 側も同じ %g ベースの同じ手順を使うので、出力は必ず一致する。
 * -------------------------------------------------------------------- */
static void format_float32_shortest(char *buf, size_t bufsz, float v) {
    /* NaN は glibc の %g が符号ビットを見て "-nan" を出すが、Python の
     * %g は常に "nan" を出す。往復不能な値なので表記を揃える。 */
    if (v != v) { snprintf(buf, bufsz, "nan"); return; }
    if (!isfinite(v)) { snprintf(buf, bufsz, "%g", (double)v); return; }
    for (int prec = 1; prec <= 9; prec++) {
        snprintf(buf, bufsz, "%.*g", prec, (double)v);
        if ((float)strtod(buf, NULL) == v) return;
    }
    snprintf(buf, bufsz, "%.9g", (double)v);
}

static void format_double_shortest(char *buf, size_t bufsz, double v) {
    if (v != v) { snprintf(buf, bufsz, "nan"); return; }   /* "-nan" を出さない */
    if (!isfinite(v)) { snprintf(buf, bufsz, "%g", v); return; }
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(buf, bufsz, "%.*g", prec, v);
        if (strtod(buf, NULL) == v) return;
    }
    snprintf(buf, bufsz, "%.17g", v);
}

/* ========================================================================
 * 型付き数値表示ヘルパー
 * ======================================================================== */
static void cmd_typed_display(BiEditor *editor,
                               uint64_t x, uint64_t x2, bool xf2, char type_char)
{
    int size;
    const char *label;
    switch (type_char) {
        case 's': size = 2;  label = "int16";    break;
        case 'i': size = 4;  label = "int32";    break;
        case 'l': size = 8;  label = "int64";    break;
        case 'q': size = 16; label = "int128";   break;
        case 'f': size = 4;  label = "float32";  break;
        case 'd': size = 8;  label = "float64";  break;
        case 'Q': size = 16; label = "float128"; break;
        /* 符号なし: type_char を負値で区別するため別途文字列引数が必要なので
         * ここでは type_char に ASCII の 'S','I','L' を内部コードとして使う */
        case 'S': size = 2;  label = "uint16";   break;  /* ?us */
        case 'I': size = 4;  label = "uint32";   break;  /* ?ui */
        case 'L': size = 8;  label = "uint64";   break;  /* ?ul */
        default:  return;
    }

    uint64_t start = x;
    uint64_t end   = xf2 ? x2 : x;
    /* [重大な欠陥の修正] 「複数行表示になるか」を end>start という範囲の
     * バイト数だけで決めていたが、実際に出力される行数は
     * floor((end-start)/size)+1 であり、型の幅(size)が範囲より広い場合
     * (例: 4バイトの範囲を128bit型の?qで見る)は end>start でも実際には
     * 1行しか出ない。bi.py 側は実際に生成した行数(len(lines_out))で
     * 判定しており、その基準に合わせてここも「2行以上出力されるか」を
     * 直接計算する。 */
    int multi = (end - start) >= (uint64_t)size;

    if (multi && !editor->scriptingflag) {
        terminal_locate(&editor->term, 0, BOTTOMLN+1);
        terminal_color(&editor->term, 6, 0);
    }

    uint64_t pos = start;
    while (pos <= end) {
        uint8_t raw[16] = {0};
        for (int i = 0; i < size; i++) {
            size_t addr = (size_t)(pos + i);
            raw[i] = addr < editor->memory.mem.size
                   ? editor->memory.mem.data[addr] : 0;
        }

        /* エンディアン変換 (ビッグエンディアン指定時はバイト反転) */
        if (g_big_endian) {
            uint8_t tmp[16];
            for (int i = 0; i < size; i++) tmp[i] = raw[size - 1 - i];
            memcpy(raw, tmp, size);
        }

        char val_str[256];
        switch (type_char) {
            case 's': {
                int16_t v; memcpy(&v, raw, 2);
                snprintf(val_str, sizeof(val_str), "%d", (int)v);
                break;
            }
            case 'i': {
                int32_t v; memcpy(&v, raw, 4);
                snprintf(val_str, sizeof(val_str), "%d", v);
                break;
            }
            case 'l': {
                int64_t v; memcpy(&v, raw, 8);
                snprintf(val_str, sizeof(val_str), "%lld", (long long)v);
                break;
            }
            case 'q': {
                /* 128-bit: hi/lo 形式 */
                uint64_t lo; int64_t hi;
                memcpy(&lo, raw,     8);
                memcpy(&hi, raw + 8, 8);
                if (hi == 0) {
                    snprintf(val_str, sizeof(val_str), "%llu",
                             (unsigned long long)lo);
                } else if (hi == -1LL && (lo >> 63)) {
                    uint64_t alo = ~lo + 1;
                    int64_t  ahi = ~hi + (alo == 0 ? 1 : 0);
                    snprintf(val_str, sizeof(val_str), "-%llu%018llu",
                             (unsigned long long)llabs(ahi),
                             (unsigned long long)alo);
                } else {
                    snprintf(val_str, sizeof(val_str), "%lld * 2^64 + %llu",
                             (long long)hi, (unsigned long long)lo);
                }
                break;
            }
            case 'f': {
                float v; memcpy(&v, raw, 4);
                format_float32_shortest(val_str, sizeof(val_str), v);
                break;
            }
            case 'd': {
                double v; memcpy(&v, raw, 8);
                format_double_shortest(val_str, sizeof(val_str), v);
                break;
            }
            case 'Q': {
                long double v = 0.0L;
                size_t ld_size = sizeof(long double);
                memcpy(&v, raw, ld_size < 16 ? ld_size : 16);
                snprintf(val_str, sizeof(val_str), "%.21Lg", v);
                break;
            }
            case 'S': {
                uint16_t v; memcpy(&v, raw, 2);
                snprintf(val_str, sizeof(val_str), "%u", (unsigned)v);
                break;
            }
            case 'I': {
                uint32_t v; memcpy(&v, raw, 4);
                snprintf(val_str, sizeof(val_str), "%u", v);
                break;
            }
            case 'L': {
                uint64_t v; memcpy(&v, raw, 8);
                snprintf(val_str, sizeof(val_str), "%llu", (unsigned long long)v);
                break;
            }
            default:
                snprintf(val_str, sizeof(val_str), "(unknown)");
        }

        char line_buf[512];
        snprintf(line_buf, sizeof(line_buf),
                 "%08llX: (%s) %s", (unsigned long long)pos, label, val_str);

        if (editor->scriptingflag) {
            if (editor->verbose || g_cmdmode) printf("%s\n", line_buf);
        } else if (multi) {
            printf("%s\n", line_buf);
            fflush(stdout);
        } else {
            display_clrmm(&editor->display);
            terminal_color(&editor->term, 6, 0);
            terminal_locate(&editor->term, 0, BOTTOMLN);
            printf("%s", line_buf);
            fflush(stdout);
        }

        pos += (uint64_t)size;
        if (pos > end) break;
    }

    if (!editor->scriptingflag) {
        if (multi) {
            terminal_color(&editor->term, 4, 0);
            printf("[ Hit any key ]");
            fflush(stdout);
            terminal_getch();
            terminal_clear(&editor->term);
        } else {
            terminal_getch();
            display_clrmm(&editor->display);
        }
    }
}

/* ========================================================================
 * 16進ダンプ表示ヘルパー: [start],[end] h
 *   範囲 [x..x2] を g_bpl バイト/行 (-8 指定時は 8) で
 *   「アドレス + 16進 + ASCII」表示する。
 *   行頭は g_bpl バイト境界に丸めて桁を揃える。
 *   - 対話モード      : 画面はクリアせず、最下行からシアンで表示しキー入力で復帰。
 *   - スクリプト/-c   : -v または -c 実行時に標準出力へプレーン出力（-s 非verboseは無出力）。
 *   表示アドレスはファイル絶対値 (バッファ index + g_partial.offset)。
 *   範囲省略時 (xf2 無し) は 1 バイトのみ対象。
 * ======================================================================== */
static void cmd_hexdump(BiEditor *editor,
                        uint64_t x, uint64_t x2, bool xf, bool xf2)
{
    /* スクリプト(-s)モードで非verbose時は無出力。-c コマンド実行時は出力する。 */
    if (editor->scriptingflag && !editor->verbose && !g_cmdmode) return;
    update_bpl();

    size_t   mem_len = editor->memory.mem.size;
    uint64_t start   = xf ? x : 0;
    uint64_t end     = xf2 ? x2 : (mem_len > 0 ? (uint64_t)(mem_len - 1) : 0);
    if (end < start) { uint64_t t = start; start = end; end = t; }

    if (!editor->scriptingflag) {
        /* 画面はクリアせず、最下行からシアンで表示する */
        terminal_locate(&editor->term, 0, BOTTOMLN + 1);
        terminal_color(&editor->term, 4, 0);   /* シアン (coltab[5]=96) */
    }

    printf("             ");
    for (int i = 0; i < g_bpl; i++) printf("+%X ", i);
    for (int i = 0; i < g_bpl; i++) printf("%X", i);
    printf("\n");

    if (!editor->scriptingflag) {
        terminal_color(&editor->term, 5, 0);   /* シアン (coltab[5]=96) */
    }

    uint64_t row = start - (start % (uint64_t)g_bpl);   /* g_bpl バイト境界へ丸める */
    while (row <= end) {
        uint64_t file_addr = (row + (uint64_t)g_partial.offset) & 0xffffffffffffULL;
        char hexpart[64];    /* "XX " * 16 + 終端 */
        char ascpart[128];   /* UTF-8対応: 最大16×4バイト + 終端 */
        size_t hp = 0, ap = 0;
        /* ヘックスペイン: 常にバイト単位 */
        for (int i = 0; i < g_bpl; i++) {
            uint64_t cur = row + (uint64_t)i;
            if (cur < start || cur > end) {
                hexpart[hp++] = ' '; hexpart[hp++] = ' '; hexpart[hp++] = ' ';
            } else if (cur >= mem_len) {
                hexpart[hp++] = '~'; hexpart[hp++] = '~'; hexpart[hp++] = ' ';
            } else {
                uint8_t b = editor->memory.mem.data[cur];
                char tmp[4];
                snprintf(tmp, sizeof(tmp), "%02X ", b);
                hexpart[hp++] = tmp[0]; hexpart[hp++] = tmp[1]; hexpart[hp++] = tmp[2];
            }
        }
        hexpart[hp] = '\0';
        /* ASCIIペイン: UTF-8対応 */
        for (int i = 0; i < g_bpl; ) {
            uint64_t cur = row + (uint64_t)i;
            if (cur < start || cur > end) { ascpart[ap++] = ' '; i++; continue; }
            if (cur >= mem_len)           { ascpart[ap++] = '~'; i++; continue; }
            uint8_t b = editor->memory.mem.data[cur];
            if (b >= 0xC0 && b <= 0xF7) {
                int nbytes = (b <= 0xDF) ? 2 : (b <= 0xEF) ? 3 : 4;
                uint64_t end_cur = cur + (uint64_t)nbytes - 1;
                if (end_cur <= end && cur + (size_t)nbytes <= mem_len) {
                    bool valid = true;
                    for (int k = 1; k < nbytes; k++) {
                        if ((editor->memory.mem.data[cur + k] & 0xC0) != 0x80) {
                            valid = false; break;
                        }
                    }
                    if (valid) {
                        for (int k = 0; k < nbytes; k++)
                            ascpart[ap++] = (char)editor->memory.mem.data[cur + k];
                        int pads = (nbytes == 4) ? 2 : 1;
                        for (int k = 0; k < pads; k++) ascpart[ap++] = ' ';
                        i += nbytes;
                        continue;
                    }
                }
            }
            ascpart[ap++] = (b >= 0x20 && b <= 0x7E) ? (char)b : '.';
            i++;
        }
        ascpart[ap] = '\0';
        printf("%012llX %s%s\n",
               (unsigned long long)file_addr, hexpart, ascpart);
        row += (uint64_t)g_bpl;
    }
    fflush(stdout);

    if (!editor->scriptingflag) {
        terminal_color(&editor->term, 4, 0);
        printf("[ hit a key ]");
        fflush(stdout);
        terminal_getch();
        terminal_clear(&editor->term);
        terminal_resetcolor(&editor->term);
        display_repaint(&editor->display, editor->filemgr.filename);
    }
}

static int editor_commandline_single(BiEditor *editor, const char *line) {
    editor->cp = display_fpos(&editor->display);
    /* '@'コマンド(Python exec)行はコメント除去をしない。
     * 文字列リテラル内の '#' がコメントと誤認識されるのを防ぐため。 */
    const char *parsed_line = (line[0] == '@') ? line : parser_comment(line);
    
    if (parsed_line[0] == '\0') return -1;
    editor->parser.expr_error = false;

    /* エンディアン切り替え (_big / _little) */
    if (parsed_line[0] == '_') {
        if (strcmp(parsed_line, "_big") == 0) {
            g_big_endian = true;
            display_stdmm(&editor->display, "Switched to big endian.",
                          editor->scriptingflag, editor->verbose);
        } else if (strcmp(parsed_line, "_little") == 0) {
            g_big_endian = false;
            display_stdmm(&editor->display, "Switched to little endian.",
                          editor->scriptingflag, editor->verbose);
        } else {
            display_stderr(&editor->display, "Unknown command. Use '_big' or '_little'.",
                           editor->scriptingflag, editor->verbose);
        }
        return -1;
    }

    /* 型付き数値表示 (?s/?i/?l/?q/?f/?d/?Q/?us/?ui/?ul) — 範囲なし版はここで処理 */
    if (parsed_line[0] == '?' && parsed_line[1] != '\0') {
        char type_ch = 0;
        if (strchr("silqfdQ", parsed_line[1]) && parsed_line[2] == '\0')
            type_ch = parsed_line[1];
        else if (parsed_line[1] == 'u' && parsed_line[2] != '\0' && parsed_line[3] == '\0') {
            if      (parsed_line[2] == 's') type_ch = 'S';
            else if (parsed_line[2] == 'i') type_ch = 'I';
            else if (parsed_line[2] == 'l') type_ch = 'L';
        }
        if (type_ch) {
            uint64_t cur = display_fpos(&editor->display);
            cmd_typed_display(editor, cur, cur, false, type_ch);
            return -1;
        }
    }

    // 終了コマンド
    if (strcmp(parsed_line, "q") == 0) {
        if (editor->memory.lastchange) {
            display_stderr(&editor->display, "No write since last change. To overriding quit, use 'q!'.",
                          editor->scriptingflag, editor->verbose);
            return -1;
        }
        return 0;
    } else if (strcmp(parsed_line, "q!") == 0) {
        g_quit_discard = true;
        return 0;
    } else if (strcmp(parsed_line, "wq") == 0 || strcmp(parsed_line, "wq!") == 0) {
        char msg[256];
        bool success;
        if (g_partial.active) {
            success = filemgr_writefile_partial(&editor->filemgr,
                          editor->filemgr.filename, msg, sizeof(msg));
        } else {
            success = filemgr_writefile(&editor->filemgr,
                          editor->filemgr.filename, msg, sizeof(msg));
        }
        if (success) {
            editor->memory.lastchange = false;
            display_stdmm(&editor->display, "File written and quit.", editor->scriptingflag, editor->verbose);
            return 0;
        } else {
            return -1;
        }
    }
    
    // Undo/Redo
    else if (strcmp(parsed_line, "u") == 0 || strcmp(parsed_line, "undo") == 0) {
        editor_undo(editor);
        return -1;
    } else if (strcmp(parsed_line, "U") == 0 || strcmp(parsed_line, "redo") == 0) {
        editor_redo(editor);
        return -1;
    }
    
    // ファイル書き込み
    else if (parsed_line[0] == 'w') {
        /* ---- wp: パーシャルライト ---- */
        /* Fix: 元の条件 (p1=='p' || (p1=='p' && p2=='\0')) は A||(A&&B) で常に A と等価。
         *      :wp のみ（ファイル名なし）と :wp <filename>（ファイル名あり）を正しく区別する。 */
        if (parsed_line[1] == 'p') {
            /* :wp または :wp <filename> */
            char msg[256];
            const char *fname = editor->filemgr.filename;
            const char *after = parsed_line + 2;
            while (*after == ' ') after++;
            if (*after) fname = after;

            bool success = filemgr_writefile_partial(&editor->filemgr, fname, msg, sizeof(msg));
            if (success) {
                editor->memory.lastchange = false;
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            } else {
                display_stderr(&editor->display, msg, editor->scriptingflag, editor->verbose);
            }
            return -1;
        }
        char msg[256];
        bool fname_specified = (strlen(parsed_line) >= 2);
        const char *fname = editor->filemgr.filename;
        if (fname_specified) {
            fname = parsed_line + 1;
            while (*fname == ' ') fname++;
            if (*fname == '\0') fname_specified = false;
        }
        bool success;
        if (!fname_specified && g_partial.active) {
            /* パーシャルモード中の :w はパーシャルライト */
            success = filemgr_writefile_partial(&editor->filemgr, fname, msg, sizeof(msg));
        } else {
            success = filemgr_writefile(&editor->filemgr, fname, msg, sizeof(msg));
        }
        if (!fname_specified && success) {
            editor->memory.lastchange = false;
        }
        if (msg[0]) {
            if (success) {
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            } else {
                display_stderr(&editor->display, msg, editor->scriptingflag, editor->verbose);
            }
        }
        return -1;
    }
    
    // Python実行 (@コマンド)
    else if (parsed_line[0] == '@') {
        if (strlen(parsed_line) >= 2) {
            const char *python_code = parsed_line + 1;
            
            // 空白をスキップ
            while (*python_code == ' ') python_code++;
            
            if (*python_code == '\0') {
                // 構文エラー: Pythonコードが空
                display_stderr(&editor->display, "Syntax error: No Python code specified.",
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
            
            // 一時ファイルにPythonコードを書き出し
            /* [Bug7修正] 固定パス /tmp/bi_python_tmp.py を mkstemp() に変更。
             * 旧実装は固定パスへのシンボリックリンク攻撃 (TOCTOU) が可能だった。
             * @コマンドはユーザーが自分で書くコードを実行する機能なので
             * インジェクション検証は行わず、ファイル生成の安全性のみ確保する。 */
            /* mkstemp は POSIX 標準。python3 は拡張子なしでも実行できる。 */
            char tmp_path[] = "/tmp/bi_exec_XXXXXX";
            int  tmp_fd = mkstemp(tmp_path);
            if (tmp_fd < 0) {
                display_stderr(&editor->display, "Cannot create temporary file.", 
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
            FILE *tmp = fdopen(tmp_fd, "w");
            if (!tmp) {
                close(tmp_fd); unlink(tmp_path);
                display_stderr(&editor->display, "Cannot create temporary file.", 
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
            fprintf(tmp, "%s\n", python_code);
            fclose(tmp);   /* tmp_fd も close される */

            if (!editor->scriptingflag) {
                display_clrmm(&editor->display);
                terminal_color(&editor->term, 7, 0);
                terminal_locate(&editor->term, 0, BOTTOMLN);
            }

            char cmd[sizeof(tmp_path) + 32];
            snprintf(cmd, sizeof(cmd), "python3 %s 2>&1", tmp_path);
            int ret = system(cmd);
            (void)ret;

            if (!editor->scriptingflag) {
                terminal_color(&editor->term, 4, 0);
                printf("[ Hit a key ]");
                fflush(stdout);
                terminal_getch();
                terminal_clear(&editor->term);
            }

            unlink(tmp_path);
        } else {
            // 構文エラー: @の後に何もない
            display_stderr(&editor->display, "Syntax error: No Python code specified.",
                          editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    
    // 特殊コマンド
    // シェルコマンド実行
    else if (parsed_line[0] == '!') {
        if (strlen(parsed_line) >= 2) {
            const char *shell_cmd = parsed_line + 1;
            while (*shell_cmd == ' ') shell_cmd++;
            
            if (*shell_cmd == '\0') {
                // 構文エラー: シェルコマンドが空
                display_stderr(&editor->display, "Syntax error: No shell command specified.",
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
            
            if (!editor->scriptingflag) {
                terminal_color(&editor->term, 7, 0);
                printf("\n");
                fflush(stdout);
            }
            int ret = system(parsed_line + 1);
            (void)ret;  // 返り値を使用（警告抑制）
            
            if (!editor->scriptingflag) {
                terminal_color(&editor->term, 4, 0);
                printf("[ Hit any key to return ]");
                fflush(stdout);
                terminal_getch();
                terminal_clear(&editor->term);
            }
        } else {
            // 構文エラー: !の後に何もない
            display_stderr(&editor->display, "Syntax error: No shell command specified.",
                          editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    // 値の計算と表示
    else if (parsed_line[0] == '?') {
        if (strlen(parsed_line) >= 2) {
            size_t idx = 1;
            uint64_t v = parser_expression(&editor->parser, parsed_line, &idx);
            if (v == UNKNOWN) {
                display_stderr(&editor->display, "Invalid expression.",
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
            if (v != UNKNOWN) {
                /* bi.py の printvalue() と同じく常に3文字幅にする
                 * ('^@ ' / ' . ' / '\'a\'')。 */
                char s[4] = " . ";
                if (v < 0x20) {
                    snprintf(s, sizeof(s), "^%c ", (char)(v + '@'));
                } else if (v > 0x7E) {
                    strcpy(s, " . ");
                } else {
                    snprintf(s, sizeof(s), "'%c'", (char)v);
                }
                
                /* bi.py の printvalue() と同一の書式に揃える。
                 * 10進は幅10で右詰め、16進(16桁)/8進(24桁)は bi.py と
                 * 同じく4桁ごとに空白で区切る。b行の4桁区切りとも揃う。 */
                char hexbuf[17], octbuf[25];
                char spaced_hex[24], spaced_oct[32];
                snprintf(hexbuf, sizeof(hexbuf), "%016llX", (unsigned long long)v);
                snprintf(octbuf, sizeof(octbuf), "%024llo", (unsigned long long)v);
                group4(hexbuf, spaced_hex, sizeof(spaced_hex));
                group4(octbuf, spaced_oct, sizeof(spaced_oct));

                char msg[256];
                snprintf(msg, sizeof(msg),
                        "d%10llu  x%s  o%s %s",
                        (unsigned long long)v, spaced_hex, spaced_oct, s);
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                
                if (!editor->scriptingflag) {
                    // インタラクティブモードのみバイナリ表示してキー入力待ち
                    terminal_locate(&editor->term, 0, BOTTOMLN + 1);
                    terminal_color(&editor->term, 6, 0);
                    printf("b");
                    for (int i = 63; i >= 0; i--) {
                        if (i % 4 == 3 && i!=63) printf(" ");
                        printf("%d", (int)((v >> i) & 1));
                    }
                    fflush(stdout);
                    terminal_getch();
                    terminal_locate(&editor->term, 0, BOTTOMLN + 1);
                    printf("%*s", 80, "");
                    fflush(stdout);
                } else {
                    // スクリプトモード
                    if (editor->verbose) {
                        printf("b");
                        for (int i = 63; i >= 0; i--) {
                            if (i % 4 == 3 && i!=63) printf(" ");
                            printf("%d", (int)((v >> i) & 1));
                        }
                        printf("\n");
                    }
                }
            }
        }
        return -1;
    }
    // 検索
    else if (parsed_line[0] == '/') {
        // 検索処理
        if (strlen(parsed_line) > 2 && parsed_line[0] == '/' && parsed_line[1] == '/') {
            // Hex検索 (//で始まる)
            ByteArray sm;
            parser_get_hexs(&editor->parser, parsed_line, 2, &sm);
            if (editor_expr_rejected(editor)) {
                bytearray_free(&sm);
                return -1;
            }
            if (sm.size > 0) {
                bytearray_free(&editor->search.smem);
                editor->search.smem = sm;
                editor->search.regexp = false;
                editor->search.remem[0] = '\0';
                
                matcharray_clear(&editor->display.highlight_ranges);
                search_all(&editor->search, editor->memory.mem.size,
                          &editor->display.highlight_ranges);
                
                if (editor->display.highlight_ranges.size > 0) {
                    display_jump(&editor->display, editor->display.highlight_ranges.data[0].pos);
                    char msg[256];
                    snprintf(msg, sizeof(msg), "Found %zu match(es)",
                            editor->display.highlight_ranges.size);
                    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                } else {
                    display_stderr(&editor->display, "Not found", editor->scriptingflag, editor->verbose);
                }
            } else {
                // 構文エラー: 検索パターンが無効
                display_stderr(&editor->display, "Syntax error: Invalid hex search pattern.",
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
        } else if (strlen(parsed_line) > 1 && parsed_line[0] == '/') {
            // 正規表現検索
            // 末尾の / を削除
            char pattern[LINE_MAX_SIZE];
            strncpy(pattern, parsed_line + 1, LINE_MAX_SIZE - 1);
            pattern[sizeof(pattern) - 1] = '\0';

            /* 末尾の / を探して削除。末尾の / は対話モード(上の 'ch == /'
             * ハンドラ)や bi.py の get_restr() と同様に省略可能とする
             * (無ければエラーにせずそのまま扱う)。以前は必須にしていた
             * ため、コマンドラインモード(-c/-s/':'プロンプト)でだけ
             * "/pattern"(閉じ'/'なし)が構文エラーになり、対話モードでの
             * 通常の使い方と食い違っていた。 */
            size_t len = strlen(pattern);
            if (len > 0 && pattern[len - 1] == '/') {
                pattern[len - 1] = '\0';
            }

            if (pattern[0]) {
                char rerr_[128];
                if (!editor_regex_valid(pattern, rerr_, sizeof(rerr_))) {
                    char emsg_[256];
                    snprintf(emsg_, sizeof(emsg_),
                             "Invalid regular expression: %s", rerr_);
                    display_stderr(&editor->display, emsg_,
                                  editor->scriptingflag, editor->verbose);
                } else {
                strncpy(editor->search.remem, pattern, sizeof(editor->search.remem) - 1);
                editor->search.remem[sizeof(editor->search.remem) - 1] = '\0';
                editor->search.regexp = true;
                bytearray_free(&editor->search.smem);
                bytearray_init(&editor->search.smem);
                
                matcharray_clear(&editor->display.highlight_ranges);
                search_all(&editor->search, editor->memory.mem.size,
                          &editor->display.highlight_ranges);
                
                if (editor->display.highlight_ranges.size > 0) {
                    display_jump(&editor->display, editor->display.highlight_ranges.data[0].pos);
                    char msg[256];
                    snprintf(msg, sizeof(msg), "Found %zu match(es)",
                            editor->display.highlight_ranges.size);
                    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                } else {
                    display_stderr(&editor->display, "Not found", editor->scriptingflag, editor->verbose);
                }
                }
            } else {
                // 構文エラー: 空の正規表現
                display_stderr(&editor->display, "Syntax error: Empty regex pattern.",
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
        }
        return -1;
    }
    
    // ファイル読み込み（範囲なし）
    else if (parsed_line[0] == 'r') {
        /* ---- pr: パーシャルリード ---- */
        if (parsed_line[1] == 'p') {
            /*
             * :rp — 起動時コマンドラインで指定した範囲を再ロード
             */
            char msg[256];
            bool success = filemgr_readfile_partial(
                &editor->filemgr, editor->filemgr.filename,
                g_partial.init_offset, g_partial.init_length,
                msg, sizeof(msg));
            if (success) {
                display_jump(&editor->display, 0);
                matcharray_clear(&editor->display.highlight_ranges);
                display_stdmm(&editor->display, msg,
                              editor->scriptingflag, editor->verbose);
            } else {
                display_stderr(&editor->display, msg,
                               editor->scriptingflag, editor->verbose);
            }
            return -1;
        }

        if (strlen(parsed_line) < 2) {
            /* :r のみ — パーシャルモードを解除せず再読み込み
             *   パーシャル中 → 同じオフセット・長さで再ロード
             *   通常モード  → ファイル全体を再ロード            */
            char msg[256];
            bool success;
            if (g_partial.active) {
                success = filemgr_readfile_partial(&editor->filemgr,
                              editor->filemgr.filename,
                              g_partial.offset, g_partial.length,
                              msg, sizeof(msg));
            } else {
                success = filemgr_readfile(&editor->filemgr,
                              editor->filemgr.filename, msg, sizeof(msg));
            }
            /* 破綻点修正: 以前は success を見る前に display_jump(0) と
             * matcharray_clear() を無条件実行していたため、読み込みに
             * 失敗した(ファイルが権限変更/ディレクトリ化されていた等)
             * 場合でもバッファは無変更のままカーソルだけ0へ飛び、
             * 検索ハイライトも消えて成否を誤解させていた。bi.py 側は
             * 元々 if success: の中でだけ行っており、それに揃える。 */
            if (success) {
                display_jump(&editor->display, 0);
                matcharray_clear(&editor->display.highlight_ranges);
                display_stdmm(&editor->display,
                              msg[0] ? msg : "Original file read.",
                              editor->scriptingflag, editor->verbose);
            } else {
                display_stderr(&editor->display,
                               msg[0] ? msg : "Read error.",
                               editor->scriptingflag, editor->verbose);
            }
            return -1;
        }
    }  /* end of else if (parsed_line[0] == 'r') */
    
    // スクリプト実行（T/tコマンド）
    else if (parsed_line[0] == 'T' || parsed_line[0] == 't') {
        if (strlen(parsed_line) >= 2) {
            bool old_verbose = editor->verbose;
            bool old_scripting = editor->scriptingflag;
            
            editor->verbose = (parsed_line[0] == 'T');
            
            const char *scriptfile = parsed_line + 1;
            while (*scriptfile == ' ') scriptfile++;
            
            if (*scriptfile) {
                printf("\n");
                int result = editor_scripting(editor, scriptfile);
                g_quit_discard = false;   /* スクリプト内の q! は外へ波及させない */

                /* [重大な欠陥の修正] bi.py の同箇所
                 * (self.verbose and not self.scriptingflag: 待機→
                 *  self.scriptingflag復元→not scriptingflag: 画面クリア)
                 * と同じ手順を踏む。editor_scripting() はもう scriptingflag
                 * を書き換えないので、この時点の editor->scriptingflag は
                 * まだ呼び出し前(外側)の値のまま。対話モード由来
                 * (scriptingflag==false)でTを使ったときだけキー入力を
                 * 待ち、その後スタックから復元してから画面をクリアする。
                 * 以前はこの待機・クリア処理自体が丸ごと欠落しており、
                 * ネストしたT/t実行後の画面がbi.pyと食い違っていた。 */
                if (editor->verbose && !editor->scriptingflag) {
                    display_stdmm(&editor->display, "[ Hit any key ]",
                                  editor->scriptingflag, editor->verbose);
                    terminal_getch();
                }

                editor->verbose = old_verbose;
                editor->scriptingflag = old_scripting;
                if (!editor->scriptingflag) {
                    terminal_clear(&editor->term);
                }

                if (result == 0 || result == 1) {
                    return result;
                }
            } else {
                // 構文エラー: スクリプトファイルが指定されていない
                display_stderr(&editor->display, "Syntax error: No script file specified.",
                              editor->scriptingflag, editor->verbose);
                editor->verbose = old_verbose;
                editor->scriptingflag = old_scripting;
            }
        } else {
            // 構文エラー: T/tの後に何もない
            display_stderr(&editor->display, "Syntax error: No script file specified.",
                          editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    
    // 検索（n/N）
    else if (parsed_line[0] == 'n') {
        if (!editor->search.regexp && editor->search.smem.size == 0) {
            display_stderr(&editor->display, "No data to search.",
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
        size_t pos = search_next(&editor->search, display_fpos(&editor->display) + 1,
                                editor->memory.mem.size);
        if (pos != (size_t)-1) {
            if (editor->display.highlight_ranges.size == 0) {
                search_all(&editor->search, editor->memory.mem.size,
                          &editor->display.highlight_ranges);
            }
            display_jump(&editor->display, pos);
        } else {
            display_stderr(&editor->display, "Not found.",
                           editor->scriptingflag, editor->verbose);
        }
        return -1;
    } else if (parsed_line[0] == 'N') {
        if (!editor->search.regexp && editor->search.smem.size == 0) {
            display_stderr(&editor->display, "No data to search.",
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
        /* cur==0 のとき cur-1 は size_t アンダーフローするが、
         * search_last 内でクランプされるので呼び出し側はそのまま渡してよい。 */
        size_t pos = search_last(&editor->search, display_fpos(&editor->display) - 1,
                                editor->memory.mem.size);
        if (pos != (size_t)-1) {
            if (editor->display.highlight_ranges.size == 0) {
                search_all(&editor->search, editor->memory.mem.size,
                          &editor->display.highlight_ranges);
            }
            display_jump(&editor->display, pos);
        } else {
            display_stderr(&editor->display, "Not found.",
                           editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    
    // 範囲コマンドのパース
    size_t idx = parser_skipspc(parsed_line, 0);
    uint64_t x = parser_expression(&editor->parser, parsed_line, &idx);
    bool xf = false, xf2 = false;

    if (x == UNKNOWN) {
        x = display_fpos(&editor->display);
    } else {
        xf = true;
    }
    uint64_t x2 = x;
    
    idx = parser_skipspc(parsed_line, idx);
    if (!xf && parsed_line[idx] == '*') {
        /* 先頭アドレス省略 + '*length' 形式:
         * カレント位置 '.' から '.+length-1' を範囲とする (comma 不要)。
         * x はカレント位置という明示的な範囲始点として確定するので、
         * 以降の "xf && xf2" による範囲指定判定 (i/I の fill 等) が
         * 効くよう xf も true にする ('.,*length' を書いたのと同じ扱い)。
         * display_fpos() はバッファ相対値を返す (明示 '.' は
         * parser_to_abs() 経由でファイル絶対値へ変換されてから xf=true に
         * なる) ため、ここでも同じ変換を通してから xf を立てないと、
         * パーシャル編集中の絶対値チェック/差し引きが二重にずれる。 */
        idx = parser_skipspc(parsed_line, idx + 1);
        uint64_t t = parser_expression(&editor->parser, parsed_line, &idx);
        if (t == UNKNOWN) t = 1;
        x = parser_to_abs(x);
        x2 = x + t - 1;
        xf = true;
        xf2 = true;
    } else if (parsed_line[idx] == ',') {
        idx = parser_skipspc(parsed_line, idx + 1);
        if (parsed_line[idx] == '*') {
            idx = parser_skipspc(parsed_line, idx + 1);
            uint64_t t = parser_expression(&editor->parser, parsed_line, &idx);
            if (t == UNKNOWN) t = 1;
            x2 = x + t - 1;
            xf2= true;
        } else {
            uint64_t t = parser_expression(&editor->parser, parsed_line, &idx);
            if (t != UNKNOWN) {
                x2 = t;
                xf2 = true;
            }
        }
    }

    /* {} 式が拒否されたら、省略扱いにせずここで止める */
    if (editor_expr_rejected(editor)) return -1;

    if (x2 < x) x2 = x;
    idx = parser_skipspc(parsed_line, idx);

    /* パーシャル編集中: ユーザー入力アドレスはファイル絶対値
     * → バッファ相対インデックス (addr - g_partial.offset) に変換
     * ただし rp コマンドは絶対アドレスをそのまま使うので変換しない */
    {
        const char *nc = &parsed_line[idx];
        bool is_rp = (nc[0] == 'r' && nc[1] == 'p');
        if (g_partial.active && g_partial.offset > 0 && !is_rp) {
            /* 窓の外を指す絶対アドレスは "Invalid range." として拒否する。
             * 以前は bi.py に合わせて max(0, addr - offset) にクランプして
             * いたが、これは窓外のアドレスを黙って窓の先頭 1 バイトへ潰す。
             * 例: -o 100 -l 10 で読んだ状態の '0,f i aa' が 0x100 の 1
             * バイトだけを書き換え、16 バイト埋めたつもりの利用者に何も
             * 知らせずに済ませてしまう。bi.py 側も同時に拒否へ揃えた。
             * 末尾への追記を妨げないよう、上限は offset+mem.size を許す。 */
            uint64_t lo = (uint64_t)g_partial.offset;
            uint64_t hi = (uint64_t)g_partial.offset + (uint64_t)editor->memory.mem.size;
            if ((xf  && (x  < lo || x  > hi)) ||
                (xf2 && (x2 < lo || x2 > hi))) {
                display_stderr(&editor->display, "Invalid range.",
                               editor->scriptingflag, editor->verbose);
                return -1;
            }
            if (xf) {
                x = x - g_partial.offset;
            }
            if (xf2) {
                x2 = x2 - g_partial.offset;
            }
            else if (xf) x2 = x;  /* x2 = x と連動していたケース */
        }
    }

    if (parsed_line[idx] == '\0') {
        display_jump(&editor->display, x);
        return -1;
    }
    
    return execute_command(editor, parsed_line, idx, x, x2, xf, xf2);
}

int editor_commandline(BiEditor *editor, const char *line) {
    /* '::'区切りマルチステートメント対応。'\::'はリテラルの'::'。
     * シェルの'&&'と同様に、あるステートメントがdisplay_stderr()経由の
     * エラーを起こした場合、以降のステートメントの実行を打ち切る
     * (axx.py版のcommandline()と同じ考え方)。error_occurredはセッション
     * 全体を通した「一度でもエラーが発生したか」を示すsticky flag
     * (非対話実行の終了コード判定用、行5442参照)なので、直接は使わず
     * ステートメントごとに退避/リセット/合成することで「このステート
     * メントがエラーを起こしたか」だけを取り出す。 */
    int len = (int)strlen(line);
    char *buf = malloc(len + 1);
    if (!buf) return -1;

    int ret = -1;
    int bi = 0;
    int i = 0;
    while (i <= len) {
        if (line[i] == '\\' && line[i+1] == ':' && line[i+2] == ':') {
            buf[bi++] = ':';
            buf[bi++] = ':';
            i += 3;
        } else if ((line[i] == ':' && line[i+1] == ':') || line[i] == '\0') {
            buf[bi] = '\0';
            /* 先頭・末尾の空白を除去 */
            char *stmt = buf;
            while (*stmt == ' ' || *stmt == '\t') stmt++;
            int slen = (int)strlen(stmt);
            while (slen > 0 && (stmt[slen-1] == ' ' || stmt[slen-1] == '\t')) stmt[--slen] = '\0';
            if (*stmt) {
                bool err_before = editor->display.error_occurred;
                editor->display.error_occurred = false;
                ret = editor_commandline_single(editor, stmt);
                bool stmt_failed = editor->display.error_occurred;
                editor->display.error_occurred = err_before || stmt_failed;
                if (ret == 0) { free(buf); return 0; }
                if (stmt_failed) break;
            }
            bi = 0;
            if (line[i] == '\0') break;
            i += 2;
        } else {
            buf[bi++] = line[i];
            i++;
        }
    }
    free(buf);
    return ret;
}

/* シフト/ローテートの繰り返し回数上限(compareコマンドのFCMP_MAXNに倣う) */
#define MAX_SHIFT_TIMES 8192

/* 破綻点修正: i/I コマンドの "*N" 明示的繰り返しや範囲指定fillモードは、
 * repeat_count/range_len をそのまま bytearray_push() のループ回数に使うため
 * 上限が無く、桁を1つ打ち間違えるだけで(例: "0i 41*99999999999")数百GB
 * 相当のメモリ確保・ループを試みてハングアップしていた。妥当な上限(1GiB)
 * を設けて明確なエラーにする。(MAX_FILL_SIZE 自体はファイル冒頭に移動し、
 * memory_overwrite/memory_insert のアドレスgapチェックと共有している) */

/* 破綻点修正: ビット演算・シフト/ローテートの対象範囲がバッファ内に収まって
 * いるか検査する。これらのコマンドはd(削除)/y(ヤンク)と違って範囲チェックを
 * 行わず、memory_set()のバッファ自動拡張(0埋め)にそのまま乗っていたため、
 * 終了アドレスの入力ミスだけでファイルサイズが際限なく膨れ上がる事故に
 * なっていた(例: 2バイトのファイルに対し "0,200000|ff" を実行すると
 * 200万バイト超に肥大化する)。d と同じく、範囲がバッファ末尾を超える場合は
 * 明確なエラーとして拒否する。 */
static bool editor_check_op_range(BiEditor *editor, uint64_t x, uint64_t x2) {
    size_t mem_len = editor->memory.mem.size;
    if (mem_len == 0 || x >= mem_len || x2 >= mem_len) {
        display_stderr(&editor->display, "Invalid range.",
                       editor->scriptingflag, editor->verbose);
        return false;
    }
    return true;
}

int execute_command(BiEditor *editor, const char *line, size_t idx,
                    uint64_t x, uint64_t x2, bool xf, bool xf2) {
    /* 型付き数値表示 (?s/?i/?l/?q/?f/?d/?Q/?us/?ui/?ul) — 範囲付き版 */
    if (line[idx] == '?') {
        char type_ch = 0;
        const char *rest = line + idx + 1;
        if (strchr("silqfdQ", rest[0]) && rest[1] == '\0')
            type_ch = rest[0];
        else if (rest[0] == 'u' && rest[1] != '\0' && rest[2] == '\0') {
            if      (rest[1] == 's') type_ch = 'S';
            else if (rest[1] == 'i') type_ch = 'I';
            else if (rest[1] == 'l') type_ch = 'L';
        }
        if (type_ch) {
            cmd_typed_display(editor, x, x2, xf2, type_ch);
            return -1;
        }
    }

    /* 16進ダンプ: [start],[end] h */
    if (line[idx] == 'h') {
        cmd_hexdump(editor, x, x2, xf, xf2);
        return -1;
    }

    // yank
    if (line[idx] == 'y') {
        idx++;
        if (!xf && !xf2) {
            ByteArray m;
            idx = parser_skipspc(line, idx);
            if (line[idx] == '/' && line[idx + 1] != '/') {
                /* y/str: 文字列をヤンクする (bi.py の get_str_or_hexs と同じ)。
                 * 以前は常に16進データとして解析していたため、文字列形式では
                 * ヤンクバッファが空になっていた。 */
                char str[LINE_MAX_SIZE];
                idx = parser_get_restr(line, idx + 1, str);
                bytearray_init(&m);
                for (size_t i = 0; str[i]; i++) {
                    bytearray_push(&m, (uint8_t)str[i]);
                }
            } else {
                idx = parser_get_hexs(&editor->parser, line, idx, &m);
            }
            if (editor_expr_rejected(editor)) {
                bytearray_free(&m);
                return -1;
            }
            bytearray_free(&editor->memory.yank);
            editor->memory.yank = m;
        } else {
            memory_yank(&editor->memory, x, x2);
        }
        char msg[256];
        snprintf(msg, sizeof(msg), "%zu bytes yanked.", editor->memory.yank.size);
        display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
        return -1;
    }
    
 /* ========================================================================
  * [start],[end] w <filename>   --- 範囲を別ファイルに書き出し（エクスポート）
  * ======================================================================== */
    if (line[idx] == 'w') {
        idx++;                              /* 'w' をスキップ */
        idx = parser_skipspc(line, idx);

        if (line[idx] == '\0') {
            display_stderr(&editor->display,
                "Filename required for range write (ex: 100,1ff w dump.bin)",
                editor->scriptingflag, editor->verbose);
            return -1;
        }

        /* 行末までをファイル名として取得（スペースを含む名前もOK） */
        char fname[4096];
        size_t flen = 0;
        while (line[idx] && flen < sizeof(fname) - 1) {
            fname[flen++] = line[idx++];
        }
        fname[flen] = '\0';

        /* 範囲チェック */
        if (!xf || !xf2 || x > x2) {
            display_stderr(&editor->display, "Invalid range.", 
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
        if (x >= editor->memory.mem.size) {
            display_stderr(&editor->display, "Range start is beyond end of buffer.", 
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
        if (x2 >= editor->memory.mem.size) {
            x2 = editor->memory.mem.size - 1;
        }

        /* 範囲データを抽出 */
        ByteArray data;
        bytearray_init(&data);
        for (uint64_t i = x; i <= x2; i++) {
            bytearray_push(&data, editor->memory.mem.data[i]);
        }

        /* 書き込み */
        /* [破綻点修正] この範囲書き込み(start,end w fn)コマンドはfilemgr_writefile()
         * を経由せず独自にfopen()を呼んでいたため、そちらに追加済みのerrnoベースの
         * 理由分け(is a directory./permission denied.)が適用されず、常に汎用の
         * "Cannot open output file."になっていた(bi.pyのwrtfile()は正しく理由を
         * 報告する)。filemgr_writefile()と同じ分岐をここにも適用する。 */
        errno = 0;
        FILE *f = fopen(fname, "wb");
        if (!f) {
            char wmsg[300];
            switch (filemgr_classify_open_errno(errno)) {
                case FS_OPEN_ERR_ISDIR:
                    snprintf(wmsg, sizeof(wmsg), "Cannot write '%s': is a directory.", fname);
                    break;
                case FS_OPEN_ERR_ACCES:
                    snprintf(wmsg, sizeof(wmsg), "Cannot write '%s': permission denied.", fname);
                    break;
                case FS_OPEN_ERR_NOENT:
                case FS_OPEN_ERR_OTHER:
                    snprintf(wmsg, sizeof(wmsg), "Cannot write '%s': %s.", fname, strerror(errno));
                    break;
                default:
                    snprintf(wmsg, sizeof(wmsg), "Cannot open output file.");
                    break;
            }
            display_stderr(&editor->display, wmsg, 
                           editor->scriptingflag, editor->verbose);
            bytearray_free(&data);
            return -1;
        }
        size_t written = fwrite(data.data, 1, data.size, f);
        bool write_ok = (written == data.size) && !ferror(f);
        /* fclose() 自体もバッファのフラッシュ失敗(ENOSPC等)を戻り値で報告する。
         * 小さい書き込みは fwrite() 時点では成功して見えても、実際のディスクへの
         * 反映は fclose() 時のフラッシュで初めて失敗することがある(/dev/full で実証)。 */
        if (fclose(f) != 0) write_ok = false;

        char msg[256];
        if (!write_ok) {
            /* [破綻点修正] 短い書き込みを成功扱いのまま件数だけ表示していた。
             * 失敗を明確なエラーとして報告する(filemgr_writefile と同種の修正)。 */
            snprintf(msg, sizeof(msg), "error - write failed: only %zu/%zu bytes written to '%s'.",
                     written, data.size, fname);
            display_stderr(&editor->display, msg, editor->scriptingflag, editor->verbose);
        } else {
            snprintf(msg, sizeof(msg), "%zu bytes written to '%s'", written, fname);
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
        }

        bytearray_free(&data);
        return -1;
    }

    // paste
    if (line[idx] == 'p') {
        if (editor->memory.yank.size > 0) {
            editor_save_undo_state(editor);
            memory_overwrite(&editor->memory, x, editor->memory.yank.data, editor->memory.yank.size);
            editor_commit_undo(editor);
            char msg[256];
            snprintf(msg, sizeof(msg), "%llu bytes pasted.", (unsigned long long)editor->memory.yank.size);
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            display_jump(&editor->display, x + editor->memory.yank.size);
        } else {
            display_stderr(&editor->display, "Yank buffer empty.",
                           editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    
    if (line[idx] == 'P') {
        if (editor->memory.yank.size > 0) {
            editor_save_undo_state(editor);
            memory_insert(&editor->memory, x, editor->memory.yank.data, editor->memory.yank.size);
            editor_commit_undo(editor);
            char msg[256];
            snprintf(msg, sizeof(msg), "%llu bytes pasted (insert).", (unsigned long long)editor->memory.yank.size);
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            display_jump(&editor->display, x + editor->memory.yank.size);
        } else {
            display_stderr(&editor->display, "Yank buffer empty.",
                           editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    
    // mark
    if (line[idx] == 'm') {
        if (line[idx + 1] >= 'a' && line[idx + 1] <= 'z') {
            editor->memory.mark[line[idx + 1] - 'a'] = x;
            return -1;
        } else if (line[idx + 1] != '\0') {
            // 構文エラー: 無効なマーク文字
            display_stderr(&editor->display, "Syntax error: Invalid mark character (use 'ma' to 'mz').",
                          editor->scriptingflag, editor->verbose);
            return -1;
        }
        // 'm'だけの場合は次の処理へ（未認識コマンドとして処理される）
    }
    
    // partial read: [offset,end] rp
    // Fix: 重複ハンドラを統合。xf があれば絶対アドレスで範囲指定、
    //      なければ init_offset/init_length を使う。
    if (line[idx] == 'r' && line[idx + 1] == 'p') {
        size_t abs_off  = xf  ? (size_t)x  : g_partial.init_offset;
        size_t load_len = xf2 ? ((size_t)x2 >= abs_off ? (size_t)x2 - abs_off + 1 : 0)
                               : g_partial.init_length;
        char msg[256];
        bool success = filemgr_readfile_partial(
            &editor->filemgr, editor->filemgr.filename,
            abs_off, load_len, msg, sizeof(msg));
        if (success) {
            g_partial.init_offset = abs_off;
            g_partial.init_length = load_len;
            display_jump(&editor->display, 0);
            matcharray_clear(&editor->display.highlight_ranges);
            display_stdmm(&editor->display, msg,
                          editor->scriptingflag, editor->verbose);
        } else {
            display_stderr(&editor->display, msg,
                           editor->scriptingflag, editor->verbose);
        }
        return -1;
    }

    // read file (r/R commands)
    if (line[idx] == 'r' || line[idx] == 'R') {
        char cmd = line[idx];
        idx++;
        idx = parser_skipspc(line, idx);

        /* ファイル名省略時はカレントファイルを使う */
        const char *filename = (idx >= strlen(line))
                               ? editor->filemgr.filename
                               : line + idx;
        /* [破綻点修正] r/Rコマンドもfilemgr_readfileとは別に独自にfopen()
         * を呼んでおり、同じ問題(fopen失敗理由の未区別、及びLinux/glibcで
         * fopen(dir,"rb")が成功した場合にftell()がディレクトリに対し巨大値
         * を返し得ることへの対処漏れ)を抱えていた。bi.pyのr/Rは
         * `File read error: {e.strerror}.`で理由を報告するのに対し、
         * C版はディレクトリ指定時に的外れな"Memory allocation error."を
         * 返していた(ftellの巨大値でmallocが失敗するため)。
         * filemgr_readfileと同じerrno/fstatベースの判定を適用する。 */
        errno = 0;
        FILE *f = fopen(filename, "rb");
        if (!f) {
            char rmsg[300];
            switch (filemgr_classify_open_errno(errno)) {
                case FS_OPEN_ERR_NOENT:
                    snprintf(rmsg, sizeof(rmsg), "File read error: No such file or directory.");
                    break;
                case FS_OPEN_ERR_ISDIR:
                    snprintf(rmsg, sizeof(rmsg), "File read error: Is a directory.");
                    break;
                case FS_OPEN_ERR_ACCES:
                    snprintf(rmsg, sizeof(rmsg), "File read error: Permission denied.");
                    break;
                case FS_OPEN_ERR_OTHER:
                    snprintf(rmsg, sizeof(rmsg), "File read error: %s.", strerror(errno));
                    break;
                default:
                    snprintf(rmsg, sizeof(rmsg), "File read error.");
                    break;
            }
            display_stderr(&editor->display, rmsg,
                          editor->scriptingflag, editor->verbose);
            return -1;
        }

        /* fopen(dir, "rb") はLinux/glibcでは成功し得るため、ここでも
         * 明示的にディレクトリ判定を行う。 */
        if (filemgr_fd_is_directory(f)) {
            fclose(f);
            display_stderr(&editor->display, "File read error: Is a directory.",
                          editor->scriptingflag, editor->verbose);
            return -1;
        }

        // ファイルサイズを取得
        fseek(f, 0, SEEK_END);
        long fsize = ftell(f);
        fseek(f, 0, SEEK_SET);
        
        if (fsize > 0) {
            uint8_t *buffer = malloc(fsize);
            if (buffer) {
                size_t read_size = fread(buffer, 1, fsize, f);
                fclose(f);
                
                editor_save_undo_state(editor);
                if (cmd == 'r') {
                    // overwrite
                    memory_overwrite(&editor->memory, x, buffer, read_size);
                } else {
                    // insert
                    memory_insert(&editor->memory, x, buffer, read_size);
                }
                editor_commit_undo(editor);
                
                char msg[256];
                snprintf(msg, sizeof(msg), "%zu bytes read from %s", read_size, filename);
                display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
                display_jump(&editor->display, x + read_size);
                
                free(buffer);
                return -1;
            } else {
                fclose(f);
                display_stderr(&editor->display, "Memory allocation error.", 
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
        } else {
            fclose(f);
            display_stderr(&editor->display, "File specified is empty.",
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
    }
    
    // delete
    if (line[idx] == 'd') {
        editor_save_undo_state(editor);
        if (memory_delete(&editor->memory, x, x2, true, memory_yank)) {
            editor_commit_undo(editor);
            char msg[256];
            snprintf(msg, sizeof(msg), "%llu bytes deleted.", (unsigned long long)(x2 - x + 1));
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            display_jump(&editor->display, x);
        } else {
            display_stderr(&editor->display, "Invalid range.", editor->scriptingflag,editor->verbose);
            editor_dec_undo(editor);
        }
        return -1;
    }
    
    // insert/overwrite
    // execute_command() 内の i / I 処理部分を以下のように置き換え

    if (line[idx] == 'i' || line[idx] == 'I') {
        char ch = line[idx];
        idx++;
        idx = parser_skipspc(line, idx);

        // データ部分を読み込む
        ByteArray pattern;
        bytearray_init(&pattern);

        bool is_repeat = false;
        uint64_t repeat_count = 1;

        // まずパターンを読む（//16進列 か /.../文字列 か 素の16進列）
        if (line[idx] == '/' && line[idx + 1] == '/') {
            /* 明示的な16進データ指定: i//xx yy zz / I//xx yy zz
             * （素の "i xx yy zz" と同じ16進列だが、文字列形式 "i/text" と
             *  書式を揃えて明示できるようにする。parser_get_hexs が先頭の
             *  "//" を読み飛ばすので idx をそのまま渡す） */
            idx = parser_get_hexs(&editor->parser, line, idx, &pattern);
        } else if (line[idx] == '/') {
            char str[LINE_MAX_SIZE];
            idx = parser_get_restr(line, idx + 1, str);
            for (size_t i = 0; str[i]; i++) {
                bytearray_push(&pattern, (uint8_t)str[i]);
            }
        } else {
            idx = parser_get_hexs(&editor->parser, line, idx, &pattern);
        }

        if (editor_expr_rejected(editor)) {
            bytearray_free(&pattern);
            return -1;
        }

        if (pattern.size == 0) {
            display_stderr(&editor->display, "No data specified.", 
                           editor->scriptingflag, editor->verbose);
            bytearray_free(&pattern);
            return -1;
        }

        // * n のパターンをチェック
        idx = parser_skipspc(line, idx);
        if (line[idx] == '*') {
            /* 繰り返し回数は uint64_t で受ける。
             * 以前は int だったため "*4294967301" のような値が符号付き
             * 整数オーバーフロー(未定義動作)を起こし、小さな正の値
             * (この例では 5)に回り込んで MAX_FILL_SIZE チェックを
             * すり抜けていた。bi.py は多倍長整数なので
             * "Repeat count too large" で拒否しており挙動が食い違う。
             * オーバーフローは飽和させ、後段の MAX_FILL_SIZE チェックで
             * bi.py と同じメッセージで拒否されるようにする。 */
            uint64_t n;
            idx++;
            idx = parser_skipspc(line, idx);
			n=0;
			while (isdigit((unsigned char)line[idx])) {
				unsigned d = (unsigned)(line[idx] - '0');
				if (n > (UINT64_MAX - 1 - d) / 10)
					n = UINT64_MAX - 1;   /* 飽和(UNKNOWN と衝突させない) */
				else
					n = 10 * n + d;
				idx++;
			}
            if (n != UNKNOWN && n > 0) {
                is_repeat = true;
                repeat_count = n;
            } else if (!(xf && xf2)) {
                display_stderr(&editor->display, "Invalid repeat count.", 
                               editor->scriptingflag, editor->verbose);
                bytearray_free(&pattern);
                return -1;
            }
        }

        /* 範囲と *n を同時に与えたとき (0,f i 55 *2) は範囲を優先し、
         * *n は読み捨てる。範囲全体をパターンで埋める。bi.py も同じ規則。 */
        if (xf && xf2) {
            is_repeat = false;
            repeat_count = 1;
        }

        // 範囲チェック（削除・上書き系で重要）
        if (xf && xf2) {  // 範囲指定あり
            if (x > x2) {
                display_stderr(&editor->display, "Invalid range (start > end).", 
                               editor->scriptingflag, editor->verbose);
                bytearray_free(&pattern);
                return -1;
            }
            /* end>=N でもクランプせず、start..end をパターンで埋め尽くす。
             * memory_overwrite / memory_insert (bytearray_insert) が末尾を
             * 自動拡張し、start>=N の場合は N..start-1 を 00 でゼロ埋めする。
             * Python 版 bi.py の i/I 範囲指定と同一の挙動。 */
        } else if (xf&&!xf2) {
			x2=x;
		} else {
            // 範囲指定なし → カーソル位置から
            x = display_fpos(&editor->display);
            x2 = x;  // とりあえず1バイト扱い（後で調整）
        }

        if (is_repeat) {
            if ((uint64_t)pattern.size > 0 &&
                repeat_count > MAX_FILL_SIZE / (uint64_t)pattern.size) {
                char emsg[80];
                snprintf(emsg, sizeof(emsg), "Repeat count too large (max %llu bytes total).",
                         (unsigned long long)MAX_FILL_SIZE);
                display_stderr(&editor->display, emsg, editor->scriptingflag, editor->verbose);
                bytearray_free(&pattern);
                return -1;
            }
        } else if (xf && xf2 && (x2 - x + 1) > MAX_FILL_SIZE) {
            char emsg[80];
            snprintf(emsg, sizeof(emsg), "Fill size too large (max %llu bytes).",
                     (unsigned long long)MAX_FILL_SIZE);
            display_stderr(&editor->display, emsg, editor->scriptingflag, editor->verbose);
            bytearray_free(&pattern);
            return -1;
        }

        editor_save_undo_state(editor);

        if (ch == 'I') {  // insert (挿入)
            ByteArray data_to_insert;
            bytearray_init(&data_to_insert);

            if (is_repeat) {
                // * n の場合 → パターンをn回繰り返す
                for (uint64_t r = 0; r < repeat_count; r++) {
                    for (size_t k = 0; k < pattern.size; k++) {
                        bytearray_push(&data_to_insert, pattern.data[k]);
                    }
                }
            } else if (xf && xf2) {
                // 範囲指定あり → 範囲長に合わせて繰り返し
                uint64_t range_len = x2 - x + 1;
                uint64_t full = range_len / pattern.size;
                uint64_t rem  = range_len % pattern.size;

                for (uint64_t r = 0; r < full; r++) {
                    for (size_t k = 0; k < pattern.size; k++) {
                        bytearray_push(&data_to_insert, pattern.data[k]);
                    }
                }
                for (size_t k = 0; k < rem; k++) {
                    bytearray_push(&data_to_insert, pattern.data[k]);
                }
            } else {
                // 範囲なし → パターンをそのまま1回
                for (size_t k = 0; k < pattern.size; k++) {
                    bytearray_push(&data_to_insert, pattern.data[k]);
                }
            }

            memory_insert(&editor->memory, x, data_to_insert.data, data_to_insert.size);
            editor_commit_undo(editor);
            display_jump(&editor->display, x + data_to_insert.size);

            char msg[256];
            snprintf(msg, sizeof(msg), "%zu bytes inserted.", data_to_insert.size);
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);

            bytearray_free(&data_to_insert);
        }
        else {  // 'i' → overwrite
            uint64_t range_len = 1;
            if (!xf&&!xf2) {
                range_len = pattern.size * repeat_count;
            } else if (xf&&xf2) {
                range_len=x2-x+1;
            } else if (xf&&!xf2) {
                range_len=pattern.size * repeat_count;
            } else {
                range_len=0;
            }
            ByteArray data_to_write;
            bytearray_init(&data_to_write);

            if (is_repeat) {
                // * n の場合 → パターンをn回（範囲を超えてもOK）
                for (uint64_t r = 0; r < repeat_count; r++) {
                    for (size_t k = 0; k < pattern.size; k++) {
                        bytearray_push(&data_to_write, pattern.data[k]);
                    }
                }
                // 範囲より長い場合は切り捨て
                if (data_to_write.size > range_len) {
                    data_to_write.size = range_len;
                }
            } else {
                // 範囲に合わせて繰り返し埋める
                uint64_t full = range_len / pattern.size;
                uint64_t rem  = range_len % pattern.size;

                for (uint64_t r = 0; r < full; r++) {
                    for (size_t k = 0; k < pattern.size; k++) {
                        bytearray_push(&data_to_write, pattern.data[k]);
                    }
                }
                for (size_t k = 0; k < rem; k++) {
                    bytearray_push(&data_to_write, pattern.data[k]);
                }
            }

            memory_overwrite(&editor->memory, x, data_to_write.data, data_to_write.size);
            editor_commit_undo(editor);
            display_jump(&editor->display, x + data_to_write.size);

            char msg[256];
            /* bi.py は範囲指定のフィル(<start>,<end> i data)を "filled."、
             * 単なる上書き([offset]i data [*n])を "overwritten." と呼び分ける。
             * 両実装で文言を揃える。
             * 範囲と *n を同時に与えたときは範囲が優先されて is_repeat は
             * 偽になっているので、ここも "filled." になる。 */
            if (xf && xf2 && !is_repeat) {
                snprintf(msg, sizeof(msg), "%zu bytes filled.", data_to_write.size);
            } else {
                snprintf(msg, sizeof(msg), "%zu bytes overwritten.", data_to_write.size);
            }
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);

            bytearray_free(&data_to_write);
        }

        bytearray_free(&pattern);
        return -1;
    }
    
    // substitute (s command)
    if (line[idx] == 's') {
        int r = editor_scommand(editor, x, x2, xf, xf2, line, idx + 1);
        return r;
    }
    
    // NOT (~command)
    if (line[idx] == '~') {
        if (!editor_check_op_range(editor, x, x2)) return -1;
        editor_save_undo_state(editor);
        editor_openot(editor, x, x2);
        editor_commit_undo(editor);
        display_jump(&editor->display, x2 + 1);
        return -1;
    }
    
    // Shift/Rotate (<, > commands)
    if (line[idx] == '<' || line[idx] == '>') {
        char direction = line[idx];
        idx++;
        bool multibyte = false;
        
        if (idx < strlen(line) && line[idx] == direction) {
            multibyte = true;
            idx++;
        }
        
        int times = 1;
        idx = parser_skipspc(line, idx);
        uint64_t t = parser_expression(&editor->parser, line, &idx);
        bool times_too_large = false;
        if (t != UNKNOWN) {
            /* [重大な欠陥の修正] 従来は uint64_t の t を無条件に (int)t へ
             * キャストしてから MAX_SHIFT_TIMES と比較していた。t が
             * 2^31 以上だとその変換自体が処理系依存/負値化し、以下のような
             * 誤動作を起こしていた:
             *   - t=2^31 付近 → times が負になり MAX_SHIFT_TIMES 超過を
             *     素通りした上、for(t=0;t<times;t++) が1回も回らず無言の
             *     no-op になる(bi.py は多倍長整数なので同じ入力を正しく
             *     "Repeat count too large" で拒否する)。
             *   - t=2^32+5 のように上位ビットだけが大きい値 → 下位32bitの
             *     "5" にすり替わり、要求と全く異なる回数だけ実行されて
             *     しまう。
             * uint64_t のまま上限と比較してから int へ落とす。 */
            if (t > (uint64_t)MAX_SHIFT_TIMES) {
                times_too_large = true;
            } else {
                times = (int)t;
            }
        }

        int bit = -1;
        idx = parser_skipspc(line, idx);
        if (idx < strlen(line) && line[idx] == ',') {
            idx++;
            uint64_t b = parser_expression(&editor->parser, line, &idx);
            if (b != UNKNOWN) {
                bit = (int)b;
            }
        }

        if (editor_expr_rejected(editor)) return -1;
        if (!editor_check_op_range(editor, x, x2)) return -1;
        /* 破綻点修正: times(繰り返し回数)に上限が無かったため、Python版と
         * 同様の対策としてcompareコマンドのFCMP_MAXNに倣った上限を設ける
         * (C版自体は高速だが、bi.py側との仕様の一貫性のため揃える)。 */
        if (times_too_large) {
            char emsg[64];
            snprintf(emsg, sizeof(emsg), "Repeat count too large (max %d).", MAX_SHIFT_TIMES);
            display_stderr(&editor->display, emsg, editor->scriptingflag, editor->verbose);
            return -1;
        }

        editor_save_undo_state(editor);
        editor_shift_rotate(editor, x, x2, times, bit, multibyte, direction);
        editor_commit_undo(editor);
        return -1;
    }
    
    // コマンド文字を判定
    /* 破綻点修正: 従来は cmd_idx を進めながら行の残り全体を前方スキャンし、
     * 途中のどこかに 'c'/'C'/'v'/'&'/'|'/'^'/'f' が現れた時点でそれを
     * コマンドとして採用していた。bi.py 側 (line[idx] in "IivCc&|^<>f")
     * は現在位置の1文字だけを見る位置判定であり、この関数内の他の全ての
     * コマンド判定 ('s'/'~'/'<'/'>' 等、直前を参照) とも位置判定で揃って
     * いる。前方スキャンだと、未対応のコマンド文字を打ったときに後方の
     * 引数やコメントの中にたまたま 'c'/'v' 等の文字が含まれているだけで
     * (例: "z C6"、"z v1" のように、無関係な文字列の一部として)それを
     * 誤ってコマンドとして実行し、エラーも出さずにファイルを書き換えて
     * しまっていた。現在位置の1文字のみを見るように修正し、bi.py と
     * 判定方法を一致させる。 */
    char cmd = 0;
    if (idx < strlen(line)) {
        char ch = line[idx];
        if (ch == 'c' || ch == 'C' || ch == 'v' || ch == '&' || ch == '|' || ch == '^' || ch == 'f') {
            cmd = ch;
            idx = idx + 1;
        }
    }
    
    if (cmd == 0) {
        // コマンド文字が見つからない場合
        if (idx < strlen(line) && line[idx] != '\0' && line[idx] != ' ') {
            // 未認識のコマンド文字がある
            display_stderr(&editor->display, "Unrecognized command.", 
                          editor->scriptingflag, editor->verbose);
        }
        return -1;
    }
    
    // 第3引数を取得
    idx = parser_skipspc(line, idx);
    uint64_t x3 = parser_expression(&editor->parser, line, &idx);
    if (editor_expr_rejected(editor)) return -1;
    if (x3 == UNKNOWN) {
        display_stderr(&editor->display, "Invalid parameter.", 
                      editor->scriptingflag, editor->verbose);
        return -1;
    }
    if (cmd=='c' || cmd=='C' || cmd=='v' || cmd=='f') {
        /* パーシャル編集中: x3 もバッファ相対に変換。
         * parse_range_command と同じく、窓の外は黙って丸めず
         * "Invalid range." として拒否する (bi.py の _partial_rel と対)。 */
        if (g_partial.active && g_partial.offset > 0) {
            uint64_t lo = (uint64_t)g_partial.offset;
            uint64_t hi = (uint64_t)g_partial.offset + (uint64_t)editor->memory.mem.size;
            if (x3 < lo || x3 > hi) {
                display_stderr(&editor->display, "Invalid range.",
                               editor->scriptingflag, editor->verbose);
                return -1;
            }
            x3 = x3 - g_partial.offset;
        }
    }
    // copy/Copy (c/C commands)
    if (cmd == 'c' || cmd == 'C') {
        /* 破綻点修正 (axx.py port): 範囲がバッファ末尾を大きく超えると、
         * このあと使う"%llu bytes copied."等のメッセージが実際にコピー
         * された m.size ではなく要求範囲 (x2-x+1) をそのまま使っており、
         * 実際には数バイトしかコピーされていないのに巨大な成功件数を
         * 報告する不整合になっていた。d(削除)と同様、範囲がバッファ内に
         * 収まらない場合は拒否する。 */
        if (!editor_check_op_range(editor, x, x2)) return -1;
        editor_save_undo_state(editor);
        
        ByteArray m;
        bytearray_init(&m);
        
        // データを読み出し
        for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
            bytearray_push(&m, editor->memory.mem.data[i]);
        }
        
        // yankバッファにも保存
        bytearray_free(&editor->memory.yank);
        editor->memory.yank = bytearray_copy(&m);
        
        if (cmd == 'c') {
            // overwrite
            memory_overwrite(&editor->memory, x3, m.data, m.size);
            editor_commit_undo(editor);
            char msg[256];
            snprintf(msg, sizeof(msg), "%llu bytes copied.", (unsigned long long)(x2 - x + 1));
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            display_jump(&editor->display, x3 + m.size);
        } else {
            // insert
            memory_insert(&editor->memory, x3, m.data, m.size);
            editor_commit_undo(editor);
            char msg[256];
            snprintf(msg, sizeof(msg), "%llu bytes inserted.", (unsigned long long)m.size);
            display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
            display_jump(&editor->display, x3 + m.size);
        }
        
        bytearray_free(&m);
        return -1;
    }
    
    // move (v command)
    if (cmd == 'v') {
        /* 破綻点修正: '&'/'|'/'^'/'~'/'<'/'>' と違い v はこれまで範囲チェックを
         * 一切行わず editor_movmem() に直行していた。start<=dest<=end の
         * no-op や start>=len の no-op では問題にならないが、start がバッファ
         * 内で end だけ極端に大きい場合(例: "1,99999999999999 v 0")、
         * editor_movmem() 内の読み出しループが end-start+1 回まわり実質
         * ハングする。end が EOF を跨ぐこと自体は意図した仕様(zero-pad)
         * なので editor_check_op_range は使わず、i/I と同じ MAX_FILL_SIZE
         * による範囲長の上限チェックだけを行う。 */
        if (x2 >= x && (x2 - x + 1) > MAX_FILL_SIZE) {
            char emsg[80];
            snprintf(emsg, sizeof(emsg), "Fill size too large (max %llu bytes).",
                     (unsigned long long)MAX_FILL_SIZE);
            display_stderr(&editor->display, emsg, editor->scriptingflag, editor->verbose);
            return -1;
        }
        editor_save_undo_state(editor);
        uint64_t xp = editor_movmem(editor, x, x2, x3);
        editor_commit_undo(editor);
        display_jump(&editor->display, xp);
        return -1;
    }
    
    // ビット演算
    if (cmd == '&') {
        if (!editor_check_op_range(editor, x, x2)) return -1;
        editor_save_undo_state(editor);
        editor_opeand(editor, x, x2, x3);
        editor_commit_undo(editor);
        display_jump(&editor->display, x2 + 1);
        return -1;
    }
    if (cmd == '|') {
        if (!editor_check_op_range(editor, x, x2)) return -1;
        editor_save_undo_state(editor);
        editor_opeor(editor, x, x2, x3);
        editor_commit_undo(editor);
        display_jump(&editor->display, x2 + 1);
        return -1;
    }
    if (cmd == '^') {
        if (!editor_check_op_range(editor, x, x2)) return -1;
        editor_save_undo_state(editor);
        editor_opexor(editor, x, x2, x3);
        editor_commit_undo(editor);
        display_jump(&editor->display, x2 + 1);
        return -1;
    }
    
    /* ========================================================================
     * [start],[end] f [start2]  — 2領域バイト比較（バンド幅±10 の LCS diff）
     * Region1: mem[start..end]
     * Region2: mem[start2 .. start2+(end-start)] (同長)
     * 表示: 8バイト/行、一致=白、差異=赤
     * ======================================================================== */
    if (cmd == 'f') {
        if (!xf || !xf2 || x > x2) {
            display_stderr(&editor->display,
                "Invalid range. Usage: start,end f start2",
                editor->scriptingflag, editor->verbose);
            return -1;
        }
        if (editor->scriptingflag && !editor->verbose && !g_cmdmode) {
            return -1;
        }

        update_bpl();
#define FCMP_SPAN 10
#define FCMP_MAXN 8192

        size_t n1 = (size_t)(x2 - x + 1);
        if (n1 > FCMP_MAXN) {
            n1 = FCMP_MAXN;
            display_stdmm(&editor->display,
                "  Note: comparison truncated to 8192 bytes.",
                editor->scriptingflag, editor->verbose);
        }
        size_t n2 = n1;

        /* 範囲外バイト用に安全なバッファを確保（OOB は 0 で埋める） */
        size_t mem_sz = editor->memory.mem.size;
        size_t x_u  = (size_t)x,  x3_u = (size_t)x3;
        uint8_t *s1_buf = (uint8_t *)calloc(n1, 1);
        uint8_t *s2_buf = (uint8_t *)calloc(n2, 1);
        if (!s1_buf || !s2_buf) {
            free(s1_buf); free(s2_buf);
            display_stderr(&editor->display, "Memory allocation error.",
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
        if (x_u < mem_sz)
            memcpy(s1_buf, editor->memory.mem.data + x_u,
                   (n1 <= mem_sz - x_u) ? n1 : mem_sz - x_u);
        if (x3_u < mem_sz)
            memcpy(s2_buf, editor->memory.mem.data + x3_u,
                   (n2 <= mem_sz - x3_u) ? n2 : mem_sz - x3_u);
        const uint8_t *s1 = s1_buf;
        const uint8_t *s2 = s2_buf;

        /* ---- バンド幅 ±FCMP_SPAN の LCS DP ---- */
        int span = FCMP_SPAN;
        int bw   = 2 * span + 1;   /* バンド幅 */

        /* dp[i*bw + d]  : LCS長   d = j - i + span  (j = i+d-span) */
        /* dir[i*bw + d] : 1=上(s1削除) 2=左(s2挿入) 3=斜め一致 4=斜め不一致 */
        int    *dp  = (int    *)calloc((n1 + 1) * (size_t)bw, sizeof(int));
        uint8_t *dir = (uint8_t *)calloc((n1 + 1) * (size_t)bw, sizeof(uint8_t));
        if (!dp || !dir) {
            free(dp); free(dir);
            display_stderr(&editor->display, "Memory allocation error.",
                           editor->scriptingflag, editor->verbose);
            return -1;
        }

        /* 境界初期化: dp[0][j] = 0 (dir=2), dp[i][0] = 0 (dir=1) */
        /* i=0行: d = j - 0 + span = j + span */
        for (int jj = 1; jj <= span && jj <= (int)n2; jj++)
            dir[0 * bw + jj + span] = 2;
        /* j=0列: d = 0 - i + span = span - i */
        for (int ii = 1; ii <= span && ii <= (int)n1; ii++)
            dir[ii * bw + span - ii] = 1;

        /* DP 充填 */
        for (int ii = 1; ii <= (int)n1; ii++) {
            int jlo = ii - span; if (jlo < 1) jlo = 1;
            int jhi = ii + span; if (jhi > (int)n2) jhi = (int)n2;
            for (int jj = jlo; jj <= jhi; jj++) {
                int d   = jj - ii + span;
                int cur = ii * bw + d;
                int best = -1;
                uint8_t bdir = 0;

                /* 斜め (ii-1, jj-1) */
                if (ii >= 1 && jj >= 1) {
                    int dd = jj - 1 - (ii - 1) + span;
                    if (dd >= 0 && dd < bw) {
                        int prev = dp[(ii-1)*bw + dd];
                        if (s1[ii-1] == s2[jj-1]) {
                            int v = prev + 1;
                            if (v > best) { best = v; bdir = 3; }
                        } else {
                            if (prev > best) { best = prev; bdir = 4; }
                        }
                    }
                }
                /* 上 (ii-1, jj): d2 = jj - (ii-1) + span = d+1 */
                {
                    int dd = d + 1;
                    if (dd >= 0 && dd < bw) {
                        int v = dp[(ii-1)*bw + dd];
                        if (v > best) { best = v; bdir = 1; }
                    }
                }
                /* 左 (ii, jj-1): d2 = (jj-1) - ii + span = d-1 */
                if (jj >= 1) {
                    int dd = d - 1;
                    if (dd >= 0 && dd < bw) {
                        int v = dp[ii*bw + dd];
                        if (v > best) { best = v; bdir = 2; }
                    }
                }

                if (best < 0) best = 0;
                dp[cur] = best;
                dir[cur] = bdir;
            }
        }

        /* ---- トレースバック ---- */
        /* align_a[k], align_b[k]: -1 はギャップ */
        int *align_a = (int *)malloc((n1 + n2 + 4) * sizeof(int));
        int *align_b = (int *)malloc((n1 + n2 + 4) * sizeof(int));
        if (!align_a || !align_b) {
            free(dp); free(dir); free(align_a); free(align_b);
            display_stderr(&editor->display, "Memory allocation error.",
                           editor->scriptingflag, editor->verbose);
            return -1;
        }
        size_t np = 0;

        int ci = (int)n1, cj = (int)n2;
        while (ci > 0 || cj > 0) {
            int in_band = (abs(ci - cj) <= span);
            if (!in_band || ci == 0) {
                /* バンド外または s1 使い切り → s2 を消費 */
                if (cj > 0) {
                    align_a[np] = -1;
                    align_b[np] = (int)(uint8_t)s2[cj-1];
                    np++;
                    cj--;
                } else {
                    /* s2 も使い切り → s1 を消費（残りを削除扱い） */
                    align_a[np] = (int)(uint8_t)s1[ci-1];
                    align_b[np] = -1;
                    np++;
                    ci--;
                }
            } else if (cj == 0) {
                align_a[np] = (int)(uint8_t)s1[ci-1];
                align_b[np] = -1;
                np++; ci--;
            } else {
                int d = cj - ci + span;
                uint8_t dv = dir[ci * bw + d];
                if (dv == 3 || dv == 4) {   /* 斜め */
                    align_a[np] = (int)(uint8_t)s1[ci-1];
                    align_b[np] = (int)(uint8_t)s2[cj-1];
                    np++; ci--; cj--;
                } else if (dv == 1) {        /* 上: s1 削除 */
                    align_a[np] = (int)(uint8_t)s1[ci-1];
                    align_b[np] = -1;
                    np++; ci--;
                } else {                     /* 左: s2 挿入 */
                    align_a[np] = -1;
                    align_b[np] = (int)(uint8_t)s2[cj-1];
                    np++; cj--;
                }
            }
        }
        free(dp); free(dir);

        /* 逆順に並べ直す */
        for (size_t i = 0; i < np / 2; i++) {
            int ta = align_a[i]; align_a[i] = align_a[np-1-i]; align_a[np-1-i] = ta;
            int tb = align_b[i]; align_b[i] = align_b[np-1-i]; align_b[np-1-i] = tb;
        }

        /* ---- 表示: 8ペア/行, 白ベース・差異を赤 ---- */
        /* 絶対アドレスフォーマットヘルパー (負値対応, 12桁hex, buf は20バイト以上必要) */
#define FMTADDR(buf, a) do { \
    long long _fa = (long long)(a); \
    if (_fa < 0) snprintf(buf, 20, "-%012llX", (unsigned long long)((-_fa) & 0xFFFFFFFFFFFFULL)); \
    else         snprintf(buf, 20, "%012llX",  (unsigned long long)(  _fa  & 0xFFFFFFFFFFFFULL)); \
} while(0)
        long long addr1_base = (long long)(size_t)x  + (long long)g_partial.offset;
        long long addr2_base = (long long)(size_t)x3 + (long long)g_partial.offset;
        char _hbuf1[20], _hbuf2[20];
        FMTADDR(_hbuf1, addr1_base);
        FMTADDR(_hbuf2, addr2_base);
        /* -c (g_cmdmode) 実行時もカラーのエスケープシーケンスを出力する。 */
        editor->term.force_color = g_cmdmode;
        terminal_color(&editor->term,4,0);
        if (g_bpl == 8) {
            /* -8 指定時は 4 バイト/行で幅が狭いため、基準アドレスを別行に
             * 出し、桁見出しをデータ列 (14桁目 / 40桁目) に揃える。 */
            /* " R1 base " + 12桁 = 21桁。R2 側は下の " R2-addr" と同じ
             * 27桁目から始まるよう 6 桁詰める。 */
            printf(" R1 base %s      R2 base %s\n", _hbuf1, _hbuf2);
            printf(" R1-addr      ");
            for (int i = 0; i < g_bpl / 2; i++) printf("+%X ", i);
            printf(" R2-addr      ");
            for (int i = 0; i < g_bpl / 2; i++) printf("+%X ", i);
            printf("\n");
        } else {
        printf(" R1-addr      Region1 (%s)   R2-addr      Region2 (%s)\n",
               _hbuf1, _hbuf2);
        }
        terminal_color(&editor->term,7,0);
        fflush(stdout);

        bool any_diff = false;

        /* ギャップを除いた実バイトオフセットを別途カウント */
        size_t off1 = 0, off2 = 0;

        /* 1行あたりのペア数: -8 指定時は 4、通常は 8 */
        const size_t fw = (size_t)(g_bpl / 2);
        for (size_t rs = 0; rs < np; rs += fw) {
            size_t re = rs + fw < np ? rs + fw : np;
            bool row_diff = false;

            /* この行の先頭時点での実バイトオフセットを保存 */
            size_t row_off1 = off1;
            size_t row_off2 = off2;

            /* 範囲外フラグを事前計算（最大8エントリ） */
            bool oob_a[8] = {false,false,false,false,false,false,false,false};
            bool oob_b[8] = {false,false,false,false,false,false,false,false};
            /* fw は 4 または 8 なので oob_a/b[8] に収まる */
            {
                size_t to1 = off1, to2 = off2;
                for (size_t k = rs; k < re; k++) {
                    size_t ki = k - rs;
                    if (align_a[k] >= 0) { oob_a[ki] = (x_u + to1 >= mem_sz); to1++; }
                    if (align_b[k] >= 0) { oob_b[ki] = (x3_u + to2 >= mem_sz); to2++; }
                }
            }

            /* 差異チェック（OOB も差異として扱う） */
            for (size_t k = rs; k < re; k++) {
                size_t ki = k - rs;
                if (align_a[k] != align_b[k] || oob_a[ki] != oob_b[ki])
                    { row_diff = true; any_diff = true; break; }
            }
            (void)row_diff; /* row_diff は末尾 * 表示で使用 */

            /* アドレス表示: Region1 / Region2 それぞれの実バイト絶対アドレス */
            char _abuf1[20], _abuf2[20];
            FMTADDR(_abuf1, addr1_base + (long long)row_off1);
            FMTADDR(_abuf2, addr2_base + (long long)row_off2);
            terminal_color(&editor->term,5,0);
            printf(" %s ", _abuf1);

            /* Region1 */
            terminal_color(&editor->term,7,0);
            for (size_t k = rs; k < rs + fw; k++) {
                if (k < re) {
                    size_t ki = k - rs;
                    bool diff = (align_a[k] != align_b[k] || oob_a[ki] != oob_b[ki]);
                    if (!diff)  terminal_rev(&editor->term);
                    if (align_a[k] < 0)  printf("~~");
                    else if (oob_a[ki])  printf("~~");
                    else                 printf("%02X", (uint8_t)align_a[k]);
                    if (!diff)  terminal_revreset(&editor->term);
                    printf(" ");
                } else {
                    printf("   ");
                }
            }

            terminal_color(&editor->term,5,0);
            printf(" %s ", _abuf2);

            /* Region2 */
            terminal_color(&editor->term,7,0);
            for (size_t k = rs; k < rs + fw; k++) {
                if (k < re) {
                    size_t ki = k - rs;
                    bool diff = (align_a[k] != align_b[k] || oob_a[ki] != oob_b[ki]);
                    if (!diff)  terminal_rev(&editor->term);
                    if (align_b[k] < 0)  printf("~~");
                    else if (oob_b[ki])  printf("~~");
                    else                 printf("%02X", (uint8_t)align_b[k]);
                    if (!diff)  terminal_revreset(&editor->term);
                    printf(" ");
                } else {
                    printf("   ");
                }
            }

            printf("%s\n", row_diff ? "*" : "");
            fflush(stdout);

            /* この行で消費した実バイト数をオフセットに加算（ギャップは除く） */
            for (size_t k = rs; k < re; k++) {
                if (align_a[k] >= 0) off1++;
                if (align_b[k] >= 0) off2++;
            }
        }

        /*
        printf("\x1b[0m");   // 色リセット
        fflush(stdout);
        */

        free(align_a); free(align_b);
        free(s1_buf); free(s2_buf);

        if ((!editor->scriptingflag)||g_cmdmode) {
            terminal_color(&editor->term,4,0);
        }
        editor->term.force_color = false;
        char *msg=!any_diff?"  Identical.":"  Differences found.";
        printf("%s\n",msg);
        fflush(stdout);
        printf("\x1b[0m");   /* 色リセット */
        if (!editor->scriptingflag) {
            terminal_color(&editor->term,4,0);
            printf("[ Hit a key ]");
            terminal_getch();
            terminal_clear(&editor->term);
            display_repaint(&editor->display, editor->filemgr.filename);
        }
        return -1;
    }
    
    display_stderr(&editor->display, "Unrecognized command.", editor->scriptingflag, editor->verbose);
    return -1;
}

/* ========================================================================
 * 編集操作関数の実装
 * ======================================================================== */

void editor_opeand(BiEditor *editor, uint64_t x, uint64_t x2, uint64_t x3) {
    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
        memory_set(&editor->memory, i, memory_read(&editor->memory, i) & (x3 & 0xFF));
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "%llu bytes anded.", (unsigned long long)(x2 - x + 1));
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
}

void editor_opeor(BiEditor *editor, uint64_t x, uint64_t x2, uint64_t x3) {
    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
        memory_set(&editor->memory, i, memory_read(&editor->memory, i) | (x3 & 0xFF));
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "%llu bytes ored.", (unsigned long long)(x2 - x + 1));
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
}

void editor_opexor(BiEditor *editor, uint64_t x, uint64_t x2, uint64_t x3) {
    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
        memory_set(&editor->memory, i, memory_read(&editor->memory, i) ^ (x3 & 0xFF));
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "%llu bytes xored.", (unsigned long long)(x2 - x + 1));
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
}

void editor_openot(BiEditor *editor, uint64_t x, uint64_t x2) {
    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
        memory_set(&editor->memory, i, (~memory_read(&editor->memory, i)) & 0xFF);
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "%llu bytes noted.", (unsigned long long)(x2 - x + 1));
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
}

uint64_t editor_movmem(BiEditor *editor, uint64_t start, uint64_t end, uint64_t dest) {
    if (start <= dest && dest <= end) {
        return end + 1;
    }
    
    size_t len = editor->memory.mem.size;
    if (start >= len) {
        return dest;
    }
    
    /* データを読み出し
     *
     * bi.py 側は redmem(start,end) を使っており、バッファ末尾を超えた分は
     * 0 として読み、常に (end-start+1) バイトを返す。ここで
     * "i < len" で打ち切ると m が短くなり、範囲が EOF を跨いだときだけ
     * bi.py と結果の長さが食い違っていた
     * (例: 1 バイトのファイルに "0,3 v 8" で bi.c=5 バイト / bi.py=8 バイト)。
     * memory_read() は範囲外で 0 を返すので、redmem() と同じ挙動になる。 */
    ByteArray m;
    bytearray_init(&m);
    for (uint64_t i = start; i <= end; i++) {
        bytearray_push(&m, memory_read(&editor->memory, i));
    }
    
    // 元の位置から削除（yankにも保存）
    memory_delete(&editor->memory, start, end, true, memory_yank);
    
    uint64_t xp;
    if (dest > len) {
        uint64_t adjusted = dest - (end - start + 1);
        memory_overwrite(&editor->memory, adjusted, m.data, m.size);
        xp = adjusted + m.size;
    } else {
        if (dest > start) {
            memory_insert(&editor->memory, dest - (end - start + 1), m.data, m.size);
            xp = dest - (end - start) + m.size - 1;
        } else {
            memory_insert(&editor->memory, dest, m.data, m.size);
            xp = dest + m.size;
        }
    }
    
    char msg[256];
    snprintf(msg, sizeof(msg), "%llu bytes moved.", (unsigned long long)(end - start + 1));
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
    
    bytearray_free(&m);
    return xp;
}

void editor_shift_rotate(BiEditor *editor, uint64_t x, uint64_t x2, int times, 
                        int bit, bool multibyte, char direction) {
    for (int t = 0; t < times; t++) {
        if (!multibyte) {
            // バイト単位
            if (bit < 0) {
                // ローテート
                if (direction == '<') {
                    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
                        uint8_t m = memory_read(&editor->memory, i);
                        uint8_t c = (m & 0x80) >> 7;
                        memory_set(&editor->memory, i, (m << 1) | c);
                    }
                } else {
                    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
                        uint8_t m = memory_read(&editor->memory, i);
                        uint8_t c = (m & 0x01) << 7;
                        memory_set(&editor->memory, i, (m >> 1) | c);
                    }
                }
            } else {
                // シフト
                uint8_t carry = bit & 1;
                if (direction == '<') {
                    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
                        memory_set(&editor->memory, i, (memory_read(&editor->memory, i) << 1) | carry);
                    }
                } else {
                    for (uint64_t i = x; i <= x2 && i < editor->memory.mem.size; i++) {
                        memory_set(&editor->memory, i, (memory_read(&editor->memory, i) >> 1) | (carry << 7));
                    }
                }
            }
        } else {
            /* マルチバイトshift/rotate: 1ビットのキャリーをバイト間で伝播させる。
             * __uint128_t を使う旧実装は 16 バイト超の範囲をクランプしていた。
             * 新実装はバイト単位ループで任意長の範囲を扱える。
             *
             * エンディアンと方向で処理順を使い分ける:
             *   big-endian  << : 右から左 (x2→x)  carry = bit7 → bit0 of 左隣
             *   big-endian  >> : 左から右 (x→x2)  carry = bit0 → bit7 of 右隣
             *   little-endian <<: 左から右 (x→x2)  carry = bit7 → bit0 of 右隣
             *   little-endian >>: 右から左 (x2→x)  carry = bit0 → bit7 of 左隣 */
            if (x >= editor->memory.mem.size) continue;
            uint64_t x2c = (x2 < editor->memory.mem.size - 1)
                           ? x2 : editor->memory.mem.size - 1;

            bool rot = (bit < 0);
            uint8_t carry_bit = rot ? 0 : (uint8_t)(bit & 1);
            uint8_t b, nc, c;

            if (direction == '<') {
                if (g_big_endian) {
                    /* big-endian 左: 右から左へ処理。MSBビット(byte[x] bit7)がLSBへ巻く */
                    c = rot ? ((memory_read(&editor->memory, x) >> 7) & 1) : carry_bit;
                    for (int64_t i = (int64_t)x2c; i >= (int64_t)x; i--) {
                        b  = memory_read(&editor->memory, (uint64_t)i);
                        nc = (b >> 7) & 1;
                        memory_set(&editor->memory, (uint64_t)i, ((b << 1) & 0xFF) | c);
                        c  = nc;
                    }
                } else {
                    /* little-endian 左: 左から右へ処理。MSBビット(byte[x2c] bit7)がLSBへ巻く */
                    c = rot ? ((memory_read(&editor->memory, x2c) >> 7) & 1) : carry_bit;
                    for (uint64_t i = x; i <= x2c; i++) {
                        b  = memory_read(&editor->memory, i);
                        nc = (b >> 7) & 1;
                        memory_set(&editor->memory, i, ((b << 1) & 0xFF) | c);
                        c  = nc;
                    }
                }
            } else {
                if (g_big_endian) {
                    /* big-endian 右: 左から右へ処理。LSBビット(byte[x2c] bit0)がMSBへ巻く */
                    c = rot ? (memory_read(&editor->memory, x2c) & 1) : carry_bit;
                    for (uint64_t i = x; i <= x2c; i++) {
                        b  = memory_read(&editor->memory, i);
                        nc = b & 1;
                        memory_set(&editor->memory, i, (b >> 1) | (c << 7));
                        c  = nc;
                    }
                } else {
                    /* little-endian 右: 右から左へ処理。LSBビット(byte[x] bit0)がMSBへ巻く */
                    c = rot ? (memory_read(&editor->memory, x) & 1) : carry_bit;
                    for (int64_t i = (int64_t)x2c; i >= (int64_t)x; i--) {
                        b  = memory_read(&editor->memory, (uint64_t)i);
                        nc = b & 1;
                        memory_set(&editor->memory, (uint64_t)i, (b >> 1) | (c << 7));
                        c  = nc;
                    }
                }
            }
        }
    }
}

size_t editor_searchnextnoloop(BiEditor *editor, size_t fp) {
    if (!editor->search.regexp && editor->search.smem.size == 0) {
        return (size_t)-1;
    }
    /* 呼び出し元(editor_scommand)は置換のたびにバッファを書き換えて再度
     * 呼ぶため、毎回キャッシュを作り直して新しいバッファ内容に対して
     * 探索する必要がある。 */
    search_begin_scan(&editor->search);

    size_t curpos = fp;
    while (curpos < editor->memory.mem.size) {
        int f = editor->search.regexp ? 
                search_hitre(&editor->search, curpos) : 
                search_hit(&editor->search, curpos);
        
        if (f == 1) {
            return curpos;
        } else if (f < 0) {
            return (size_t)-1;
        }
        curpos++;
    }
    return (size_t)-1;
}

int editor_scommand(BiEditor *editor, uint64_t start, uint64_t end, 
                    bool xf, bool xf2, const char *line, size_t idx) {
    /*
     * undo 記録はこの関数が自前で管理する。
     * 呼び出し元で editor_save_undo_state / editor_commit_undo を呼ぶ必要はない。
     */
    editor_save_undo_state(editor);   /* 差分記録を開始 */

    editor->search.nff = false;
    size_t pos = display_fpos(&editor->display);
    
    idx = parser_skipspc(line, idx);
    if (!xf && !xf2) {
        start = 0;
        end = editor->memory.mem.size > 0 ? editor->memory.mem.size - 1 : 0;
    }
    
    // 検索パターンを取得
    if (idx < strlen(line) && line[idx] == '/') {
        idx++;
        if (idx < strlen(line) && line[idx] != '/') {
            // 正規表現
            char pattern[LINE_MAX_SIZE];
            idx = parser_get_restr(line, idx, pattern);
            /* 不正な正規表現を「0件置換」と取り違えないよう、ここで検証する。
             * 不正時は直前の有効な検索パターンを保持する。
             * 文言は bi.py と共通 (エンジン固有の詳細は付けない)。 */
            if (!editor_regex_valid(pattern, NULL, 0)) {
                editor_dec_undo(editor);  /* 変更なしのままキャンセル */
                display_stderr(&editor->display, "Invalid regular expression.",
                              editor->scriptingflag, editor->verbose);
                return -1;
            }
            editor->search.regexp = true;
            strncpy(editor->search.remem, pattern, sizeof(editor->search.remem) - 1);
            editor->search.remem[sizeof(editor->search.remem) - 1] = '\0';
            /* Fix: 正規表現の span はマッチするまで不明。
             *      search_hitre() がマッチ時に span をセットするので 0 に初期化しておく。
             *      strlen(pattern) を設定すると置換時に誤ったバイト数が削除される。 */
            editor->search.span = 0;
        } else if (idx < strlen(line) && line[idx] == '/') {
            // 16進数
            ByteArray sm;
            idx = parser_get_hexs(&editor->parser, line, idx + 1, &sm);
            if (editor_expr_rejected(editor)) {
                editor_dec_undo(editor);  /* 変更なしのままキャンセル */
                bytearray_free(&sm);
                return -1;
            }
            bytearray_free(&editor->search.smem);
            editor->search.smem = sm;
            editor->search.regexp = false;
            editor->search.remem[0] = '\0';
            editor->search.span = sm.size;
        } else {
            editor_dec_undo(editor);  /* 変更なしのままキャンセル */
            display_stderr(&editor->display, "Invalid syntax.", 
                          editor->scriptingflag, editor->verbose);
            return -1;
        }
    }
    
    /* Fix: 正規表現モードでは span はマッチ時に search_hitre() がセットするため
     *      ここでは 0 のまま正常。非正規表現（16進パターン）のみゼロチェックする。 */
    if (!editor->search.regexp && editor->search.span == 0) {
        editor_dec_undo(editor);  /* 変更なしのままキャンセル */
        display_stderr(&editor->display, "Specify search object.", 
                      editor->scriptingflag, editor->verbose);
        return -1;
    }
    
    // 置換テキストを取得
    ByteArray replacement;
    bytearray_init(&replacement);
    
    idx = parser_skipspc(line, idx);
    if (idx < strlen(line) && line[idx] == '/') {
        idx++;
        if (idx >= strlen(line)) {
            // 構文エラー: /の後に何もない
            editor_dec_undo(editor);  /* 変更なしのままキャンセル */
            display_stderr(&editor->display, "Syntax error: Missing replacement pattern.", 
                          editor->scriptingflag, editor->verbose);
            bytearray_free(&replacement);
            return -1;
        }
        if (line[idx] == '/') {
            // 16進数
            idx = parser_get_hexs(&editor->parser, line, idx + 1, &replacement);
            if (editor_expr_rejected(editor)) {
                editor_dec_undo(editor);  /* 変更なしのままキャンセル */
                bytearray_free(&replacement);
                return -1;
            }
        } else {
            // 文字列
            char str[LINE_MAX_SIZE];
            idx = parser_get_restr(line, idx, str);
            for (size_t i = 0; str[i]; i++) {
                bytearray_push(&replacement, str[i]);
            }
        }
    }
    
    // 置換実行
    int cnt = 0;
    display_jump(&editor->display, start);
    
    while (true) {
        size_t found_pos = editor_searchnextnoloop(editor, display_fpos(&editor->display));
        
        if (found_pos == (size_t)-1) {
            /* 検索エラー: それまでの置換分をコミット（0件なら commit_undo が自動で no-op にする） */
            break;
        }
        
        display_jump(&editor->display, found_pos);
        size_t i = display_fpos(&editor->display);
        
        if (i <= end) {
            /* [#1修正] ゼロ幅正規表現マッチ (例: a* / x? が空文字列にマッチ) は
             * 置換幅 0 のため delete が no-op となり、検索位置も前進せず
             * 無限ループ／全位置への暴走挿入に陥る。幅 0 のときは何もせず停止する。 */
            if (editor->search.regexp && editor->search.span == 0) {
                break;
            }
            /* 今回のヒット幅を確定（regex は search_hitre が span を都度更新する） */
            size_t span_here = editor->search.span;
            memory_delete(&editor->memory, i, i + span_here - 1, false, memory_yank);
            if (replacement.size > 0) {
                memory_insert(&editor->memory, i, replacement.data, replacement.size);
            }
            /* 置換でバッファ長が replacement.size - span_here だけ変化し、以降の
             * 位置がその分ずれる。走査範囲の終端 end も同量ずらして元の論理範囲を
             * 保つ（伸長時に途中で打ち切られる不具合の修正）。size_t の法演算により
             * 縮小（負の差分）も正しく反映される。 */
            end += replacement.size - span_here;
            /* 非ゼロ幅マッチでは span(>0) バイト削除でバッファが必ず縮むため、
             * pos = i + replacement.size で同一位置の再マッチ無限ループは起きない。 */
            pos = i + replacement.size;
            cnt++;
            display_jump(&editor->display, pos);
        } else {
            break;
        }
    }
    
    display_jump(&editor->display, pos);
    char msg[256];
    snprintf(msg, sizeof(msg), "  %d times replaced.", cnt);
    display_stdmm(&editor->display, msg, editor->scriptingflag, editor->verbose);
    
    bytearray_free(&replacement);
    editor_commit_undo(editor);   /* 全置換完了でコミット（0件なら no-op） */
    return -1;
}

/* ========================================================================
 * スクリプト実行
 * ======================================================================== */

int editor_scripting(BiEditor *editor, const char *scriptfile) {
    FILE *f = fopen(scriptfile, "r");
    if (!f) {
        display_stderr(&editor->display, "Script file open error.", 
                      editor->scriptingflag, editor->verbose);
        return -1;
    }
    
    /* 破綻点修正: 従来は char line[4096] の固定バッファに fgets() で
     * 読み込んでいたため、4095バイトを超える1行(例: 大量のhexバイトを
     * 並べる "0 i 41 41 41 ...*3000" のようなiコマンド行)があると、
     * fgets はバッファを埋めた時点で(改行に達していなくても)一旦
     * 返ってしまい、ファイル位置は行の途中のまま次の fgets 呼び出しへ
     * 進む。この結果、1行のはずのスクリプト行が複数の物理行に分断され、
     * 後半部分が全く無関係な別のコマンド行として誤って解釈・実行されて
     * しまっていた(実機確認: 3000バイトのhexデータをinsertする1行の
     * スクリプトで、Python版は3000バイト全て挿入して正常終了するのに
     * 対し、C版は行の途中で分断された結果1364バイトしか書き込めず、
     * 後半の断片が構文エラーとなって異常終了していた)。
     * bi.py 側の f.readline() は行長に上限が無いため、この問題は
     * 発生しない。POSIX の getline() は必要に応じてバッファを自動的に
     * 再確保して行全体を読み切るため、これに置き換えて揃える。 */
    char *line = NULL;
    size_t linecap = 0;
    ssize_t linelen;
    int flag = -1;
    /* [重大な欠陥の修正] 以前はここで無条件に scriptingflag=true にしていた。
     * トップレベルの -s はmain()が呼び出し前に既に true をセットしているので
     * 実害は無いが、対話モード中に T/t コマンドでこの関数がネスト呼び出し
     * されると、外側が対話モード(scriptingflag=false)であっても実行中だけ
     * 強制的に true になってしまい、bi.py の scripting() (self.scriptingflag
     * を一切変更しない)とパリティが崩れていた。呼び出し側(main() の -s、
     * T/tハンドラ)が必要な値を設定してから呼ぶ設計に統一し、ここでは
     * 触らない。 */

    while ((linelen = getline(&line, &linecap, f)) != -1) {
        editor_check_sigint_emergency_save();
        // 改行を削除
        while (linelen > 0 && (line[linelen-1] == '\n' || line[linelen-1] == '\r')) {
            line[--linelen] = '\0';
        }
        
        if (line[0] == '\0') continue;  // 空行をスキップ
        
        if (editor->verbose) {
            printf("%s\n", line);
        }
        
        flag = editor_commandline(editor, line);
        
        if (flag == 0) {
            free(line);
            fclose(f);
            return 0;
        } else if (flag == 1) {
            free(line);
            fclose(f);
            return 1;
        }
    }
    
    free(line);
    fclose(f);
    return 0;
}

/* -o/-l/-e の引数を16進数として厳密に検証する。
 * [重大な欠陥の修正] strtoull() の戻り値をチェックせずそのまま使っていたため、
 * "bi file -o zzz" のように数値として解釈できない値を渡しても無警告で 0 として
 * 処理を続行していた(bi.py 側は argparse の type=lambda x: int(x,16) により
 * 起動時にエラー終了するのでパリティが崩れていた)。空文字列・先頭以外に
 * 不正な文字がある・全体が空白のみ、をいずれも拒否する。 */
static bool parse_hex_arg(const char *s, size_t *out) {
    if (!s || !*s) return false;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 16);
    if (end == s || *end != '\0' || errno == ERANGE) return false;
    *out = (size_t)v;
    return true;
}

int print_usage(char *fn) {
    fprintf(stderr, "Usage: %s [options] <file> [options]\n", fn);
    fprintf(stderr, "  Options can appear before or after <file>.\n");
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -s <script>  Execute script file\n");
    fprintf(stderr, "  -t <color>   Color scheme: 'black' (white on black), 'white' (black on white), 'color' (multi-color, default), 'default' (terminal default)\n");
    fprintf(stderr, "  -v           Verbose mode (show commands when scripting)\n");
    fprintf(stderr, "  -w           Write file when exiting script\n");
    fprintf(stderr, "  -o <offset>  Partial edit: start offset (hex)\n");
    fprintf(stderr, "  -l <length>  Partial edit: length in bytes (hex)\n");
    fprintf(stderr, "  -e <end>     Partial edit: end offset inclusive (hex)\n");
    fprintf(stderr, "  -c <command> Execute a single bi command non-interactively, then exit\n");
    return 1;
}

/* [重大な欠陥の修正] bi.py の main() は SIGINT を KeyboardInterrupt として
 * 捕まえ、editor.memory.lastchange が立っていれば <file>.save へ退避保存
 * してから終了コード130で終わる。C版は terminal_restore_on_signal が
 * termios を復元するだけで即座にプロセスを終了しており、未保存の変更が
 * 無条件に失われていた。ハンドラ自体はフラグ(g_sigint_pending)を立てる
 * だけにしておき(async-signal-safeでないfopen/fwriteをハンドラの中で
 * 直接呼ばないため)、ブロッキング呼び出しから戻った安全な地点でこの
 * 関数を呼んで実際の退避保存を行う。既存ファイルは上書きしない
 * (bi.py の _emergency_save_path と同じ規則)。 */
static void editor_check_sigint_emergency_save(void) {
    if (!g_sigint_pending) return;
    g_sigint_pending = 0;

    BiEditor *editor = g_signal_editor;
    if (editor && editor->memory.lastchange) {
        char base[4160];
        snprintf(base, sizeof(base), "%s.save",
                 (g_signal_filename && *g_signal_filename) ? g_signal_filename : "bi");
        char path[4224];
        strncpy(path, base, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
        struct stat st;
        if (stat(path, &st) == 0) {
            char stamp[32];
            time_t now = time(NULL);
            strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
            snprintf(path, sizeof(path), "%s.%s", base, stamp);
            int n = 0;
            while (stat(path, &st) == 0) {
                n++;
                snprintf(path, sizeof(path), "%s.%s.%d", base, stamp, n);
            }
        }
        char msg[256];
        if (filemgr_writefile(&editor->filemgr, path, msg, sizeof(msg))) {
            fprintf(stderr, "\nInterrupted. memory saved to %s.\n", path);
        }
    }
    if (editor) terminal_dispcursor(&editor->term);
    fflush(stderr);
    fflush(stdout);
    exit(130);
}

/* ========================================================================
 * main関数
 * ======================================================================== */
int main(int argc, char *argv[]) {
    /* [Bug9修正] SIGINTなどでターミナルがrawモードのままにならないよう
     * シグナルハンドラを最初に設置する。 */
    terminal_setup_signal_handlers();

    // コマンドライン引数処理
    const char *filename = NULL;
    const char *scriptfile = NULL;
    const char *command = NULL;   /* -c で指定された単発コマンド */
    const char *termcol = "color";   /* -t 省略時は color */
    bool verbose = false;
    bool write_on_exit = false;
    size_t partial_offset = 0;
    size_t partial_length = 0;  /* 0 = EOF まで */
    bool   partial_mode   = false;
    
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    /* -e の値を後処理するため別途保持 */
    bool   has_end_opt    = false;
    size_t end_offset_raw = 0;

    /* 全引数を1パスで走査 — ファイル名は '-' で始まらない最初の引数 */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            scriptfile = argv[++i];
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            termcol = argv[++i];
        } else if (strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "-w") == 0) {
            write_on_exit = true;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            if (!parse_hex_arg(argv[++i], &partial_offset)) {
                fprintf(stderr, "Invalid hex value for -o: '%s'\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            }
            partial_mode   = true;
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            if (!parse_hex_arg(argv[++i], &partial_length)) {
                fprintf(stderr, "Invalid hex value for -l: '%s'\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            }
            partial_mode   = true;
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            if (!parse_hex_arg(argv[++i], &end_offset_raw)) {
                fprintf(stderr, "Invalid hex value for -e: '%s'\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            }
            has_end_opt    = true;
            partial_mode   = true;
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            command = argv[++i];
        } else if (argv[i][0] != '-') {
            /* オプションでない引数 = ファイル名（最初の1つのみ採用） */
            if (filename == NULL) {
                filename = argv[i];
            }
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return 1;
        }
    }

    /* -e は -o が確定してから長さへ変換（指定順序に依存しない） */
    if (has_end_opt) {
        if (end_offset_raw >= partial_offset) {
            partial_length = end_offset_raw - partial_offset + 1;
        } else {
            fprintf(stderr, "Error: -e value (0x%zX) is less than -o value (0x%zX).\n",
                    end_offset_raw, partial_offset);
            return 1;
        }
    }

    if (filename == NULL) {
        print_usage(argv[0]);
        return 1;
    }
    
    // エディタ初期化
    BiEditor editor;
    editor_init(&editor, termcol);
    editor.verbose = verbose;
    strncpy(editor.filemgr.filename, filename, sizeof(editor.filemgr.filename) - 1);
    editor.filemgr.filename[sizeof(editor.filemgr.filename) - 1] = '\0';

    /* SIGINT時の退避保存(editor_check_sigint_emergency_save)が対象を
     * 見つけられるよう登録する。 */
    g_signal_editor   = &editor;
    g_signal_filename = filename;

    // 画面クリア（非対話モード以外）。-s スクリプト または -c コマンドは非対話。
    bool noninteractive = (scriptfile != NULL) || (command != NULL);
    if (noninteractive) {
        editor.scriptingflag = true;
    } else {
        terminal_clear(&editor.term);
    }
    
    // 起動時パーシャル範囲を保存（:rp コマンドで再ロードに使用）
    g_partial.init_offset = partial_offset;
    g_partial.init_length = partial_length;

    // ファイル読み込み
    char msg[256];
    bool success;
    if (partial_mode) {
        success = filemgr_readfile_partial(&editor.filemgr, filename,
                                           partial_offset, partial_length,
                                           msg, sizeof(msg));
    } else {
        success = filemgr_readfile(&editor.filemgr, filename, msg, sizeof(msg));
    }
    if (!success) {
        fprintf(stderr, "%s\n", msg);
        editor_free(&editor);
        return 1;
    } else if (msg[0]) {
        display_stdmm(&editor.display, msg, editor.scriptingflag, editor.verbose);
    }
    
    // スクリプト/コマンド実行、またはインタラクティブモード
    if (noninteractive) {
        int exit_code = 0;
        if (scriptfile) {
            editor_scripting(&editor, scriptfile);
            /* [修正] lastchange は wq 等の書き込み成功でリセットされるため、
             * 「保存済みで未保存の変更がない」場合まで誤って"Nothing done."と
             * 表示してしまっていた。modified はファイル読み込み時以外リセット
             * されないため、こちらでセッション中に一度でも変更があったかを
             * 正しく判定できる。 */
            if (!editor.memory.modified) {
                printf("Nothing done.\n");
            }
        }
        if (command) {
            g_cmdmode = true;
            g_quit_discard = false;   /* -s のスクリプト内の q! は対象外 */
            editor_commandline(&editor, command);
            /* q! は変更の破棄を意味するので、下の自動書き込みを行わない
             * (-w 指定時も同じ)。戻り値 0 は t/T の正常終了でも返るため、
             * 判定には使えない。 */
            if (g_quit_discard) {
                editor.memory.lastchange = false;
            }
            g_cmdmode = false;
        }

        /* -c 実行時は変更があれば自動で書き込む（-w 指定がなくても）。
         * -s 単独の挙動は従来どおり（-w 指定時のみ書き込み）。 */
        bool auto_write = write_on_exit || (command != NULL);
        if (auto_write && editor.memory.lastchange) {
            char write_msg[256];
            if (partial_mode || g_partial.active) {
                success = filemgr_writefile_partial(&editor.filemgr, filename,
                                                    write_msg, sizeof(write_msg));
            } else {
                success = filemgr_writefile(&editor.filemgr, filename,
                                            write_msg, sizeof(write_msg));
            }
            if (success) {
                if (editor.verbose) {
                    printf("%s\n", write_msg);
                }
            } else {
                fprintf(stderr, "%s\n", write_msg);
                exit_code = 1;
            }
        }

        /* -s/-c 実行中に display_stderr() を経由したエラーが一度でも出ていれば
         * 失敗として exit(1) を返す（通常の終了種別フラグは終了コードに使わない）。 */
        if (editor.display.error_occurred) {
            exit_code = 1;
        }

        editor_free(&editor);
        return exit_code;
    } else {
        // インタラクティブモード
        editor_fedit(&editor);
        
        // 終了処理
        terminal_color(&editor.term, 7, 0);
        terminal_dispcursor(&editor.term);
        terminal_locate(&editor.term, 0, BOTTOMLN+1);
        
        editor_free(&editor);
        return 0;
    }
}
