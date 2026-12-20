/*
 * sim_backend.h - ターゲット・バックエンドのインターフェース
 *
 * CSV 実行、GUI サーバ、周期実行ループなどの共通部分は、このインターフェースだけを通して
 * ターゲット（対象ソフトの実行環境）に触る。ホストのポインタでターゲットのメモリを直接触らない。
 *
 * バックエンドが提供するもの:
 *   (1) シンボル表: 変数（名前、ファイル、関数内 static なら関数名、ターゲット上のアドレス、型）と
 *       関数（名前、アドレス、引数と戻り値の型）。名前の書式（file.c/func@var など）の解決は
 *       共通部分（sim_expr.c）がこの表を使って行う。lookup_var を実装すれば置き換えられる。
 *   (2) ターゲットのアドレス空間に対するバイト列の読み書き（read / write）。
 *       ポインタ幅とエンディアンは ptr_size / big_endian で申告する。
 *   (3) 関数の呼び出し（call）: 整数引数列を渡し、戻り値の生のビット列を受け取る。
 *   (4) ターゲット上のメモリ確保（alloc）: `$ptr` 用。reset で解放される。
 *   (5) 初期状態へのリセット（reset）。
 *   (6) シンボルの列挙（var_count/var_at、func_count/func_at）。検索は共通部分が行う。
 *
 * 型記述（sim_type）はバックエンドが所有し、バックエンドを閉じるまで有効であること。
 */
#ifndef SIM_BACKEND_H
#define SIM_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SIM_T_VOID = 0,
    SIM_T_INT,      /* 符号付き整数（enum もここ） */
    SIM_T_UINT,     /* 符号なし整数 */
    SIM_T_BOOL,
    SIM_T_FLOAT,    /* size 4 = float、8 = double */
    SIM_T_PTR,
    SIM_T_ARRAY,
    SIM_T_STRUCT,
    SIM_T_UNION,
    SIM_T_FUNC,
    SIM_T_UNKNOWN
} sim_kind;

typedef struct sim_type sim_type;

typedef struct {
    const char *name;        /* 匿名の構造体/共用体メンバは "" */
    uint32_t offset;         /* 構造体先頭からのバイト位置 */
    int32_t bit_offset;      /* ビットフィールドなら構造体先頭からのビット位置、違えば -1 */
    uint32_t bit_size;       /* ビットフィールドの幅 */
    const sim_type *type;
} sim_member;

struct sim_type {
    sim_kind kind;
    const char *name;        /* 表示名（"unsigned char"、"struct eng_status" など） */
    uint32_t size;           /* バイト数 */
    const sim_type *target;  /* PTR の指す先（NULL = void）、ARRAY の要素 */
    uint32_t count;          /* ARRAY の要素数 */
    const sim_member *members;
    int nmembers;
    int is_const;           /* この型自身の const。PTR の指す先は target が保持 */
};

typedef struct {
    const char *name;
    const char *file;        /* 定義しているソースファイル（パス可）。不明なら "" */
    const char *func;        /* 関数内 static なら関数名、違えば NULL */
    uint64_t addr;           /* ターゲット上のアドレス */
    const sim_type *type;
    int is_external;         /* グローバル（extern リンケージ）なら 1、ファイル内 static なら 0 */
    int is_const;            /* 書き込み不可 */
} sim_var;

typedef struct {
    const char *name;
    const char *file;
    uint64_t addr;
    const sim_type *ret;     /* NULL = void */
    int nparams;
    const char *const *param_names;
    const sim_type *const *param_types;
    int variadic;
    int is_external;
} sim_func;

typedef struct sim_backend sim_backend;

/* ソースファイル情報（リアルタイムソースコードトレース・デバッグ用） */
typedef struct {
    int id;                  /* 0 .. src_file_count-1 */
    const char *name;        /* デバッグ情報内の表示名（例: "app.c"） */
    const char *path;        /* 解決済みのローカルファイルパス（見つからなければ NULL） */
} sim_src_file;

