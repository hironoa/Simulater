/* sim_csv.h - WinAMS 形式のテスト CSV の実行と結果 CSV の書き出し */
#ifndef SIM_CSV_H
#define SIM_CSV_H

#include "sim_expr.h"

typedef struct {
    const char *outdir;     /* 結果 CSV の出力フォルダ */
    int expect_actual;      /* 読み直しで "実測?(期待)" の実測側を期待値にする */
    int fixed_time;         /* 実行時間を 0.0000ms に固定（テスト用） */
    int quiet;              /* NG の詳細を出さない */
    const char *const *inputs;  /* 同じ実行で渡されたすべての入力（結果で上書きしないため。NULL 可） */
    int ninputs;
    int no_write;           /* 1 なら結果 CSV を書き出さない（sim diff 等の内部実行用） */
    void (*on_row_end)(void *ctx, sim_ctx *c, const char *func, int row_index,
                       sim_ref *const *out_refs, int nout);
    void *on_row_ctx;
} sim_csv_opts;

typedef struct {
    long total, ok, ng, nocheck;
    int errors;             /* 実行できなかったブロックの数 */
    long call_failures;     /* 入力書込・関数呼出に失敗した行の数 */
    double seconds;         /* 対象関数の呼び出しにかかった合計時間 */
} sim_csv_stats;

/* 全入力の出力先の衝突を実行前に検査する。衝突なら -1。ファイルは作らない */
int sim_csv_check_outputs(const sim_csv_opts *o);

/* 1 ファイルを実行して結果を書く。読めない/書けないなら -1 */
int sim_csv_run_file(sim_ctx *c, const char *path, const sim_csv_opts *o, sim_csv_stats *st);

/* CSV のセルを b に足す。',' '"' や前後の空白を含むなら "..." で囲み、'"' は二重にする（読み込みと対） */
void sim_csv_cell(sim_buf *b, const char *v);

/* GUI の読み込み用: 先頭の mod ブロックを表にする（2 つ目以降のブロックは読まず、数だけを nblocks に数える） */
typedef struct {
    char *func;
    int nin, nout;
    char **names;           /* nin + nout 個 */
    int nrows;
    char ***cells;          /* nrows 行 × nin 列（空セルは NULL） */
    int ninit, init_every;
    size_t init_header, init_values; /* parser line indices; not playback rows */
    char **init_names, **init_cells;
    char *warning;
    int nstubs;             /* % 行（%,スタブ関数,元の関数）の数 */
    char **stub_funcs, **stub_origs;
    int init_columns;       /* GUI flattened initialization columns */
    int nblocks;            /* ファイル中の mod ブロックの数（先頭のブロックを含む） */
} sim_csv_table;

int sim_csv_load_table(const char *data, size_t len, sim_csv_table *t, char *err, size_t errlen);
void sim_csv_table_free(sim_csv_table *t);
/* t の % 行の置換をバックエンドに入れ替えて適用する（% 行がなければ解除）。失敗なら -1 と err */
int sim_csv_apply_stubs(sim_backend *b, const sim_csv_table *t, char *err, size_t errlen);
/* GUI: expand initialization into ordered ordinary input columns. */
void sim_csv_table_expand_init(sim_csv_table *t, int mode);

#endif
