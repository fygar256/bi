#!/usr/bin/env python3
import sys
import tty
import termios
import string
import re
import os
import io
import time
import argparse

# ========================================================================
# 定数
# ========================================================================
# 1操作あたりの undo 差分記録に使ってよいメモリ量の上限。
#
# setmem() は1バイト書き換えるごとにタプルを1つ積むため、記録量は
# ファイルサイズの百倍を超えて膨らむ(実測 bi.py で約157倍)。上限が無いと
# 0,$ ^ ff のようなファイル全体への操作が数十MBのファイルでも数GBを
# 確保して OOM killer に落とされ、-w 指定時はファイルが無変更のまま
# 何の表示も出ないまま終了していた。
#
# 超過した時点でその操作の差分は破棄し(メモリは即座に返す)、操作自体は
# 最後まで実行して "This operation can not undo." を出す。
MAX_UNDO_BYTES = 256 * 1024 * 1024   # 256 MiB
# 差分1エントリあたりの概算コスト。5要素タプル+リストスロット≒96 バイト。
# 見積り式  cost = UNDO_ENTRY_COST + data_bytes * 2  を bi.c と共通で使い、
# 両実装が同じファイル・同じ操作で必ず同じ位置で上限に当たるようにする
# (bi.c 側 UNDO_ENTRY_COST と必ず一致させること)。
UNDO_ENTRY_COST = 96

# address-gap-hang 対策(bi.c の MAX_FILL_SIZE と共通)。setmem/insmem/ovwmem が
# バッファ末尾より先の巨大なアドレスへ自動拡張しようとすると、その分だけ
# bytearray を確保・ゼロ埋めしてハング/MemoryError になる
# (例: 2バイトのファイルに "999999999999 i 41" で末尾までのギャップを
# ゼロ埋めしようとする)。ギャップがこれを超える一括拡張は行わず、安全側に
# 倒して無警告の no-op とする(bi.c 側と同じ意図)。
MAX_FILL_SIZE = 0x40000000  # 1 GiB

# Parser.get_value() の "{式}" 電卓機能(bi.doc記載の仕様)で eval() に渡す前の
# ホワイトリスト。bi.c 側の [Bug7修正]（旧実装が固定パスへ式をそのまま書いて
# popen/python3 実行しており "{__import__('os').system(...)}" 等のコマンド
# インジェクションが可能だった件の修正）と同じ方針・同じ文字集合を使う。
# 数字・16進文字・演算子・括弧・空白しか通さないため、識別子を書ける文字が
# 16進の a-f/A-F と x/X しか残らず、os 等のモジュール名や関数名そのものを
# 式中に書けなくなる。
CALC_EXPR_ALLOWED_CHARS = frozenset("0123456789abcdefABCDEFxX+-*/%()& |^~<>! \t")


def _fmt_float32(v):
    """float32 を「読み戻すと同じビットパターンに戻る最短の10進表現」にする。

    バイナリエディタでは表示された数値から格納バイト列を復元できることが
    必要。repr() は float32 でも double として最短化するため
    3.1415927410125732 のように float32 には存在しない精度の桁まで
    ノイズとして出てしまう。float として往復判定して桁を詰める。
    bi.c format_float32_shortest() と同じ %g ベースの同じ手順。
    """
    import struct as _s
    if v != v or v in (float('inf'), float('-inf')):
        return '%g' % v
    for prec in range(1, 10):
        t = '%.*g' % (prec, v)
        try:
            if _s.unpack('f', _s.pack('f', float(t)))[0] == v:
                return t
        except OverflowError:
            # 最大値付近では、丸めた値が float32 の範囲を超えることがある
            # (例: 3.4028235e+38 -> '3e+38' は可、'3.403e+38' は範囲外)。
            # C の strtof() は inf を返して不一致になるので、同様に次の桁へ進む。
            continue
    return '%.9g' % v


def _fmt_float64(v):
    """float64 を最短往復表現にする(bi.c format_double_shortest() と同一)。

    repr() でもほぼ同じ結果になるが、指数表記へ切り替える閾値の規則が
    Python と C の %g で違うため、両実装の出力を必ず一致させるには
    同じ %g ベースの手順を使う必要がある。
    """
    if v != v or v in (float('inf'), float('-inf')):
        return '%g' % v
    for prec in range(1, 18):
        t = '%.*g' % (prec, v)
        if float(t) == v:
            return t
    return '%.17g' % v

# ========================================================================
# readline フォールバック実装 (C版の #ifndef HAVE_READLINE から移植)
# ========================================================================
try:
    import readline
    HAVE_READLINE = True
except ImportError:
    HAVE_READLINE = False
    import sys
    print("Warning: readline module not available. Using fallback implementation.", 
          file=sys.stderr)
    
    class ReadlineFallback:
        """
        C版の readline 代替実装を Python に移植
        readlineがない環境（Windowsなど）でも基本的な機能を提供
        """
        def __init__(self):
            self._history = []
        
        def add_history(self, line):
            """履歴に追加（重複は除く）"""
            if line and (not self._history or self._history[-1] != line):
                self._history.append(line)
                # 履歴サイズの制限
                if len(self._history) > 1000:
                    self._history.pop(0)
        
        def clear_history(self):
            """履歴をクリア"""
            self._history = []
        
        def get_history_item(self, index):
            """履歴項目を取得（1-indexed、readline互換）"""
            if 1 <= index <= len(self._history):
                return self._history[index - 1]
            return None
        
        def get_current_history_length(self):
            """現在の履歴数を取得"""
            return len(self._history)

        def set_pre_input_hook(self, hook=None):
            """readline非対応環境用スタブ（何もしない）"""
            pass

        def insert_text(self, text):
            """readline非対応環境用スタブ（何もしない）"""
            pass

        def redisplay(self):
            """readline非対応環境用スタブ（何もしない）"""
            pass
    
    readline = ReadlineFallback()




# ========================================================================
# グローバル変数: @コマンド(exec)からアクセス可能
# ({}式は数値と演算子だけの電卓で、ここの変数は参照できない)
#   mem  -- 編集中ファイルのバイト列 (bytearray)。MemoryBuffer.mem は
#           このグローバルを直接参照するプロパティで、二重管理はしない。
#   cp   -- 現在のカーソル位置 (int, current position)。BiEditor.cp も同様。
#   setmem(addr, data) -- memへの書き込みヘルパー
#
#   bytearray を使うのは、旧実装の「1バイトごとに Python の int オブジェクトを
#   保持する list[int]」だと大きいファイル(バイナリエディタ本来の用途である
#   ディスクイメージや実行ファイルなど)でメモリ使用量・編集速度が破綻するため。
# ========================================================================
mem: bytearray = bytearray()
cp: int = 0

def setmem(addr: int, data: int) -> None:
    """グローバルな mem[] にバイト値を書き込む。
    addr がバッファ末尾を超える場合は自動的に0埋め拡張する。

    [欠陥の修正] MemoryBuffer.setmem() が持つ address-gap-hang 対策
    (MAX_FILL_SIZE=1GiBを超えるギャップは拡張しない)がここには無かった。
    この関数は '@' コマンド(call_exec、globals()経由でユーザーのPythonコードに
    直接公開されている)から到達できるため、"@setmem(999999999999999, 1)" の
    ように打つだけで、通常のコマンド経路が防いでいたはずの巨大アドレスへの
    ゼロ埋め拡張によるOOM/ハングが素通りで再発できてしまっていた。
    """
    global mem
    if addr >= len(mem):
        if addr - len(mem) > MAX_FILL_SIZE:
            return
        mem += bytearray(addr - len(mem) + 1)
    mem[addr] = int(data) & 0xff


# ========================================================================
# パーシャル編集の状態管理 (C版 g_partial 相当)
# ========================================================================
class _PartialState:
    def __init__(self):
        self.active = False       # パーシャルモード有効フラグ
        self.offset = 0           # ファイル内の開始オフセット
        self.length = 0           # 読み込んだバイト数
        self.init_offset = 0      # 起動時コマンドラインで指定したオフセット
        self.init_length = 0      # 起動時コマンドラインで指定した長さ（0=EOFまで）

g_partial = _PartialState()

# 1行に表示するバイト数。端末が 16 バイト表示に必要な 78 桁
# (アドレス13 + hex 48 + ASCII 16 + 余白1) に満たない場合は 8 に落とす。
BPL = 16
NARROW_COLS = 78
# 直近に検出した端末の桁数 (タイトル行の折り返し防止に使う)
SCR_COLS = 80


def update_bpl():
    """端末幅から 1 行あたりの表示バイト数 (BPL) を決め直す。
    端末サイズが取れない場合 (パイプ出力など) は 16 のままにする。"""
    global BPL, SCR_COLS
    try:
        cols = os.get_terminal_size().columns
    except OSError:
        cols = NARROW_COLS      # フォールバック: 通常幅として扱う
    SCR_COLS = cols
    BPL = 16 if cols >= NARROW_COLS else 8
    return BPL


class Terminal:
    """ターミナル制御を担当するクラス"""
    ESC = '\x1b['
    
    def __init__(self, termcol='color', get_scripting=None):
        self.termcol = termcol
        self.coltab = [30, 91, 94, 95, 92, 96, 93, 97]
        self.bcoltab = [40, 101, 104, 105, 102, 106, 103, 107]
        # () -> bool を返すコールバック。True のときエスケープシーケンスを抑制する
        self.get_scripting = get_scripting
        # True のときスクリプト中でもカラー系エスケープのみ出力を許可する
        # （f コマンドを -c で色付き出力するために使用）。
        self.force_color = False
    
    def _scripting(self):
        return self.get_scripting is not None and self.get_scripting()
    
    def nocursor(self):
        if self._scripting(): return
        print(f"{self.ESC}?25l", end='', flush=True)
    
    def dispcursor(self):
        if self._scripting(): return
        print(f"{self.ESC}?25h", end='', flush=True)
    
    def up(self, n=1):
        if self._scripting(): return
        print(f"{self.ESC}{n}A", end='')
    
    def down(self, n=1):
        if self._scripting(): return
        print(f"{self.ESC}{n}B", end='')
    
    def right(self, n=1):
        if self._scripting(): return
        print(f"{self.ESC}{n}C", end='')
    
    def left(self, n=1):
        if self._scripting(): return
        print(f"{self.ESC}{n}D", end='', flush=True)
    
    def locate(self, x=0, y=0):
        if self._scripting(): return
        print(f"{self.ESC}{y+1};{x+1}H", end='', flush=True)
    
    def scrollup(self, n=1):
        if self._scripting(): return
        print(f"{self.ESC}{n}S", end='')
    
    def scrolldown(self, n=1):
        if self._scripting(): return
        print(f"{self.ESC}{n}T", end='')
    
    def clear(self):
        if self._scripting(): return
        if self.termcol == 'color':
            # coltab フルカラーモード
            print("\033[40m", end='')
        elif self.termcol == 'black':
            # 黒地に白: fg=白(37), bg=黒(40) 固定
            print("\033[40m", end='')
        elif self.termcol == 'white':
            # 白地に黒: fg=黒(30), bg=白(47) 固定
            print(f"\033[47m", end='')

        print(f"{self.ESC}2J", end='', flush=True)
        self.locate()
    
    def clraftcur(self):
        if self._scripting(): return
        print(f"{self.ESC}0J", end='', flush=True)
    
    def clrline(self):
        if self._scripting(): return
        print(f"{self.ESC}2K", end='', flush=True)

    def eol(self):
        """カーソル位置から行末までを消すエスケープ。
        表示幅が狭くなった直後に、前の広い表示の残骸が行末に居座るのを防ぐ。"""
        return '' if self._scripting() else f"{self.ESC}K"
    
    def rev(self):
        if self._scripting() and not self.force_color: return
        print(f"{self.ESC}7m",end='',flush=True)

    def revreset(self):
        if self._scripting() and not self.force_color: return
        print(f"{self.ESC}27m",end='',flush=True)


    def color(self, col1=7, col2=0):
        if self._scripting() and not self.force_color: return
        if self.termcol == 'color':
            # coltab フルカラーモード（UI要素ごとに色が変わる・従来の挙動）
            print(f"{self.ESC}{self.coltab[col1]};{self.bcoltab[col2]}m", end='', flush=True)
        elif self.termcol == 'black':
            # 黒地に白: fg=白(37), bg=黒(40) 固定
            print(f"{self.ESC}37m{self.ESC}40m", end='', flush=True)
        elif self.termcol == 'white':
            # 白地に黒: fg=黒(30), bg=白(47) 固定
            print(f"{self.ESC}30m{self.ESC}47m", end='', flush=True)
        # else: -t default → カラーエスケープを出力しない（端末本来の色を維持）
    
    def resetcolor(self):
        if self._scripting() and not self.force_color: return
        print(f"{self.ESC}0m", end='')

    def highlight_color(self):
        """検索ヒット箇所のハイライト色 (緑地に明るいシアン・太字)"""
        if self._scripting() and not self.force_color: return
        print(f"\x1b[1;96;44m", end='', flush=True)
    
    @staticmethod
    def getch():
        fd = sys.stdin.fileno()
        old_settings = termios.tcgetattr(fd)
        try:
            tty.setraw(fd)
            return sys.stdin.read(1)
        finally:
            termios.tcsetattr(fd, termios.TCSADRAIN, old_settings)


class HistoryManager:
    """コマンド履歴管理クラス"""
    def __init__(self):
        self.histories = {
            'command': [],
            'search': []
        }
    
    def get_history_list(self):
        return [readline.get_history_item(i) for i in range(1, readline.get_current_history_length() + 1)]
    
    def set_history_list(self, mode):
        history_items = self.histories[mode]
        readline.clear_history()
        for item in history_items:
            readline.add_history(item)
    
    def getln(self, s="", mode="command"):
        mode = "search" if mode == "search" else "command"
        self.set_history_list(mode)
        try:
            user_input = input(s)
        except (EOFError, KeyboardInterrupt):
            # Ctrl+D/Ctrl+C でのコマンドライン入力中断はキャンセル扱いにする
            user_input = ""
        
        self.histories[mode] = self.get_history_list()
        return user_input


class MemoryBuffer:
    """メモリバッファ管理クラス。

    バッファ実体はモジュールグローバルの mem (bytearray) そのもの。
    self.mem はそのグローバルを直接読み書きするプロパティであり、
    インスタンスごとにコピーを持たない（@exec / {}eval からの mem[] 参照
    と同一の実体を指すことを保証し、手動同期を不要にするため）。
    """
    UNKNOWN = 0xffffffffffffffffffffffffffffffff

    def __init__(self):
        self.mem = bytearray()
        self.yank = []
        self.mark = [self.UNKNOWN] * 26
        self.modified = False
        self.lastchange = False
        self._diff_log = None   # None=非記録中, list=記録中
        self._diff_bytes = 0        # 記録済み差分の概算メモリ使用量
        self._diff_overflow = False # MAX_UNDO_BYTES 超過で記録を放棄した
        # save_undo_state()/commit_undo() の呼び出し漏れ検出用フック。
        # BiEditor が設定する（scripting中は undo を意図的に無効化しているため
        # 呼ばれない）。将来コマンドを追加する際に undo 記録を忘れると、
        # 変更が undo_stack に載らず「静かに」undo 不能になるのを防ぐ。
        self._untracked_mutation_hook = None

    @property
    def mem(self):
        return globals()['mem']

    @mem.setter
    def mem(self, value):
        global mem
        mem = value if isinstance(value, bytearray) else bytearray(value)

    def set_untracked_mutation_hook(self, fn):
        self._untracked_mutation_hook = fn

    def _check_untracked(self):
        if self._diff_log is None and self._untracked_mutation_hook is not None:
            self._untracked_mutation_hook()

    # ------------------------------------------------------------------
    # 差分記録 API
    # ------------------------------------------------------------------
    def begin_diff(self):
        """差分記録を開始する"""
        self._diff_log = []
        self._diff_bytes = 0
        self._diff_overflow = False

    def _diff_reserve(self, data_bytes=0):
        """これから data_bytes バイト分の差分を積んでよいか調べる。

        記録site が list(...) を組み立てる *前* に呼ぶこと。予算超過なら
        ここで記録済み差分をすべて捨ててメモリを返し、overflow を立てて
        False を返す。呼び出し側は差分を作らず本来の書き換えだけを行う。

        見積り式は bi.c の difflog_reserve() と共通。同じファイル・同じ
        操作なら両実装が必ず同じ位置で上限に当たる。
        """
        if self._diff_log is None or self._diff_overflow:
            return False
        cost = UNDO_ENTRY_COST + data_bytes * 2
        if cost > MAX_UNDO_BYTES or self._diff_bytes + cost > MAX_UNDO_BYTES:
            self._diff_log = []      # 記録済み差分を解放
            self._diff_bytes = 0
            self._diff_overflow = True
            return False
        self._diff_bytes += cost
        return True

    def end_diff(self):
        """差分記録を終了し、記録済み差分リストを返す

        overflow したかどうかは _diff_overflow で別途参照する
        (次の begin_diff() まで保持される)。
        """
        log = self._diff_log
        self._diff_log = None
        return log if log else []

    def cancel_diff(self):
        """差分記録を破棄して終了する"""
        self._diff_log = None
        self._diff_bytes = 0
        self._diff_overflow = False

    def __len__(self):
        return len(self.mem)

    def readmem(self, addr):
        if addr >= len(self.mem):
            return 0
        return self.mem[addr] & 0xff

    def setmem(self, addr, data):
        self._check_untracked()
        orig_len = len(self.mem)
        if addr >= len(self.mem):
            # address-gap-hang 対策: bi.c memory_set() と同じ理由。
            if addr - len(self.mem) > MAX_FILL_SIZE:
                return
            self.mem += bytearray(addr - len(self.mem) + 1)
        old_val = self.mem[addr]
        new_val = int(data) & 0xff
        if self._diff_reserve(0):
            # ('ovw', addr, old_byte, new_byte, orig_mem_len)
            self._diff_log.append(('ovw', addr, old_val, new_val, orig_len))
        self.mem[addr] = new_val
        self.modified = True
        self.lastchange = True

    def insmem(self, start, mem2):
        self._check_untracked()
        mem2 = bytearray(b & 0xff for b in mem2)
        if start >= len(self.mem):
            # address-gap-hang 対策: bi.c memory_insert() と同じ理由。
            if start - len(self.mem) > MAX_FILL_SIZE:
                return
            # 末尾を超える挿入: N..start-1 を 0 で埋めてから mem2 を連結。
            # 差分ログには「実際に挿入された領域 (0埋め分 + mem2)」を旧末尾
            # 位置 old_len から記録する。pattern 部分だけを記録すると
            # _apply_diff_inverse の 'ins'(=del mem[start:start+len(data)])
            # で 0埋め分が消えず、undo が完全に元へ戻らない。
            old_len = len(self.mem)
            inserted = bytearray(start - old_len) + mem2
            # 0埋めギャップも記録対象なので見積りは inserted 全体。
            if self._diff_reserve(len(inserted)):
                self._diff_log.append(('ins', old_len, list(inserted)))
            self.mem += inserted
            self.modified = True
            self.lastchange = True
            return

        if self._diff_reserve(len(mem2)):
            self._diff_log.append(('ins', start, list(mem2)))
        self.mem[start:start] = mem2
        self.modified = True
        self.lastchange = True

    def delmem(self, start, end, yf, yankmem_func):
        length = end - start + 1
        if length <= 0 or start >= len(self.mem) or end>len(self.mem)-1:
            return False
        self._check_untracked()

        if self._diff_reserve(length):
            self._diff_log.append(('del', start, list(self.mem[start:end+1])))

        if yf:
            yankmem_func(start, end)

        del self.mem[start:end+1]
        self.lastchange = True
        self.modified = True
        return True

    def yankmem(self, start, end):
        length = end - start + 1
        if length <= 0 or start >= len(self.mem):
            return 0

        self.yank = []
        # 破綻点修正: 従来はrange(start, end+1)でend(バッファ末尾を超える
        # 巨大な値もありうる)まで丸ごとループし、ループ内でj<len(mem)を
        # 判定してスキップしていたため、範囲外を指定しただけで無意味な
        # 反復が大量に発生しハングアップしていた(例: 2バイトのファイルに
        # "0,99999999999 y" で8秒以上応答なし)。ループの範囲自体を
        # バッファ末尾でクランプする(bi.c の memory_yank は元々この形)。
        end = min(end, len(self.mem) - 1)
        self.yank = [self.mem[j] & 0xff for j in range(start, end + 1)]
        return len(self.yank)

    def ovwmem(self, start, mem0):
        if not mem0:
            return
        # address-gap-hang 対策: bi.c memory_overwrite() と同じ理由。
        if start + len(mem0) > len(self.mem) and \
                (start + len(mem0)) - len(self.mem) > MAX_FILL_SIZE:
            return
        self._check_untracked()

        mem0 = bytearray(b & 0xff for b in mem0)

        # old_region と mem0 の両方を持つので見積りは長さの2倍。
        if self._diff_reserve(len(mem0) * 2):
            orig_len = len(self.mem)
            # 変更前の該当領域を保存（拡張予定分は 0 で補完）
            old_region = list(self.mem[start:start+len(mem0)])
            while len(old_region) < len(mem0):
                old_region.append(0)
            self._diff_log.append(('ovw_region', start, old_region, list(mem0), orig_len))

        # start が末尾より先にある(ギャップができる)場合も含め、必要な長さまで
        # まとめて0埋めしてから一括で置き換える。
        final_len = max(len(self.mem), start + len(mem0))
        if final_len > len(self.mem):
            self.mem += bytearray(final_len - len(self.mem))
        self.mem[start:start+len(mem0)] = mem0

        self.lastchange = True
        self.modified = True

    def redmem(self, start, end):
        m = []
        for i in range(start, end + 1):
            if len(self.mem) > i:
                m.append(self.mem[i] & 0xff)
            else:
                m.append(0)
        return m

    def regulate_mem(self):
        """bytearray は要素が常に 0-255 の int であることを型として保証する
        ため、現在は前方互換のための no-op(大きいバッファでの無駄な
        O(n) ループを避ける)。"""
        pass