/* トレース設定 */
typedef struct {
    int enabled;             /* 0 = OFF（オーバーヘッドなし）, 1 = ON */
    const char *func_filter; /* NULL または "" なら全関数、指定時は一致する関数のみ時系列ログ記録 */
    size_t max_events;       /* 時系列リングバッファ上限（0 なら既定 2000） */
    int keep_on_reset;       /* 1 なら reset() しても累積通過回数（total_hits）を保持する（バッチカバレッジ用） */
} sim_trace_cfg;

/* 通過行の集計（1 周期 / 累積） */
typedef struct {
    int file_id;             /* sim_src_file.id */
    uint32_t line;           /* 1 始まりの行番号 */
    uint32_t hits;           /* 直近周期での通過回数 */
    uint32_t total_hits;     /* 累積通過回数 */
    uint32_t last_cycle;     /* 最後に通過した周期番号 */
    const char *func;        /* 所属関数名（不明なら ""） */
} sim_trace_hit;

/* 時系列トレースログの 1 エントリ */
typedef struct {
    uint64_t seq;            /* 単調増加シーケンス番号（1 始まり） */
    uint32_t cycle;          /* 呼び出し周期番号 */
    int file_id;             /* sim_src_file.id */
    uint32_t line;           /* 1 始まりの行番号 */
    const char *func;        /* 所属関数名（不明なら ""） */
} sim_trace_event;

/* デバッグ実行制御（ブレークポイント・行ステップ） */
typedef enum {
    SIM_DBG_ABORT = -1,    /* 呼び出しを中断して復帰（リセット時など） */
    SIM_DBG_RUN = 0,       /* 続行（次のブレークポイントまで） */
    SIM_DBG_STEP_INTO = 1, /* 次のソース行で停止（関数内へ入る） */
    SIM_DBG_STEP_OVER = 2, /* 同じか浅い呼び出し深さの次のソース行で停止 */
    SIM_DBG_STEP_OUT = 3,  /* 呼び出し元のソース行で停止 */
    SIM_DBG_PAUSE = 4      /* 次に到達した任意のソース行で停止 */
} sim_dbg_action;

typedef struct {
    int paused;            /* 1 ならブレークまたはステップで関数途中に停止中 */
    int file_id;           /* 停止中のソースファイル ID（不明なら -1） */
    uint32_t line;         /* 停止中の行番号（不明なら 0） */
    const char *func;      /* 停止中の関数名（不明なら ""） */
    const char *reason;    /* "breakpoint" / "step" / "pause" / "" */
} sim_dbg_state;

typedef struct {
    int file_id;
    uint32_t line;
} sim_bp_loc;

typedef int (*sim_dbg_pause_cb)(void *ctx, const sim_dbg_state *st);

/* コールスタックの 1 フレーム / 実行パスの 1 行 */
typedef struct {
    int file_id;             /* sim_src_file.id（不明なら -1） */
    uint32_t line;           /* 1 始まりの行番号（不明なら 0） */
    uint32_t pc;             /* RL78 の PC（native では 0） */
    const char *func;        /* 関数名（不明なら ""） */
} sim_call_frame;

typedef struct {
    int file_id;
    uint32_t line;
    const char *func;
} sim_path_step;

/* 変数書き換え元の逆引き（データ・ウォッチポイント）の 1 イベント */
typedef struct {
    uint64_t seq;            /* 単調増加シーケンス番号（1 始まり） */
    uint32_t cycle;          /* 呼び出し周期番号 */
    const char *var_name;    /* 監視対象の名前 */
    uint64_t addr;           /* 監視対象の先頭アドレス */
    uint32_t size;           /* 監視対象のバイト数 */
    uint64_t old_val;        /* 書き込み前の値（最大 8 バイト） */
    uint64_t new_val;        /* 書き込み後の値（最大 8 バイト） */
    uint32_t pc;             /* RL78 の PC（native では 0） */
    int file_id;             /* ソースファイル ID（不明なら -1） */
    uint32_t line;           /* 行番号（不明なら 0） */
    const char *func;        /* 書き換えた関数名（不明なら ""） */
} sim_write_event;

/* 実行の統計（exec_stats）。単位はターゲットの命令数とクロック数 */
typedef struct {
    uint64_t insns;          /* これまでに実行した命令数（スタートアップを含む） */
    uint64_t clocks;         /* これまでに実行したクロック数 */
    uint64_t calls;          /* call の回数 */
    uint64_t startup_insns;  /* スタートアップ（リセットから初期設定終了まで）の命令数 */
    uint64_t xl_insns;       /* insns のうち、C に変換したコードで実行した命令数（変換方式でなければ 0） */
    int xl_mode;             /* 実行方式: 0 解釈実行、1 変換（exec = xlate）、2 照合（exec = verify） */
} sim_exec_stats;

/* バックエンドを開くときの指定（sim_backend_open） */
typedef struct {
    const char *exe_dir;     /* 実行ファイルのあるフォルダ */
    const char *abs_path;    /* ロードモジュール（.abs）。NULL なら設定ファイルの abs= */
    const char *cfg_path;    /* 設定ファイル。NULL なら .abs と同じフォルダの sim.cfg（あれば） */
    const char **defines;
    int ndefines;
    const char **cdefs;      /* --cdef 名前[=値]（defines の条件付きコンパイル用の定義マクロ） */
    int ncdefs;
    const char *mtpj_path;   /* --mtpj: CS+ のプロジェクトファイル。NULL なら設定ファイルの mtpj= */
    const char *csv_init;    /* CLI override: auto / once / every */
    const char *exec;        /* --exec: interp / xlate / verify / native。NULL なら設定ファイルの exec=（既定 interp） */
    int quiet_xlate;         /* 1 なら変換方式の経過（実行方式、変換の進み具合）を表示しない */
    int lmf_names;
    int trace_startup;       /* スタートアップを単命令で診断 */
    unsigned trace_head, trace_tail; /* 0 は既定（50 / 100） */
    int enable_trace;        /* 1 なら exec = native 等でソース行トレース用の計装を有効にする（sim gui 用） */
    int verbose;             /* 1 なら読み込み中の警告や詳細を標準エラーに出す */
} sim_open_opts;

/* 自動ローカル変数・引数の現在値（ブレーク停止中・行ステップ実行中に取得） */
typedef struct {
    const char *name;        /* 変数名 */
    const char *type_name;   /* 型名（例: "unsigned char"） */
    int is_param;            /* 引数なら 1、ローカル変数なら 0 */
    int is_float;            /* 浮動小数なら 1 */
    int is_signed;           /* 符号付き整数なら 1 */
    uint32_t size;           /* バイト数（1..8） */
    uint64_t raw;            /* 生の値（リトルエンディアン整数 / IEEE754 ビット列） */
    double value;            /* 数値（表示用） */
} sim_local_val;

struct sim_backend {
    const char *name;        /* "mock" など */
    int ptr_size;            /* ターゲットのポインタのバイト数 */
    int big_endian;          /* 0 = リトルエンディアン */
    const char *default_func;/* GUI の既定の周期関数（NULL 可） */

    /* (6) シンボルの列挙 */
    size_t (*var_count)(sim_backend *b);
    const sim_var *(*var_at)(sim_backend *b, size_t i);
    size_t (*func_count)(sim_backend *b);
    const sim_func *(*func_at)(sim_backend *b, size_t i);

    /* (2) メモリの読み書き。範囲外なら -1 を返し、err に理由を書く */
    int (*read)(sim_backend *b, uint64_t addr, void *buf, size_t n, char *err, size_t errlen);
    int (*write)(sim_backend *b, uint64_t addr, const void *buf, size_t n, char *err, size_t errlen);

    /* (3) 関数の呼び出し。args は引数の型に合わせて符号/ゼロ拡張済みの値。
     *     ret_raw には戻り値の生のビット列（下位 ret->size バイト。float は IEEE のビット列）。
     *     失敗なら -1 と err。 */
    int (*call)(sim_backend *b, const sim_func *f, const int64_t *args, int nargs,
                uint64_t *ret_raw, char *err, size_t errlen);

    /* (4) ターゲット上のメモリ確保（0 で初期化）。reset で解放される。 */
    int (*alloc)(sim_backend *b, size_t size, uint64_t *addr, char *err, size_t errlen);

    /* (5) 変数を初期状態に戻し、alloc した領域を解放する */
    int (*reset)(sim_backend *b, char *err, size_t errlen);