class SearchEngine:
    """検索エンジンクラス"""

    def __init__(self, memory_buffer, display, get_flags=None):
        self.memory = memory_buffer
        self.display = display
        self.get_flags = get_flags  # () -> (scripting, verbose)
        self.smem = []
        self.regexp = False
        self.remem = ''
        self.span = 0
        self.nff = True
        self._regex_matches = None  # begin_scan() までは None (未走査)
        self._regex_error = False

    def stdmm(self, s):
        if self.get_flags is not None:
            scripting, verbose = self.get_flags()
        else:
            scripting, verbose = False, False
        self.display.stdmm(s, scripting, verbose)

    def stdmm_wait(self, s):
        """スクリプティング中（-v含む）は常に抑制するメッセージ用"""
        if self.get_flags is not None and self.get_flags()[0]:
            return
        self.display.stdmm(s, False, False)

    def clrmm(self):
        self.display.clrmm()
    
    def hit(self, addr):
        for i in range(len(self.smem)):
            if addr + i < len(self.memory.mem) and self.memory.mem[addr + i] == self.smem[i]:
                continue
            else:
                return 0
        return 1
    
    def begin_scan(self):
        """新しい検索操作の開始時に呼ぶ: hitre() の全マッチキャッシュを破棄する。

        旧実装は hitre(addr) 呼び出しのたびにアドレスから固定128バイトだけを
        切り出して re.match を試みていたため、128バイトを超える位置に
        マッチの後半がある正規表現（例: 'A+END' で A が129個以上続く場合）
        を検出できなかった。バッファ全体を対象に re.finditer を一度だけ
        走査してマッチ開始位置を全て求めておき、hitre() はその結果を
        参照するだけにすることで、長さの制限なく正しくマッチできるように
        している（走査自体も1バイトずつ Python で re.match するより高速）。
        """
        self._regex_matches = None
        self._regex_error = False

    def _ensure_regex_scan(self):
        if self._regex_matches is not None or self._regex_error:
            return
        self._regex_matches = {}
        if not self.remem:
            return
        try:
            pattern = re.compile(self.remem)
        except re.error:
            self._regex_error = True
            return

        raw = bytes(self.memory.mem)
        try:
            text = raw.decode('utf-8')
            encoding = 'utf-8'
        except UnicodeDecodeError:
            text = raw.decode('latin-1')
            encoding = 'latin-1'

        if encoding == 'latin-1':
            # latin-1 は1バイト=1文字なので文字位置がそのままバイト位置になる
            for m in pattern.finditer(text):
                self._regex_matches.setdefault(m.start(), m.end() - m.start())
        else:
            # utf-8 は文字位置とバイト位置がずれるため対応表を作る
            char_to_byte = []
            b = 0
            for ch in text:
                char_to_byte.append(b)
                b += len(ch.encode('utf-8'))
            char_to_byte.append(b)  # 番兵(文字列末尾のバイト位置)
            for m in pattern.finditer(text):
                start_b = char_to_byte[m.start()]
                end_b = char_to_byte[m.end()]
                self._regex_matches.setdefault(start_b, end_b - start_b)

    def hitre(self, addr):
        if not self.remem:
            return -1

        self.span = 0
        self._ensure_regex_scan()
        if self._regex_error:
            return -1

        span = self._regex_matches.get(addr)
        if span is None:
            return 0
        self.span = span
        return 1
    
    def searchnext(self, fp, mem_len):
        if mem_len == 0:
            self.clrmm()
            return None
        self.begin_scan()
        curpos = fp
        start = fp
        wrapped = False
        if not self.regexp and not self.smem:
            return False
        self.stdmm_wait("Wait.")
        while True:
            f = self.hitre(curpos) if self.regexp else self.hit(curpos)
            
            if f == 1:
                if not wrapped:
                    self.clrmm()
                return curpos
            elif f < 0:
                if not wrapped:
                    self.clrmm()
                return None
            
            curpos += 1
            
            if curpos >= mem_len:
                if self.nff:
                    if not wrapped:
                        self.stdmm_wait("Search reached BOTTOM, wrap around to TOP.")
                        wrapped = True
                    curpos = 0
                else:
                    self.clrmm()
                    return None
            
            if curpos == start:
                self.clrmm()
                return None
    
    def searchlast(self, fp, mem_len):
        if mem_len == 0:
            self.clrmm()
            return None
        self.begin_scan()
        wrapped = False
        if fp < 0:
            fp = mem_len - 1
        curpos = fp
        start = fp
        if not self.regexp and not self.smem:
            return False
        if not wrapped:
            self.stdmm_wait("Wait.")
        while True:
            f = self.hitre(curpos) if self.regexp else self.hit(curpos)
            
            if f == 1:
                if not wrapped:
                    self.clrmm()
                return curpos
            elif f < 0:
                if not wrapped:
                    self.clrmm()
                return None
            
            curpos -= 1
            if curpos < 0:
                self.stdmm_wait("Search reached TOP, wrap around to BOTTOM.")
                wrapped = True
                curpos = mem_len - 1
            
            if curpos == start:
                self.clrmm()
                return None

    def search_all(self, mem_len, max_results=10000):
        """全てのマッチ箇所を検索して返す"""
        matches = []
        if mem_len == 0:
            return matches
        if not self.regexp and not self.smem:
            return matches
        self.begin_scan()

        self.stdmm_wait("Searching all matches...")
        curpos = 0
        
        while curpos < mem_len and len(matches) < max_results:
            f = self.hitre(curpos) if self.regexp else self.hit(curpos)
            
            if f == 1:
                # マッチした位置と長さを保存
                match_len = self.span if self.regexp else len(self.smem)
                matches.append((curpos, match_len))
                # 次の検索位置は現在のマッチの後から
                curpos += max(1, match_len)
            elif f < 0:
                break
            else:
                curpos += 1
        
        self.clrmm()
        return matches


class Display:
    """画面表示クラス"""
    # クラス定数はフォールバック用の最小値として残す
    _MIN_DATA_ROWS = 3   # データ行の最小数
    _HEADER_ROWS   = 3   # タイトル2行 + ヘッダー1行
    _FOOTER_ROWS   = 2   # メッセージ行 + カーソル情報行

    def __init__(self, terminal, memory_buffer):
        self.term = terminal
        self.memory = memory_buffer
        self.homeaddr = 0
        self.curx = 0
        self.cury = 0
        self.utf8 = False
        self.insmod = False
        # 複数のハイライト範囲をリストで管理 [(pos, len), ...]
        self.highlight_ranges = []
        # 画面サイズに応じた行数を初期化
        self.update_screen_size()

    def update_screen_size(self):
        """端末サイズを取得して BOTTOMLN / LENONSCR を再計算する。
        取得できない場合はデフォルト値 (BOTTOMLN=22) を使用する。"""
        update_bpl()           # 幅の変化にも追従させる
        try:
            rows = os.get_terminal_size().lines
        except OSError:
            rows = 24          # フォールバック
        # パーシャルモード中かつ25行以上のときだけPARTIAL行を独立させる
        # それ以外はフッター2行のみ使い、BOTTOMLN+1が画面最下部になる
        self.has_partial_row = (rows >= 25) and g_partial.active
        footer = self._FOOTER_ROWS + (1 if self.has_partial_row else 0)
        # BOTTOMLN = 最終データ行の次 (メッセージ行)
        # レイアウト: 0,1=タイトル  2=ヘッダー  3..BOTTOMLN-1=データ  BOTTOMLN=メッセージ
        #             BOTTOMLN+1=カーソル詳細  [BOTTOMLN+2=PARTIAL(パーシャルかつ25行以上時)]
        data_rows = max(self._MIN_DATA_ROWS, rows - self._HEADER_ROWS - footer)
        self.BOTTOMLN  = self._HEADER_ROWS + data_rows   # == data_rows + 3
        self.LENONSCR  = data_rows * BPL
    
    def fpos(self):
        return self.homeaddr + self.curx // 2 + self.cury * BPL
    
    def jump(self, addr):
        if addr < self.homeaddr or addr >= self.homeaddr + self.LENONSCR:
            self.homeaddr = addr - (addr % (BPL * 16))
        i = addr - self.homeaddr
        self.curx = (i % BPL) * 2
        self.cury = (i // BPL)
    
    def scrup(self):
        if self.homeaddr >= BPL:
            self.homeaddr -= BPL
    
    def scrdown(self):
        self.homeaddr += BPL
    
    def inccurx(self):
        if self.curx < BPL * 2 - 1:
            self.curx += 1
        else:
            self.curx = 0
            if self.cury < self.LENONSCR // BPL - 1:
                self.cury += 1
            else:
                self.scrdown()
    
    def is_highlighted(self, addr):
        """指定アドレスがハイライト範囲に含まれるか判定"""
        for pos, length in self.highlight_ranges:
            if pos <= addr < pos + length:
                return True
        return False
    
    def printchar(self, a):
        if a >= len(self.memory.mem):
            print("~", end='', flush=True)
            return 1
        
        if self.utf8:
            if self.memory.mem[a] < 0x80 or 0x80 <= self.memory.mem[a] <= 0xbf or 0xf8 <= self.memory.mem[a] <= 0xff:
                print(chr(self.memory.mem[a] & 0xff) if 0x20 <= self.memory.mem[a] <= 0x7e else '.', end='')
                return 1
            elif 0xc0 <= self.memory.mem[a] <= 0xdf:
                m = [self.memory.readmem(a), self.memory.readmem(a + 1)]
                try:
                    ch = bytes(m).decode('utf-8')
                    # 2バイト=2桁ぶんに揃えるため末尾空白1つ(3/4バイト分岐と同様の整列)
                    print(f"{ch} ", end='', flush=True)
                    return 2
                except UnicodeDecodeError:
                    print(".", end='')
                    return 1
            elif 0xe0 <= self.memory.mem[a] <= 0xef:
                m = [self.memory.readmem(a), self.memory.readmem(a + 1), self.memory.readmem(a + 2)]
                try:
                    ch = bytes(m).decode('utf-8')
                    print(f"{ch} ", end='', flush=True)
                    return 3
                except UnicodeDecodeError:
                    print(".", end='')
                    return 1
            elif 0xf0 <= self.memory.mem[a] <= 0xf7:
                m = [self.memory.readmem(a), self.memory.readmem(a + 1), 
                     self.memory.readmem(a + 2), self.memory.readmem(a + 3 )]
                try:
                    ch = bytes(m).decode('utf-8')
                    print(f"{ch}  ", end='', flush=True)
                    return 4
                except UnicodeDecodeError:
                    print(".", end='')
                    return 1
        else:
            print(chr(self.memory.mem[a] & 0xff) if 0x20 <= self.memory.mem[a] <= 0x7e else '.', end='')
            return 1
    
    def _putline(self, row, text):
        """row 行目の先頭へ移動し、端末幅で切り詰めてから行末まで消して描く。
        改行に頼って行を送ると、行が折り返したときに以降の行が1行ずつ
        押し下げられて表示が重なるため、必ず絶対位置で描く。"""
        self.term.locate(0, row)
        print(text[:SCR_COLS] + self.term.eol(), end='', flush=True)

    def print_title(self, filename):
        self.term.locate(0, 0)
        self.term.color(6)
        if BPL == 8:
            # 幅が狭いので 1 文字フラグに圧縮し、ヘッダー行の ASCII 欄
            # "01234567" の "6"/"7" の桁 (13 + 3*8 + 6 = 43 / 44) の
            # 真上に来るよう配置する。
            #   1行目: utf8 = u/a ("6" の桁)  モード = o/i ("7" の桁)
            #   2行目: modified = m/n ("7" の桁)
            u = 'u' if self.utf8 else 'a'
            m = 'i' if self.insmod else 'o'
            self._putline(0, f'{"bi Py 3.5.4 by Taisuke Maekawa":<43}{u}{m}')
            self.term.color(5)
            fn = filename[0:30]
            self._putline(1, f'{fn:<30}{len(self.memory.mem):>12}  '
                             f'{"m" if self.memory.modified else "n"}')
            return
        self._putline(0, f'bi Py version 3.5.4 by Taisuke Maekawa          utf8mode:{"off" if not self.utf8 else "on "}     {"insert   " if self.insmod else "overwrite"}')
        self.term.color(5)
        if len(filename) > 35:
            fn = filename[0:35]
        else:
            fn = filename
        self._putline(1, f'file:[{fn:<35}] length:{len(self.memory.mem)} bytes [{("not " if not self.memory.modified else "")+"modified"}]')
    
    def repaint(self, filename):
        self.update_screen_size()   # リサイズに追従
        self.print_title(filename)
        self.term.nocursor()
        self.term.locate(0, 2)
        self.term.color(4)
        hdr = "".join(f"+{i:X} " for i in range(BPL))
        asc = "".join(f"{i:X}" for i in range(BPL))
        self._putline(2, f"OFFSET       {hdr}{asc}")
        self.term.color(7)
        addr = self.homeaddr
        for y in range(self.LENONSCR // BPL):
            self.term.color(5)
            self.term.locate(0, 3 + y)
            print(f"{(addr + y * BPL + g_partial.offset) & 0xffffffffffff:012X} ", end='')
            self.term.color(7)
            for i in range(BPL):
                a = y * BPL + i + addr
                in_hl = (self.highlight_ranges and self.is_highlighted(a))
                if in_hl:
                    self.term.highlight_color()
                    print(f"~~" if a >= len(self.memory.mem) else f"{self.memory.mem[a] & 0xff:02X}", end='')
                    self.term.resetcolor()
                    self.term.color(7)
                    print(" ", end='')
                else:
                    self.term.color(7)
                    print(f"~~ " if a >= len(self.memory.mem) else f"{self.memory.mem[a] & 0xff:02X} ", end='')
            self.term.color(7)
            self.term.color(6)
            a = y * BPL + addr
            by = 0
            # [欠陥の修正] col(表示した「文字数」)を by(消費した「バイト数」)
            # とは別に数える。UTF-8モードではマルチバイト文字1個が複数バイト
            # を消費するため、16バイトぶんの行が16文字未満で終わることがある
            # (例: 2バイト文字が8個で16バイト=8文字)。bi.c の display_repaint
            # は文字数を数えて16文字に満たない分を空白でパディングしており、
            # ASCII/UTF-8パネルの右端が行ごとにずれないようにしている。
            # ここに対応するパディングが無かったため、多バイト文字を含む行だけ
            # パネル幅が縮んでいた。
            col = 0
            while by < BPL and col < BPL:
                in_hl = (self.highlight_ranges and self.is_highlighted(a))
                if in_hl:
                    self.term.highlight_color()
                    c = self.printchar(a)
                    self.term.resetcolor()
                    self.term.color(6)
                else:
                    self.term.color(6)
                    c = self.printchar(a)
                a += c
                by += c
                col += 1
            while col < BPL:
                print(" ", end='')
                col += 1
            print(self.term.eol(), end='', flush=True)
        self.term.color(0)
        self.term.dispcursor()
    
    def printdata(self):
        addr = self.fpos()
        file_addr = addr + g_partial.offset  # 実ファイル上のアドレス
        a = self.memory.readmem(addr)
        # カーソル位置のバイト詳細（実ファイルアドレスで表示）
        self.term.color(6)
        s = '.'
        if a < 0x20:
            s = '^' + chr(a + ord('@'))
        elif a > 0x7e:
            s = '.'
        else:
            s = "'" + chr(a) + "'"
        # 末尾をスペースで埋めたり幅を超えたりすると、最下行で折り返して
        # 画面がスクロールし、上のタイトル行がずれて重なって見える。
        # _putline() で端末幅に切り詰め、余りは行末消去で片付ける。
        if addr < len(self.memory.mem):
            self._putline(self.BOTTOMLN + 1,
                          f"{file_addr:012X} : 0x{a:02X} 0b{a:08b} 0o{a:03o} {a} {s}")
        else:
            self._putline(self.BOTTOMLN + 1, f"{file_addr:012X} : ~~")

        # PARTIAL ステータス: 25行以上のとき BOTTOMLN+2 に独立表示、それ以外は BOTTOMLN+1 に上書き
        partial_row = self.BOTTOMLN + 2 if self.has_partial_row else self.BOTTOMLN + 1
        if g_partial.active:
            self.term.color(6)
            # g_partial.length は元の読込長(writefile_partial のtail算出に使う)なので変更せず、
            # 表示は編集後の現在のバッファ長を見せる。
            cur_len = len(self.memory.mem)
            # 狭幅時は見出しを詰め、末尾の単位も省いて 1 行に収める
            if BPL == 8:
                tag, ofs_label, len_label, unit = "PART ", "ofs:", "len:", ""
            else:
                tag, ofs_label, len_label, unit = ("PARTIAL  ", "file_offset:",
                                                   "length:", " bytes")
            self._putline(partial_row,
                          f" {tag}{ofs_label}0x{g_partial.offset:012X}"
                          f"  {len_label}0x{cur_len:X}({cur_len}){unit}")
        elif self.has_partial_row:
            self.term.locate(0, partial_row)
            self.term.clrline()
    
    def disp_curpos(self):
        self.term.color(4)
        self.term.locate(self.curx // 2 * 3 + 12, self.cury + 3)
        print("[", end='', flush=True)
        self.term.locate(self.curx // 2 * 3 + 15, self.cury + 3)
        print("]", end='', flush=True)
    
    def erase_curpos(self):
        self.term.color(7)
        self.term.locate(self.curx // 2 * 3 + 12, self.cury + 3)
        print(" ", end='', flush=True)
        self.term.locate(self.curx // 2 * 3 + 15, self.cury + 3)
        print(" ", end='', flush=True)
    
    def clrmm(self):
        self.term.locate(0, self.BOTTOMLN)
        self.term.color(6)
        self.term.clrline()
    
    def stdmm(self, s, scripting, verbose):
        if scripting:
            if verbose:
                print(s)
        else:
            self.clrmm()
            self.term.color(4)
            self.term.locate(0, self.BOTTOMLN)
            print(" " + s, end='', flush=True)
    
    def warnmm(self, s, scripting, verbose):
        """操作は成功しているが必ず伝えるべき事柄を出す。

        stdmm はスクリプト中 -v 無しだと沈黙するので、undo 履歴の破棄の
        ような「黙って起きると困る」通知には使えない。stderr は
        error_occurred を立ててスクリプトやマルチステートメントを
        打ち切ってしまうので、これも使えない。その中間として、常に
        出すが処理は止めない経路を用意する。(bi.c display_warnmm と対)
        """
        del verbose   # -v の有無によらず常に出す
        if scripting:
            # 破綻点修正: stdout はリダイレクト時ブロックバッファなので、
            # 先に流しておかないとこの警告が直前の通常メッセージより前に
            # 現れて出力順が狂う(bi.c display_warnmm の fflush(stdout) と対)。
            sys.stdout.flush()
            print(s, file=sys.stderr)
        else:
            self.clrmm()
            self.term.color(3)
            self.term.locate(0, self.BOTTOMLN)
            print(" " + s, end='', flush=True)

    def stderr(self, s, scripting, verbose):
        if scripting:
            print(s, file=sys.stderr)
        else:
            self.clrmm()
            self.term.color(3)
            self.term.locate(0, self.BOTTOMLN)
            print(" " + s, end='', flush=True)


class Parser:
    """コマンドパーサークラス"""
    UNKNOWN = 0xffffffffffffffffffffffffffffffff
    
    def __init__(self, memory_buffer, display):
        self.memory = memory_buffer
        self.display = display
        # {} 式が拒否された印。UNKNOWN だけでは「アドレスの省略」と区別できず、
        # カレント位置へ黙って書き込んでしまうため、別に覚えておく。
        # commandline_() が文ごとに消し、BiEditor._expr_rejected() が調べる。
        self.expr_error = False

    @staticmethod
    def to_abs(v):
        """内部のバッファ相対アドレスをファイル絶対アドレスへ変換する。

        コマンドラインのアドレスはファイル絶対値で与える仕様であり、
        parse_range_command が一律に g_partial.offset を引いて
        バッファ相対へ戻す。ところが '$' / '.' / マークはもともと
        バッファ相対の内部値を返していたため、パーシャル編集中に
        offset が二重に引かれて範囲が先頭 1 バイトへ潰れていた。
        ここで絶対値へ揃えることで、引き算が 1 回だけ効くようにする。
        """
        if g_partial.active and g_partial.offset > 0:
            return v + g_partial.offset
        return v

    @staticmethod
    def skipspc(s, idx):
        while idx < len(s):
            if s[idx] == ' ':
                idx += 1
            else:
                break
        return idx
    
    def get_value(self, s, idx):
        if idx >= len(s):
            return self.UNKNOWN, idx
        idx = self.skipspc(s, idx)
        if idx >= len(s):
            return self.UNKNOWN, idx
        ch = s[idx]
        
        if ch == '$':
            idx += 1
            v = len(self.memory.mem) - 1 if len(self.memory.mem) != 0 else 0
            v = self.to_abs(v)
        elif ch == '{':
            # 評価に成功したときだけ元へ戻す (途中の return は全て拒否扱い)
            prev_error = self.expr_error
            self.expr_error = True
            idx += 1
            u = ''
            while idx < len(s):
                if s[idx] == '}':
                    idx += 1
                    break
                u += s[idx]
                idx += 1
            else:
                return self.UNKNOWN, idx
            
            # [重大な脆弱性の修正] {} は電卓式評価 (bi.doc 記載の仕様)。
            # 従来は __builtins__ だけを空にして dict(globals()) をそのまま
            # eval の名前空間に渡していたが、globals() にはこのモジュールが
            # import 済みの os/sys/io/re 等がそのまま残っており、
            # "{os.system('...')}" のように __import__ を経由しない式だけで
            # 任意コード実行ができてしまっていた（__builtins__ を潰しても
            # 既に import 済みのモジュールへの参照そのものは塞げない）。
            #
            # bi.c 側の [Bug7修正]（固定パスへの popen 実行が同種のコマンド
            # インジェクションを許していた件）と同じ方針で、式全体を
            # CALC_EXPR_ALLOWED_CHARS のホワイトリストで事前検証し、
            # 違反があれば eval を呼ばず即 UNKNOWN を返す。識別子を書ける
            # 文字が16進の a-f/A-F と x/X しか残らないため、os 等の名前を
            # 式中に書くこと自体ができなくなる。名前空間も dict(globals())
            # ではなく空の globals に絞り、多重の防御にする。
            if not all(c in CALC_EXPR_ALLOWED_CHARS for c in u):
                return self.UNKNOWN, idx
            try:
                v = int(eval(u, {"__builtins__": {}}, {}))
            except Exception:
                return self.UNKNOWN, idx
            self.expr_error = prev_error
        elif ch == '^':
            # '^' はファイル先頭を表す値 (bi.doc 記載の仕様)。
            #
            # ただし行頭の '^' は XOR コマンド '[start,end]^<data>' の
            # 範囲省略形 ('^ff' = カレント位置を 0xff と XOR) と衝突する。
            # 行頭では、次の非空白が ',' '+' '-' か行末のときだけ値として
            # 扱う。XOR のデータは16進バイト列なので、これらが続く形は
            # XOR コマンドとしては元々成立せず、既存の使い方は壊れない。
            j = self.skipspc(s, idx + 1)
            at_head = (s[:idx].strip() == '')
            if at_head and not (j >= len(s) or s[j] in ',+-'):
                v = self.UNKNOWN          # 行頭の '^ff' 等は XOR コマンド
            else:
                idx += 1
                v = self.to_abs(0)
        elif ch == '.':
            idx += 1
            v = self.to_abs(self.display.fpos())
        elif ch == "'" and len(s) > idx + 1 and 'a' <= s[idx + 1] <= 'z':
            idx += 1
            v = self.memory.mark[ord(s[idx]) - ord('a')]
            if v == self.UNKNOWN:
                return self.UNKNOWN, idx - 1
            else:
                v = self.to_abs(v)
                idx += 1
        elif idx < len(s) and s[idx] in '0123456789abcdefABCDEF':
            x = 0
            while idx < len(s) and s[idx] in '0123456789abcdefABCDEF':
                x = 16 * x + int("0x" + s[idx], 16)
                idx += 1
            v = x
        elif ch == '%':
            x = 0
            idx += 1
            while idx < len(s) and s[idx] in '0123456789':
                x = 10 * x + int(s[idx])
                idx += 1
            v = x
        else:
            v = self.UNKNOWN
        
        if v < 0:
            v = 0
        return v, idx
    
    def expression(self, s, idx):
        x, idx = self.get_value(s, idx)
        # +/- を左から右へ連鎖評価する（単発のみだった旧実装の修正）。
        # 右オペランドが解釈不能(UNKNOWN)なら、その演算子を適用せず停止する
        # （末尾に演算子が残る "100+" 等で巨大値が混入するのを防ぐ）。
        while len(s) > idx and x != self.UNKNOWN and s[idx] in '+-':
            op = s[idx]
            y, idx = self.get_value(s, idx + 1)
            if y == self.UNKNOWN:
                break
            if op == '+':
                x = x + y
            else:
                x = x - y
                if x < 0:
                    x = 0
        return x, idx
    
    @staticmethod
    def get_restr(s, idx):
        m = ''
        while idx < len(s):
            if s[idx] == '/':
                break
            
            if idx + 1 < len(s) and s[idx:idx+2] == "\\\\":
                m += '\\\\'
                idx += 2
            elif idx + 1 < len(s) and s[idx:idx+2] == chr(0x5c) + '/':
                m += '/'
                idx += 2
            elif s[idx] == '\\' and len(s) - 1 == idx:
                idx += 1
                break
            else:
                m += s[idx]
                idx += 1
        return m, idx
    
    def get_hexs(self, s, idx):
        m = []
        while idx < len(s):
            v, idx = self.expression(s, idx)
            if v == self.UNKNOWN:
                break
            m.append(v & 0xff)
        return m, idx
    
    def get_str_or_hexs(self, line, idx):
        idx = self.skipspc(line, idx)
        if idx < len(line) and line[idx] == '/':
            idx += 1
            if idx < len(line) and line[idx] == '/':
                m, idx = self.get_hexs(line, idx + 1)
            else:
                s, idx = self.get_restr(line, idx)
                try:
                    bseq = s.encode('utf-8')
                except UnicodeEncodeError:
                    return [], idx
                m = list(bseq)
        else:
            m = []
        return m, idx
    
    def get_str(self, line, idx):
        s, idx = self.get_restr(line, idx)
        try:
            bseq = s.encode('utf-8')
        except UnicodeEncodeError:
            return [], idx
        m = list(bseq)
        return m, idx
    
    @staticmethod
    def comment(s):
        idx = 0
        m = ''
        while idx < len(s):
            if s[idx] == '#':
                break
            
            if idx + 1 < len(s) and s[idx:idx+2] == chr(0x5c) + '#':
                m += '#'
                idx += 2
            
            elif idx + 1 < len(s) and s[idx:idx+2] == chr(0x5c) + 'n':
                m += '\n'
                idx += 2
            else:
                m += s[idx]
                idx += 1
        
        return m


class FileManager:
    """ファイル入出力管理クラス"""
    def __init__(self, memory_buffer):
        self.memory = memory_buffer
        self.filename = ""
        self.newfile = False
    
    def readfile(self, fn):
        try:
            f = open(fn, "rb")
        except FileNotFoundError:
            # 存在しないファイルのみ「新規ファイル」として空バッファで開く。
            self.newfile = True
            self.memory.mem = []
            return True, "<new file>"
        except IsADirectoryError:
            # ディレクトリを誤って指定した場合は明確に拒否する。
            # (空バッファ化して保存すると元データ破壊につながるため)
            return False, f"Cannot open '{fn}': is a directory."
        except PermissionError:
            return False, f"Cannot open '{fn}': permission denied."
        except OSError as e:
            # その他の I/O エラーも新規ファイル扱いにせず原因を報告する。
            return False, f"Cannot open '{fn}': {e.strerror or e}."
        else:
            self.newfile = False
            try:
                with f:
                    self.memory.mem = bytearray(f.read())
                return True, None
            except MemoryError:
                return False, "Memory overflow."
            except OSError as e:
                # 読み込み中の I/O エラーも握り潰さず報告する。
                return False, f"Read error on '{fn}': {e.strerror or e}."
    
    def writefile(self, fn):
        self.memory.regulate_mem()
        try:
            with open(fn, "wb") as f:
                f.write(bytes(self.memory.mem))
            return True, "File written."
        # 破綻点修正: readfile/readfile_partial/writefile_partial は
        # IsADirectoryError/PermissionError を明示的に小文字メッセージで
        # 処理しているが、writefile()だけはこれらを持たず OSError の
        # 汎用ハンドラに落ちていた。汎用ハンドラは e.strerror(glibcの
        # strerror、先頭大文字の"Is a directory"/"Permission denied")を
        # そのまま使うため、同じ原因でも 'w'/'wq' コマンド(=writefile経由、
        # 最も一般的な書き込み経路)だけメッセージの大文字小文字が
        # bi.c(常に小文字)およびbi.py自身の他の経路と食い違っていた
        # (実機確認: `w /tmp` でPython="Cannot write '/tmp': Is a
        # directory."、C="Cannot write '/tmp': is a directory.")。
        # 他の3箇所と同じ明示分岐を追加して統一する。
        except IsADirectoryError:
            return False, f"Cannot write '{fn}': is a directory."
        except PermissionError:
            return False, f"Cannot write '{fn}': permission denied."
        except OSError as e:
            return False, f"Cannot write '{fn}': {e.strerror or e}."

    def wrtfile(self, start, end, fn):
        self.memory.regulate_mem()
        try:
            with open(fn, "wb") as f:
                for i in range(start, end + 1):
                    if i < len(self.memory.mem):
                        f.write(bytes([self.memory.mem[i]]))
                    else:
                        f.write(bytes([0]))
            return True, None
        # 破綻点修正: writefile()と同根。range-write("start,end w fn")用の
        # このメソッドも同じ理由で明示分岐が欠けていたため追加。
        except IsADirectoryError:
            return False, f"Cannot write '{fn}': is a directory."
        except PermissionError:
            return False, f"Cannot write '{fn}': permission denied."
        except OSError as e:
            return False, f"Cannot write '{fn}': {e.strerror or e}."
    def readfile_partial(self, fn, offset, max_len=0):
        """パーシャルリード: fn の offset から max_len バイト(0=EOF まで)を読む"""
        global g_partial
        try:
            f = open(fn, "rb")
        except FileNotFoundError:
            # 存在しないファイルのみ新規パーシャルファイルとして開く。
            self.newfile = True
            self.memory.mem = []
            g_partial.active = True
            g_partial.offset = offset
            g_partial.length = 0
            return True, "<new file>"
        except IsADirectoryError:
            return False, f"Cannot open '{fn}': is a directory."
        except PermissionError:
            return False, f"Cannot open '{fn}': permission denied."
        except OSError as e:
            return False, f"Cannot open '{fn}': {e.strerror or e}."
        with f:
            try:
                fsize = f.seek(0, 2)
            except OSError:
                return False, f"Partial read error: cannot seek '{fn}'."
            if fsize <= offset:
                return False, f"Partial read error: offset 0x{offset:X} exceeds file size (0x{fsize:X})."
            available = fsize - offset
            read_len = available if (max_len == 0 or max_len > available) else max_len
            try:
                f.seek(offset)
                data = f.read(read_len)
            except OSError:
                return False, f"Partial read error: I/O error reading '{fn}'."
        actually_read = len(data)
        self.memory.mem = bytearray(data)
        g_partial.active = True
        g_partial.offset = offset
        g_partial.length = actually_read
        self.newfile = False
        self.memory.modified = False
        self.memory.lastchange = False
        if actually_read != read_len:
            return True, f"Partial read warning: requested {read_len} bytes but only {actually_read} bytes read."
        return True, f"Partial load: offset=0x{offset:X}, {actually_read} bytes read."

    def writefile_partial(self, fn):
        """パーシャルライト: g_partial.offset から上書き（テール保護あり）

        ファイル構造:
            [ヘッダ: 0 .. offset-1]
            [パーシャル領域(旧): offset .. offset+g_partial.length-1]
            [テール: offset+g_partial.length .. EOF]

        旧実装の問題:
            offset に新データを書くだけでテールを保護しなかった。
            ・新データが旧領域より短い場合 → テール前に旧データが残留して破損
            ・新データが旧領域より長い場合 → テールを上書きして破損

        修正方針:
            ① テール (offset+g_partial.length 以降) を読み退ける
            ② offset に新データを書く
            ③ テールをその直後に書く
            ④ truncate して余剰バイトを除去

        長さが変わらないときはテールが動かないので、①③④を省いて
        その場で上書きする。巨大なファイルの一部だけを直すときに、
        後続データを全部メモリへ読み込まずに済む。
        """
        global g_partial
        if not g_partial.active:
            return self.writefile(fn)
        self.memory.regulate_mem()
        # 破綻点修正: 従来は open(fn, "r+b") の失敗理由を一切区別せず、
        # 常に「ファイルが存在しない→新規作成」のフォールバックへ進んで
        # いた。ディレクトリを指定した場合など、FileNotFoundError以外の
        # 理由でもこのフォールバックに入ってしまい、続く open(fn, "wb")
        # も同じ理由で失敗して "Partial write error: cannot create" と
        # いう、原因(ディレクトリ指定等)を示さない曖昧なメッセージに
        # なっていた。readfile_partial と同じ理由分けに揃える。
        try:
            f = open(fn, "r+b")
        except FileNotFoundError:
            # ファイルが存在しない場合は新規作成
            try:
                with open(fn, "wb") as f:
                    if g_partial.offset > 0:
                        f.write(b'\x00' * g_partial.offset)
                    f.write(bytes(self.memory.mem))
                return True, f"Partial write: offset=0x{g_partial.offset:X}, {len(self.memory.mem)} bytes written (new file)."
            except OSError:
                return False, f"Partial write error: cannot create '{fn}'."
        except IsADirectoryError:
            return False, f"Cannot open '{fn}': is a directory."
        except PermissionError:
            return False, f"Cannot open '{fn}': permission denied."
        except OSError as e:
            return False, f"Cannot open '{fn}': {e.strerror or e}."
        same_length = (len(self.memory.mem) == g_partial.length)
        try:
            with f:
                # ① テールを読み退ける
                tail_start = g_partial.offset + g_partial.length
                f.seek(0, 2)                  # ファイル末尾
                file_size = f.tell()
                tail = b''
                if not same_length and tail_start < file_size:
                    f.seek(tail_start)
                    tail = f.read()

                # ② 新データを書く
                f.seek(g_partial.offset)
                written = f.write(bytes(self.memory.mem))

                # ③ テールを書き戻す
                if tail:
                    f.write(tail)

                # ④ 余剰バイトを除去
                if not same_length:
                    f.truncate()
        except OSError:
            return False, f"Partial write error: I/O error while writing '{fn}'."
        if written != len(self.memory.mem):
            return False, f"Partial write error: wrote {written}/{len(self.memory.mem)} bytes to '{fn}'."
        return True, f"Partial write: offset=0x{g_partial.offset:X}, {written} bytes written."


class BiEditor:
    """バイナリエディタのメインクラス"""
    def __init__(self, termcol='color'):
        self.scriptingflag = False
        self.verbose = False
        # -c での単発コマンド実行中フラグ。
        # True のとき x/?/f 等の表示系コマンドは -v 非依存で標準出力へ出す。
        self.cmdmode = False
        # q! が実行された印。-c の自動書き込みを取りやめる判定に使う。
        # t/T で呼んだスクリプト内の q! はそのスクリプトを終えるだけなので、
        # t/T の処理が戻るときに消す (bi.c の g_quit_discard と同じ)。
        self.quit_discard = False
        self.term = Terminal(termcol, get_scripting=lambda: self.scriptingflag)
        self.memory = MemoryBuffer()
        self.memory.set_untracked_mutation_hook(self._warn_untracked_mutation)
        self.display = Display(self.term, self.memory)
        self.parser = Parser(self.memory, self.display)
        self.history = HistoryManager()
        self.search = SearchEngine(self.memory, self.display,
                                   get_flags=lambda: (self.scriptingflag, self.verbose))
        self.filemgr = FileManager(self.memory)
        
        self.stack = []
        self.cp = 0
        self.endian = 'little'  # エンディアン ('little' or 'big')
        # ↑ self.cp はモジュールグローバル cp を直接読み書きするプロパティ
        # (下記参照)。@exec / {}eval が参照する cp と同一の実体を保証する。
        
        # Undo/Redo機能用（差分方式）
        self.undo_stack = []  # 各エントリ: {'diff': [...], 'mark_before': [...], ...}
        self.redo_stack = []
        self.max_undo_levels = 100  # 最大undo回数
        self._undo_mark_snapshot = None    # begin_undo() 時点の mark スナップショット
        self._undo_meta_snapshot = None    # begin_undo() 時点の modified/lastchange
        self._undo_cursor_snapshot = None  # begin_undo() 時点のカーソル位置
        # stderr() を経由したエラーが一度でも発生したかを記録する。
        # 非対話(-s/-c)実行時の終了コード判定に使う（対話編集中は無視）。
        self.error_occurred = False

    @property
    def cp(self):
        return globals()['cp']

    @cp.setter
    def cp(self, value):
        global cp
        cp = value

    def _warn_untracked_mutation(self):
        """save_undo_state()/commit_undo() の対で囲まれていないバッファ変更を
        検出したときの通知。scripting中は undo を意図的に無効化しているため
        対象外（save_undo_state が begin_diff を呼ばないのは仕様通り）。"""
        if not self.scriptingflag:
            self.stderr("warning: buffer modified without undo tracking (missing save_undo_state?).")

    def stdmm(self, s):
        self.display.stdmm(s, self.scriptingflag, self.verbose)

    def stdmm_wait(self, s):
        """スクリプティング中（-v含む）は常に抑制するメッセージ用"""
        if self.scriptingflag:
            return
        self.display.stdmm(s, False, False)

    # ------------------------------------------------------------------
    # 差分 undo/redo ヘルパー
    # ------------------------------------------------------------------
    def _apply_diff_inverse(self, diff_log):
        """差分リストを逆順に逆適用する（undo 用）"""
        for entry in reversed(diff_log):
            op = entry[0]
            if op == 'ovw':
                # ('ovw', addr, old_byte, new_byte, orig_mem_len)
                _, addr, old_byte, new_byte, orig_len = entry
                # orig_len より短くなっていた場合も考慮して復元
                while len(self.memory.mem) <= addr:
                    self.memory.mem.append(0)
                self.memory.mem[addr] = old_byte
                # mem が拡張されていたなら縮める
                if orig_len < len(self.memory.mem):
                    del self.memory.mem[orig_len:]
            elif op == 'ovw_region':
                # ('ovw_region', start, old_region, new_region, orig_len)
                _, start, old_region, new_region, orig_len = entry
                for i, v in enumerate(old_region):
                    if start + i < len(self.memory.mem):
                        self.memory.mem[start + i] = v
                if orig_len < len(self.memory.mem):
                    del self.memory.mem[orig_len:]
            elif op == 'ins':
                # ('ins', start, data) → undo は削除
                _, start, data = entry
                del self.memory.mem[start:start + len(data)]
            elif op == 'del':
                # ('del', start, data) → undo は挿入
                _, start, data = entry
                self.memory.mem[start:start] = data

    def _apply_diff_forward(self, diff_log):
        """差分リストを順方向に適用する（redo 用）"""
        for entry in diff_log:
            op = entry[0]
            if op == 'ovw':
                _, addr, old_byte, new_byte, orig_len = entry
                while len(self.memory.mem) <= addr:
                    self.memory.mem.append(0)
                self.memory.mem[addr] = new_byte
            elif op == 'ovw_region':
                _, start, old_region, new_region, orig_len = entry
                # new_region に合わせて拡張
                while len(self.memory.mem) < start + len(new_region):
                    self.memory.mem.append(0)
                for i, v in enumerate(new_region):
                    self.memory.mem[start + i] = v
            elif op == 'ins':
                _, start, data = entry
                self.memory.mem[start:start] = data
            elif op == 'del':
                _, start, data = entry
                del self.memory.mem[start:start + len(data)]

    def save_undo_state(self):
        """操作前に呼び出す: 差分記録を開始し mark/meta/カーソル位置をスナップショット"""
        # [変更] 従来はここで scriptingflag をチェックして即 return し、
        # -s/-c(スクリプト・単発コマンド)実行中は undo/redo の差分記録を
        # 一切行わない仕様だった(パフォーマンス配慮による意図的な設計)。
        # 依頼により、スクリプト実行中も対話モードと同じ経路で差分記録を
        # 行うよう変更する(scriptingflag による早期returnを撤去)。
        # 前回の記録が完了していない場合は先に確定させる
        if self.memory._diff_log is not None:
            self.commit_undo()
        self._undo_mark_snapshot = list(self.memory.mark)
        self._undo_meta_snapshot = (self.memory.modified, self.memory.lastchange)
        self._undo_cursor_snapshot = self.display.fpos()  # 操作前のカーソル位置を保存
        self.memory.begin_diff()

    def commit_undo(self):
        """操作後に呼び出す: 記録した差分をスタックに積む"""
        # [変更] save_undo_state と同じ理由で scriptingflag ガードを撤去。
        if self._undo_mark_snapshot is None:
            self.memory.cancel_diff()
            return
        diff_log = self.memory.end_diff()
        if self.memory._diff_overflow:
            # 記録量が MAX_UNDO_BYTES を超えたためこの操作の差分は残っていない。
            # 操作自体は完了しているので、バッファは「記録の無い変更」を被った
            # 状態にある。このまま古い undo エントリを undo_stack の先頭に
            # 残しておくと、それを pop して逆適用したときに今回の(記録の無い)
            # 変更の上に別の時点の内容を書き戻してデータを破壊する。
            #
            # [修正] 以前はこれを避けるため undo_stack/redo_stack を丸ごと
            # 消去していたが、それより前の(まだ安全に戻せる)履歴まで一緒に
            # 失っていた。ここでは記録の無い変更があった位置に「バリア」を
            # 1つ積むだけにする。undo() はバリアを検出したら pop せずに
            # 諦めるので、バリアより古い履歴が誤って逆適用されることはなく、
            # かつバリアが積まれるまでの履歴は保持される。
            # redo_stack はこの操作の直前の状態を前提にしているため、今回の
            # 記録の無い変更で前提が崩れる。安全に破棄する。
            self._undo_mark_snapshot = None
            self._undo_meta_snapshot = None
            self._undo_cursor_snapshot = None
            self.redo_stack = []
            self.undo_stack.append(self.UNDO_BARRIER)
            if len(self.undo_stack) > self.max_undo_levels:
                self.undo_stack.pop(0)
            # 操作は成功しているので stderr は使えない(error_occurred を立てて
            # スクリプト/マルチステートメントを打ち切ってしまう)。かといって
            # stdmm では -v 無しのスクリプト実行時に沈黙し、undo 履歴が消えた
            # ことが伝わらない。常に出して処理は止めない warnmm を使う。
            self.warnmm("This operation can not undo.")
            return
        if not diff_log:
            self._undo_mark_snapshot = None
            self._undo_meta_snapshot = None
            self._undo_cursor_snapshot = None
            return
        state = {
            'diff': diff_log,
            'mark_before': self._undo_mark_snapshot,
            'mark_after': list(self.memory.mark),
            'modified_before': self._undo_meta_snapshot[0],
            'lastchange_before': self._undo_meta_snapshot[1],
            'cursor_before': self._undo_cursor_snapshot,  # 操作前のカーソル位置
            'cursor_after': self.display.fpos(),           # 操作後のカーソル位置
        }
        self._undo_mark_snapshot = None
        self._undo_meta_snapshot = None
        self._undo_cursor_snapshot = None
        self.undo_stack.append(state)
        if len(self.undo_stack) > self.max_undo_levels:
            self.undo_stack.pop(0)
        self.redo_stack = []

    def dec_undo(self):
        """操作が失敗したとき: 今回の差分記録を破棄する"""
        self.memory.cancel_diff()
        self._undo_mark_snapshot = None
        self._undo_meta_snapshot = None

    def undo(self):
        """差分を逆適用して undo を実行"""
        if not self.undo_stack:
            self.stdmm("No more undo.")
            return False

        if self.undo_stack[-1] is self.UNDO_BARRIER:
            # この先(スタックの下)は記録の無い変更より前の履歴で、今の
            # バッファに対して逆適用すると壊れるため安全に辿れない。
            # バリアは pop せずに残す(何度 undo を試みても同じ位置で
            # 止まる)。
            self.warnmm("This operation can not undo.")
            return False

        state = self.undo_stack.pop()

        # undo を押した瞬間の現在位置を cursor_after に上書き保存する。
        # こうすることで、次に redo したとき「undo を押す直前の場所」に戻れる。
        state['cursor_after'] = self.display.fpos()

        # 同じ state を redo スタックに積む（forward diff を保持）
        self.redo_stack.append(state)

        # 差分を逆適用
        self._apply_diff_inverse(state['diff'])
        self.memory.mark = list(state['mark_before'])
        self.memory.modified = state['modified_before']
        self.memory.lastchange = state['lastchange_before']

        # カーソル位置は変えず、範囲外の場合のみクランプする
        mem_len = len(self.memory.mem)
        cur = self.display.fpos()
        if mem_len == 0:
            self.display.jump(0)
        elif cur >= mem_len:
            self.display.jump(mem_len - 1)

        self.stdmm(f"Undo. ({len(self.undo_stack)} more)")
        return True

    def redo(self):
        """差分を順適用して redo を実行"""
        if not self.redo_stack:
            self.stdmm("No more redo.")
            return False

        state = self.redo_stack.pop()

        # redo を押した瞬間の現在位置を cursor_before に上書き保存する。
        # こうすることで、次に undo したとき「redo を押す直前の場所」に戻れる。
        state['cursor_before'] = self.display.fpos()

        # 同じ state を undo スタックに戻す
        self.undo_stack.append(state)

        # 差分を順適用
        self._apply_diff_forward(state['diff'])
        self.memory.mark = list(state['mark_after'])
        self.memory.modified = True
        self.memory.lastchange = True

        # カーソル位置は変えず、範囲外の場合のみクランプする
        mem_len = len(self.memory.mem)
        cur = self.display.fpos()
        if mem_len == 0:
            self.display.jump(0)
        elif cur >= mem_len:
            self.display.jump(mem_len - 1)

        self.stdmm(f"Redo. ({len(self.redo_stack)} more)")
        return True
    
    def warnmm(self, s):
        """常に表示するが error_occurred は立てない通知(bi.c と対)"""
        self.display.warnmm(s, self.scriptingflag, self.verbose)

    def stderr(self, s):
        self.error_occurred = True
        self.display.stderr(s, self.scriptingflag, self.verbose)
    
    def disp_marks(self):
        j = 0
        self.term.locate(0, self.display.BOTTOMLN)
        self.term.color(7)
        for i in 'abcdefghijklmnopqrstuvwxyz':
            m = self.memory.mark[j]
            if m == MemoryBuffer.UNKNOWN:
                print(f"{i} = unknown         ", end='')
            else:
                print(f"{i} = {self.memory.mark[j]:012X}    ", end='')
            j += 1
            if j % 3 == 0:
                print()
        self.term.color(4)
        print("[ hit any key ]")
        Terminal.getch()
        self.term.clear()
    
    def invoke_shell(self, line):
        if self.scriptingflag:
            # -s/-c では画面操作もキー入力待ちもしない (bi.c と同じ)。
            # cron など端末の無い環境で getch() が例外になるのを防ぐ。
            sys.stdout.flush()
            os.system(line.lstrip())
            return
        self.term.color(7)
        print()
        os.system(line.lstrip())
        self.term.color(4)
        print("[ Hit any key to return ]", end='', flush=True)
        Terminal.getch()
        self.term.clear()
    
    def printvalue(self, s):
        v, idx = self.parser.expression(s, 0)
        if v == Parser.UNKNOWN:
            return
        
        s = ' . '
        if v < 0x20:
            s = '^' + chr(v + ord('@')) + ' '
        elif v > 0x7e:
            s = ' . '
        else:
            s = "'" + chr(v) + "'"
        
        # 値のビット長に応じて桁幅を拡張し、64bit超の値が切り捨てられないようにする。
        # 既定幅(hex16/oct24/bin64)を下限とし、グルーピング単位(4桁)に切り上げる。
        def _w(need, default):
            return max(default, ((need + 3) // 4) * 4)
        bits = v.bit_length()
        hexw = _w((bits + 3) // 4, 16)   # 必要16進桁数 = ceil(bits/4)
        octw = _w((bits + 2) // 3, 24)   # 必要8進桁数  = ceil(bits/3)
        binw = _w(bits, 64)
        x = f"{v:0{hexw}X}"
        spaced_hex = ' '.join([x[i:i+4] for i in range(0, hexw, 4)])
        o = f"{v:0{octw}o}"
        spaced_oct = ' '.join([o[i:i+4] for i in range(0, octw, 4)])
        b = f"{v:0{binw}b}"
        spaced_bin = ' '.join([b[i:i+4] for i in range(0, binw, 4)])
        
        msg = f"d{v:>10}  x{spaced_hex}  o{spaced_oct} {s}\nb{spaced_bin}"
        
        if self.scriptingflag:
            if self.verbose:
                print(msg)
        else:
            self.display.clrmm()
            self.term.color(6)
            self.term.locate(0, self.display.BOTTOMLN)
            print(msg, end='', flush=True)
            Terminal.getch()
            self.term.locate(0, self.display.BOTTOMLN + 1)
            # 80 個のスペースで消すと端末幅が 80 桁未満のとき折り返して
            # 画面がスクロールするため、行全体の消去を使う。
            self.term.clrline()
    
    def call_exec(self, line):
        if len(line) <= 1:
            self.stderr("No python code specified.")
            return
        line = line[1:]

        # self.memory.mem / self.cp はグローバル mem/cp を直接指すプロパティ
        # なので、exec() 実行前に別途同期する必要はない。

        # @exec はバッファ(mem)を任意に書き換えられるが、通常コマンドと違い
        # MemoryBuffer.setmem() を経由しないため差分ログに乗らない。
        # そこで exec 実行前のバッファ全体をスナップショットしておき、
        # 実行後に旧バッファと比較して差分を undo_stack に積む。
        # [変更] 従来は対話モードのみ有効(scripting 中は undo を取らない)
        # だったが、save_undo_state/commit_undo と同じ理由で撤去し、
        # スクリプト実行中も同じ経路で記録する。
        #
        # 破綻点修正: exec は任意のPythonコードでバッファのどこをどう
        # 変えるか事前に分からないため、他のコマンドのように実際の変更量
        # だけを _diff_reserve() する経路が使えない。スナップショットを
        # 取る前に「バッファ全体が変化した」という最悪ケースを仮定して
        # コストを見積り、MAX_UNDO_BYTES を超えるなら最初からスナップ
        # ショット自体を取らない(setmem 等が使う _diff_reserve と同じ
        # 見積り式・同じ上限)。これを怠ると、大容量ファイルに対する
        # @exec のたびに buf_before/buf_after という2つのバッファ全体
        # コピーが無条件に作られ、他の編集経路のために導入した
        # MAX_UNDO_BYTES の予算を素通りしてOOMし得た。
        mem_len = len(self.memory.mem)
        undo_enabled = (UNDO_ENTRY_COST + mem_len * 2) <= MAX_UNDO_BYTES
        if undo_enabled:
            # list ではなく bytes でスナップショットする(list はint要素+
            # ポインタ配列でバッファの数倍のメモリを食うため)。
            buf_before = bytes(self.memory.mem)
            mark_before = list(self.memory.mark)
            meta_before = (self.memory.modified, self.memory.lastchange)
            cursor_before = self.display.fpos()

        try:
            if self.scriptingflag:
                exec(line, globals())
            else:
                self.display.clrmm()
                self.term.color(7)
                self.term.locate(0, self.display.BOTTOMLN)
                exec(line, globals())
                self.term.color(4)
                self.term.clrline()
                print("[ Hit a key ]", end='', flush=True)
                Terminal.getch()
                self.term.clear()
                self.display.repaint(self.filemgr.filename)
        except Exception as e:
            self.stderr(f"python exec() error: {e}")
            return

        # exec() が mem をリスト等の非bytearrayに差し替えた場合に備え型を正規化する
        # (self.mem のセッターが bytearray へ変換する)。
        self.memory.mem = self.memory.mem

        if not undo_enabled:
            # スナップショットを取っていないので変化の有無を安価には確認
            # できない。exec は何でもできる以上、変化したかもしれない側に
            # 倒して modified/lastchange を無条件で立てる(誤って立てるのは
            # 無害だが、変化を見逃して未保存扱いにしないのは危険なため)。
            self.memory.modified   = True
            self.memory.lastchange = True
            # commit_undo() のオーバーフロー処理と同じ理由: この記録の無い
            # 変更より前の undo_stack をそのまま残すと、後で pop して
            # 逆適用したときに壊れる。バリアを積んで安全に頭打ちにする。
            self.redo_stack = []
            self.undo_stack.append(self.UNDO_BARRIER)
            if len(self.undo_stack) > self.max_undo_levels:
                self.undo_stack.pop(0)
            self.warnmm("This operation can not undo.")
            return

        # バッファが実際に変化した場合のみ modified/lastchange を更新する
        buf_after = bytes(self.memory.mem)
        if buf_after != buf_before:
            self.memory.modified   = True
            self.memory.lastchange = True

            diff_log = self._build_exec_diff(buf_before, buf_after)
            if diff_log:
                state = {
                    'diff': diff_log,
                    'mark_before': mark_before,
                    'mark_after': list(self.memory.mark),
                    'modified_before': meta_before[0],
                    'lastchange_before': meta_before[1],
                    'cursor_before': cursor_before,
                    'cursor_after': self.display.fpos(),
                }
                self.undo_stack.append(state)
                if len(self.undo_stack) > self.max_undo_levels:
                    self.undo_stack.pop(0)
                self.redo_stack = []

    def _build_exec_diff(self, before, after):
        """exec 前後のバッファを比較し、undo 用の差分リストを生成する。
        共通の先頭・末尾を除いた中央の変化区間のみを ovw_region / ins / del
        で表現する。_apply_diff_inverse / _apply_diff_forward と互換。
        """
        lb, la = len(before), len(after)
        # 先頭の共通部分長
        head = 0
        while head < lb and head < la and before[head] == after[head]:
            head += 1
        # 末尾の共通部分長 (head と重ならない範囲で)
        tail = 0
        while (tail < lb - head and tail < la - head and
               before[lb - 1 - tail] == after[la - 1 - tail]):
            tail += 1
        # before/after は bytes で渡ってくる。他の差分エントリ
        # (setmem/insmem/ovwmem 側)と型を揃えるため list に変換する。
        old_mid = list(before[head:lb - tail])
        new_mid = list(after[head:la - tail])
        diff = []
        if len(old_mid) == len(new_mid):
            # 長さ不変: 領域上書き1エントリで表現
            # ('ovw_region', start, old_region, new_region, orig_len)
            diff.append(('ovw_region', head, old_mid, new_mid, lb))
        else:
            # 長さ変化: 旧中央を削除してから新中央を挿入する2エントリ
            if old_mid:
                diff.append(('del', head, old_mid))
            if new_mid:
                diff.append(('ins', head, new_mid))
        return diff

    def fedit(self):
        """フルスクリーンエディタモード"""
        stroke = False
        ch = ''
        
        while True:
            # self.cp はグローバル cp を直接指すプロパティなので同期不要
            self.cp = self.display.fpos()
            self.display.repaint(self.filemgr.filename)
            self.display.printdata()
            self.term.locate(self.display.curx // 2 * 3 + 13 + (self.display.curx & 1), self.display.cury + 3)
            ch = Terminal.getch()
            if ch == '':
                # 標準入力がEOFに達した(端末切断等)。sys.stdin.read(1)は以後
                # 常に''を返し続けるため、無限ビジーループ(CPU100%)や
                # ''がstring.hexdigitsへの部分文字列一致でTrueになり
                # int("0x"+"",16)がValueErrorを起こす問題を避けるため、
                # ここで明示的に異常終了として扱う(main()側で緊急保存される)。
                raise EOFError("stdin reached EOF (terminal disconnected?)")
            self.display.clrmm()
            self.search.nff = True
            
            # エスケープシーケンス処理
            if ch == chr(27):
                c2 = Terminal.getch()
                if c2 == chr(91):  # '[' - エスケープシーケンス
                    c3 = Terminal.getch()
                    if c3 == 'A':
                        ch = 'k'
                    elif c3 == 'B':
                        ch = 'j'
                    elif c3 == 'C':
                        ch = 'l'
                    elif c3 == 'D':
                        ch = 'h'
                    elif c3 == chr(50):
                        ch = 'i'
                else:
                    # ESC単独 - ハイライトをクリア
                    self.display.highlight_ranges = []
                    continue
            
            # 検索コマンド
            # 破綻点修正: searchnext/searchlast は検索パターン未設定のとき
            # None ではなく False を返す(538/577行)が、この分岐は
            # 「pos is not None and pos is not False」で真の場合のみ jump し、
            # 「elif pos is None」で「Not found.」を出す形になっていたため、
            # pos が False のケースがどちらにも該当せず、キー入力が完全に
            # 無反応になっていた(ジャンプもせず、エラーメッセージも出ない)。
            # スクリプトモード側(line[0]=='n'/'N' の分岐)は事前に
            # regexp/smem 未設定を検知して "No data to search." を出しており、
            # これと同じメッセージを出すよう揃える。
            if ch == 'n':
                pos = self.search.searchnext(self.display.fpos() + 1, len(self.memory))
                if pos is not None and pos is not False:
                    # ハイライト範囲が空の場合、全マッチを再検索してハイライト
                    if not self.display.highlight_ranges:
                        matches = self.search.search_all(len(self.memory))
                        if matches:
                            self.display.highlight_ranges = matches
                    self.display.jump(pos)
                elif pos is False:
                    self.stderr("No data to search.")
                elif pos is None:
                    self.stderr("Not found.")
                continue
            elif ch == 'N':
                pos = self.search.searchlast(self.display.fpos() - 1, len(self.memory))
                if pos is not None and pos is not False:
                    # ハイライト範囲が空の場合、全マッチを再検索してハイライト
                    if not self.display.highlight_ranges:
                        matches = self.search.search_all(len(self.memory))
                        if matches:
                            self.display.highlight_ranges = matches
                    self.display.jump(pos)
                elif pos is False:
                    self.stderr("No data to search.")
                elif pos is None:
                    self.stderr("Not found.")
                continue
            
            # Undo/Redo
            elif ch == 'u':
                self.undo()
                continue
            elif ch == chr(18) or ch=='U':  # Ctrl+R
                self.redo()
                continue
            
            # スクロールコマンド
            elif ch == chr(2):  # Ctrl+B
                if self.display.homeaddr >= 256:
                    self.display.homeaddr -= 256
                else:
                    self.display.homeaddr = 0
                continue
            elif ch == chr(6):  # Ctrl+F
                self.display.homeaddr += 256
                continue
            elif ch == chr(0x15):  # Ctrl+U
                if self.display.homeaddr >= 128:
                    self.display.homeaddr -= 128
                else:
                    self.display.homeaddr = 0
                continue
            elif ch == chr(4):  # Ctrl+D
                self.display.homeaddr += 128
                continue
            
            # カーソル移動
            elif ch == '^':
                self.display.curx = 0
                continue
            elif ch == '$':
                self.display.curx = BPL * 2 - 2
                continue
            elif ch == 'j':
                self.commit_undo()   # 入力途中のニブルを破棄せず undo 可能な形で確定
                stroke = False
                if self.display.cury < self.display.LENONSCR // BPL - 1:
                    self.display.cury += 1
                else:
                    self.display.scrdown()
                continue
            elif ch == 'k':
                self.commit_undo()   # 入力途中のニブルを破棄せず undo 可能な形で確定
                stroke = False
                if self.display.cury > 0:
                    self.display.cury -= 1
                else:
                    self.display.scrup()
                continue
            elif ch == 'h':
                self.commit_undo()   # 入力途中のニブルを破棄せず undo 可能な形で確定
                stroke = False
                if self.display.curx > 0:
                    self.display.curx -= 1
                else:
                    if self.display.fpos() != 0:
                        self.display.curx = BPL * 2 - 1
                        if self.display.cury > 0:
                            self.display.cury -= 1
                        else:
                            self.display.scrup()
                continue
            elif ch == 'l':
                self.commit_undo()   # 入力途中のニブルを破棄せず undo 可能な形で確定
                stroke = False
                self.display.inccurx()
                continue
            
            # 表示モード切替
            elif ch == chr(25):  # Ctrl+Y
                self.display.utf8 = not self.display.utf8
                self.term.clear()
                self.display.repaint(self.filemgr.filename)
                continue
            elif ch == chr(12):  # Ctrl+L
                self.term.clear()
                self.display.repaint(self.filemgr.filename)
                continue
            
            # ファイル操作 (Z: :wq! 相当、パーシャル対応、失敗でも終了)
            elif ch == 'Z':
                if g_partial.active:
                    success, msg = self.filemgr.writefile_partial(self.filemgr.filename)
                else:
                    success, msg = self.filemgr.writefile(self.filemgr.filename)
                self.memory.lastchange = False
                if not success:
                    self.stderr(msg)
                return True
            elif ch == 'q':
                if self.memory.lastchange:
                    self.stdmm("No write since last change. To overriding quit, use 'q!'.")
                    continue
                return False
            
            # マーク操作
            elif ch == 'M':
                self.disp_marks()
                continue
            elif ch == 'm':
                ch = Terminal.getch().lower()
                if 'a' <= ch <= 'z':
                    self.memory.mark[ord(ch) - ord('a')] = self.display.fpos()
                continue
            
            # 検索
            elif ch == '/':
                self.do_search()
                continue
            elif ch == "'":
                ch = Terminal.getch().lower()
                if 'a' <= ch <= 'z':
                    mark_pos = self.memory.mark[ord(ch) - ord('a')]
                    if mark_pos != MemoryBuffer.UNKNOWN:
                        self.display.jump(mark_pos)
                continue
            
            # ヤンク・ペースト
            elif ch == 'p':
                y = list(self.memory.yank)
                if y:
                    self.save_undo_state()
                    self.memory.ovwmem(self.display.fpos(), y)
                    self.commit_undo()
                    self.stdmm(f"{len(y)} bytes pasted.")
                    self.display.jump(self.display.fpos() + len(y))
                continue
            elif ch == 'P':
                y = list(self.memory.yank)
                if y:  # yankバッファが空でない場合のみハイライトをクリア
                    self.save_undo_state()
                    self.display.highlight_ranges = []
                    self.memory.insmem(self.display.fpos(), y)
                    self.commit_undo()
                    self.stdmm(f"{len(y)} bytes pasted (insert).")
                    self.display.jump(self.display.fpos() + len(y))
                continue
            
            # 編集モード
            if ch == 'i':
                self.display.insmod = not self.display.insmod
                stroke = False
            elif len(ch) == 1 and ch in string.hexdigits:
                addr = self.display.fpos()
                c = int("0x" + ch, 16)
                sh = 4 if not self.display.curx & 1 else 0
                mask = 0xf if not self.display.curx & 1 else 0xf0
                if self.display.insmod:
                    if not stroke and addr < len(self.memory.mem):
                        # 実際に挿入が行われるのでundo保存とハイライトをクリア
                        self.save_undo_state()
                        self.display.highlight_ranges = []
                        self.memory.insmem(addr, [c << sh])
                    else:
                        if not stroke:
                            self.save_undo_state()
                        self.memory.setmem(addr, self.memory.readmem(addr) & mask | c << sh)
                    stroke = (not stroke) if not self.display.curx & 1 else False
                    if not stroke:
                        self.commit_undo()  # 1バイト分の入力完了でコミット
                else:
                    if self.memory._diff_log is None:  # 記録中の差分が無ければ開始（移動でcurxが奇数のまま戻っても確実に再武装）
                        self.save_undo_state()
                    self.memory.setmem(addr, self.memory.readmem(addr) & mask | c << sh)
                    if (self.display.curx & 1) == 1:  # 下位ニブル完了でコミット
                        self.commit_undo()
                self.display.inccurx()
            elif ch == 'x':
                # 削除が成功した場合のみundo保存とハイライトをクリア
                self.save_undo_state()
                if self.memory.delmem(self.display.fpos(), self.display.fpos(), False, self.memory.yankmem):
                    self.commit_undo()
                    self.display.highlight_ranges = []
                else:
                    self.stderr("Invalid range.")
                    self.dec_undo()
            elif ch == ':':
                self.display.disp_curpos()
                # コマンド実行前のファイル長を保存
                before_len = len(self.memory.mem)
                f = self.commandln()
                # コマンド実行後にファイル長が変わった場合のみハイライトをクリア
                if len(self.memory.mem) != before_len:
                    self.display.highlight_ranges = []
                self.display.erase_curpos()
                if f == 1:
                    return True
                elif f == 0:
                    return False
    
    def do_search(self):
        """検索実行"""
        self.display.disp_curpos()
        self.term.locate(0, self.display.BOTTOMLN)
        self.term.color(7)
        # '/' は入力欄へ差し込まず、プロンプトとして表示して後から補う (bi.c と
        # 同じ)。pre_input_hook による差し込みは libedit 版 readline や
        # readline の無い環境では働かず、検索パターンの先頭が欠けていた。
        readline.set_pre_input_hook(None)
        s = '/' + self.history.getln("/", "search")
        self.searchsub(self.parser.comment(s))
        self.display.erase_curpos()
    
    def _expr_rejected(self):
        """直前の解析で {} 式が拒否されていればエラーを出して True を返す。
        (bi.c の editor_expr_rejected と同じ)"""
        if not self.parser.expr_error:
            return False
        self.parser.expr_error = False
        self.stderr("Invalid expression.")
        return True

    def searchsub(self, line):
        """検索サブルーチン"""
        if len(line) > 2 and line[0:2] == '//':
            self.parser.expr_error = False
            sm, idx = self.parser.get_hexs(line, 2)
            if self._expr_rejected():
                return
            self.searchhex(sm)
        elif len(line) > 1 and line[0] == '/':
            m, idx = self.parser.get_restr(line, 1)
            self.searchstr(m)
    
    def searchstr(self, s):
        """文字列検索 - 全てのマッチをハイライト"""
        if s != "":
            # '/' 検索は正規表現として扱う。不正な正規表現を「Not found」と
            # 取り違えないよう、ここでパターンを検証して明示的にエラー表示する。
            # 不正時は検索状態を変更せず、直前の有効なパターンを保持する。
            try:
                re.compile(s)
            except re.error as e:
                self.stderr(f"Invalid regular expression: {e}")
                return False
            self.search.regexp = True
            self.search.remem = s
            
            # 全てのマッチ箇所を検索
            matches = self.search.search_all(len(self.memory))
            
            if matches:
                # ハイライト範囲を設定
                self.display.highlight_ranges = matches
                # 最初のマッチ位置にジャンプ
                first_pos = matches[0][0]
                self.display.jump(first_pos)
                self.stdmm(f"Found {len(matches)} match(es)")
                return True
            else:
                self.display.highlight_ranges = []
                self.stderr("Not found")
        return False

    def searchhex(self, sm):
        """16進検索 - 全てのマッチをハイライト"""
        self.search.remem = ''
        self.search.regexp = False
        if sm:
            self.search.smem = sm
            
            # 全てのマッチ箇所を検索
            matches = self.search.search_all(len(self.memory))
            
            if matches:
                # ハイライト範囲を設定
                self.display.highlight_ranges = matches
                # 最初のマッチ位置にジャンプ
                first_pos = matches[0][0]
                self.display.jump(first_pos)
                self.stdmm(f"Found {len(matches)} match(es)")
                return True
            else:
                self.display.highlight_ranges = []
                self.stderr("Not found")
        return False

    def commandln(self):
        """コマンドライン入力"""
        self.term.locate(0, self.display.BOTTOMLN)
        self.term.color(7)
        readline.set_pre_input_hook(lambda: (readline.insert_text(''), readline.redisplay()))
        line = self.history.getln(':', "command").lstrip()
        return self.commandline(line)
    
    def _split_statements(self, line):
        r"""'::'区切りでステートメントに分割（'\::'はリテラルの'::'）"""
        parts = []
        current = []
        i = 0
        while i < len(line):
            if line[i] == '\\' and i + 2 < len(line) and line[i+1] == ':' and line[i+2] == ':':
                current.append('::')
                i += 3
            elif line[i] == ':' and i + 1 < len(line) and line[i+1] == ':':
                parts.append(''.join(current).strip())
                current = []
                i += 2
            else:
                current.append(line[i])
                i += 1
        parts.append(''.join(current).strip())
        return parts

    def commandline(self, line):
        """コマンド実行（'::'区切りマルチステートメント対応）。

        シェルの'&&'と同様に、あるステートメントがstderr()経由の
        エラーを起こした場合、以降のステートメントの実行を打ち切る。
        error_occurredはセッション全体を通した「一度でもエラーが
        発生したか」を示すsticky flag(非対話実行の終了コード判定用)
        なので、直接は使わずステートメントごとに退避/リセット/合成
        することで「このステートメントがエラーを起こしたか」だけを
        取り出す。
        """
        try:
            stmts = self._split_statements(line)
            result = -1
            for stmt in stmts:
                _err_before = self.error_occurred
                self.error_occurred = False
                result = self.commandline_(stmt)
                _stmt_failed = self.error_occurred
                self.error_occurred = _err_before or _stmt_failed
                if result == 0:
                    return 0
                if _stmt_failed:
                    break
            return result
        except MemoryError:
            self.stderr("Memory overflow.")
            return -1
    
    def commandline_(self, line):
        """コマンド処理メイン"""
        # self.cp はグローバル cp を直接指すプロパティなので同期不要
        self.cp = self.display.fpos()
        self.parser.expr_error = False
        if line.startswith('@'):
            # '@'コマンド(Python exec)行はコメント除去をしない。
            # 文字列リテラル内の '#' がコメントと誤認識されるのを防ぐため。
            pass
        else:
            line = self.parser.comment(line)
        if line == '':
            return -1
        
        # エンディアン切り替え
        if line[0] == '_':
            if line == '_big':
                self.endian = 'big'
                self.stdmm("Switched to big endian.")
            elif line == '_little':
                self.endian = 'little'
                self.stdmm("Switched to little endian.")
            else:
                self.stderr("Unknown command. Use '_big' or '_little'.")
            return -1

        # 型付き数値表示 (?s/?i/?l/?q/?f/?d/?Q/?us/?ui/?ul) — 範囲なし版はここから parse_range_command へ
        if line[0] == '?' and len(line) >= 2 and (
                line[1] in 'silqfdQ' or line[1:] in ('us', 'ui', 'ul')):
            return self.parse_range_command(line)

        # 終了コマンド
        if line == 'q':
            if self.memory.lastchange:
                self.stderr("No write since last change. To overriding quit, use 'q!'.")
                return -1
            return 0
        elif line == 'q!':
            self.quit_discard = True
            return 0
        elif line == 'wq' or line == 'wq!':
            if g_partial.active:
                success, msg = self.filemgr.writefile_partial(self.filemgr.filename)
            else:
                success, msg = self.filemgr.writefile(self.filemgr.filename)
            if success:
                self.memory.lastchange = False
                self.stdmm("File written and quit.")
                return 0
            else:
                self.stderr(msg)
                return -1
        
        # Undo/Redo
        elif line == 'u' or line == 'undo':
            self.undo()
            return -1
        elif line == 'U' or line == 'redo':
            self.redo()
            return -1

        # ファイル書き込み
        elif line[0] == 'w':
            # :wp [file] — 明示的パーシャルライト
            if len(line) >= 2 and line[1] == 'p':
                fname = line[2:].lstrip() or self.filemgr.filename
                success, msg = self.filemgr.writefile_partial(fname)
                if success:
                    self.memory.lastchange = False
                    self.stdmm(msg)
                else:
                    self.stderr(msg)
                return -1
            # :w / :w filename
            fname_specified = len(line) >= 2 and line[1:].lstrip() != ''
            if fname_specified:
                success, msg = self.filemgr.writefile(line[1:].lstrip())
            elif g_partial.active:
                success, msg = self.filemgr.writefile_partial(self.filemgr.filename)
                if success:
                    self.memory.lastchange = False
            else:
                success, msg = self.filemgr.writefile(self.filemgr.filename)
                if success:
                    self.memory.lastchange = False
            if msg:
                if success:
                    self.stdmm(msg)
                else:
                    self.stderr(msg)
            return -1
        
        # ファイル読み込み
        elif line[0] == 'r' and len(line)>=2 and line[1]=='p':
            # :rp — 起動時コマンドラインで指定した範囲を再ロード
            success, msg = self.filemgr.readfile_partial(
                self.filemgr.filename,
                g_partial.init_offset,
                g_partial.init_length)
            if success:
                self.display.jump(0)
                self.display.highlight_ranges = []
                self.stdmm(msg)
            else:
                self.stderr(msg)
            return -1
        elif line[0] == 'r' and len(line)<2:
            if g_partial.active:
                success, msg = self.filemgr.readfile_partial(
                    self.filemgr.filename,
                    g_partial.offset, g_partial.length)
            else:
                success, msg = self.filemgr.readfile(self.filemgr.filename)
            if success:
                self.display.jump(0)
                self.display.highlight_ranges = []
                self.stdmm(msg if msg else "Original file read.")
            else:
                self.stderr(msg)
            return -1
        
        # スクリプト実行
        elif line[0] == 'T' or line[0] == 't':
            if len(line) >= 2:
                s = line[1:].lstrip()
                self.stack.append(self.scriptingflag)
                self.stack.append(self.verbose)
                self.verbose = True if line[0] == 'T' else False
                print("")
                self.scripting(s)
                self.quit_discard = False   # スクリプト内の q! は外へ波及させない
                # [破綻点修正] verbose時に無条件で Terminal.getch()(キー
                # 入力待ち)と画面クリアを行っていたため、-s/-c(非対話)
                # 実行中にネストした T(verboseなスクリプト呼び出し)が
                # あると、端末が無い/標準入力がリダイレクトされている
                # 状況でキー入力を待とうとして ioctl エラーとなり
                # 異常終了していた(実機確認: `-s outer.bis` から
                # `T inner.bis` を呼ぶと `[Errno 25] Inappropriate
                # ioctl for device` で異常終了。C版はこの待機処理自体が
                # 無いため問題なく完走する)。self.scriptingflag は
                # scripting() 自体では変更されないため、この時点では
                # T/t 呼び出し前の(外側の)値のままであり、対話モード
                # 由来かどうかの判定に使える。対話モード(scriptingflag
                # が False)のときだけ待機・画面クリアを行うよう修正する。
                if self.verbose and not self.scriptingflag:
                    self.stdmm("[ Hit any key ]")
                    Terminal.getch()
                self.verbose = self.stack.pop()
                self.scriptingflag = self.stack.pop()
                if not self.scriptingflag:
                    self.term.clear()
                return -1
            else:
                self.stderr("Specify script file name.")
                return -1
        
        # 検索
        elif line[0] == 'n':
            if not self.search.regexp and not self.search.smem:
                self.stderr("No data to search.")
                return -1
            pos = self.search.searchnext(self.display.fpos() + 1, len(self.memory))
            if pos is not None:
                if not self.display.highlight_ranges:
                    matches = self.search.search_all(len(self.memory))
                    if matches:
                        self.display.highlight_ranges = matches
                self.display.jump(pos)
            else:
                self.stderr("Not found.")
            return -1
        elif line[0] == 'N':
            if not self.search.regexp and not self.search.smem:
                self.stderr("No data to search.")
                return -1
            pos = self.search.searchlast(self.display.fpos() - 1, len(self.memory))
            if pos is not None:
                if not self.display.highlight_ranges:
                    matches = self.search.search_all(len(self.memory))
                    if matches:
                        self.display.highlight_ranges = matches
                self.display.jump(pos)
            else:
                self.stderr("Not found.")
            return -1
        
        # 特殊コマンド
        elif line[0] == '@':
            self.call_exec(line)
            self.display.jump(cp)
            return -1
        elif line[0] == '!':
            if len(line) >= 2:
                self.invoke_shell(line[1:])
            else:
                self.stderr("No shell command specified.")
            return -1
        elif line[0] == '?':
            if len(line) >= 2:
                v, _ = self.parser.expression(line[1:], 0)
                if v == Parser.UNKNOWN:
                    self.stderr("Invalid expression.")
                else:
                    self.printvalue(line[1:])
            else:
                self.stderr("Invalid expression.")
            return -1
        elif line[0] == '/':
            self.searchsub(line)
            return -1
        
        # アドレス範囲コマンドのパース
        return self.parse_range_command(line)
    
    def parse_range_command(self, line):
        """範囲指定コマンドのパース"""
        idx = self.parser.skipspc(line, 0)
        
        x, idx = self.parser.expression(line, idx)
        xf = False
        xf2 = False
        if x == Parser.UNKNOWN:
            x = self.display.fpos()
        else:
            xf = True
        x2 = x

        idx = self.parser.skipspc(line, idx)
        if not xf and idx < len(line) and line[idx] == '*':
            # 先頭アドレス省略 + '*length' 形式:
            # カレント位置 '.' から '.+length-1' を範囲とする (comma 不要)。
            # x はカレント位置という明示的な範囲始点として確定するので、
            # xf も true にする ('.,*length' と書いたのと同じ扱いにし、
            # xf を参照する h コマンド等の start 判定を効かせる)。
            # display.fpos() はバッファ相対値を返す (明示 '.' は
            # parser.to_abs() 経由でファイル絶対値へ変換されてから xf=True
            # になる) ため、ここでも同じ変換を通してから xf を立てないと、
            # パーシャル編集中の絶対値チェック/差し引きが二重にずれる。
            idx = self.parser.skipspc(line, idx + 1)
            t, idx = self.parser.expression(line, idx)
            if t == Parser.UNKNOWN:
                t = 1
            x = self.parser.to_abs(x)
            x2 = x + t - 1
            xf = True
            xf2 = True
        elif idx < len(line) and line[idx] == ',':
            idx = self.parser.skipspc(line, idx + 1)
            if idx < len(line) and line[idx] == '*':
                idx = self.parser.skipspc(line, idx + 1)
                t, idx = self.parser.expression(line, idx)
                if t == Parser.UNKNOWN:
                    t = 1
                x2 = x + t - 1
                xf2 = True
            else:
                t, idx = self.parser.expression(line, idx)
                if t == Parser.UNKNOWN:
                    x2 = x
                else:
                    x2 = t
                    xf2 = True
        else:
            x2 = x

        # {} 式が拒否されたら、省略扱いにせずここで止める
        if self._expr_rejected():
            return -1

        if x2 < x:
            x2 = x
        
        idx = self.parser.skipspc(line, idx)

        # パーシャル編集中: ユーザー入力アドレスはファイル絶対値
        # → バッファ相対インデックス (addr - g_partial.offset) に変換
        # ただし rp コマンドは絶対アドレスをそのまま使うので変換しない
        #
        # 以前は max(0, addr - g_partial.offset) でクランプしていたため、
        # 窓の外を指すアドレスが黙って窓の先頭 1 バイトへ潰れていた。
        # 例: -o 100 -l 10 で読んだ状態の '0,f i aa' が 0x100 の 1 バイト
        # だけを書き換え、16 バイト埋めたつもりの利用者に何も知らせずに
        # 済ませてしまう。窓外は "Invalid range." として拒否する。
        # 末尾への追記を妨げないよう、上限は offset+len(mem) までを許す。
        next_cmd = line[idx:idx+2] if idx + 1 < len(line) else line[idx:idx+1]
        if g_partial.active and g_partial.offset > 0 and next_cmd != 'rp':
            lo = g_partial.offset
            hi = g_partial.offset + len(self.memory.mem)
            if (xf and not (lo <= x <= hi)) or (xf2 and not (lo <= x2 <= hi)):
                self.stderr("Invalid range.")
                return -1
            if xf:
                x  = x  - g_partial.offset
            if xf2:
                x2 = x2 - g_partial.offset
            elif xf:           # x2 = x と連動していたケース
                x2 = x

        if idx == len(line):
            self.display.jump(x)
            return -1
        
        # 各種コマンドの処理
        return self.execute_command(line, idx, x, x2, xf, xf2)
    
    def cmd_typed_display(self, x, x2, xf, xf2, type_char):
        """型付き数値表示コマンド (?s/?i/?l/?q/?f/?d/?Q)"""
        import struct, ctypes

        size_map = {'s': 2, 'i': 4, 'l': 8, 'q': 16, 'f': 4, 'd': 8, 'Q': 16,
                    'us': 2, 'ui': 4, 'ul': 8}
        label_map = {'s': 'int16', 'i': 'int32', 'l': 'int64', 'q': 'int128',
                     'f': 'float32', 'd': 'float64', 'Q': 'float128',
                     'us': 'uint16', 'ui': 'uint32', 'ul': 'uint64'}
        size = size_map[type_char]
        be = (self.endian == 'big')
        endian_ch = '>' if be else '<'
        mem_len = len(self.memory.mem)

        start = int(x)
        end   = int(x2) if xf2 else start

        lines_out = []
        pos = start
        while pos <= end:
            if len(self.memory.mem)>=pos+size:
                raw = bytes([self.memory.readmem(pos + i) for i in range(size)])
                try:
                    if type_char == 's':
                        val = struct.unpack(endian_ch + 'h', raw)[0]
                        s = str(val)
                    elif type_char == 'i':
                        val = struct.unpack(endian_ch + 'i', raw)[0]
                        s = str(val)
                    elif type_char == 'l':
                        val = struct.unpack(endian_ch + 'q', raw)[0]
                        s = str(val)
                    elif type_char == 'q':
                        val = int.from_bytes(raw, 'big' if be else 'little', signed=True)
                        s = str(val)
                    elif type_char == 'f':
                        val = struct.unpack(endian_ch + 'f', raw)[0]
                        s = _fmt_float32(val)
                    elif type_char == 'd':
                        val = struct.unpack(endian_ch + 'd', raw)[0]
                        s = _fmt_float64(val)
                    elif type_char == 'Q':
                        # 128-bit float: ctypes long double (platform dependent)
                        if be:
                            raw = raw[::-1]
                        buf = (ctypes.c_ubyte * 16)(*raw)
                        ld = ctypes.cast(buf, ctypes.POINTER(ctypes.c_longdouble)).contents.value
                        s = repr(ld)
                    elif type_char == 'us':
                        val = struct.unpack(endian_ch + 'H', raw)[0]
                        s = str(val)
                    elif type_char == 'ui':
                        val = struct.unpack(endian_ch + 'I', raw)[0]
                        s = str(val)
                    elif type_char == 'ul':
                        val = struct.unpack(endian_ch + 'Q', raw)[0]
                        s = str(val)
                except Exception as e:
                    s = f'(error: {e})'
            else:
                s='~~~~~~~~'
            lines_out.append(f"{pos:08X}: ({label_map[type_char]}) {s}")
            pos += size
            if pos > end and end != start:
                break

        output = '\n'.join(lines_out)

        if self.scriptingflag:
            if self.verbose or self.cmdmode:
                print(output)
        else:
            self.display.clrmm()
            self.term.color(6)
            self.term.locate(0, self.display.BOTTOMLN)
            # 複数行は1行にまとめて表示、長ければスクロール
            if len(lines_out) == 1:
                print(lines_out[0], end='', flush=True)
            else:
                self.term.locate(0,self.display.BOTTOMLN+1)
                # 複数: 画面下に表示してキー待ち
                print("", flush=True)
                for ln in lines_out:
                    print(ln)
                self.term.color(4)
                print("[ Hit any key ]", end='', flush=True)
                Terminal.getch()
                self.term.clear()
                return -1
            Terminal.getch()
            self.term.locate(0, self.display.BOTTOMLN)
            self.term.clrline()
        return -1

    def cmd_hexdump(self, x, x2, xf, xf2):
        """16進ダンプ表示コマンド: [start],[end] h

        範囲 [x..x2] を BPL バイト/行 (-8 指定時は 8) で
        「アドレス + 16進 + ASCII」表示する。
        行頭は BPL バイト境界に丸めて桁を揃える。
        - 対話モード      : 画面はクリアせず、最下行からシアンで表示してキー入力で復帰。
        - スクリプト/-c   : -v または -c 実行時に標準出力へプレーン出力（-s 非verboseでは無出力）。
        表示アドレスはファイル絶対値 (バッファ index + g_partial.offset)。
        範囲省略時 (xf2 無し) は 1 バイトのみ対象。
        """
        # スクリプト(-s)モードで非verbose時は無出力。-c コマンド実行時は出力する。
        if self.scriptingflag and not self.verbose and not self.cmdmode:
            return
        update_bpl()
        mem_len = len(self.memory.mem)
        start = int(x) if xf else 0
        end = int(x2) if xf2 else (mem_len - 1 if mem_len > 0 else 0)
        if end < start:
            start, end = end, start

        # 行はリストに溜めず逐次生成する。
        # `<addr> h` は end を省略すると end=EOF になり、addr が EOF より
        # 大きいと直後の start/end スワップで [EOF..addr] という巨大範囲に
        # 反転する。以前はここで全行を lines_out に溜めていたため
        # `%10000000000 h` のような指定でメモリを食い潰し、OS に
        # kill された(bi.c は 1 行ずつ printf するので落ちない)。
        # ジェネレータにして bi.c と同じ逐次出力に揃える。
        def _rows():
            row = start - (start % BPL)         # BPL バイト境界へ丸める
            while row <= end:
                file_addr = (row + g_partial.offset) & 0xffffffffffff
                hexs = []
                ascs = []
                for i in range(BPL):
                    cur = row + i
                    if cur < start or cur > end:
                        hexs.append("  ")       # 指定範囲外の余白
                    elif cur >= mem_len:
                        hexs.append("~~")       # バッファ外
                    else:
                        b = self.memory.mem[cur] & 0xff
                        hexs.append(f"{b:02X}")
                i = 0
                while i < BPL:
                    cur = row + i
                    if cur < start or cur > end:
                        ascs.append(' ')
                        i += 1
                        continue
                    if cur >= mem_len:
                        ascs.append('~')
                        i += 1
                        continue
                    b = self.memory.mem[cur] & 0xff
                    if 0xc0 <= b <= 0xf7:
                        if   b <= 0xdf: nbytes = 2
                        elif b <= 0xef: nbytes = 3
                        else:           nbytes = 4
                        if cur + nbytes - 1 <= end and cur + nbytes <= mem_len:
                            raw = bytes([self.memory.mem[cur + k] & 0xff for k in range(nbytes)])
                            try:
                                ch = raw.decode('utf-8')
                                pad = '  ' if nbytes == 4 else ' '
                                ascs.append(ch + pad)
                                i += nbytes
                                continue
                            except Exception:
                                pass
                    ascs.append(chr(b) if 0x20 <= b <= 0x7e else '.')
                    i += 1
                hexstr = ' '.join(hexs) 
                yield f"{file_addr:012X} {hexstr} {''.join(ascs)}"
                row += BPL

        dump_hdr = ("             " + "".join(f"+{i:X} " for i in range(BPL))
                    + "".join(f"{i:X}" for i in range(BPL)))

        if self.scriptingflag:
            print(dump_hdr)
            for ln in _rows():
                print(ln)
            return

        # 対話モード: 画面はクリアせず、最下行からシアンで表示してキー待ち
        self.term.locate(0, self.display.BOTTOMLN + 1)
        self.term.color(4)          # シアン (coltab[5]=96)
        print(dump_hdr)
        self.term.color(5)          # シアン (coltab[5]=96)
        for ln in _rows():
            print(ln)
        self.term.color(4)
        print("[ hit a key ]", end='', flush=True)
        Terminal.getch()
        self.term.clear()
        self.term.resetcolor()
        self.display.repaint(self.filemgr.filename)

    def execute_command(self, line, idx, x, x2, xf, xf2):
        """個別コマンドの実行"""
        # 型付き数値表示 (?s/?i/?l/?q/?f/?d/?Q/?us/?ui/?ul)
        if idx < len(line) and line[idx] == '?':
            rest = line[idx + 1:]
            if rest in ('s', 'i', 'l', 'q', 'f', 'd', 'Q', 'us', 'ui', 'ul'):
                return self.cmd_typed_display(x, x2, xf, xf2, rest)

        # 16進ダンプ: [start],[end] h
        if idx < len(line) and line[idx] == 'h':
            self.cmd_hexdump(x, x2, xf, xf2)
            return -1

        # yank
        if idx < len(line) and line[idx] == 'y':
            idx += 1
            if not xf and not xf2:
                m, idx = self.parser.get_str_or_hexs(line, idx)
                if self._expr_rejected():
                    return -1
                self.memory.yank = list(m)
            else:
                cnt = self.memory.yankmem(x, x2)
            
            self.stdmm(f"{len(self.memory.yank)} bytes yanked.")
            return -1
     # ========================================================================
     # [start],[end] w <file>   --- 指定範囲のエリアを別ファイルに書き出す
     # ========================================================================
        if idx < len(line) and line[idx] == 'w':
            idx += 1
            fn = line[idx:].lstrip()          # ファイル名（スペースも含む）
            if not fn:
                self.stderr("Filename required for range write (ex: 100,1ff w dump.bin)")
                return -1

            # 範囲チェック
            if not xf or not xf2 or x > x2:
                self.stderr("Invalid range.")
                return -1
            if x >= len(self.memory.mem):
                self.stderr("Range start is beyond end of buffer.")
                return -1
            if x2 >= len(self.memory.mem):
                x2 = len(self.memory.mem) - 1

            # 書き出し（FileManager.wrtfile をそのまま利用）
            success, msg = self.filemgr.wrtfile(x, x2, fn)
            if success:
                self.stdmm(f"{x2 - x + 1} bytes written to '{fn}'")
            else:
                self.stderr(msg or "Write error.")
            return -1
        
        # paste
        if idx < len(line) and line[idx] == 'p':
            y = list(self.memory.yank)
            if y:
                self.save_undo_state()
                self.memory.ovwmem(x, y)
                self.commit_undo()
                self.stdmm(f"{len(y)} bytes pasted.")
                self.display.jump(x + len(y))
            else:
                self.stderr("Yank buffer empty.")
            return -1
        
        if idx < len(line) and line[idx] == 'P':
            y = list(self.memory.yank)
            if y:
                self.save_undo_state()
                self.memory.insmem(x, y)
                self.commit_undo()
                self.stdmm(f"{len(y)} bytes pasted (insert).")
                self.display.jump(x + len(y))
            else:
                self.stderr("Yank buffer empty.")
            return -1
        
        # mark
        if idx + 1 < len(line) and line[idx] == 'm':
            if 'a' <= line[idx + 1] <= 'z':
                self.memory.mark[ord(line[idx + 1]) - ord('a')] = x
            else:
                self.stderr("Invalid mark character (use 'ma' to 'mz').")
            return -1
        
        # partial read with new offset: [offset] rp  /  [offset,end] rp
        # x, x2 は絶対アドレスのまま（parse_range_command での変換をスキップ済み）
        if idx + 1 < len(line) and line[idx] == 'r' and line[idx + 1] == 'p':
            abs_off  = x if xf else g_partial.init_offset
            load_len = (x2 - abs_off + 1) if xf2 else g_partial.init_length
            success, msg = self.filemgr.readfile_partial(
                self.filemgr.filename, abs_off, load_len)
            if success:
                g_partial.init_offset = abs_off
                g_partial.init_length = load_len
                self.display.jump(0)
                self.display.highlight_ranges = []
                self.stdmm(msg)
            else:
                self.stderr(msg)
            return -1

        # read file — ファイル名省略時はカレントファイルを使う
        if idx < len(line) and (line[idx] == 'r' or line[idx] == 'R'):
            ch = line[idx]
            idx += 1
            fn = line[idx:].lstrip() if idx < len(line) else ''
            if fn == '':
                fn = self.filemgr.filename  # 省略時はカレントファイル
            data = []
            read_error = False
            try:
                with open(fn, "rb") as f:
                    data = bytearray(f.read())
            except OSError as e:
                self.stderr(f"File read error: {e.strerror or e}.")
                read_error = True
            if data:
                self.save_undo_state()
                if ch == 'r':
                    self.memory.ovwmem(x, data)
                elif ch == 'R':
                    self.memory.insmem(x, data)
                self.commit_undo()
                self.display.jump(x + len(data))
            elif not read_error:
                self.stderr("File specified is empty.")
            return -1
        
        if idx < len(line):
            ch = line[idx]
        else:
            ch = ''
        
        # delete
        if ch == 'd':
            self.save_undo_state()
            if self.memory.delmem(x, x2, True, self.memory.yankmem):
                self.commit_undo()
                self.stdmm(f"{x2 - x + 1} bytes deleted.")
                self.display.jump(x)
            else:
                self.dec_undo()
                self.stderr("Invalid range.")
            return -1

        # substitute
        elif ch == 's':
            self.scommand(x, x2, xf, xf2, line, idx + 1)
            return -1
        
        # not
        if idx < len(line) and line[idx] == '~':
            if not self._check_op_range(x, x2):
                return -1
            self.save_undo_state()
            self.openot(x, x2)
            self.commit_undo()
            self.display.jump(x2 + 1)
            return -1
        
        # その他の複雑なコマンド
        if idx < len(line) and line[idx] in "IivCc&|^<>f":
            return self.execute_complex_command(line, idx, x, x2, xf, xf2)
        
        self.stderr("Unrecognized command.")
        return -1
    
    def execute_complex_command(self, line, idx, x, x2, xf, xf2):
        """複雑なコマンドの実行（シフト、ビット演算など）"""
        ch = line[idx]
        idx += 1
        
        # シフト・ローテート
        if ch in '<>':
            multibyte = False
            if idx < len(line) and line[idx] == ch:
                idx += 1
                multibyte = True
            
            times, idx = self.parser.expression(line, idx)
            if times == Parser.UNKNOWN:
                times = 1
            
            if idx < len(line) and line[idx] == ',':
                bit, idx = self.parser.expression(line, idx + 1)
            else:
                bit = Parser.UNKNOWN

            if self._expr_rejected():
                return -1
            if not self._check_op_range(x, x2):
                return -1
            # 破綻点修正: times(繰り返し回数)に上限が無く、Pythonレベルの
            # ループで1回ごとにsetmem()/readmem()を呼ぶ実装のため、現実的な
            # 大きさの値でも極端に遅くなっていた(例: 2バイト範囲でも
            # times=100000で3秒以上)。compareコマンドのFCMP_MAXNと同様の
            # 上限を設ける。
            if times > self.MAX_SHIFT_TIMES:
                self.stderr(f"Repeat count too large (max {self.MAX_SHIFT_TIMES}).")
                return -1

            self.save_undo_state()
            self.shift_rotate(x, x2, times, bit, multibyte, ch)
            self.commit_undo()
            return -1
        
        # insert/Insert
        if ch == 'i' or ch == 'I':
            idx = self.parser.skipspc(line, idx)
            if line[idx:idx+2] == '//':
                # 明示的な16進データ指定: i//xx yy zz / I//xx yy zz
                # （素の "i xx yy zz" と同じく16進列を読むが、文字列形式
                #  "i/text" と書式を揃えて明示できるようにする）
                m, idx = self.parser.get_hexs(line, idx + 2)
            elif idx < len(line) and line[idx] == '/':
                m, idx = self.parser.get_str(line, idx + 1)
            else:
                m, idx = self.parser.get_hexs(line, idx)
            if self._expr_rejected():
                return -1

            if idx < len(line) and line[idx] == '*':
                idx += 1
                v = 0
                while idx < len(line) and line[idx] in '0123456789':
                    v = 10 * v + int(line[idx])
                    idx += 1
                length = v
                is_repeat = True
            else:
                length = 1
                is_repeat = False

            # fill mode for 'i' with range
            # 範囲(x,x2)と repeat(*n)が両方指定された場合 (例: "0,f i 55 *2")
            # は範囲を優先し、*n は読み捨てる。範囲全体をデータで埋める。
            # bi.c も同じ規則にしてある。
            if ch == 'i' and xf2:
                if len(m):
                    if (x2 - x + 1) > self.MAX_FILL_SIZE:
                        self.stderr(f"Fill size too large (max {self.MAX_FILL_SIZE} bytes).")
                        return -1
                    data = m * ((x2 - x + 1) // len(m)) + m[0:((x2 - x + 1) % len(m))]
                    self.save_undo_state()
                    self.memory.ovwmem(x, data)
                    self.commit_undo()
                    self.stdmm(f"{len(data)} bytes filled.")
                    self.display.jump(x + len(data))
                else:
                    self.stderr("No data specified.")
                return -1

            if ch == 'I' and xf2:
                if len(m):
                    if (x2 - x + 1) > self.MAX_FILL_SIZE:
                        self.stderr(f"Fill size too large (max {self.MAX_FILL_SIZE} bytes).")
                        return -1
                    data = m * ((x2 - x + 1) // len(m)) + m[0:((x2 - x + 1) % len(m))]
                    self.save_undo_state()
                    self.memory.insmem(x, data)
                    self.commit_undo()
                    self.stdmm(f"{len(data)} bytes inserted.")
                    self.display.jump(x + len(data))
                else:
                    self.stderr("No data specified.")
                return -1

            if length == Parser.UNKNOWN:
                self.stderr("Invalid repeat count after '*'.")
                return -1
            if length * max(1, len(m)) > self.MAX_FILL_SIZE:
                self.stderr(f"Repeat count too large (max {self.MAX_FILL_SIZE} bytes total).")
                return -1
            data = m * length
            if data:
                self.save_undo_state()
                if ch == 'i':
                    self.memory.ovwmem(x, data)
                    self.commit_undo()
                    self.stdmm(f"{len(data)} bytes overwritten.")
                else:
                    self.memory.insmem(x, data)
                    self.commit_undo()
                    self.stdmm(f"{len(data)} bytes inserted.")
                self.display.jump(x + len(data))
            else:
                self.stderr("No data specified.")
            return -1
        
        # 残りのコマンドは第3引数が必要
        x3, idx = self.parser.expression(line, idx)
        if self._expr_rejected():
            return -1
        if x3 == Parser.UNKNOWN:
            self.stderr("Invalid parameter.")
            return -1
        
        # copy/Copy
        if ch == 'c':
            # 破綻点修正: redmem()は範囲をそのままrange(x,x2+1)でループするため、
            # x2がバッファ末尾を大きく超える値だとハングし、しかも範囲外は
            # 0埋めして要求範囲と同じ長さを返す仕様のため、抜けたとしても
            # コピー先に巨大な0埋めデータを書き込みバッファが肥大化する。
            # d(削除)と同様、範囲がバッファ内に収まらない場合は拒否する。
            if not self._check_op_range(x, x2):
                return -1
            # パーシャル編集中: x3 もバッファ相対に変換(窓外は拒否)
            x3 = self._partial_rel(x3)
            if x3 is None:
                return -1
            self.save_undo_state()
            self.memory.yankmem(x, x2)
            m = self.memory.redmem(x, x2)
            self.memory.ovwmem(x3, m)
            self.commit_undo()
            self.stdmm(f"{x2 - x + 1} bytes copied.")
            self.display.jump(x3 + (x2 - x + 1))
            return -1
        elif ch == 'C':
            # 破綻点修正: 'c' と同じ理由(redmem()の範囲チェック)。
            if not self._check_op_range(x, x2):
                return -1
            # パーシャル編集中: x3 もバッファ相対に変換(窓外は拒否)
            x3 = self._partial_rel(x3)
            if x3 is None:
                return -1
            self.save_undo_state()
            m = self.memory.redmem(x, x2)
            self.memory.yankmem(x, x2)
            self.memory.insmem(x3, m)
            self.commit_undo()
            self.stdmm(f"{x2 - x + 1} bytes inserted.")
            self.display.jump(x3 + len(m))
            return -1
        
        # move
        elif ch == 'v':
            # 破綻点修正: bi.c 側と同じ理由。start が範囲内でも end だけ極端に
            # 大きいと movmem() 内の redmem(start, end) が end-start+1 バイトの
            # bytearray を確保しようとしてハング/MemoryError になる
            # (例: "1,99999999999999 v 0")。end が EOF を跨ぐこと自体は
            # 意図した仕様(zero-pad)なので _check_op_range は使わず、i/I と
            # 同じ MAX_FILL_SIZE による範囲長の上限チェックだけを行う。
            if x2 >= x and (x2 - x + 1) > self.MAX_FILL_SIZE:
                self.stderr(f"Fill size too large (max {self.MAX_FILL_SIZE} bytes).")
                return -1
            # パーシャル編集中: x3 もバッファ相対に変換(窓外は拒否)
            x3 = self._partial_rel(x3)
            if x3 is None:
                return -1
            self.save_undo_state()
            xp = self.movmem(x, x2, x3)
            self.commit_undo()
            self.display.jump(xp)
            return -1
        
        # ビット演算
        elif ch == '&':
            if not self._check_op_range(x, x2):
                return -1
            self.save_undo_state()
            self.opeand(x, x2, x3)
            self.commit_undo()
            self.display.jump(x2 + 1)
            return -1
        elif ch == '|':
            if not self._check_op_range(x, x2):
                return -1
            self.save_undo_state()
            self.opeor(x, x2, x3)
            self.commit_undo()
            self.display.jump(x2 + 1)
            return -1
        elif ch == '^':
            if not self._check_op_range(x, x2):
                return -1
            self.save_undo_state()
            self.opexor(x, x2, x3)
            self.commit_undo()
            self.display.jump(x2 + 1)
            return -1

        # ====================================================================
        # [start],[end] f [start2]  — 2領域バイト比較（バンド幅±10 の LCS diff）
        # Region1: mem[start..end]
        # Region2: mem[start2 .. start2+(end-start)] (同長)
        # 表示: 8バイト/行、一致=白、差異=赤
        # ====================================================================
        elif ch == 'f':
            if not xf or not xf2 or x > x2:
                self.stderr("Invalid range. Usage: start,end f start2")
                return -1
            if self.scriptingflag and not self.verbose and not self.cmdmode:
                return -1
            # パーシャル編集中: x3(region2開始)もバッファ相対へ変換する。
            # x/x2 は parse_range_command で変換済みだが x3 は未変換のため、
            # c/C/v と同じくここで offset を引く（未対応だと region2 が
            # バッファ外を読み、表示アドレスもズレる不具合の修正）。
            x3 = self._partial_rel(x3)
            if x3 is None:
                return -1
            update_bpl()
            FCMP_SPAN = 10
            FCMP_MAXN = 8192

            n1 = int(x2 - x + 1)
            if n1 > FCMP_MAXN:
                n1 = FCMP_MAXN
                self.stdmm("  Note: comparison truncated to 8192 bytes.")

            n2 = n1

            # 範囲外バイト用に安全なバッファを確保（OOB は 0 で埋める）
            mem_size = len(self.memory.mem)
            s1 = [self.memory.mem[int(x) + i] if int(x) + i < mem_size else 0 for i in range(n1)]
            s2 = [self.memory.mem[int(x3) + i] if int(x3) + i < mem_size else 0 for i in range(n2)]

            span = FCMP_SPAN
            bw   = 2 * span + 1  # バンド幅

            # dp[i*bw + d], dir[i*bw + d]
            dp  = [0] * ((n1 + 1) * bw)
            dirb = [0] * ((n1 + 1) * bw)  # 1=上 2=左 3=斜め一致 4=斜め不一致

            # 境界初期化
            for jj in range(1, min(span, n2) + 1):
                dirb[0 * bw + jj + span] = 2
            for ii in range(1, min(span, n1) + 1):
                dirb[ii * bw + span - ii] = 1

            # DP 充填
            for ii in range(1, n1 + 1):
                jlo = max(1, ii - span)
                jhi = min(n2, ii + span)
                for jj in range(jlo, jhi + 1):
                    d   = jj - ii + span
                    cur = ii * bw + d
                    best = -1
                    bdir = 0

                    # 斜め (ii-1, jj-1)
                    if ii >= 1 and jj >= 1:
                        dd = jj - 1 - (ii - 1) + span
                        if 0 <= dd < bw:
                            prev = dp[(ii - 1) * bw + dd]
                            if s1[ii - 1] == s2[jj - 1]:
                                v = prev + 1
                                if v > best:
                                    best = v; bdir = 3
                            else:
                                if prev > best:
                                    best = prev; bdir = 4

                    # 上 (ii-1, jj)
                    dd = d + 1
                    if 0 <= dd < bw:
                        v = dp[(ii - 1) * bw + dd]
                        if v > best:
                            best = v; bdir = 1

                    # 左 (ii, jj-1)
                    if jj >= 1:
                        dd = d - 1
                        if 0 <= dd < bw:
                            v = dp[ii * bw + dd]
                            if v > best:
                                best = v; bdir = 2

                    if best < 0:
                        best = 0
                    dp[cur]   = best
                    dirb[cur] = bdir

            # トレースバック
            align_a = []
            align_b = []
            ci, cj = n1, n2
            while ci > 0 or cj > 0:
                in_band = (abs(ci - cj) <= span)
                if not in_band or ci == 0:
                    # バンド外または s1 使い切り → s2 を消費
                    if cj > 0:
                        align_a.append(-1)
                        align_b.append(s2[cj - 1])
                        cj -= 1
                    else:
                        # s2 も使い切り → s1 を消費（残りを削除扱い）
                        align_a.append(s1[ci - 1])
                        align_b.append(-1)
                        ci -= 1
                elif cj == 0:
                    align_a.append(s1[ci - 1])
                    align_b.append(-1)
                    ci -= 1
                else:
                    d  = cj - ci + span
                    dv = dirb[ci * bw + d]
                    if dv == 3 or dv == 4:  # 斜め
                        align_a.append(s1[ci - 1])
                        align_b.append(s2[cj - 1])
                        ci -= 1; cj -= 1
                    elif dv == 1:           # 上: s1 削除
                        align_a.append(s1[ci - 1])
                        align_b.append(-1)
                        ci -= 1
                    else:                   # 左: s2 挿入
                        align_a.append(-1)
                        align_b.append(s2[cj - 1])
                        cj -= 1

            # 逆順に並べ直す
            align_a.reverse()
            align_b.reverse()
            np_ = len(align_a)

            # 表示: FCMP_PERLINE ペア/行 (-8 指定時は 4、通常は 8)
            fw = BPL // 2
            def _fmt_addr(a):
                if a < 0:
                    return f"-{(-a):012X}"
                return f"{a:012X}"
            addr1_base = int(x) + g_partial.offset
            addr2_base = int(x3) + g_partial.offset
            # -c (cmdmode) 実行時もカラーのエスケープシーケンスを出力する。
            self.term.force_color = self.cmdmode
            self.term.color(4)
            if fw == 4:
                # -8 指定時は 4 バイト/行で幅が狭いため、基準アドレスを
                # 別行に出し、桁見出しをデータ列 (14桁目 / 40桁目) に揃える。
                cols = "".join(f"+{i:X} " for i in range(fw))
                # " R1 base " + 12桁 = 21桁。R2 側は下の " R2-addr" と同じ
                # 27桁目から始まるよう 6 桁詰める。
                print(f" R1 base {_fmt_addr(addr1_base)}"
                      f"      R2 base {_fmt_addr(addr2_base)}")
                print(f" R1-addr      {cols} R2-addr      {cols}")
            else:
                print(f" R1-addr      Region1 ({_fmt_addr(addr1_base)})   R2-addr      Region2 ({_fmt_addr(addr2_base)})")

            any_diff = False
            off1 = 0
            off2 = 0

            rs = 0
            while rs < np_:
                re = min(rs + fw, np_)

                # 範囲外フラグを事前計算（最大 fw エントリ）
                oob_a = [False] * fw
                oob_b = [False] * fw
                to1, to2 = off1, off2
                for k in range(rs, re):
                    ki = k - rs
                    if align_a[k] >= 0:
                        oob_a[ki] = (int(x) + to1 >= mem_size)
                        to1 += 1
                    if align_b[k] >= 0:
                        oob_b[ki] = (int(x3) + to2 >= mem_size)
                        to2 += 1

                row_diff = any(
                    align_a[k] != align_b[k] or oob_a[k - rs] != oob_b[k - rs]
                    for k in range(rs, re))
                if row_diff:
                    any_diff = True

                row_off1 = off1
                row_off2 = off2

                r1_abs = addr1_base + row_off1
                r2_abs = addr2_base + row_off2
                self.term.color(5)
                print(f" {_fmt_addr(r1_abs)} ", end='')
                self.term.color(7)

                # Region1
                for k in range(rs, rs + fw):
                    if k < re:
                        ki = k - rs
                        diff = (align_a[k] != align_b[k] or oob_a[ki] != oob_b[ki])
                        if not diff:
                            self.term.rev()
                        if align_a[k] < 0:
                            print("~~", end='')
                        elif oob_a[ki]:
                            print("~~", end='')
                        else:
                            print(f"{align_a[k]:02X}", end='')
                        if not diff:
                            self.term.revreset()
                        print(" ", end='')
                    else:
                        print("   ", end='')

                self.term.color(5)
                print(f" {_fmt_addr(r2_abs)} ", end='')
                self.term.color(7)

                # Region2
                for k in range(rs, rs + fw):
                    if k < re:
                        ki = k - rs
                        diff = (align_a[k] != align_b[k] or oob_a[ki] != oob_b[ki])
                        if not diff:
                            self.term.rev()
                        if align_b[k] < 0:
                            print("~~", end='')
                        elif oob_b[ki]:
                            print("~~", end='')
                        else:
                            print(f"{align_b[k]:02X}", end='')
                        if not diff:
                            self.term.revreset()
                        print(" ", end='')
                    else:
                        print("   ", end='')

                print("*") if row_diff else print()
                sys.stdout.flush()

                for k in range(rs, re):
                    if align_a[k] >= 0:
                        off1 += 1
                    if align_b[k] >= 0:
                        off2 += 1

                rs += fw

            if not self.scriptingflag or self.cmdmode:
                self.term.color(4)
            if not any_diff:
                msg = "  Identical."
            else:
                msg = "  Differences found."
            print(msg,  flush=True)
            print("\x1b[0m", end='', flush=True)
            self.term.force_color = False

            if not self.scriptingflag:
                self.term.color(4)
                print("[ Hit a key ]",end="",flush=True)
                Terminal.getch()
                self.term.clear()
                self.display.repaint(self.filemgr.filename)

            return -1

        return -1
    
    # 各種操作メソッド
    MAX_SHIFT_TIMES = 8192  # シフト/ローテートの繰り返し回数上限(compare の FCMP_MAXN に倣う)
    # 破綻点修正: i/I コマンドの "*N" 明示的繰り返しや範囲指定fillモードは、
    # data = m * length のようにNをそのまま乗じるため上限が無く、桁を1つ
    # 打ち間違えるだけで(例: "0i 41*99999999999")数百GB相当のメモリ確保を
    # 試みてハングアップ/スワップ枯渇/MemoryErrorになっていた。妥当な
    # 上限(1GiB)を設けて明確なエラーにする。
    # モジュールtop-level定数(MemoryBuffer.setmem/insmem/ovwmem と共有)をそのまま使う。
    MAX_FILL_SIZE = MAX_FILL_SIZE

    # undo_stack に積む「バリア」の目印。MAX_UNDO_BYTES 超過で差分を記録
    # できなかった操作があったことを表す特別なエントリ(通常の state辞書とは
    # 区別できる一意なオブジェクト)。undo() はこれを検出したら pop せずに
    # 諦める(bi.c 側 DiffState.is_barrier と対)。
    UNDO_BARRIER = object()

    def _check_op_range(self, x, x2):
        """ビット演算・シフト/ローテートの対象範囲がバッファ内に収まっているか検査する。

        破綻点修正: これらのコマンドはd(削除)/y(ヤンク)と違って範囲チェックを
        行わず、setmem()のバッファ自動拡張(0埋め)にそのまま乗っていたため、
        終了アドレスの入力ミスだけでファイルサイズが際限なく膨れ上がる事故に
        なっていた(例: 2バイトのファイルに対し "0,200000|ff" を実行すると
        200万バイト超に肥大化する)。d と同じく、範囲がバッファ末尾を超える
        場合は明確なエラーとして拒否する。
        """
        mem_len = len(self.memory.mem)
        if mem_len == 0 or x >= mem_len or x2 >= mem_len:
            self.stderr("Invalid range.")
            return False
        return True

    def _partial_rel(self, v):
        """パーシャル編集中の絶対アドレス v をバッファ相対へ変換する。

        parse_range_command と同じ規則で、窓の外を指す値は黙って丸めず
        "Invalid range." として拒否する(c/C/v/f の転送先アドレス用)。
        戻り値は変換後のアドレス、範囲外なら None。
        """
        if not (g_partial.active and g_partial.offset > 0):
            return v
        lo = g_partial.offset
        hi = g_partial.offset + len(self.memory.mem)
        if not (lo <= v <= hi):
            self.stderr("Invalid range.")
            return None
        return v - g_partial.offset

    def opeand(self, x, x2, x3):
        for i in range(x, x2 + 1):
            self.memory.setmem(i, self.memory.readmem(i) & (x3 & 0xff))
        self.stdmm(f"{x2 - x + 1} bytes anded.")
    
    def opeor(self, x, x2, x3):
        for i in range(x, x2 + 1):
            self.memory.setmem(i, self.memory.readmem(i) | (x3 & 0xff))
        self.stdmm(f"{x2 - x + 1} bytes ored.")
    
    def opexor(self, x, x2, x3):
        for i in range(x, x2 + 1):
            self.memory.setmem(i, self.memory.readmem(i) ^ (x3 & 0xff))
        self.stdmm(f"{x2 - x + 1} bytes xored.")
    
    def openot(self, x, x2):
        for i in range(x, x2 + 1):
            self.memory.setmem(i, (~(self.memory.readmem(i)) & 0xff))
        self.stdmm(f"{x2 - x + 1} bytes noted.")
    
    def movmem(self, start, end, dest):
        if start <= dest <= end:
            return end + 1
        l = len(self.memory.mem)
        if start >= l:
            return dest
        m = self.memory.redmem(start, end)
        self.memory.delmem(start, end, True, self.memory.yankmem)
        if dest > l:
            adjusted = dest - (end - start + 1)
            self.memory.ovwmem(adjusted, m)
            xp = adjusted + len(m)
        else:
            if dest > start:
                self.memory.insmem(dest - (end - start + 1), m)
                xp = dest - (end - start) + len(m) - 1
            else:
                self.memory.insmem(dest, m)
                xp = dest + len(m)
        self.stdmm(f"{end - start + 1} bytes moved.")
        return xp
    
    def shift_rotate(self, x, x2, times, bit, multibyte, direction):
        """シフト・ローテート操作"""
        for i in range(times):
            if not multibyte:
                if bit == Parser.UNKNOWN:
                    if direction == '<':
                        self.left_rotate_byte(x, x2)
                    else:
                        self.right_rotate_byte(x, x2)
                else:
                    if direction == '<':
                        self.left_shift_byte(x, x2, bit & 1)
                    else:
                        self.right_shift_byte(x, x2, bit & 1)
            else:
                if bit == Parser.UNKNOWN:
                    if direction == '<':
                        self.left_rotate_multibyte(x, x2)
                    else:
                        self.right_rotate_multibyte(x, x2)
                else:
                    if direction == '<':
                        self.left_shift_multibyte(x, x2, bit & 1)
                    else:
                        self.right_shift_multibyte(x, x2, bit & 1)
    
    def left_shift_byte(self, x, x2, c):
        for i in range(x, x2 + 1):
            self.memory.setmem(i, (self.memory.readmem(i) << 1) | (c & 1))
    
    def right_shift_byte(self, x, x2, c):
        for i in range(x, x2 + 1):
            self.memory.setmem(i, (self.memory.readmem(i) >> 1) | ((c & 1) << 7))
    
    def left_rotate_byte(self, x, x2):
        for i in range(x, x2 + 1):
            m = self.memory.readmem(i)
            c = (m & 0x80) >> 7
            self.memory.setmem(i, (m << 1) | c)
    
    def right_rotate_byte(self, x, x2):
        for i in range(x, x2 + 1):
            m = self.memory.readmem(i)
            c = (m & 0x01) << 7
            self.memory.setmem(i, (m >> 1) | c)
    
    def get_multibyte_value(self, x, x2):
        v = 0
        be = (self.endian == 'big')
        if be:
            # ビッグエンディアン: x が MSB
            for i in range(x, x2 + 1):
                v = (v << 8) | self.memory.readmem(i)
        else:
            # リトルエンディアン: x が LSB
            for i in range(x2, x - 1, -1):
                v = (v << 8) | self.memory.readmem(i)
        return v
    
    def put_multibyte_value(self, x, x2, v):
        be = (self.endian == 'big')
        if be:
            # ビッグエンディアン: x2 から x へ LSB → MSB の順で書き戻す
            for i in range(x2, x - 1, -1):
                self.memory.setmem(i, v & 0xff)
                v >>= 8
        else:
            # リトルエンディアン: x から x2 へ LSB → MSB の順で書き戻す
            for i in range(x, x2 + 1):
                self.memory.setmem(i, v & 0xff)
                v >>= 8
    
    def left_shift_multibyte(self, x, x2, c):
        v = self.get_multibyte_value(x, x2)
        self.put_multibyte_value(x, x2, (v << 1) | c)
    
    def right_shift_multibyte(self, x, x2, c):
        v = self.get_multibyte_value(x, x2)
        self.put_multibyte_value(x, x2, (v >> 1) | (c << ((x2 - x) * 8 + 7)))
    
    def left_rotate_multibyte(self, x, x2):
        v = self.get_multibyte_value(x, x2)
        c = 1 if v & (1 << ((x2 - x) * 8 + 7)) else 0
        self.put_multibyte_value(x, x2, (v << 1) | c)
    
    def right_rotate_multibyte(self, x, x2):
        v = self.get_multibyte_value(x, x2)
        c = 1 if v & 0x1 else 0
        self.put_multibyte_value(x, x2, (v >> 1) | (c << ((x2 - x) * 8 + 7)))

    def scommand(self, start, end, xf, xf2, line, idx):
        """置換コマンド
        undo 記録はこの関数が自前で管理する。
        呼び出し元で save_undo_state / commit_undo を呼ぶ必要はない。
        """
        self.save_undo_state()   # undo 差分記録を開始
        self.search.nff = False
        pos = self.display.fpos()
        
        idx = self.parser.skipspc(line, idx)
        if not xf and not xf2:
            start = 0
            end = len(self.memory.mem) - 1
        
        m = ''
        if idx < len(line) and line[idx] == '/':
            idx += 1
            if idx < len(line) and line[idx] != '/':
                m, idx = self.parser.get_restr(line, idx)
                # 不正な正規表現を「0件置換」と取り違えないよう、ここで検証する。
                # 不正時は直前の有効な検索パターンを保持する。
                # 文言は bi.c と共通 (エンジン固有の詳細は付けない)。
                try:
                    re.compile(m)
                except re.error:
                    self.dec_undo()  # 変更なしのままキャンセル
                    self.stderr("Invalid regular expression.")
                    return
                self.search.regexp = True
                self.search.remem = m
                # span はマッチ実行後に hitre() が更新するため、ここでは 1 以上の仮値を設定して
                # 「検索対象あり」チェックだけ通す。実際の削除幅は searchnextnoloop 後に使う self.search.span で決まる。
                self.search.span = max(1, len(m))
            elif idx < len(line) and line[idx] == '/':
                sm, idx = self.parser.get_hexs(line, idx + 1)
                if self._expr_rejected():
                    self.dec_undo()  # 変更なしのままキャンセル
                    return
                self.search.smem = sm
                self.search.regexp = False
                self.search.remem = ''
                self.search.span = len(self.search.smem)
            else:
                self.dec_undo()  # 変更なしのままキャンセル
                self.stderr("Invalid syntax.")
                return
        
        if self.search.span == 0:
            self.dec_undo()  # 変更なしのままキャンセル
            self.stderr("Specify search object.")
            return
        
        n, idx = self.parser.get_str_or_hexs(line, idx)
        if self._expr_rejected():
            self.dec_undo()  # 変更なしのままキャンセル
            return

        i = start
        cnt = 0
        self.display.jump(i)
        
        while True:
            f = self.searchnextnoloop(self.display.fpos())
            
            i = self.display.fpos()
            
            if f < 0:
                # 検索エラー: それまでの置換分をコミット（0 件なら commit_undo が自動で no-op にする）
                self.commit_undo()
                return
            elif i <= end and f == 1:
                # ゼロ幅正規表現マッチ (例: a* / x? が空文字列にマッチ) は
                # 置換幅 0 のため delmem が no-op となり、検索位置も前進せず
                # 無限ループ／暴走挿入に陥る。幅 0 のときは何もせず停止する。
                if self.search.regexp and self.search.span == 0:
                    self.display.jump(pos)
                    self.commit_undo()
                    self.stdmm(f"  {cnt} times replaced.")
                    return
                # 今回のヒット幅を確定（regex は hitre が span を都度更新する）
                span_here = self.search.span
                self.memory.delmem(i, i + span_here - 1, False, self.memory.yankmem)
                self.memory.insmem(i, n)
                # 置換でバッファ長が len(n)-span_here だけ変化し、以降の
                # 位置がその分ずれる。走査範囲の終端 end も同量ずらして
                # 元の論理範囲を保つ（伸長時に途中で打ち切られる不具合の修正）。
                end += len(n) - span_here
                pos = i + len(n)
                cnt += 1
                i = pos
                self.display.jump(i)
            else:
                self.display.jump(pos)
                self.commit_undo()   # 全置換完了でコミット
                self.stdmm(f"  {cnt} times replaced.")
                return
    
    def searchnextnoloop(self, fp):
        """ループしない検索"""
        cur_pos = fp

        if not self.search.regexp and not self.search.smem:
            return 0
        # 呼び出し元(scommand)は置換のたびにバッファを書き換えて再度呼ぶため、
        # 毎回キャッシュを作り直して新しいバッファ内容に対して探索する。
        self.search.begin_scan()
        self.stdmm_wait("Wait.")
        while True:
            if self.search.regexp:
                f = self.search.hitre(cur_pos)
            else:
                f = self.search.hit(cur_pos)
            
            if f == 1:
                self.display.jump(cur_pos)
                self.display.clrmm()
                return 1
            
            elif f < 0:
                self.display.clrmm()
                return -1
            
            cur_pos += 1
            
            if cur_pos >= len(self.memory.mem):
                self.display.jump(len(self.memory.mem))
                self.display.clrmm()
                return 0
    
    def scripting(self, scriptfile):
        """スクリプト実行"""
        try:
            f = open(scriptfile, "rt")
        except OSError as e:
            self.stderr(f"Script file open error: {e.strerror or e}.")
            return False

        with f:
            line = f.readline()
            while line:
                if self.verbose:
                    print(line,end='')
                line=line.strip()
                flag = self.commandline(line)
                if flag == 0:
                    return 0
                elif flag == 1:
                    return 1
                line = f.readline()
        return 0


def _emergency_save_path(original_file):
    """緊急保存用のパスを決定する。既存ファイルを絶対に上書きしない。"""
    base = f"{original_file}.save" if original_file else "bi.save"
    if not os.path.exists(base):
        return base
    candidate = f"{base}.{time.strftime('%Y%m%d-%H%M%S')}"
    path = candidate
    n = 0
    while os.path.exists(path):
        n += 1
        path = f"{candidate}.{n}"
    return path


def _emergency_save(editor, original_file):
    """予期しない例外/中断発生時にバッファを退避保存する。戻り値: 保存先パス or None"""
    path = _emergency_save_path(original_file)
    try:
        ok, _msg = editor.filemgr.writefile(path)
        return path if ok else None
    except Exception:
        return None


def main():
    """メイン関数"""
    ap = argparse.ArgumentParser(
        usage='%(prog)s [-h] [options] <file> [options]',
        description='Binary editor. Options can appear before or after <file>.'
    )
    ap.add_argument('file', help='file to edit')
    ap.add_argument('-s', '--script', type=str, default='', metavar='script.bi',
                    help='bi script file')
    ap.add_argument('-t', '--termcolor', type=str, default='color',
                    help="color scheme: 'black' (white on black), 'white' (black on white), 'color' (multi-color mode, default), 'default' (use terminal default)")
    ap.add_argument('-v', '--verbose', action='store_true',
                    help='verbose when processing script')
    ap.add_argument('-w', '--write', action='store_true',
                    help='write file when exiting script')
    ap.add_argument('-o', '--offset', type=lambda x: int(x, 16), default=None,
                    metavar='OFFSET', help='partial edit: start offset (hex)')
    ap.add_argument('-l', '--length', type=lambda x: int(x, 16), default=None,
                    metavar='LENGTH', help='partial edit: length in bytes (hex)')
    ap.add_argument('-e', '--end', type=lambda x: int(x, 16), default=None,
                    metavar='END', help='partial edit: end offset inclusive (hex)')
    ap.add_argument('-c', '--command', type=str, default=None, metavar='COMMAND',
                    help='execute a single bi command non-interactively, then exit')
    args = ap.parse_args()

    update_bpl()   # 端末幅に応じた 1 行あたりのバイト数を決定

    # パーシャルモードの判定・長さ計算
    partial_mode = False
    partial_offset = args.offset if args.offset is not None else 0
    partial_length = 0  # 0 = EOF まで

    if args.offset is not None:
        partial_mode = True
    if args.length is not None:
        partial_length = args.length
        partial_mode = True
    if args.end is not None:
        if args.end < partial_offset:
            print(f"Error: -e value (0x{args.end:X}) is less than -o value (0x{partial_offset:X}).",
                  file=sys.stderr)
            sys.exit(1)
        partial_length = args.end - partial_offset + 1
        partial_mode = True

    # 起動時パーシャル範囲を g_partial に保存（:rp コマンドで再ロードに使用）
    g_partial.init_offset = partial_offset
    g_partial.init_length = partial_length

    # エディタの初期化
    editor = BiEditor(termcol=args.termcolor)
    editor.filemgr.filename = args.file
    editor.verbose = args.verbose

    # 非対話モード判定（-s スクリプト または -c コマンド）
    noninteractive = bool(args.script) or (args.command is not None)

    # 画面クリア（非対話モード以外）
    if noninteractive:
        editor.scriptingflag = True
    else:
        editor.term.clear()

    # ファイル読み込み
    if partial_mode:
        success, msg = editor.filemgr.readfile_partial(args.file, partial_offset, partial_length)
    else:
        success, msg = editor.filemgr.readfile(args.file)

    if not success:
        print(msg, file=sys.stderr)
        sys.exit(1)
    elif msg:
        editor.stdmm(msg)

    # スクリプト/コマンド実行、またはインタラクティブモード
    exit_code = 0
    try:
        if noninteractive:
            if args.script:
                editor.scripting(args.script)
                # [修正] lastchange は wq 等の書き込み成功でリセットされるため、
                # 保存済みで未保存の変更がないだけの場合まで誤って
                # 'Nothing done.' と表示してしまっていた。modified はファイル
                # 読み込み時以外リセットされないため、セッション中に一度でも
                # 変更があったかを正しく判定できる。
                if not editor.memory.modified:
                    print('Nothing done.')
            if args.command is not None:
                editor.cmdmode = True
                editor.quit_discard = False   # -s のスクリプト内の q! は対象外
                editor.commandline(args.command)
                # q! は変更の破棄を意味するので、下の自動書き込みを行わない
                # (-w 指定時も同じ)。
                if editor.quit_discard:
                    editor.memory.lastchange = False
                editor.cmdmode = False
            # -c 実行時は変更があれば自動で書き込む（-w 指定がなくても）。
            # -s 単独の挙動は従来どおり（-w 指定時のみ書き込み）。
            auto_write = args.write or (args.command is not None)
            if auto_write and editor.memory.lastchange:
                if g_partial.active:
                    ok, wmsg = editor.filemgr.writefile_partial(args.file)
                else:
                    ok, wmsg = editor.filemgr.writefile(args.file)
                if ok:
                    if editor.verbose:
                        print(wmsg)
                else:
                    print(wmsg, file=sys.stderr)
                    exit_code = 1
            # 非対話実行中に stderr() を経由したエラーが出ていれば失敗扱い。
            if editor.error_occurred:
                exit_code = 1
        else:
            editor.fedit()
    except KeyboardInterrupt:
        # Ctrl+C: 端末復帰は finally に任せ、変更があれば退避保存する。
        if editor.memory.lastchange:
            saved = _emergency_save(editor, args.file)
            if saved:
                print(f"\nInterrupted. memory saved to {saved}.", file=sys.stderr)
        exit_code = 130
    except Exception as exc:
        saved = _emergency_save(editor, args.file)
        if saved:
            editor.stderr(f"Some error occured ({exc}). memory saved to {saved}.")
        else:
            editor.stderr(f"Some error occured ({exc}). emergency save also failed.")
        exit_code = 1
        # 対話モードでは通常の操作エラー（タイプミス等）は終了コードに
        # 影響させない。想定外の例外で退避保存した場合のみ exit(1)。
    finally:
        # 終了処理（Ctrl+C や例外で中断した場合も必ず端末を復帰させる）
        editor.term.color(7)
        editor.term.dispcursor()
        editor.term.locate(0, editor.display.BOTTOMLN+1)

    if exit_code:
        sys.exit(exit_code)


if __name__ == "__main__":
    main()