    /* (1) 省略可: 名前の解決を置き換える。file/func は NULL 可。見つからなければ NULL。
     *     NULL のままなら共通部分が var_at を使って解決する。 */
    const sim_var *(*lookup_var)(sim_backend *b, const char *file, const char *func, const char *name);

    void (*close)(sim_backend *b);

    /* 省略可: ポインタ型の値をターゲットのアドレスに換算する（RL78 の near ポインタは 0xF0000 を足す、
     *         far ポインタは下位 20 ビット）。NULL なら値そのものをアドレスとする */
    uint64_t (*ptr_to_addr)(sim_backend *b, const sim_type *ptr_type, uint64_t value);

    /* 省略可: 実行の統計。NULL なら命令数やクロック数は分からない */
    void (*exec_stats)(sim_backend *b, sim_exec_stats *st);
    /* CPU のクロック周波数（Hz）。0 より大きければ、結果 CSV の実行時間を call のクロック数から換算する。
     * 0 なら実時間を測る */
    double cpu_hz;

    /* 省略可: すべての関数を C に変換してコンパイルしておく（sim xlate）。0 なら成功 */
    int (*xlate_all)(sim_backend *b, char *err, size_t errlen);

    /* 省略可: `sim info` 用の概要を out に書く */
    void (*print_info)(sim_backend *b, FILE *out);

    /* 省略可: CSV の % 行（%,スタブ関数,元の関数）による置換。呼ぶたびに前回の指定を捨てて入れ替える
     * （n = 0 で解除）。sim.cfg の stub / skip と同じ元の関数なら、こちらを優先する。
     * 関数が見つからないなどで失敗したら -1 と err を返し、CSV による置換は 1 つもない状態にする */
    int (*set_csv_stubs)(sim_backend *b, const char *const *origs, const char *const *stubs, int n,
                         char *err, size_t errlen);

    /* 省略可: ソース行情報とリアルタイムトレース */
    size_t (*src_file_count)(sim_backend *b);
    const sim_src_file *(*src_file_at)(sim_backend *b, size_t i);
    int (*trace_configure)(sim_backend *b, const sim_trace_cfg *cfg);
    void (*trace_begin_cycle)(sim_backend *b, uint32_t cycle);
    size_t (*trace_read_hits)(sim_backend *b, sim_trace_hit *out, size_t cap, int only_last_cycle);
    size_t (*trace_read_events)(sim_backend *b, uint64_t after_seq, sim_trace_event *out, size_t cap);
    void (*trace_clear)(sim_backend *b);

    /* 省略可: 行ブレークポイントと行ステップ実行 */
    int (*bp_set)(sim_backend *b, int file_id, uint32_t line);
    int (*bp_remove)(sim_backend *b, int file_id, uint32_t line);
    size_t (*bp_list)(sim_backend *b, sim_bp_loc *out, size_t cap);
    void (*dbg_set_pause_cb)(sim_backend *b, sim_dbg_pause_cb cb, void *ctx);
    void (*dbg_request_pause)(sim_backend *b);

    /* 省略可: 変数書き換え元の逆引き（データ・ウォッチポイント） */
    int (*write_watch_add)(sim_backend *b, const char *name, uint64_t addr, uint32_t size);
    int (*write_watch_remove)(sim_backend *b, uint64_t addr, uint32_t size);
    size_t (*write_watch_read)(sim_backend *b, uint64_t after_seq, sim_write_event *out, size_t cap);
    int (*write_watch_detail)(sim_backend *b, uint64_t seq,
                              sim_call_frame *frames, size_t fcap, size_t *nf,
                              sim_path_step *steps, size_t scap, size_t *ns,
                              sim_path_step *cycle_lines, size_t ccap, size_t *nc);
    void (*write_watch_clear)(sim_backend *b);

    /* 省略可: 現在停止中（実行中）関数の自動ローカル変数・引数の値を読み出す */
    size_t (*read_locals)(sim_backend *b, sim_local_val *out, size_t cap);

    int csv_init;            /* 0 auto, 1 once, 2 every */
    void *impl;              /* バックエンド固有のデータ */
};

/* リンクされたバックエンドを開く。失敗なら NULL と err。 */
sim_backend *sim_backend_open(const sim_open_opts *o, char *err, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif
