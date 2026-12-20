#define _CRT_SECURE_NO_WARNINGS
#include "sim_gui.h"
#include "sim_csv.h"
#include "sim_json.h"
#include "sim_platform.h"

#include <math.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <iconv.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIM_VERSION "0.1.0"
#define SSE_INTERVAL_MS 50
#define SSE_MAX_ROWS 2000

/* ================================================================ 状態 */

typedef struct { char *name; sim_ref *ref; int col; } watch_t;
typedef struct { char *name; sim_ref *ref; sim_cellval val; char *text; int col; } hold_t;
/* 反映待ちの単発書き込み（名前ごとに 1 個。同じ名前に書き直したら置き換える） */
typedef struct { char *name; sim_ref *ref; sim_cellval val; char *text; int col; } pend_t;
/* v = 出力 nout 個の数値（SSE の samples 用。読めなければ NAN）。
 * txt = 出力 nout 個 + 入力 nin 個のセルの文字列を NUL 区切りで並べたもの（空文字列は値なし）。
 * エクスポートはこの文字列を使う。入力は書いたセルの元の文字列（'XYZ'、1|2|3、0x78 など）、
 * 出力は sim run が結果 CSV に書くのと同じ表記（配列は全要素）なので、保存した CSV を再実行すると同じ結果になる */
typedef struct { uint64_t step; int nout, nin; double *v; char *txt; } rec_row;

typedef enum {
    TRIG_EQ = 0, TRIG_NE, TRIG_GT, TRIG_GE, TRIG_LT, TRIG_LE, TRIG_CHANGED
} trig_op_t;

typedef struct {
    char *name;
    sim_ref *ref;
    trig_op_t op;
    double value;
    int has_prev;
    double prev;
} trig_cond_t;

typedef struct {
    sim_ctx *c;
    sim_backend *b;
    sim_mutex *mu;
    sim_cond *cv;

    int running;
    uint64_t step;
    uint64_t budget;          /* step コマンドの残り */
    double speed;
    double period_ms;
    int overrun;
    char func[256];
    char error[1200];
    int need_reset;          /* 失敗周期の部分的な変更を次の記録に混ぜない */
    uint64_t state_ver;
    uint64_t values_ver;      /* 一時停止中の現在値（event: values）を送り直す合図 */

    watch_t *watch;
    int nwatch;
    uint64_t watch_ver;
    hold_t *holds;
    int nholds;
    hold_t *inits;
    int *init_every;
    int ninits;
    int init_stale;          /* 実行後に once の一覧が変わり、リセット待ち */
    const char *signals_path;
    const char *variants_path;
    pend_t *pend;
    int npend;
    /* 関数の変更などで解決し直せずに外した固定・監視（直近の /api/control・/api/load-csv の分）。
     * JSON の {"name","kind","message"} を ',' で並べたもの。state の "dropped" に載せる */
    sim_buf dropped;

    sim_csv_table play;
    sim_ref **play_refs;
    int play_cols;            /* play_refs の数 */
    int *play_col_ids;
    int play_active;
    int play_pos;

    char **out_cols;
    int nout_cols;
    char **in_cols;
    int nin_cols;
    rec_row *ring;
    size_t cap;
    uint64_t total;
    uint64_t epoch;

    char html_path[4096];
    int port;

    /* リアルタイムソースコードトレース */
    int trace_enabled;
    char trace_func_filter[256];
    size_t trace_max_events;
    uint64_t trace_ver;

    /* 行ブレークポイント・ステップ実行 */
    int dbg_paused;
    int dbg_file_id;
    uint32_t dbg_line;
    char dbg_func[256];
    char dbg_reason[32];
    int dbg_next_action;    /* -2 = 待機中, SIM_DBG_* = 次のアクション */
    int dbg_aborted;

    /* オシロスコープ型・条件トリガ停止 */
    int trig_enabled;
    int trig_or;            /* 0 = AND（すべて成立）, 1 = OR（いずれか成立） */
    uint32_t trig_post_steps;
    int trig_armed;
    uint32_t trig_countdown;
    int trig_fired;
    uint64_t trig_fired_step;
    char trig_summary[256];
    trig_cond_t *trigs;
    int ntrigs;

    /* 変数書き換え元の逆引き */
    char **ww_names;
    uint64_t *ww_addrs;
    uint32_t *ww_sizes;
    int nww;
} gui_t;

static gui_t G;

static void state_changed(void) { G.state_ver++; sim_cond_broadcast(G.cv); }
static void values_changed(void) { G.values_ver++; sim_cond_broadcast(G.cv); }

static int col_index(char ***cols, int *n, const char *name)
{
    int i;
    for (i = 0; i < *n; i++) if (strcmp((*cols)[i], name) == 0) return i;
    *cols = sim_xrealloc(*cols, (size_t)(*n + 1) * sizeof **cols);
    (*cols)[*n] = sim_xstrdup(name);
    return (*n)++;
}

static void rec_clear(void)
{
    size_t i;
    for (i = 0; i < G.cap; i++) {
        free(G.ring[i].v);
        free(G.ring[i].txt);
        G.ring[i].v = NULL;
        G.ring[i].txt = NULL;
    }
    G.total = 0;
    G.epoch++;
    G.trace_ver++;
}

/* in = 入力 nin 個のセルの文字列（NULL は値なし） */
static void rec_push(uint64_t step, char *const *in, int nin)
{
    rec_row *r = &G.ring[G.total % G.cap];
    char **out;
    sim_buf tb;
    int i;
    free(r->v);
    free(r->txt);
    r->step = step;
    r->nout = G.nout_cols;
    r->nin = nin;
    r->v = sim_xmalloc(sizeof(double) * (size_t)(r->nout + 1));
    out = sim_xcalloc((size_t)r->nout + 1, sizeof *out);
    for (i = 0; i < r->nout; i++) r->v[i] = NAN;
    for (i = 0; i < G.nwatch; i++) {
        double d;
        int col = G.watch[i].col, match;
        char err[256];
        sim_buf cb;
        if (col >= r->nout) continue;
        if (sim_ref_read_double(G.c, G.watch[i].ref, &d) == 0) r->v[col] = d;
        sim_buf_init(&cb);
        if (sim_ref_check(G.c, G.watch[i].ref, NULL, NULL, &cb, &match, err, sizeof err) == 0 && cb.len) {
            free(out[col]);
            out[col] = cb.p;   /* 持ち主を移す */
        } else {
            sim_buf_free(&cb);
        }
    }
    sim_buf_init(&tb);
    for (i = 0; i < r->nout; i++) {
        if (out[i]) sim_buf_adds(&tb, out[i]);
        sim_buf_addc(&tb, 0);
        free(out[i]);
    }
    free(out);
    for (i = 0; i < nin; i++) {
        if (in[i]) sim_buf_adds(&tb, in[i]);
        sim_buf_addc(&tb, 0);
    }
    r->txt = tb.p;   /* 列が 0 個なら NULL */
    G.total++;
}

/* 記録のセルを idx に並べる（出力 0..nout-1、入力 nout..）。値がなければ "" */
static void rec_cells(const rec_row *r, const char **idx)
{
    const char *p = r->txt;
    int k;
    for (k = 0; k < r->nout + r->nin; k++) {
        idx[k] = p ? p : "";
        if (p) p += strlen(p) + 1;
    }
}

/* 入力の記録: in[col] を text に置き換える（同じステップで同じ列に何度も書いたら最後の値） */
static void rec_set_in(char **in, int *nin, int col, const char *text)
{
    if (col < 0) return;
    free(in[col]);
    in[col] = sim_xstrdup(text);
    if (col + 1 > *nin) *nin = col + 1;
}

/* ================================================================ 周期実行 */

static void set_error(const char *msg)
{
    snprintf(G.error, sizeof G.error, "%s", msg);
    fprintf(stderr, "sim gui: %s\n", msg);
    state_changed();
}

static void free_pend(pend_t *p)
{
    free(p->name);
    free(p->text);
    sim_ref_free(p->ref);
    sim_cellval_free(&p->val);
}

/* 1 ステップの入力 1 個（単発書き込み・固定・CSV の再生） */
typedef struct {
    int col;                  /* 記録の入力列（エクスポートの入力列の順） */
    int seq;                  /* 集めた順（同じ列の中では後のものが勝つ） */
    sim_ref *ref;
    const sim_cellval *val;
    const char *text;
    int play_row;             /* CSV の再生なら行番号（1 から）、違えば 0 */
} step_in_t;

static int step_in_cmp(const void *a, const void *b)
{
    const step_in_t *x = a, *y = b;
    if (x->col != y->col) return x->col < y->col ? -1 : 1;
    return x->seq < y->seq ? -1 : (x->seq > y->seq);
}

/* 1 ステップの入力を書き込み、書いたセルの元の文字列を in[列] に記録する。
 * /api/write の書き込み（単発・固定）も CSV の再生も、止まっているときを含めてここ（ステップの開始時）でだけ
 * メモリに反映する。保存した CSV を sim run で再実行したときと同じになるように、sim run が 1 行の入力列を
 * 左から順に 1 回ずつ書くのに合わせる:
 *   - 単発書き込み・固定・CSV の再生をまとめて、入力列の番号（エクスポートの列の順）の昇順に書く。
 *     受け付けた順や種類の順ではない（P1 の固定と P1_bit.no0 の単発のように重なる先があると結果が変わる）
 *   - 同じ列（同じ名前）への書き込みが何個かあれば、最後のもの（単発 < 固定 < 再生。単発は名前ごとに 1 個）
 *     だけを書く。記録は 1 列 1 セルなので、前のものも書くと '$' の確保が二重になる・長い文字列の残りが残るなど、
 *     再実行と合わなくなる
 *   - 空の値（空セル）は書かず、記録もしない */
static int apply_inputs_locked(char **in, int *nin)
{
    char err[1024];
    int i, j, failed = 0, npv = G.play_active ? G.play.nin : 0;
    int n = 0, cap = G.ninits + G.npend + G.nholds + (G.play_active ? G.play.nin : 0) + 1;
    step_in_t *v = sim_xcalloc((size_t)cap, sizeof *v);
    sim_cellval *pv = sim_xcalloc((size_t)(G.play_active ? G.play.nin : 0) + 1, sizeof *pv);
    for (i = 0; i < G.ninits; i++) {
        hold_t *h = &G.inits[i];
        if ((!G.init_every[i] && G.step != 0) || !sim_cellval_present(&h->val)) continue;
        v[n].col = h->col; v[n].seq = n; v[n].ref = h->ref; v[n].val = &h->val; v[n].text = h->text; n++;
    }
    for (i = 0; i < G.npend; i++) {
        pend_t *p = &G.pend[i];
        if (!sim_cellval_present(&p->val)) continue;
        v[n].col = p->col; v[n].seq = n; v[n].ref = p->ref; v[n].val = &p->val; v[n].text = p->text; n++;
    }
    for (i = 0; i < G.nholds; i++) {
        hold_t *h = &G.holds[i];
        if (!sim_cellval_present(&h->val)) continue;
        v[n].col = h->col; v[n].seq = n; v[n].ref = h->ref; v[n].val = &h->val; v[n].text = h->text; n++;
    }
    if (G.play_active && G.play_pos < G.play.nrows) {
        char **row = G.play.cells[G.play_pos];
        for (i = 0; i < G.play.nin; i++) {
            if (!row[i] || !G.play_refs[i]) continue;
            if (sim_parse_cell(row[i], strlen(row[i]), &pv[i], err, sizeof err)) {
                char m[1200];
                snprintf(m, sizeof m, "CSV %d 行目のデータ、入力 '%.128s' 値 '%.128s': %.800s",
                         G.play_pos + 1, G.play.names[i], row[i], err);
                set_error(m);
                failed = 1;
                goto done;
            }
            if (!sim_cellval_present(&pv[i])) continue;
            v[n].col = G.play_col_ids[i]; v[n].seq = n; v[n].ref = G.play_refs[i]; v[n].val = &pv[i];
            v[n].text = row[i]; v[n].play_row = G.play_pos + 1; n++;
        }
    }
    qsort(v, (size_t)n, sizeof *v, step_in_cmp);
    /* 型・値の検証をすべて済ませてから書く。メモリ依存の失敗は書く時点で分かる。 */
    for (int pass = 0; pass < 2 && !failed; pass++) {
        for (i = 0; i < n; i = j) {
            step_in_t *w;
            for (j = i + 1; j < n && v[j].col == v[i].col; j++) {}
            w = &v[j - 1];   /* 同じ列の最後のもの */
            if (pass == 0 ? sim_ref_check_value(w->ref, w->val, err, sizeof err) :
                            sim_ref_write(G.c, w->ref, w->val, err, sizeof err)) {
                char m[1200];
                int row = w->play_row ? w->play_row : (G.play_active ? G.play_pos + 1 : 0);
                if (row) {
                    snprintf(m, sizeof m, "CSV %d 行目のデータ、入力 '%.128s' 値 '%.128s': %.800s",
                             row, G.in_cols[w->col], w->text, err);
                } else {
                    snprintf(m, sizeof m, "入力 '%.128s' 値 '%.128s': %.800s",
                             G.in_cols[w->col], w->text, err);
                }
                set_error(m);
                failed = 1;
                break;
            }
            if (pass == 1) rec_set_in(in, nin, w->col, w->text);
        }
    }
done:
    free(v);
    for (i = 0; i < npv; i++) sim_cellval_free(&pv[i]);
    free(pv);
    if (G.npend) {
        for (i = 0; i < G.npend; i++) free_pend(&G.pend[i]);
        G.npend = 0;
        state_changed();   /* state の pending が空になる */
    }
    if (failed) {
        G.need_reset = 1;
        G.running = 0;
        G.budget = 0;
        G.play_active = 0;
        state_changed();
        values_changed();   /* 書き込み途中の失敗でメモリが変わった可能性がある */
        return -1;
    }
    if (G.play_active) G.play_pos++;
    return 0;
}

static void eval_triggers_locked(void)
{
    int i, matched = 0;
    if (!G.trig_enabled || G.ntrigs <= 0) return;
    if (G.trig_armed) {
        if (G.trig_countdown > 0) G.trig_countdown--;
        if (G.trig_countdown == 0) {
            G.trig_armed = 0;
            G.running = 0;
            G.budget = 0;
            state_changed();
            values_changed();
        }
        return;
    }
    for (i = 0; i < G.ntrigs; i++) {
        trig_cond_t *t = &G.trigs[i];
        double v = 0;
        int ok = 0;
        /* 読み取れない条件は不成立として扱い、AND 判定の必要条件から除外しない */
        if (!t->ref || sim_ref_read_double(G.c, t->ref, &v) != 0) continue;
        switch (t->op) {
        case TRIG_EQ: ok = (v == t->value); break;
        case TRIG_NE: ok = (v != t->value); break;
        case TRIG_GT: ok = (v > t->value); break;
        case TRIG_GE: ok = (v >= t->value); break;
        case TRIG_LT: ok = (v < t->value); break;
        case TRIG_LE: ok = (v <= t->value); break;
        case TRIG_CHANGED: ok = (t->has_prev && v != t->prev); break;
        }
        t->prev = v;
        t->has_prev = 1;
        if (ok) matched++;
    }
    if (G.trig_or ? matched > 0 : matched == G.ntrigs) {
        G.trig_fired = 1;
        G.trig_fired_step = G.step;
        snprintf(G.trig_summary, sizeof G.trig_summary, "ステップ %llu でトリガ成立", (unsigned long long)G.step);
        if (G.trig_post_steps == 0) {
            G.running = 0;
            G.budget = 0;
        } else {
            G.trig_armed = 1;
            G.trig_countdown = G.trig_post_steps;
        }
        state_changed();
        values_changed();
    }
}

static void do_step_locked(void)
{
    char err[1024];
    int in_cap = G.nin_cols;
    char **in = sim_xcalloc((size_t)in_cap + 1, sizeof *in);
    int i, nin = 0;
    if (apply_inputs_locked(in, &nin)) {
        for (i = 0; i < in_cap; i++) free(in[i]);
        free(in);
        return;
    }
    if ((G.trace_enabled || G.nww > 0) && G.b->trace_begin_cycle)
        G.b->trace_begin_cycle(G.b, (uint32_t)(G.step + 1));
    if (sim_ctx_func(G.c) && sim_ctx_call(G.c, err, sizeof err)) {
        if (G.dbg_aborted) {
            G.dbg_aborted = 0;
            for (i = 0; i < in_cap; i++) free(in[i]);
            free(in);
            return;
        }
        char msg[1200];
        snprintf(msg, sizeof msg, "%s リセットしてからやり直してください。", err);
        set_error(msg);
        G.need_reset = 1;
        G.running = 0;
        G.budget = 0;
        G.play_active = 0;
        if (G.trace_enabled) G.trace_ver++;
        state_changed();
        values_changed();   /* 入力と関数の途中までの実行でメモリが変わっている */
        for (i = 0; i < in_cap; i++) free(in[i]);
        free(in);
        return;
    }
    G.step++;
    if (G.trace_enabled || G.nww > 0) G.trace_ver++;
    rec_push(G.step, in, nin);
    eval_triggers_locked();
    for (i = 0; i < in_cap; i++) free(in[i]);
    free(in);
    if (G.play_active && G.play_pos >= G.play.nrows) {
        G.play_active = 0;
        G.running = 0;
        G.budget = 0;
        state_changed();
    }
}

/* 実行中の 1 周期の長さ（ナノ秒）。speed > 0 のときだけ使う */
static uint64_t interval_ns_locked(void) { return (uint64_t)(G.period_ms / G.speed * 1e6); }

/* 予定からこれ以上遅れたら「追いつけない」とみなす幅（ナノ秒）。4 周期ぶん、最低 20ms。
 * これより小さい遅れ（OS の起床の遅れ、たまたま重かった 1 ステップ）は、次のステップを待たずに始めて取り戻す。
 * 1 回の遅れで予定を捨てると、そのたびに実時間からずれ、オーバーランの表示も点きっぱなしになる
 * （何もしていない Mac でも起床が 5ms 遅れることがあり、周期 5ms では 1 周期ぶんの遅れは珍しくない）。
 * 計算そのものが周期に間に合わないときは遅れが積み上がるので、数ステップでこの幅を超える */
static uint64_t overrun_limit_ns(uint64_t interval)
{
    uint64_t lim = interval * 4;
    return lim < 20000000ULL ? 20000000ULL : lim;
}

/* G.mu をロックしたまま呼ぶ。期限 deadline まで、または G.cv の通知（/api/control などの制御要求）まで待つ。
 * 期限の SIM_COND_WAIT_SLACK_NS 手前までは条件変数で待ち（通知ですぐ起きる）、残りはロックを外して
 * sim_sleep_until_ns で高精度に待つ（この間の通知は残りの短い時間だけ遅れて効く）。
 * 条件変数の 1 回の待ちは最大 1 秒に区切る（POSIX の時間切れは実時間の時計なので、時計が戻されても待ちすぎない）。
 * 早く戻ることがあるので、呼び出し側は戻るたびに状態と期限を確かめ直す */
static void wait_until_locked(uint64_t deadline)
{
    uint64_t now = sim_now_ns(), left;
    if (now >= deadline) return;
    left = deadline - now;
    if (left > SIM_COND_WAIT_SLACK_NS + 1000000ULL) {
        uint64_t ms = (left - SIM_COND_WAIT_SLACK_NS) / 1000000ULL;
        if (ms > 1000) ms = 1000;
        sim_cond_wait(G.cv, G.mu, (int)ms);
    } else {
        sim_mutex_unlock(G.mu);
        sim_sleep_until_ns(deadline);
        sim_mutex_lock(G.mu);
    }
}

/* 周期実行のスレッド。G.mu を持ったまま動き、ステップの間と待機中だけ外す。
 * 待機中に制御要求（run/pause/step/reset、speed・periodMs・func の変更、CSV の読み込み）が来ると
 * すぐに起きて、実行状態と期限を確かめ直す:
 *   - pause・step・reset（running が 0、budget が残っている）: 待つのをやめて先頭に戻る（step はすぐ実行する）
 *   - speed を 0（最速）にした: すぐに次のステップを始める
 *   - 周期・速度を変えた: 次の期限を「前のステップの予定時刻 + 新しい間隔」にする。もう過ぎていればすぐ始める
 *     （変更による遅れなのでオーバーランにはしない）
 *   - 記録をやり直した（reset、関数の変更、CSV の読み込み。G.epoch が変わる）で実行中なら、すぐに 1 ステップ目を始め、
 *     そこから数え直す
 *   - それ以外（書き込み、実行中の run など）: 期限は変えずに待ち続ける */
static void sim_loop(void *arg)
{
    uint64_t next = sim_now_ns(), last_overrun = 0, last_yield = sim_now_ns();
    (void)arg;
    sim_mutex_lock(G.mu);
    for (;;) {
        if (G.budget > 0) {
            do_step_locked();
            if (G.budget > 0) G.budget--;
            if (G.budget == 0) state_changed();
            /* 続けて回る間も HTTP のスレッド（pause など）に順番を譲る。ロックを離してすぐ取り直すだけでは
             * 譲れないことがあるので、5ms に 1 回は 1ms 寝る（最速のときと同じ） */
            sim_mutex_unlock(G.mu);
            if (sim_now_ns() - last_yield > 5000000ULL) { sim_sleep_ms(1); last_yield = sim_now_ns(); }
            sim_mutex_lock(G.mu);
            next = sim_now_ns();
            continue;
        }
        if (!G.running) {
            /* 止まっている間の書き込みは反映待ちのまま。次のステップの開始時に入力として書いて記録する */
            sim_cond_wait(G.cv, G.mu, 50);
            next = sim_now_ns();
            continue;
        }
        do_step_locked();
        if (G.speed > 0) {
            uint64_t interval = interval_ns_locked();
            uint64_t now = sim_now_ns(), epoch = G.epoch;
            next += interval;
            if (now > next + overrun_limit_ns(interval)) {
                /* 追いつけない: 取り戻すのをあきらめ、いまの時刻から数え直す */
                if (!G.overrun) { G.overrun = 1; state_changed(); }
                last_overrun = now;
                next = now;
            } else if (G.overrun && now - last_overrun > 1000000000ULL) {
                G.overrun = 0;
                state_changed();
            }
            /* 遅れを取り戻している間（期限がもう過ぎている）は待たないので、ロックを離す機会がない。
             * HTTP のスレッドが止まらないよう、ここで順番を譲る（最速のときと同じく、5ms に 1 回は 1ms 寝る） */
            if (now >= next) {
                sim_mutex_unlock(G.mu);
                if (now - last_yield > 5000000ULL) { sim_sleep_ms(1); last_yield = sim_now_ns(); }
                sim_mutex_lock(G.mu);
            } else {
                last_yield = now;   /* これから待つ。待っている間はロックを離す */
            }
            /* 期限まで待つ。制御要求で起きたら状態と期限を確かめ直す */
            for (;;) {
                if (!G.running || G.budget > 0 || G.speed <= 0) break;
                if (G.epoch != epoch) { next = sim_now_ns(); break; }
                if (interval_ns_locked() != interval) {
                    uint64_t ni = interval_ns_locked();
                    next = next - interval + ni;   /* 前のステップの予定時刻 + 新しい間隔 */
                    interval = ni;
                    now = sim_now_ns();
                    if (next < now) next = now;
                }
                if (sim_now_ns() >= next) break;
                wait_until_locked(next);
            }
        } else {
            uint64_t now = sim_now_ns();
            if (G.overrun) { G.overrun = 0; state_changed(); }
            if (now - last_yield > 5000000ULL) {
                sim_mutex_unlock(G.mu);
                sim_sleep_ms(1);
                sim_mutex_lock(G.mu);
                last_yield = sim_now_ns();
            } else {
                sim_mutex_unlock(G.mu);
                sim_mutex_lock(G.mu);
            }
            next = sim_now_ns();
        }
    }
}

/* ================================================================ JSON の部品 */

static void json_holds(sim_buf *b)
{
    int i;
    sim_buf_addc(b, '[');
    for (i = 0; i < G.nholds; i++) {
        /* pending と同じく書いたセルの文字列のまま返す（数値にすると 2^53 を超える整数が丸まり、0x78 が 120 になる） */
        if (i) sim_buf_addc(b, ',');
        sim_buf_adds(b, "{\"name\":");
        sim_buf_json_str(b, G.holds[i].name);
        sim_buf_adds(b, ",\"value\":");
        sim_buf_json_str(b, G.holds[i].text);
        sim_buf_addc(b, '}');
    }
    sim_buf_addc(b, ']');
}

/* 反映待ちの単発書き込み。value は書いたセルの文字列 */
static void json_pending(sim_buf *b)
{
    int i;
    sim_buf_addc(b, '[');
    for (i = 0; i < G.npend; i++) {
        if (i) sim_buf_addc(b, ',');
        sim_buf_adds(b, "{\"name\":");
        sim_buf_json_str(b, G.pend[i].name);
        sim_buf_adds(b, ",\"value\":");
        sim_buf_json_str(b, G.pend[i].text);
        sim_buf_addc(b, '}');
    }
    sim_buf_addc(b, ']');
}

static void json_state(sim_buf *b)
{
    sim_buf_printf(b, "{\"running\":%s,\"step\":%llu,\"speed\":", G.running || G.budget ? "true" : "false",
                   (unsigned long long)G.step);
    sim_buf_json_num(b, G.speed);
    sim_buf_printf(b, ",\"initStale\":%s", G.init_stale ? "true" : "false");
    sim_buf_adds(b, ",\"inits\":[");
    for (int i = 0; i < G.ninits; i++) {
        if (i) sim_buf_addc(b, ',');
        sim_buf_adds(b, "{\"name\":"); sim_buf_json_str(b, G.inits[i].name);
        sim_buf_adds(b, ",\"value\":"); sim_buf_json_str(b, G.inits[i].text);
        sim_buf_printf(b, ",\"mode\":\"%s\"}", G.init_every[i] ? "every" : "once");
    }
    sim_buf_addc(b, ']');
    sim_buf_adds(b, ",\"holds\":");
    json_holds(b);
    sim_buf_printf(b, ",\"overrun\":%s,\"periodMs\":", G.overrun ? "true" : "false");
    sim_buf_json_num(b, G.period_ms);
    sim_buf_adds(b, ",\"func\":");
    sim_buf_json_str(b, G.func);
    sim_buf_printf(b, ",\"playback\":%s,\"error\":", G.play_active ? "true" : "false");
    sim_buf_json_str(b, G.error);
    sim_buf_printf(b, ",\"needReset\":%s", G.need_reset ? "true" : "false");
    sim_buf_adds(b, ",\"dropped\":[");
    sim_buf_add(b, G.dropped.p ? G.dropped.p : "", G.dropped.len);
    sim_buf_adds(b, "],\"pending\":");
    json_pending(b);
    sim_buf_printf(b, ",\"trigger\":{\"enabled\":%s,\"fired\":%s,\"firedStep\":%llu,\"summary\":",
                   G.trig_enabled ? "true" : "false",
                   G.trig_fired ? "true" : "false", (unsigned long long)G.trig_fired_step);
    sim_buf_json_str(b, G.trig_summary);
    /* step の残り（0 でなければ step を実行中。running も真になる） */
    sim_buf_printf(b, "},\"stepsLeft\":%llu}", (unsigned long long)G.budget);
}

static void json_watch_names(sim_buf *b)
{
    int i;
    sim_buf_addc(b, '[');
    for (i = 0; i < G.nwatch; i++) {
        if (i) sim_buf_addc(b, ',');
        sim_buf_json_str(b, G.watch[i].name);
    }
    sim_buf_addc(b, ']');
}

/* 監視変数の現在値（ステップは進めない）。読めなければ null */
static void json_values(sim_buf *b)
{
    int i;
    sim_buf_printf(b, "{\"step\":%llu,\"names\":", (unsigned long long)G.step);
    json_watch_names(b);
    sim_buf_adds(b, ",\"values\":[");
    for (i = 0; i < G.nwatch; i++) {
        double d;
        if (i) sim_buf_addc(b, ',');
        if (sim_ref_read_double(G.c, G.watch[i].ref, &d) == 0) sim_buf_json_num(b, d);
        else sim_buf_adds(b, "null");
    }
    sim_buf_adds(b, "]}");
}

static void json_hello(sim_buf *b)
{
    sim_buf_adds(b, "{\"periodMs\":");
    sim_buf_json_num(b, G.period_ms);
    sim_buf_adds(b, ",\"func\":");
    sim_buf_json_str(b, G.func);
    sim_buf_adds(b, ",\"names\":");
    json_watch_names(b);
    sim_buf_addc(b, '}');
}

/* ================================================================ HTTP */

typedef struct {
    char method[16];
    char path[2048];
    char query[4096];
    char *body;
    size_t body_len;
} req_t;

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *s, size_t n, char *out, size_t on)
{
    size_t i, k = 0;
    for (i = 0; i < n && k + 1 < on; i++) {
        if (s[i] == '%' && i + 2 < n && hexval(s[i + 1]) >= 0 && hexval(s[i + 2]) >= 0) {
            out[k++] = (char)(hexval(s[i + 1]) * 16 + hexval(s[i + 2]));
            i += 2;
        } else if (s[i] == '+') out[k++] = ' ';
        else out[k++] = s[i];
    }
    out[k] = 0;
}

static int query_param(const char *q, const char *key, char *out, size_t on)
{
    size_t kl = strlen(key);
    const char *p = q;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg >= kl + 1 && strncmp(p, key, kl) == 0 && p[kl] == '=') {
            url_decode(p + kl + 1, seg - kl - 1, out, on);
            return 1;
        }
        if (seg == kl && strncmp(p, key, kl) == 0) { out[0] = 0; return 1; }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    default: return "Internal Server Error";
    }
}

static void send_resp(sim_sock s, int code, const char *ctype, const char *body, size_t n, const char *extra)
{
    sim_buf h;
    sim_buf_init(&h);
    sim_buf_printf(&h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                       "Cache-Control: no-store\r\n"
                       "%sConnection: close\r\n\r\n",
                   code, status_text(code), ctype, n, extra ? extra : "");
    sim_send_all(s, h.p, h.len);
    if (n) sim_send_all(s, body, n);
    sim_buf_free(&h);
}

static void send_json(sim_sock s, int code, sim_buf *b)
{
    send_resp(s, code, "application/json; charset=utf-8", b->p ? b->p : "", b->len, NULL);
}

static void send_error(sim_sock s, int code, const char *msg)
{
    sim_buf b;
    sim_buf_init(&b);
    sim_buf_adds(&b, "{\"error\":");
    sim_buf_json_str(&b, msg);
    sim_buf_addc(&b, '}');
    send_json(s, code, &b);
    sim_buf_free(&b);
}

static int read_request(sim_sock s, req_t *r)
{
    sim_buf b;
    char tmp[8192];
    char *hend = NULL, *line, *p;
    size_t clen = 0, hlen;
    memset(r, 0, sizeof *r);
    sim_buf_init(&b);
    while (!hend) {
        long n = sim_recv(s, tmp, sizeof tmp);
        if (n <= 0) { sim_buf_free(&b); return -1; }
        sim_buf_add(&b, tmp, (size_t)n);
        hend = strstr(b.p, "\r\n\r\n");
        if (!hend && b.len > 65536) { sim_buf_free(&b); return -1; }
    }
    hlen = (size_t)(hend - b.p) + 4;
    /* 要求行 */
    line = b.p;
    p = strchr(line, ' ');
    if (!p) { sim_buf_free(&b); return -1; }
    snprintf(r->method, sizeof r->method, "%.*s", (int)(p - line), line);
    line = p + 1;
    p = strchr(line, ' ');
    if (!p) { sim_buf_free(&b); return -1; }
    {
        size_t ul = (size_t)(p - line);
        char *qm = memchr(line, '?', ul);
        if (qm) {
            snprintf(r->path, sizeof r->path, "%.*s", (int)(qm - line), line);
            snprintf(r->query, sizeof r->query, "%.*s", (int)(ul - (size_t)(qm - line) - 1), qm + 1);
        } else {
            snprintf(r->path, sizeof r->path, "%.*s", (int)ul, line);
        }
    }
    /* Content-Length */
    for (p = b.p; p < hend; ) {
        char *eol = strstr(p, "\r\n");
        if (!eol) break;
        if (eol - p > 15) {
            char key[16];
            int k;
            for (k = 0; k < 15; k++) key[k] = (char)((p[k] >= 'A' && p[k] <= 'Z') ? p[k] + 32 : p[k]);
            key[15] = 0;
            if (strncmp(key, "content-length:", 15) == 0) {
                /* 10 進の数字だけ（前後の空白は可）。読めない値を 0 や途中までの値にして本文を取り違えない */
                const char *q = p + 15, *qe = eol;
                uint64_t v;
                int rc;
                while (q < qe && (*q == ' ' || *q == '\t')) q++;
                while (qe > q && (qe[-1] == ' ' || qe[-1] == '\t')) qe--;
                if (q == qe || strspn(q, "0123456789") < (size_t)(qe - q)) { sim_buf_free(&b); return -3; }
                while (q + 1 < qe && *q == '0') q++;   /* 先頭の 0 は HTTP では 10 進のまま */
                rc = sim_parse_uint_n(q, (size_t)(qe - q), UINT64_MAX, &v);
                if (rc) { sim_buf_free(&b); return -2; }   /* 数字だけなので、失敗は 64 ビットを超える大きさ */
                clen = v > 64u * 1024u * 1024u ? (size_t)64u * 1024u * 1024u + 1u : (size_t)v;
            }
        }
        p = eol + 2;
    }
    if (clen > 64u * 1024u * 1024u) { sim_buf_free(&b); return -2; }
    while (b.len - hlen < clen) {
        long n = sim_recv(s, tmp, sizeof tmp);
        if (n <= 0) { sim_buf_free(&b); return -1; }
        sim_buf_add(&b, tmp, (size_t)n);
    }
    r->body = sim_xmalloc(clen + 1);
    memcpy(r->body, b.p + hlen, clen);
    r->body[clen] = 0;
    r->body_len = clen;
    sim_buf_free(&b);
    return 0;
}

/* ================================================================ API */

static void api_info(sim_sock s)
{
    sim_buf b;
    size_t i, n = sim_ctx_backend(G.c)->func_count(sim_ctx_backend(G.c));
    sim_buf_init(&b);
    sim_mutex_lock(G.mu);
    sim_buf_adds(&b, "{\"version\":\"" SIM_VERSION "\",\"backend\":");
    sim_buf_json_str(&b, G.b->name);
    sim_buf_adds(&b, ",\"periodMs\":");
    sim_buf_json_num(&b, G.period_ms);
    sim_buf_adds(&b, ",\"func\":");
    sim_buf_json_str(&b, G.func);
    sim_buf_adds(&b, ",\"functions\":[");
    for (i = 0; i < n; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_json_str(&b, G.b->func_at(G.b, i)->name);
    }
    sim_buf_printf(&b, "],\"traceSupported\":%s,\"state\":",
                   (G.b->src_file_count && G.b->trace_configure && G.b->src_file_count(G.b) > 0) ? "true" : "false");
    json_state(&b);
    sim_buf_addc(&b, '}');
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

typedef struct {
    sim_buf *out;
    const char *q;
    int limit, count;
    long visited;
} search_t;

static int scalar_t(const sim_type *t)
{
    return t && (t->kind == SIM_T_INT || t->kind == SIM_T_UINT || t->kind == SIM_T_BOOL ||
                 t->kind == SIM_T_FLOAT || t->kind == SIM_T_PTR);
}

/* members と部分一致検索が同じ子の列挙を使う。匿名階層は名前に含めない。 */
typedef void (*child_fn)(void *, const char *, const sim_type *);

static void children(const sim_type *t, const char *name, const char *sep, child_fn fn, void *arg)
{
    int i;
    if (!t) return;
    if (t->kind == SIM_T_STRUCT || t->kind == SIM_T_UNION) {
        for (i = 0; i < t->nmembers; i++) {
            const sim_member *m = &t->members[i];
            char tmp[1024];
            if (!m->name || !m->name[0]) {
                children(m->type, name, sep, fn, arg);
                continue;
            }
            if (snprintf(tmp, sizeof tmp, "%s%s%s", name, sep, m->name) < (int)sizeof tmp)
                fn(arg, tmp, m->type);
        }
    } else if (t->kind == SIM_T_ARRAY) {
        uint32_t k, n = t->count > 256 ? 256 : t->count;
        for (k = 0; k < n; k++) {
            char tmp[1024];
            if (snprintf(tmp, sizeof tmp, "%s[%u]", name, k) < (int)sizeof tmp)
                fn(arg, tmp, t->target);
        }
    }
}

typedef struct { sim_buf *out; int first; } names_t;

static void child_name(void *arg, const char *name, const sim_type *t)
{
    names_t *ns = arg;
    char err[1024];
    sim_ref *r = sim_ref_parse_symbol(G.c, name, err, sizeof err);
    (void)t;
    /* 式の長さや対応していない値渡し等で解決不能な名前を載せない。 */
    if (!r) return;
    sim_ref_free(r);
    if (!ns->first) sim_buf_addc(ns->out, ',');
    ns->first = 0;
    sim_buf_json_str(ns->out, name);
}

static int symbol_entry(search_t *st, const char *name)
{
    char tn[256], err[1024];
    sim_ref *r = sim_ref_parse_symbol(G.c, name, err, sizeof err);
    const sim_type *t;
    names_t ns = {st->out, 1};
    if (!r || sim_ref_prefix(r)) { sim_ref_free(r); return 0; }
    t = sim_ref_type(r);
    if (st->count) sim_buf_addc(st->out, ',');
    st->count++;
    sim_type_display(t, tn, sizeof tn);
    sim_buf_adds(st->out, "{\"name\":");
    sim_buf_json_str(st->out, name);
    sim_buf_adds(st->out, ",\"type\":");
    sim_buf_json_str(st->out, tn);
    sim_buf_printf(st->out, ",\"size\":%u,\"kind\":\"%s\",\"writable\":%s,\"members\":[", t ? t->size : 0,
                   sim_type_kind_name(t), sim_ref_writable(r) && scalar_t(t) ? "true" : "false");
    if (t && t->kind == SIM_T_PTR && t->target &&
        (t->target->kind == SIM_T_STRUCT || t->target->kind == SIM_T_UNION))
        children(t->target, name, "->", child_name, &ns);
    else
        children(t, name, ".", child_name, &ns);
    sim_buf_adds(st->out, "]}");
    sim_ref_free(r);
    return 1;
}

typedef struct { search_t *st; int depth; } walk_t;
static void search_rec(search_t *st, const char *name, const sim_type *t, int depth);

static void search_child(void *arg, const char *name, const sim_type *t)
{
    walk_t *w = arg;
    search_rec(w->st, name, t, w->depth + 1);
}

static void search_rec(search_t *st, const char *name, const sim_type *t, int depth)
{
    walk_t w = {st, depth};
    if (st->count >= st->limit || st->visited > 500000 || depth > 8) return;
    st->visited++;
    /* 完全一致は先に追加済み。部分一致の列挙では重複させない。 */
    if ((!st->q[0] || strcmp(name, st->q) != 0) && sim_strcasestr_found(name, st->q)) symbol_entry(st, name);
    children(t, name, ".", search_child, &w);
}

static void api_symbols(sim_sock s, req_t *r)
{
    char q[1024] = "", lim[32] = "";
    search_t st;
    sim_buf b;
    size_t i, n;
    const sim_func *f;
    query_param(r->query, "q", q, sizeof q);
    st.limit = 200;
    if (query_param(r->query, "limit", lim, sizeof lim) && lim[0]) {
        /* 1 以上の整数。上限 5000 を超える指定は 5000 件まで返す（件数の上限で、値の意味は変わらない） */
        uint64_t lv;
        int rc = sim_parse_uint(lim, UINT64_MAX, &lv);
        if (rc == SIM_NUM_RANGE) lv = UINT64_MAX;
        else if (rc || lv == 0) { send_error(s, 400, "limit は 1 以上の整数にしてください"); return; }
        st.limit = lv > 5000 ? 5000 : (int)lv;
    }
    if (st.limit > 5000) st.limit = 5000;
    st.q = q;
    st.count = 0;
    st.visited = 0;
    sim_buf_init(&b);
    st.out = &b;
    sim_buf_addc(&b, '[');
    sim_mutex_lock(G.mu);
    /* 完全な式は走査の深さ・要素数・訪問数の制限より先に解決する。 */
    if (q[0]) symbol_entry(&st, q);
    f = sim_ctx_func(G.c);
    if (f) {
        int k;
        for (k = 0; k < f->nparams; k++) {
            char tmp[512];
            snprintf(tmp, sizeof tmp, "@%s", f->param_names[k] ? f->param_names[k] : "?");
            search_rec(&st, tmp, f->param_types[k], 0);
        }
        if (f->ret && f->ret->kind != SIM_T_VOID) {
            char tmp[512];
            snprintf(tmp, sizeof tmp, "%s@@", f->name);
            search_rec(&st, tmp, f->ret, 0);
        }
    }
    n = sim_ctx_sym_count(G.c);
    for (i = 0; i < n && st.count < st.limit; i++)
        search_rec(&st, sim_ctx_sym_name(G.c, i), sim_ctx_sym_type(G.c, i), 0);
    sim_mutex_unlock(G.mu);
    sim_buf_addc(&b, ']');
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void free_watch(void)
{
    int i;
    for (i = 0; i < G.nwatch; i++) { free(G.watch[i].name); sim_ref_free(G.watch[i].ref); }
    free(G.watch);
    G.watch = NULL;
    G.nwatch = 0;
}

/* 名前の一覧を監視に設定（append なら追加）。errors に結果を書く */
static void set_watch_locked(const char *const *names, int n, int append, sim_buf *errs)
{
    int i, j;
    char err[1024];
    int first = 1;
    if (!append) free_watch();
    for (i = 0; i < n; i++) {
        sim_ref *r;
        int dup = 0;
        for (j = 0; j < G.nwatch; j++) if (strcmp(G.watch[j].name, names[i]) == 0) dup = 1;
        if (dup) continue;
        r = sim_ref_parse(G.c, names[i], err, sizeof err);
        if (!r || sim_ref_prefix(r) == '$') {
            if (r) { snprintf(err, sizeof err, "'%s': '$' は監視できません", names[i]); sim_ref_free(r); }
            if (errs) {
                if (!first) sim_buf_addc(errs, ',');
                first = 0;
                sim_buf_adds(errs, "{\"name\":");
                sim_buf_json_str(errs, names[i]);
                sim_buf_adds(errs, ",\"message\":");
                sim_buf_json_str(errs, err);
                sim_buf_addc(errs, '}');
            }
            continue;
        }
        G.watch = sim_xrealloc(G.watch, (size_t)(G.nwatch + 1) * sizeof *G.watch);
        G.watch[G.nwatch].name = sim_xstrdup(names[i]);
        G.watch[G.nwatch].ref = r;
        G.watch[G.nwatch].col = col_index(&G.out_cols, &G.nout_cols, names[i]);
        G.nwatch++;
    }
    G.watch_ver++;
    values_changed();
}

static sj_value *parse_body(sim_sock s, req_t *r)
{
    char err[256];
    sj_value *v = sj_parse(r->body, r->body_len, err, sizeof err);
    if (!v || v->type != SJ_OBJ) {
        send_error(s, 400, v ? "本文は JSON のオブジェクトにしてください" : err);
        sj_free(v);
        return NULL;
    }
    return v;
}

static void api_watch(sim_sock s, req_t *r)
{
    sj_value *v = parse_body(s, r), *arr, *it;
    const char **names;
    int n = 0;
    sim_buf b, errs;
    if (!v) return;
    arr = sj_get(v, "names");
    if (!arr || arr->type != SJ_ARR) { send_error(s, 400, "\"names\" に変数名の配列を指定してください"); sj_free(v); return; }
    names = sim_xcalloc(arr->nchild + 1, sizeof *names);
    for (it = arr->child; it; it = it->next) if (it->type == SJ_STR) names[n++] = it->str;
    sim_buf_init(&b);
    sim_buf_init(&errs);
    sim_mutex_lock(G.mu);
    set_watch_locked(names, n, 0, &errs);
    sim_buf_adds(&b, "{\"names\":");
    json_watch_names(&b);
    sim_buf_adds(&b, ",\"errors\":[");
    sim_buf_add(&b, errs.p ? errs.p : "", errs.len);
    sim_buf_adds(&b, "]}");
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
    sim_buf_free(&errs);
    free(names);
    sj_free(v);
}

static void free_hold(hold_t *h)
{
    free(h->name);
    free(h->text);
    sim_ref_free(h->ref);
    sim_cellval_free(&h->val);
}

/* 名前 name の反映待ちを捨てる */
static void drop_pending_locked(const char *name)
{
    int i;
    for (i = 0; i < G.npend; i++) {
        if (strcmp(G.pend[i].name, name) == 0) {
            free_pend(&G.pend[i]);
            memmove(&G.pend[i], &G.pend[i + 1], (size_t)(G.npend - i - 1) * sizeof *G.pend);
            G.npend--;
            return;
        }
    }
}

/* JSON の数値の表記が整数（-?数字だけ）か */
static int is_int_literal(const char *s, size_t n)
{
    size_t i = 0;
    if (!s || n == 0) return 0;
    if (s[0] == '-') i = 1;
    if (i == n) return 0;
    for (; i < n; i++) if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

/* /api/write と /api/init の共通検査。失敗時は所有物を残さない。 */
static int prepare_input(const char *name, const char *text, sim_ref **ref, sim_cellval *cv, char *err, size_t len)
{
    *ref = sim_ref_parse(G.c, name, err, len);
    if (!*ref) return -1;
    if (!sim_ref_writable(*ref)) snprintf(err, len, "'%s' には書き込めません", name);
    else if (strchr(text, '\r') || strchr(text, '\n')) snprintf(err, len, "値に改行は使えません");
    else {
        if (sim_parse_cell(text, strlen(text), cv, err, len)) { sim_ref_free(*ref); return -1; }
        if (!sim_ref_check_value(*ref, cv, err, len)) return 0;
        sim_cellval_free(cv);
    }
    sim_ref_free(*ref);
    return -1;
}

/* once の name/value を重複数も含めて比較する。並び順と every は無視する。 */
static int same_once(const hold_t *items, const int *every, int n)
{
    int old_n = 0, new_n = 0, same = 1;
    int *matched = sim_xcalloc(n + 1, sizeof *matched);
    for (int i = 0; i < n; i++) if (!every[i]) new_n++;
    for (int i = 0; i < G.ninits; i++) {
        if (G.init_every[i]) continue;
        old_n++;
        int j;
        for (j = 0; j < n; j++) {
            if (!every[j] && !matched[j] && !strcmp(G.inits[i].name, items[j].name) &&
                !strcmp(G.inits[i].text, items[j].text)) { matched[j] = 1; break; }
        }
        if (j == n) same = 0;
    }
    free(matched);
    return same && old_n == new_n;
}

static void api_init(sim_sock sock, req_t *r)
{
    sj_value *doc = parse_body(sock, r), *arr, *it;
    hold_t *items;
    int *every, n = 0;
    sim_buf errors;
    char err[1024];
    if (!doc) return;
    arr = sj_get(doc, "values");
    if (!arr || arr->type != SJ_ARR) { send_error(sock, 400, "values は配列にしてください"); sj_free(doc); return; }
    items = sim_xcalloc(arr->nchild + 1, sizeof *items);
    every = sim_xcalloc(arr->nchild + 1, sizeof *every);
    sim_buf_init(&errors);
    sim_mutex_lock(G.mu);
    for (it = arr->child; it; it = it->next) {
        const char *name = sj_get_str(it, "name", ""), *text = sj_get_str(it, "value", NULL);
        const char *mode = sj_get_str(it, "mode", "");
        err[0] = 0;
        if (G.need_reset) snprintf(err, sizeof err, "リセットが必要です");
        else if (!*name || !text || (strcmp(mode, "once") && strcmp(mode, "every"))) snprintf(err, sizeof err, "name・value・mode が不正です");
        else if (!prepare_input(name, text, &items[n].ref, &items[n].val, err, sizeof err)) {
            items[n].name = sim_xstrdup(name); items[n].text = sim_xstrdup(text);
            every[n++] = !strcmp(mode, "every");
            continue;
        }
        if (errors.len) sim_buf_addc(&errors, ',');
        sim_buf_adds(&errors, "{\"name\":"); sim_buf_json_str(&errors, name);
        sim_buf_adds(&errors, ",\"message\":"); sim_buf_json_str(&errors, err); sim_buf_addc(&errors, '}');
    }
    if (!errors.len && !G.need_reset) {
        if (G.step != 0 && !same_once(items, every, n)) G.init_stale = 1;
        for (int i = 0; i < G.ninits; i++) free_hold(&G.inits[i]);
        free(G.inits); free(G.init_every);
        G.inits = items; G.init_every = every; G.ninits = n;
        for (int i = 0; i < n; i++) items[i].col = col_index(&G.in_cols, &G.nin_cols, items[i].name);
        state_changed();
    } else {
        for (int i = 0; i < n; i++) free_hold(&items[i]);
        free(items); free(every);
    }
    int need_reset_snap = G.need_reset;
    sim_mutex_unlock(G.mu);
    if (errors.len) {
        sim_buf out; sim_buf_init(&out); sim_buf_adds(&out, "{\"errors\":[");
        sim_buf_add(&out, errors.p, errors.len); sim_buf_adds(&out, "]}"); send_json(sock, 400, &out); sim_buf_free(&out);
    } else if (need_reset_snap) send_error(sock, 400, "リセットが必要です");
    else send_resp(sock, 200, "application/json", "{\"ok\":true}", 11, NULL);
    sim_buf_free(&errors); sj_free(doc);
}

/* 固定保存先へ一時ファイル経由で書く。呼び出し元で G.mu を保持する。 */
static int save_file_atomic(const char *path, const void *data, size_t len)
{
    char *tmp = sim_xmalloc(strlen(path) + 5);
    sprintf(tmp, "%s.tmp", path);
    int rc = sim_write_file(tmp, data, len);
    if (!rc) {
#ifdef _WIN32
        wchar_t *from = sim_win_wide(tmp), *to = sim_win_wide(path);
        rc = (!from || !to || !MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING)) ? -1 : 0;
        free(from); free(to);
#else
        rc = rename(tmp, path);
#endif
    }
    if (rc) sim_remove_file(tmp);
    free(tmp);
    return rc;
}

static void api_signals(sim_sock sock, req_t *r)
{
    sim_buf out;
    char *text = NULL;
    sim_buf_init(&out);
    sim_mutex_lock(G.mu);
    if (!strcmp(r->method, "POST")) {
        if (memchr(r->body, 0, r->body_len)) {
            sim_mutex_unlock(G.mu); send_error(sock, 400, "信号情報はテキストで送ってください"); return;
        }
        if (save_file_atomic(G.signals_path, r->body, r->body_len)) {
            sim_mutex_unlock(G.mu); send_error(sock, 500, "信号情報ファイルを保存できません"); return;
        }
        sim_buf_adds(&out, "{\"ok\":true,\"path\":"); sim_buf_json_str(&out, G.signals_path); sim_buf_addc(&out, '}');
    } else {
        size_t len = 0;
        errno = 0;
        text = sim_read_file(G.signals_path, &len);
        int exists = text != NULL || errno != ENOENT;
        sim_buf_adds(&out, "{\"path\":"); sim_buf_json_str(&out, G.signals_path);
        sim_buf_printf(&out, ",\"exists\":%s,\"text\":", exists ? "true" : "false");
        if (text) sim_buf_json_strn(&out, text, len); else sim_buf_adds(&out, "null");
        sim_buf_adds(&out, ",\"error\":");
        sim_buf_json_str(&out, !text && exists ? "信号情報ファイルを読めません" : ""); sim_buf_addc(&out, '}');
    }
    sim_mutex_unlock(G.mu);
    send_json(sock, 200, &out); sim_buf_free(&out); free(text);
}

static void api_variants(sim_sock sock, req_t *r)
{
    sim_buf out;
    char err[1024] = "", *text = NULL;
    size_t len = 0;
    sj_value *doc = NULL;
    int exists = 0;
    sim_buf_init(&out);
    sim_mutex_lock(G.mu);
    if (!strcmp(r->method, "POST")) {
        doc = sj_parse(r->body, r->body_len, err, sizeof err);
        if (!doc || doc->type != SJ_OBJ || !sj_get(doc, "variants") || sj_get(doc, "variants")->type != SJ_ARR) {
            sj_free(doc); sim_mutex_unlock(G.mu); send_error(sock, 400, "variants 配列を持つ JSON オブジェクトが必要です"); return;
        }
        if (save_file_atomic(G.variants_path, r->body, r->body_len)) {
            sj_free(doc); sim_mutex_unlock(G.mu); send_error(sock, 500, "仕向ファイルを保存できません"); return;
        }
        sim_buf_adds(&out, "{\"ok\":true,\"path\":"); sim_buf_json_str(&out, G.variants_path); sim_buf_addc(&out, '}');
    } else {
        errno = 0;
        text = sim_read_file(G.variants_path, &len);
        exists = text != NULL || errno != ENOENT;
        if (text) doc = sj_parse(text, len, err, sizeof err);
        else if (exists) snprintf(err, sizeof err, "仕向ファイルを読めません");
        sim_buf_adds(&out, "{\"path\":"); sim_buf_json_str(&out, G.variants_path);
        sim_buf_printf(&out, ",\"exists\":%s,\"doc\":", exists ? "true" : "false");
        if (doc) sim_buf_add(&out, text, len); else sim_buf_adds(&out, "null");
        sim_buf_adds(&out, ",\"error\":"); sim_buf_json_str(&out, err); sim_buf_addc(&out, '}');
    }
    sim_mutex_unlock(G.mu);
    send_json(sock, 200, &out); sim_buf_free(&out); sj_free(doc); free(text);
}

/* 書き込みは止まっているときもすぐにはメモリへ反映しない。単発は反映待ち（名前ごとに最後の 1 個）、固定は固定の一覧に
 * 入れ、次のステップの開始時に apply_inputs_locked が入力列の順に書いて記録する（sim run が CSV の 1 行を処理するのと
 * 同じ規則なので、記録と保存した CSV の再実行が一致する）。値の検証はここで行い、だめなら 400 */
static void api_write(sim_sock s, req_t *r)
{
    sj_value *v = parse_body(s, r), *val;
    const char *name;
    char err[1024], num[64];
    const char *text = num;   /* 文字列はそのまま使う（長さで切り詰めない） */
    sim_ref *ref;
    sim_cellval cv;
    int hold, release, i;
    if (!v) return;
    name = sj_get_str(v, "name", NULL);
    if (!name) { send_error(s, 400, "\"name\" がありません"); sj_free(v); return; }
    release = sj_get_bool(v, "release", 0);
    hold = sj_get_bool(v, "hold", 0);
    sim_mutex_lock(G.mu);
    if (G.need_reset) {
        char msg[1400];
        snprintf(msg, sizeof msg, "%s リセットが必要です。", G.error);
        sim_mutex_unlock(G.mu);
        send_error(s, 400, msg);
        sj_free(v);
        return;
    }
    if (release) {
        for (i = 0; i < G.nholds; i++) {
            if (strcmp(G.holds[i].name, name) == 0) {
                free_hold(&G.holds[i]);
                memmove(&G.holds[i], &G.holds[i + 1], (size_t)(G.nholds - i - 1) * sizeof *G.holds);
                G.nholds--;
                break;
            }
        }
        drop_pending_locked(name);   /* 解除した名前の反映待ちも書かない */
        state_changed();
        sim_mutex_unlock(G.mu);
        send_resp(s, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, NULL);
        sj_free(v);
        return;
    }
    val = sj_get(v, "value");
    if (!val || (val->type != SJ_NUM && val->type != SJ_STR && val->type != SJ_BOOL)) {
        sim_mutex_unlock(G.mu);
        send_error(s, 400, "\"value\" に数値か文字列を指定してください");
        sj_free(v);
        return;
    }
    if (val->type == SJ_STR) text = val->str;
    else if (val->type == SJ_BOOL) snprintf(num, sizeof num, "%d", val->num != 0);
    else if (is_int_literal(val->raw, val->rawlen) && val->rawlen < sizeof num) {
        /* 整数はそのままの表記で読む（2^53 を超える整数を double に丸めて別の値にしない） */
        memcpy(num, val->raw, val->rawlen);
        num[val->rawlen] = 0;
    }
    else if (val->num == floor(val->num) && fabs(val->num) < 9e18) snprintf(num, sizeof num, "%lld", (long long)val->num);
    else snprintf(num, sizeof num, "%.17g", val->num);
    if (prepare_input(name, text, &ref, &cv, err, sizeof err)) {
        sim_mutex_unlock(G.mu); send_error(s, 400, err); sj_free(v); return;
    }
    if (hold) {
        hold_t *h = NULL;
        drop_pending_locked(name);   /* 後から固定したので、同じ名前の反映待ちは使われない */
        for (i = 0; i < G.nholds; i++) if (strcmp(G.holds[i].name, name) == 0) { h = &G.holds[i]; free_hold(h); break; }
        if (!h) {
            G.holds = sim_xrealloc(G.holds, (size_t)(G.nholds + 1) * sizeof *G.holds);
            h = &G.holds[G.nholds++];
        }
        h->name = sim_xstrdup(name);
        h->text = sim_xstrdup(text);
        h->ref = ref;
        h->val = cv;
        h->col = col_index(&G.in_cols, &G.nin_cols, name);
    } else {
        pend_t *p = NULL;
        for (i = 0; i < G.npend; i++) if (strcmp(G.pend[i].name, name) == 0) { p = &G.pend[i]; free_pend(p); break; }
        if (!p) {
            G.pend = sim_xrealloc(G.pend, (size_t)(G.npend + 1) * sizeof *G.pend);
            p = &G.pend[G.npend++];
        }
        p->name = sim_xstrdup(name);
        p->text = sim_xstrdup(text);
        p->ref = ref;
        p->val = cv;
        p->col = col_index(&G.in_cols, &G.nin_cols, name);
    }
    state_changed();
    sim_mutex_unlock(G.mu);
    send_resp(s, 200, "application/json; charset=utf-8", "{\"ok\":true}", 11, NULL);
    sj_free(v);
}

static void add_dropped(const char *name, const char *kind, const char *msg)
{
    if (G.dropped.len) sim_buf_addc(&G.dropped, ',');
    sim_buf_adds(&G.dropped, "{\"name\":");
    sim_buf_json_str(&G.dropped, name);
    sim_buf_printf(&G.dropped, ",\"kind\":\"%s\",\"message\":", kind);
    sim_buf_json_str(&G.dropped, msg);
    sim_buf_addc(&G.dropped, '}');
}

/* 引数・戻り値を参照している監視・固定は関数を変えたら解決し直す（リセット後も同じ手順を通す）。
 * 解決し直せないもの（新しい関数にない @引数、前の関数の戻り値など）は外して dropped に載せる。
 * 古い参照を残すと、前の関数の引数番号のまま新しい関数の別の引数を読み書きしてしまう */
static void reresolve_locked(void)
{
    int i, n;
    char err[1024];
    for (i = n = 0; i < G.nwatch; i++) {
        sim_ref *r = sim_ref_parse(G.c, G.watch[i].name, err, sizeof err);
        if (!r) {
            add_dropped(G.watch[i].name, "watch", err);
            free(G.watch[i].name);
            sim_ref_free(G.watch[i].ref);
            continue;
        }
        sim_ref_free(G.watch[i].ref);
        G.watch[i].ref = r;
        G.watch[n++] = G.watch[i];
    }
    G.nwatch = n;
    for (i = n = 0; i < G.nholds; i++) {
        sim_ref *r = sim_ref_parse(G.c, G.holds[i].name, err, sizeof err);
        if (r && !sim_ref_writable(r)) {
            snprintf(err, sizeof err, "'%s' には書き込めません", G.holds[i].name);
            sim_ref_free(r);
            r = NULL;
        }
        if (!r) {
            add_dropped(G.holds[i].name, "hold", err);
            free_hold(&G.holds[i]);
            continue;
        }
        sim_ref_free(G.holds[i].ref);
        G.holds[i].ref = r;
        G.holds[n++] = G.holds[i];
    }
    G.nholds = n;
    for (i = n = 0; i < G.ninits; i++) {
        sim_ref *r = sim_ref_parse(G.c, G.inits[i].name, err, sizeof err);
        if (r && !sim_ref_writable(r)) {
            snprintf(err, sizeof err, "'%s' には書き込めません", G.inits[i].name);
            sim_ref_free(r);
            r = NULL;
        }
        if (!r) {
            add_dropped(G.inits[i].name, "init", err);
            free_hold(&G.inits[i]);
            continue;
        }
        sim_ref_free(G.inits[i].ref);
        G.inits[i].ref = r;
        G.init_every[n] = G.init_every[i];
        G.inits[n++] = G.inits[i];
    }
    G.ninits = n;
    for (i = n = 0; i < G.ntrigs; i++) {
        sim_ref *r = sim_ref_parse(G.c, G.trigs[i].name, err, sizeof err);
        if (r && sim_ref_prefix(r) == '$') {
            snprintf(err, sizeof err, "'%s' はトリガ条件として読み取れません", G.trigs[i].name);
            sim_ref_free(r);
            r = NULL;
        }
        if (!r) {
            add_dropped(G.trigs[i].name, "trigger", err);
            free(G.trigs[i].name);
            sim_ref_free(G.trigs[i].ref);
            continue;
        }
        sim_ref_free(G.trigs[i].ref);
        G.trigs[i].ref = r;
        G.trigs[i].has_prev = 0;
        G.trigs[n++] = G.trigs[i];
    }
    G.ntrigs = n;
    G.watch_ver++;
    state_changed();
    values_changed();
}

/* 関数を探して対象にできるか確かめる（状態は変えない）。できなければ NULL と err */
static const sim_func *check_func_locked(const char *name, char *err, size_t errlen)
{
    const sim_func *f;
    if (strlen(name) >= sizeof G.func) {
        snprintf(err, errlen, "関数名 '%.64s...' が長すぎます（%u 文字まで）", name, (unsigned)sizeof G.func - 1);
        return NULL;
    }
    f = sim_ctx_find_func(G.c, name, err, errlen);
    if (!f || sim_ctx_check_func(f, err, errlen)) return NULL;
    return f;
}

/* 検証済みの関数に差し替える */
static void commit_func_locked(const char *name, const sim_func *f)
{
    char err[1024];
    if (sim_ctx_set_func(G.c, f, err, sizeof err)) { set_error(err); return; }  /* 検証済みなので起きない */
    snprintf(G.func, sizeof G.func, "%s", name);
    reresolve_locked();
}

/* 失敗したら以前の関数・引数・表示名をそのまま残す */
static int set_func_locked(const char *name, char *err, size_t errlen)
{
    const sim_func *f = check_func_locked(name, err, errlen);
    if (!f) return -1;
    commit_func_locked(name, f);
    return 0;
}

/* 未消化の単発書き込みを捨てる（リセット前の入力が次のステップに混ざらないように） */
static void discard_pending_locked(void)
{
    int i;
    for (i = 0; i < G.npend; i++) free_pend(&G.pend[i]);
    G.npend = 0;
}

static void free_cols(char ***cols, int *n)
{
    int i;
    for (i = 0; i < *n; i++) free((*cols)[i]);
    free(*cols);
    *cols = NULL;
    *n = 0;
}

/* 記録が空になったら（リセット・関数の変更・CSV の読み込み）、記録の列を組み直す。
 * 入力列は読み込んだ CSV の入力列をその順で先頭に、続けていま残っている固定（CSV にない名前）。
 * 出力列は監視の順。以前に書いた順の列番号を使い続けると、CSV の再生が CSV の入力列と違う順に書いてしまう */
static void rebuild_cols_locked(void)
{
    int i;
    free_cols(&G.in_cols, &G.nin_cols);
    free_cols(&G.out_cols, &G.nout_cols);
    /* 再生が終わった（または止めた）CSV の列は使わない。残しておくと、その後の手動の書き込みの順が変わる */
    if (G.play_active)
        for (i = 0; i < G.play_cols; i++) {
            /* Keep initialization and row inputs as distinct ordered columns,
               even with the same name, so partial array/string writes replay. */
            if (G.play.init_columns) {
                G.in_cols = sim_xrealloc(G.in_cols, (size_t)(G.nin_cols + 1) * sizeof *G.in_cols);
                G.play_col_ids[i] = G.nin_cols;
                G.in_cols[G.nin_cols++] = sim_xstrdup(G.play.names[i]);
            } else G.play_col_ids[i] = col_index(&G.in_cols, &G.nin_cols, G.play.names[i]);
        }
    for (i = 0; i < G.ninits; i++) G.inits[i].col = col_index(&G.in_cols, &G.nin_cols, G.inits[i].name);
    for (i = 0; i < G.nholds; i++) G.holds[i].col = col_index(&G.in_cols, &G.nin_cols, G.holds[i].name);
    for (i = 0; i < G.nwatch; i++) G.watch[i].col = col_index(&G.out_cols, &G.nout_cols, G.watch[i].name);
}

static void reset_locked(void)
{
    char err[1024];
    discard_pending_locked();
    if (G.b->reset(G.b, err, sizeof err)) {
        G.need_reset = 1;
        set_error(err);
    } else {
        G.need_reset = 0;
        G.error[0] = 0;
    }
    sim_ctx_clear_args(G.c);
    G.step = 0;
    G.init_stale = 0;
    G.overrun = 0;
    G.budget = 0;
    G.play_pos = 0;
    G.trig_armed = 0;
    G.trig_countdown = 0;
    G.trig_fired = 0;
    G.trig_fired_step = 0;
    G.trig_summary[0] = 0;
    for (int i = 0; i < G.ntrigs; i++) G.trigs[i].has_prev = 0;
    rec_clear();
    reresolve_locked();
    rebuild_cols_locked();   /* 記録が空なので、列は CSV の入力列と残った固定・監視だけから組み直す */
    state_changed();
    values_changed();
}

static void free_play_locked(void);

static void abort_dbg_pause_locked(void)
{
    if (!G.dbg_paused) return;
    G.dbg_aborted = 1;
    G.dbg_next_action = SIM_DBG_ABORT;
    sim_cond_broadcast(G.cv);
    while (G.dbg_paused) sim_cond_wait(G.cv, G.mu, 10);
}

static void api_control(sim_sock s, req_t *r)
{
    sj_value *v = parse_body(s, r);
    const char *cmd, *fn;
    char err[1024];
    sim_buf b;
    sj_value *x;
    const sim_func *nf = NULL;
    int have_speed = 0, have_period = 0;
    double speed = 0, period = 0;
    uint64_t steps = 1;
    if (!v) return;
    cmd = sj_get_str(v, "cmd", "");
    /* 先に全部確かめる。400 を返すときは何も変えない */
    if (cmd[0] && strcmp(cmd, "run") != 0 && strcmp(cmd, "pause") != 0 && strcmp(cmd, "step") != 0 &&
        strcmp(cmd, "reset") != 0) {
        snprintf(err, sizeof err, "cmd '%s' は分かりません（run / pause / step / reset）", cmd);
        send_error(s, 400, err);
        sj_free(v);
        return;
    }
    /* 数値も先に確かめる。範囲外の値を丸めたり切り詰めたりして別の値で動かさない */
    if ((x = sj_get(v, "speed"))) {
        if (x->type != SJ_NUM || !(x->num == 0 || (x->num >= 0.1 && x->num <= 100))) {
            send_error(s, 400, "\"speed\" は 0（最速）か 0.1〜100 の数値にしてください");
            sj_free(v);
            return;
        }
        have_speed = 1;
        speed = x->num;
    }
    if ((x = sj_get(v, "periodMs"))) {
        if (x->type != SJ_NUM || !(x->num >= 0.01 && x->num <= 60000)) {
            send_error(s, 400, "\"periodMs\" は 0.01〜60000 の数値にしてください");
            sj_free(v);
            return;
        }
        have_period = 1;
        period = x->num;
    }
    if ((x = sj_get(v, "steps"))) {
        /* double で正確に表せる整数（2^53 未満）だけ */
        if (x->type != SJ_NUM || x->num != floor(x->num) || x->num < 1 || x->num >= 9007199254740992.0) {
            send_error(s, 400, "\"steps\" は 1 以上の整数にしてください");
            sj_free(v);
            return;
        }
        steps = (uint64_t)x->num;
    }
    sim_mutex_lock(G.mu);
    if (G.need_reset && (strcmp(cmd, "run") == 0 || strcmp(cmd, "step") == 0)) {
        char msg[1400];
        snprintf(msg, sizeof msg, "%s リセットが必要です。", G.error);
        sim_mutex_unlock(G.mu);
        send_error(s, 400, msg);
        sj_free(v);
        return;
    }
    fn = sj_get_str(v, "func", NULL);
    if (fn && strcmp(fn, G.func) != 0) {
        nf = check_func_locked(fn, err, sizeof err);
        if (!nf) {
            sim_mutex_unlock(G.mu);
            send_error(s, 400, err);
            sj_free(v);
            return;
        }
    }
    if (!nf && !sim_ctx_func(G.c) && (strcmp(cmd, "run") == 0 || strcmp(cmd, "step") == 0)) {
        sim_mutex_unlock(G.mu);
        send_error(s, 400, "対象関数が未設定です。func で指定してください");
        sj_free(v);
        return;
    }
    if (!G.need_reset) G.error[0] = 0;
    G.dropped.len = 0;
    if (have_speed) G.speed = speed;
    if (have_period) G.period_ms = period;
    if (nf) {
        abort_dbg_pause_locked();
        /* 対象関数が変わったらターゲットをリセットして記録を区切る（前の関数の記録は消す）。
         * sim run は mod ブロックの初めにリセットするので、保存した CSV を再実行すると同じ結果になる */
        commit_func_locked(fn, nf);
        /* 読み込んだ CSV の入力列は前の関数で解決してあり、その mod 行も前の関数なので再生をやめる */
        free_play_locked();
        reset_locked();
    }
    if (strcmp(cmd, "run") == 0) G.running = 1;
    else if (strcmp(cmd, "pause") == 0) { G.running = 0; G.budget = 0; }
    else if (strcmp(cmd, "step") == 0) {
        G.running = 0;
        G.budget += steps;
    } else if (strcmp(cmd, "reset") == 0) {
        G.running = 0;
        abort_dbg_pause_locked();
        reset_locked();
    }
    state_changed();
    sim_buf_init(&b);
    if (strcmp(cmd, "step") == 0) {
        /* step は周期を待たずに続けて N 回実行する（周期実行のスレッドが budget を消化する）。
         * その場で終わるまで待って結果を返すが、待つのは最大 5 秒。終わらなければその時点の状態を返し、
         * 残りは続けて実行する（stepsLeft が 0 でなく running が真。pause で止められる）。
         * 先に受け付けた step の残りがあれば、その分も含めて終わるまで待つ */
        uint64_t t0 = sim_now_ns(), s0 = G.step, ep = G.epoch, target = G.step + G.budget;
        int timed_out = 0;
        for (;;) {
            uint64_t el;
            if (G.budget == 0 || G.step >= target || G.epoch != ep || G.dbg_paused) break;
            el = sim_now_ns() - t0;
            if (el >= 5000000000ULL) { timed_out = 1; break; }
            sim_cond_wait(G.cv, G.mu, 20);   /* 残りが 0 になれば通知で起きる。ほかの step の追加分は 20ms ごとに見る */
        }
        json_state(&b);
        b.len--;   /* 末尾の '}' の前に足す */
        sim_buf_printf(&b, ",\"stepsDone\":%llu,\"timedOut\":%s}",
                       (unsigned long long)(G.epoch == ep && G.step >= s0 ? G.step - s0 : 0),
                       timed_out ? "true" : "false");
    } else {
        json_state(&b);
    }
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
    sj_free(v);
}

static void free_play_locked(void)
{
    int i;
    for (i = 0; i < G.play_cols; i++) sim_ref_free(G.play_refs[i]);
    free(G.play_refs);
    free(G.play_col_ids);
    G.play_refs = NULL;
    G.play_col_ids = NULL;
    G.play_cols = 0;
    sim_csv_table_free(&G.play);
    G.play_active = 0;
    /* CSV の % 行による置換は、その CSV を手放すときに解除する */
    if (G.b && G.b->set_csv_stubs) { char e[64]; G.b->set_csv_stubs(G.b, NULL, NULL, 0, e, sizeof e); }
}

static void api_load_csv(sim_sock s, req_t *r)
{
    sim_csv_table t;
    char err[1024];
    int i;
    sim_buf b;
    const sim_func *nf = NULL, *f;
    sim_ref **refs;
    if (sim_csv_load_table(r->body, r->body_len, &t, err, sizeof err)) { send_error(s, 400, err); return; }
    sim_csv_table_expand_init(&t, G.b->csv_init);
    if (t.nrows == 0) {
        sim_csv_table_free(&t);
        send_error(s, 400, "再生するデータ行がありません（先頭の mod ブロック）");
        return;
    }
    /* 同じ名前（前後の空白を除いて完全一致）の入力列が複数あれば、何も変えずに 400。
     * GUI の記録は入力 1 名 = 1 列（同じステップで同じ列に書いたら最後の値）なので、sim run のように
     * 左から順に別々に書く動作を再現できず、保存した CSV とも往復しない。表記が違うだけで同じメモリを指す列
     * （P1 と P1_bit.no0 など）は別の列として受け付ける。出力列の同名・入力と出力の同名も受け付ける */
    for (i = 0; i < t.nin; i++) {
        int k;
        for (k = t.init_columns; k < i && strcmp(t.names[k], t.names[i]) != 0; k++) {}
        if (k < i && k >= t.init_columns && i >= t.init_columns) {
            char m[1200];
            snprintf(m, sizeof m,
                     "入力 %d 列目と %d 列目が同じ名前 '%.256s' です。GUI では同じ名前の入力列が複数ある CSV は"
                     "読み込めません（sim run では実行できます。左から順に書きます）",
                     k + 2, i + 2, t.names[i]);
            sim_csv_table_free(&t);
            send_error(s, 400, m);
            return;
        }
    }
    sim_mutex_lock(G.mu);
    /* 関数と入力列をすべて確かめてから差し替える。400 を返すときは以前の関数・再生・実行状態をそのまま残す */
    if (t.func[0] && strcmp(t.func, G.func) != 0) {
        nf = check_func_locked(t.func, err, sizeof err);
        if (!nf) {
            sim_mutex_unlock(G.mu);
            sim_csv_table_free(&t);
            send_error(s, 400, err);
            return;
        }
    }
    f = nf ? nf : sim_ctx_func(G.c);
    refs = sim_xcalloc((size_t)t.nin + 1, sizeof *refs);
    for (i = 0; i < t.nin; i++) {
        refs[i] = sim_ref_parse_for(G.c, f, t.names[i], err, sizeof err);
        if (!refs[i] || !sim_ref_writable(refs[i])) {
            char m[1200];
            int k;
            if (refs[i]) snprintf(err, sizeof err, "'%s' には書き込めません", t.names[i]);
            snprintf(m, sizeof m, "入力 %d 列目: %s", i + 2, err);
            for (k = 0; k <= i; k++) sim_ref_free(refs[k]);
            free(refs);
            sim_csv_table_free(&t);
            sim_mutex_unlock(G.mu);
            send_error(s, 400, m);
            return;
        }
    }
    /* 全データ行を状態を変えずに検証する（ポインタの先などは再生時に判定）。 */
    for (int row = 0; row < t.nrows; row++) {
        for (i = 0; i < t.nin; i++) {
            sim_cellval val;
            const char *text = t.cells[row][i] ? t.cells[row][i] : "";
            int bad = sim_parse_cell(text, strlen(text), &val, err, sizeof err);
            if (!bad) bad = sim_ref_check_value(refs[i], &val, err, sizeof err);
            sim_cellval_free(&val);
            if (bad) {
                char m[1200];
                int k;
                snprintf(m, sizeof m, "CSV %d 行目のデータ、入力 %d 列目 '%.128s' 値 '%.128s': %.800s",
                         row + 1, i + 2, t.names[i], text, err);
                for (k = 0; k < t.nin; k++) sim_ref_free(refs[k]);
                free(refs);
                sim_csv_table_free(&t);
                sim_mutex_unlock(G.mu);
                send_error(s, 400, m);
                return;
            }
        }
    }
    /* % 行の置換を確かめる。失敗したら以前の CSV の置換に戻して 400（以前の状態を残す） */
    if (sim_csv_apply_stubs(G.b, &t, err, sizeof err)) {
        char e2[64];
        sim_csv_apply_stubs(G.b, &G.play, e2, sizeof e2);   /* G.play が空なら解除のまま */
        for (i = 0; i < t.nin; i++) sim_ref_free(refs[i]);
        free(refs);
        sim_csv_table_free(&t);
        sim_mutex_unlock(G.mu);
        send_error(s, 400, err);
        return;
    }
    G.running = 0;
    G.budget = 0;
    abort_dbg_pause_locked();
    G.dropped.len = 0;
    if (nf) commit_func_locked(t.func, nf);
    free_play_locked();
    sim_csv_apply_stubs(G.b, &t, err, sizeof err);   /* free_play_locked が解除したので付け直す（上で確かめ済み） */
    G.play = t;
    G.play_cols = t.nin;
    G.play_refs = refs;
    G.play_col_ids = sim_xcalloc((size_t)t.nin + 1, sizeof *G.play_col_ids);
    /* 初期化列は再生と記録に使い、監視には通常の列だけを順に加える。 */
    int nwatch = 0;
    const char **watch = sim_xcalloc((size_t)(t.nin + t.nout) + 1, sizeof *watch);
    for (i = t.init_columns; i < t.nin + t.nout; i++) {
        int j;
        for (j = 0; j < nwatch && strcmp(watch[j], t.names[i]) != 0; j++) {}
        if (j == nwatch) watch[nwatch++] = t.names[i];
    }
    int previous_watches = G.nwatch;
    set_watch_locked(watch, nwatch, 1, NULL);
    sim_buf_init(&b);
    sim_buf_printf(&b, "{\"rows\":%d,\"names\":[", t.nrows);
    for (i = 0; i < nwatch; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_json_str(&b, watch[i]);
    }
    free(watch);
    sim_buf_addc(&b, ']');
    /* 今回追加できた参照を、読み込み前からある監視と比べる。 */
    int same = 0;
    for (i = previous_watches; i < G.nwatch; i++) {
        int j;
        for (j = 0; j < previous_watches; j++) {
            if (!sim_ref_same(G.watch[i].ref, G.watch[j].ref)) continue;
            sim_buf_adds(&b, same++ ? "," : ",\"same\":[");
            sim_buf_adds(&b, "{\"name\":");
            sim_buf_json_str(&b, G.watch[i].name);
            sim_buf_adds(&b, ",\"existing\":");
            sim_buf_json_str(&b, G.watch[j].name);
            sim_buf_addc(&b, '}');
        }
    }
    if (same) sim_buf_addc(&b, ']');
    /* 2 つ目以降の mod ブロックは再生しない。黙って一部だけ再生しないように応答で知らせる */
    if (t.nblocks > 1) {
        char m[512];
        snprintf(m, sizeof m,
                 "CSV に mod ブロックが %d 個あります。GUI では先頭のブロック（%.128s）だけを再生し、"
                 "2 つ目以降は再生しません（sim run ではすべて実行します）",
                 t.nblocks, t.func[0] ? t.func : G.func);
        sim_buf_printf(&b, ",\"blocks\":%d,\"warning\":", t.nblocks);
        sim_buf_json_str(&b, m);
    }
    if (t.warning) { sim_buf_adds(&b, ",\"initWarning\":"); sim_buf_json_str(&b, t.warning); }
    sim_buf_addc(&b, '}');
    G.play_active = 1;
    reset_locked();   /* 列番号（play_col_ids）は記録の列を組み直すときに CSV の入力列の順で振る */
    G.play_pos = 0;
    G.running = 1;
    state_changed();
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_export(sim_sock s)
{
    sim_buf b;
    uint64_t i, start;
    int k;
    int *in_used, *out_used, nin = 0, nout = 0;
    const char **cells = NULL;
    size_t ncells_cap = 0;
    sim_buf_init(&b);
    sim_mutex_lock(G.mu);
    if (!sim_ctx_func(G.c) && G.total == 0) {
        sim_mutex_unlock(G.mu);
        send_error(s, 400, "対象関数が未設定で記録がありません。func で指定してください");
        return;
    }
    start = G.total > G.cap ? G.total - G.cap : 0;
    in_used = sim_xcalloc((size_t)G.nin_cols + 1, sizeof *in_used);
    out_used = sim_xcalloc((size_t)G.nout_cols + 1, sizeof *out_used);
    for (i = start; i < G.total; i++) {
        size_t need = (size_t)(G.ring[i % G.cap].nout + G.ring[i % G.cap].nin) + 1;
        if (need > ncells_cap) ncells_cap = need;
    }
    cells = sim_xcalloc(ncells_cap + 1, sizeof *cells);
    /* 記録に値がある列だけを出す */
    for (i = start; i < G.total; i++) {
        rec_row *r = &G.ring[i % G.cap];
        rec_cells(r, cells);
        for (k = 0; k < r->nout; k++) if (cells[k][0]) out_used[k] = 1;
        for (k = 0; k < r->nin; k++) if (cells[r->nout + k][0]) in_used[k] = 1;
    }
    for (k = 0; k < G.nin_cols; k++) nin += in_used[k];
    for (k = 0; k < G.nout_cols; k++) nout += out_used[k];
    /* 対象関数を変えるとリセットして記録を消すので、記録はすべて今の関数のもの */
    sim_buf_printf(&b, "mod,%s,GUI記録,%d,%d\r\n", G.func, nin, nout);
    /* 読み込んだ CSV の % 行による置換が有効なら、保存した CSV を sim run で再実行しても同じ置換になるよう書き出す
     * （置換が変わるのは CSV の読み込みと対象関数の変更のときで、どちらも記録を消す） */
    /* 再生が終わっても G.play は次の読み込みか関数の変更まで残り、置換も有効なまま */
    for (k = 0; k < G.play.nstubs; k++) {
        sim_buf_adds(&b, "%,");
        sim_csv_cell(&b, G.play.stub_funcs[k]);
        sim_buf_addc(&b, ',');
        sim_csv_cell(&b, G.play.stub_origs[k]);
        sim_buf_adds(&b, "\r\n");
    }
    sim_buf_adds(&b, "#COMMENT");
    for (k = 0; k < G.nin_cols; k++) if (in_used[k]) sim_buf_printf(&b, ",%s", G.in_cols[k]);
    for (k = 0; k < G.nout_cols; k++) if (out_used[k]) sim_buf_printf(&b, ",%s", G.out_cols[k]);
    sim_buf_adds(&b, "\r\n");
    for (i = start; i < G.total; i++) {
        rec_row *r = &G.ring[i % G.cap];
        int blank = 1;
        rec_cells(r, cells);
        /* 入出力のセルがすべて空になる周期（監視・入力の登録前など）は、1 列目（コメント欄）に step N を入れる。
         * 全セルが空の行は sim run が空行として読み飛ばし、呼び出し回数が記録と合わなくなるため。
         * ほかの行の 1 列目は従来どおり空。列が 1 つもなければ、区切りのカンマを付けて 2 セルにする
         * （GUI の波形の読み込みはセルが 1 つの行を読み捨てる） */
        for (k = 0; blank && k < G.nin_cols; k++) if (in_used[k] && k < r->nin && cells[r->nout + k][0]) blank = 0;
        for (k = 0; blank && k < G.nout_cols; k++) if (out_used[k] && k < r->nout && cells[k][0]) blank = 0;
        if (blank) {
            sim_buf_printf(&b, "step %llu", (unsigned long long)r->step);
            if (nin + nout == 0) sim_buf_addc(&b, ',');
        }
        for (k = 0; k < G.nin_cols; k++) {
            if (!in_used[k]) continue;
            sim_buf_addc(&b, ',');
            if (k < r->nin) sim_csv_cell(&b, cells[r->nout + k]);
        }
        for (k = 0; k < G.nout_cols; k++) {
            if (!out_used[k]) continue;
            sim_buf_addc(&b, ',');
            if (k < r->nout) sim_csv_cell(&b, cells[k]);
        }
        sim_buf_adds(&b, "\r\n");
    }
    free(cells);
    sim_mutex_unlock(G.mu);
    free(in_used);
    free(out_used);
    send_resp(s, 200, "text/csv; charset=utf-8", b.p ? b.p : "", b.len,
              "Content-Disposition: attachment; filename=\"sim_record.csv\"\r\n");
    sim_buf_free(&b);
}

static void api_source_files(sim_sock s)
{
    sim_buf b;
    size_t i, n = 0;
    int supported;
    sim_buf_init(&b);
    sim_mutex_lock(G.mu);
    supported = G.b->src_file_count && G.b->src_file_at && G.b->trace_configure;
    if (supported) n = G.b->src_file_count(G.b);
    sim_buf_printf(&b, "{\"supported\":%s,\"files\":[", (supported && n > 0) ? "true" : "false");
    for (i = 0; i < n; i++) {
        const sim_src_file *sf = G.b->src_file_at(G.b, i);
        if (!sf) continue;
        if (i) sim_buf_addc(&b, ',');
        sim_buf_printf(&b, "{\"id\":%d,\"name\":", sf->id);
        sim_buf_json_str(&b, sf->name ? sf->name : "");
        sim_buf_printf(&b, ",\"available\":%s}", (sf->path && sf->path[0]) ? "true" : "false");
    }
    sim_buf_adds(&b, "]}");
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void append_utf8_cp(sim_buf *b, uint32_t cp)
{
    if (cp < 0x80u) {
        sim_buf_addc(b, (char)cp);
    } else if (cp < 0x800u) {
        sim_buf_addc(b, (char)(0xC0u | (cp >> 6)));
        sim_buf_addc(b, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        sim_buf_addc(b, (char)(0xE0u | (cp >> 12)));
        sim_buf_addc(b, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        sim_buf_addc(b, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        sim_buf_addc(b, (char)(0xF0u | (cp >> 18)));
        sim_buf_addc(b, (char)(0x80u | ((cp >> 12) & 0x3Fu)));
        sim_buf_addc(b, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        sim_buf_addc(b, (char)(0x80u | (cp & 0x3Fu)));
    } else {
        sim_buf_add(b, "\xEF\xBF\xBD", 3);
    }
}

static char *decode_utf16(const uint8_t *p, size_t len, int be, size_t *outlen)
{
    sim_buf b;
    size_t i = 0;
    sim_buf_init(&b);
    while (i + 1 < len) {
        uint16_t u = be ? (uint16_t)((p[i] << 8) | p[i + 1]) : (uint16_t)(p[i] | (p[i + 1] << 8));
        i += 2;
        if (u >= 0xD800u && u <= 0xDBFFu && i + 1 < len) {
            uint16_t u2 = be ? (uint16_t)((p[i] << 8) | p[i + 1]) : (uint16_t)(p[i] | (p[i + 1] << 8));
            if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                i += 2;
                append_utf8_cp(&b, 0x10000u + (((uint32_t)(u - 0xD800u) << 10) | (uint32_t)(u2 - 0xDC00u)));
                continue;
            }
        }
        append_utf8_cp(&b, u);
    }
    if (outlen) *outlen = b.len;
    sim_buf_cstr(&b);
    return b.p ? b.p : sim_xstrdup("");
}

static void score_sjis(const uint8_t *p, size_t len, long *score, size_t *errs)
{
    size_t i = 0;
    long sc = 0;
    size_t er = 0;
    while (i < len) {
        uint8_t c = p[i];
        if (c < 0x80u) { i++; continue; }
        if (c >= 0xA1u && c <= 0xDFu) { sc += 1; i++; continue; }
        if (((c >= 0x81u && c <= 0x9Fu) || (c >= 0xE0u && c <= 0xFCu)) && i + 1 < len) {
            uint8_t c2 = p[i + 1];
            if ((c2 >= 0x40u && c2 <= 0x7Eu) || (c2 >= 0x80u && c2 <= 0xFCu)) {
                sc += 2;
                i += 2;
                continue;
            }
        }
        sc -= 10;
        er++;
        i++;
    }
    *score = sc;
    *errs = er;
}

static void score_eucjp(const uint8_t *p, size_t len, long *score, size_t *errs)
{
    size_t i = 0;
    long sc = 0;
    size_t er = 0;
    while (i < len) {
        uint8_t c = p[i];
        if (c < 0x80u) { i++; continue; }
        if (c >= 0xA1u && c <= 0xFEu && i + 1 < len && p[i + 1] >= 0xA1u && p[i + 1] <= 0xFEu) {
            sc += 2;
            i += 2;
            continue;
        }
        if (c == 0x8Eu && i + 1 < len && p[i + 1] >= 0xA1u && p[i + 1] <= 0xDFu) {
            sc += 2;
            i += 2;
            continue;
        }
        if (c == 0x8Fu && i + 2 < len && p[i + 1] >= 0xA1u && p[i + 1] <= 0xFEu &&
            p[i + 2] >= 0xA1u && p[i + 2] <= 0xFEu) {
            sc += 2;
            i += 3;
            continue;
        }
        sc -= 10;
        er++;
        i++;
    }
    *score = sc;
    *errs = er;
}

static char *convert_mb_to_utf8(const char *data, size_t len, const char *enc, size_t *outlen)
{
#ifdef _WIN32
    UINT cp = CP_ACP;
    int wn, n;
    wchar_t *w;
    char *s;
    if (!strcmp(enc, "CP932")) cp = 932;
    else if (!strcmp(enc, "EUC-JP")) cp = 20932;
    else if (!strcmp(enc, "CP1252")) cp = 1252;
    if (len > 0x3FFFFFFFu) return NULL;
    wn = MultiByteToWideChar(cp, 0, data, (int)len, NULL, 0);
    if (wn <= 0) return NULL;
    w = malloc((size_t)wn * sizeof *w);
    if (!w) return NULL;
    MultiByteToWideChar(cp, 0, data, (int)len, w, wn);
    n = WideCharToMultiByte(CP_UTF8, 0, w, wn, NULL, 0, NULL, NULL);
    s = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (!s) { free(w); return NULL; }
    WideCharToMultiByte(CP_UTF8, 0, w, wn, s, n, NULL, NULL);
    s[n] = 0;
    free(w);
    if (outlen) *outlen = (size_t)n;
    return s;
#else
    iconv_t cd = iconv_open("UTF-8", enc);
    sim_buf b;
    char *inptr = (char *)data;
    size_t inleft = len;
    if (cd == (iconv_t)-1) {
        if (!strcmp(enc, "CP932")) cd = iconv_open("UTF-8", "SHIFT_JIS");
        else if (!strcmp(enc, "CP1252")) cd = iconv_open("UTF-8", "ISO-8859-1");
        if (cd == (iconv_t)-1) return NULL;
    }
    sim_buf_init(&b);
    while (inleft > 0) {
        char tmp[1024];
        char *outptr = tmp;
        size_t outleft = sizeof tmp;
        size_t rc = iconv(cd, &inptr, &inleft, &outptr, &outleft);
        if (outptr > tmp) sim_buf_add(&b, tmp, (size_t)(outptr - tmp));
        if (rc == (size_t)-1) {
            if (errno == E2BIG) continue;
            sim_buf_add(&b, "\xEF\xBF\xBD", 3);
            if (inleft > 0) { inptr++; inleft--; }
        }
    }
    iconv_close(cd);
    if (outlen) *outlen = b.len;
    sim_buf_cstr(&b);
    return b.p ? b.p : sim_xstrdup("");
#endif
}

static char *sim_text_to_utf8(const char *data, size_t len, size_t *outlen, const char **enc_out)
{
    const uint8_t *p = (const uint8_t *)data;
    if (!data || !len) {
        if (enc_out) *enc_out = "UTF-8";
        if (outlen) *outlen = 0;
        return sim_xstrdup("");
    }
    if (len >= 3 && p[0] == 0xEFu && p[1] == 0xBBu && p[2] == 0xBFu) {
        if (enc_out) *enc_out = "UTF-8";
        if (outlen) *outlen = len - 3;
        return sim_xstrndup(data + 3, len - 3);
    }
    if (len >= 2 && p[0] == 0xFFu && p[1] == 0xFEu) {
        if (enc_out) *enc_out = "UTF-16LE";
        return decode_utf16(p + 2, len - 2, 0, outlen);
    }
    if (len >= 2 && p[0] == 0xFEu && p[1] == 0xFFu) {
        if (enc_out) *enc_out = "UTF-16BE";
        return decode_utf16(p + 2, len - 2, 1, outlen);
    }
    if (len >= 4 && (len & 1u) == 0) {
        size_t i, z_even = 0, z_odd = 0, sample = len < 512 ? len : 512;
        for (i = 0; i < sample; i += 2) {
            if (p[i] == 0) z_even++;
            if (p[i + 1] == 0) z_odd++;
        }
        if (z_odd > sample / 8 && z_even == 0) {
            if (enc_out) *enc_out = "UTF-16LE";
            return decode_utf16(p, len, 0, outlen);
        }
        if (z_even > sample / 8 && z_odd == 0) {
            if (enc_out) *enc_out = "UTF-16BE";
            return decode_utf16(p, len, 1, outlen);
        }
    }
    if (sim_utf8_valid(data, len)) {
        if (enc_out) *enc_out = "UTF-8";
        if (outlen) *outlen = len;
        return sim_xstrndup(data, len);
    }
    {
        long sj_sc = 0, eu_sc = 0;
        size_t sj_er = 0, eu_er = 0;
        const char *enc = "CP932";
        const char *disp = "Shift_JIS";
        char *conv;
        score_sjis(p, len, &sj_sc, &sj_er);
        score_eucjp(p, len, &eu_sc, &eu_er);
        if (eu_er < sj_er || (eu_er == sj_er && eu_sc > sj_sc)) {
            enc = "EUC-JP";
            disp = "EUC-JP";
        } else if (sj_er > 0 && sj_sc < 0 && eu_sc < 0) {
            enc = "CP1252";
            disp = "Windows-1252";
        }
        conv = convert_mb_to_utf8(data, len, enc, outlen);
        if (conv) {
            if (enc_out) *enc_out = disp;
            return conv;
        }
    }
    if (enc_out) *enc_out = "unknown";
    if (outlen) *outlen = len;
    return sim_xstrndup(data, len);
}

static void api_source(sim_sock s, req_t *r)
{
    char id_s[32] = "";
    uint64_t id;
    char *path = NULL, *name = NULL, *text = NULL;
    size_t len = 0;
    sim_buf b;
    if (!query_param(r->query, "id", id_s, sizeof id_s) || sim_parse_uint(id_s, UINT32_MAX, &id)) {
        send_error(s, 400, "id は 0 以上の整数にしてください");
        return;
    }
    sim_mutex_lock(G.mu);
    if (G.b->src_file_count && G.b->src_file_at && id < G.b->src_file_count(G.b)) {
        const sim_src_file *sf = G.b->src_file_at(G.b, (size_t)id);
        if (sf && sf->path && sf->path[0]) {
            path = sim_xstrdup(sf->path);
            name = sim_xstrdup(sf->name ? sf->name : "");
        }
    }
    sim_mutex_unlock(G.mu);
    if (!path) {
        send_error(s, 404, "ソースファイルが見つかりません（sim.cfg の src_dir でフォルダを指定してください）");
        return;
    }
    text = sim_read_file(path, &len);
    if (!text) {
        free(path);
        free(name);
        send_error(s, 404, "ソースファイルを読めません");
        return;
    }
    {
        size_t ulen = 0;
        const char *enc = "UTF-8";
        char *ut = sim_text_to_utf8(text, len, &ulen, &enc);
        free(text);
        sim_buf_init(&b);
        sim_buf_printf(&b, "{\"id\":%u,\"name\":", (unsigned)id);
        sim_buf_json_str(&b, name);
        sim_buf_adds(&b, ",\"path\":");
        sim_buf_json_str(&b, path);
        sim_buf_adds(&b, ",\"encoding\":");
        sim_buf_json_str(&b, enc);
        sim_buf_adds(&b, ",\"content\":");
        sim_buf_json_strn(&b, ut, ulen);
        sim_buf_addc(&b, '}');
        free(ut);
    }
    free(path);
    free(name);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_trace_config(sim_sock s, req_t *r)
{
    sj_value *doc, *v;
    sim_trace_cfg cfg;
    int do_clear = 0;
    sim_buf b;
    doc = sj_parse(r->body ? r->body : "", r->body_len, NULL, 0);
    if (!doc || doc->type != SJ_OBJ) { sj_free(doc); send_error(s, 400, "JSON が不正です"); return; }
    sim_mutex_lock(G.mu);
    if (!G.b->trace_configure) {
        sim_mutex_unlock(G.mu);
        sj_free(doc);
        send_error(s, 400, "このバックエンドはソースコードトレースに対応していません");
        return;
    }
    if ((v = sj_get(doc, "enabled")) && v->type == SJ_BOOL) G.trace_enabled = v->num ? 1 : 0;
    if ((v = sj_get(doc, "funcFilter")) && v->type == SJ_STR)
        snprintf(G.trace_func_filter, sizeof G.trace_func_filter, "%s", v->str);
    if ((v = sj_get(doc, "maxEvents")) && v->type == SJ_NUM && v->num >= 100 && v->num <= 100000)
        G.trace_max_events = (size_t)v->num;
    if ((v = sj_get(doc, "clear")) && v->type == SJ_BOOL && v->num) do_clear = 1;
    if (!G.trace_max_events) G.trace_max_events = 2000;
    memset(&cfg, 0, sizeof cfg);
    cfg.enabled = G.trace_enabled;
    cfg.func_filter = G.trace_func_filter;
    cfg.max_events = G.trace_max_events;
    cfg.keep_on_reset = 0;
    G.b->trace_configure(G.b, &cfg);
    if (do_clear && G.b->trace_clear) G.b->trace_clear(G.b);
    G.trace_ver++;
    sim_cond_broadcast(G.cv);
    sim_buf_init(&b);
    sim_buf_printf(&b, "{\"enabled\":%s,\"funcFilter\":", G.trace_enabled ? "true" : "false");
    sim_buf_json_str(&b, G.trace_func_filter);
    sim_buf_printf(&b, ",\"maxEvents\":%zu}", G.trace_max_events);
    sim_mutex_unlock(G.mu);
    sj_free(doc);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void json_debug_state(sim_buf *b)
{
    sim_buf_printf(b, "{\"paused\":%s,\"fileId\":%d,\"line\":%u,\"func\":",
                   G.dbg_paused ? "true" : "false", G.dbg_paused ? G.dbg_file_id : -1,
                   G.dbg_paused ? G.dbg_line : 0u);
    sim_buf_json_str(b, G.dbg_paused ? G.dbg_func : "");
    sim_buf_adds(b, ",\"reason\":");
    sim_buf_json_str(b, G.dbg_paused ? G.dbg_reason : "");
    sim_buf_addc(b, '}');
}

static void json_breakpoints(sim_buf *b)
{
    size_t i, n = 0;
    sim_bp_loc *bps = NULL;
    if (G.b->bp_list) {
        size_t cap = G.b->bp_list(G.b, NULL, 0);
        if (cap > 0) {
            bps = sim_xmalloc(cap * sizeof *bps);
            n = G.b->bp_list(G.b, bps, cap);
            if (n > cap) n = cap;
        }
    }
    sim_buf_addc(b, '[');
    for (i = 0; i < n; i++) {
        if (i) sim_buf_addc(b, ',');
        sim_buf_printf(b, "{\"fileId\":%d,\"line\":%u}", bps[i].file_id, bps[i].line);
    }
    sim_buf_addc(b, ']');
    free(bps);
}

static int gui_dbg_pause_cb(void *ctx, const sim_dbg_state *st)
{
    int act;
    (void)ctx;
    G.dbg_paused = 1;
    G.dbg_file_id = st->file_id;
    G.dbg_line = st->line;
    snprintf(G.dbg_func, sizeof G.dbg_func, "%s", st->func ? st->func : "");
    snprintf(G.dbg_reason, sizeof G.dbg_reason, "%s", st->reason ? st->reason : "");
    G.dbg_next_action = -2;
    G.trace_ver++;
    state_changed();
    values_changed();
    while (G.dbg_next_action == -2) sim_cond_wait(G.cv, G.mu, 50);
    act = G.dbg_next_action;
    G.dbg_paused = 0;
    G.dbg_next_action = -2;
    G.trace_ver++;
    state_changed();
    return act;
}

static const char *trig_op_str(trig_op_t op)
{
    switch (op) {
    case TRIG_EQ: return "==";
    case TRIG_NE: return "!=";
    case TRIG_GT: return ">";
    case TRIG_GE: return ">=";
    case TRIG_LT: return "<";
    case TRIG_LE: return "<=";
    case TRIG_CHANGED: return "changed";
    }
    return "==";
}

static int parse_trig_op(const char *s, trig_op_t *out)
{
    if (!strcmp(s, "==")) *out = TRIG_EQ;
    else if (!strcmp(s, "!=")) *out = TRIG_NE;
    else if (!strcmp(s, ">")) *out = TRIG_GT;
    else if (!strcmp(s, ">=")) *out = TRIG_GE;
    else if (!strcmp(s, "<")) *out = TRIG_LT;
    else if (!strcmp(s, "<=")) *out = TRIG_LE;
    else if (!strcmp(s, "changed")) *out = TRIG_CHANGED;
    else return -1;
    return 0;
}

static void json_triggers(sim_buf *b)
{
    int i;
    sim_buf_printf(b, "{\"enabled\":%s,\"mode\":\"%s\",\"postSteps\":%u,\"fired\":%s,\"firedStep\":%llu,\"summary\":",
                   G.trig_enabled ? "true" : "false", G.trig_or ? "or" : "and",
                   G.trig_post_steps, G.trig_fired ? "true" : "false",
                   (unsigned long long)G.trig_fired_step);
    sim_buf_json_str(b, G.trig_summary);
    sim_buf_adds(b, ",\"conditions\":[");
    for (i = 0; i < G.ntrigs; i++) {
        if (i) sim_buf_addc(b, ',');
        sim_buf_adds(b, "{\"name\":");
        sim_buf_json_str(b, G.trigs[i].name);
        sim_buf_adds(b, ",\"op\":");
        sim_buf_json_str(b, trig_op_str(G.trigs[i].op));
        sim_buf_adds(b, ",\"value\":");
        sim_buf_json_num(b, G.trigs[i].value);
        sim_buf_addc(b, '}');
    }
    sim_buf_adds(b, "]}");
}

static void json_write_watch(sim_buf *b, uint64_t after_seq)
{
    int i;
    sim_write_event *evs = NULL;
    size_t nevs = 0, k;
    uint64_t latest = after_seq;
    sim_buf_adds(b, "{\"supported\":");
    sim_buf_adds(b, (G.b->write_watch_add && G.b->write_watch_read) ? "true" : "false");
    sim_buf_adds(b, ",\"watched\":[");
    for (i = 0; i < G.nww; i++) {
        if (i) sim_buf_addc(b, ',');
        sim_buf_adds(b, "{\"name\":");
        sim_buf_json_str(b, G.ww_names[i]);
        sim_buf_printf(b, ",\"addr\":%llu,\"size\":%u}", (unsigned long long)G.ww_addrs[i], G.ww_sizes[i]);
    }
    sim_buf_adds(b, "],\"events\":[");
    if (G.b->write_watch_read) {
        size_t cap = 500;
        evs = sim_xmalloc(cap * sizeof *evs);
        nevs = G.b->write_watch_read(G.b, after_seq, evs, cap);
        if (nevs > cap) nevs = cap;
        for (k = 0; k < nevs; k++) {
            if (k) sim_buf_addc(b, ',');
            sim_buf_printf(b, "{\"seq\":%llu,\"cycle\":%u,\"varName\":",
                           (unsigned long long)evs[k].seq, evs[k].cycle);
            sim_buf_json_str(b, evs[k].var_name ? evs[k].var_name : "");
            sim_buf_printf(b, ",\"oldVal\":%llu,\"newVal\":%llu,\"pc\":%u,\"fileId\":%d,\"line\":%u,\"func\":",
                           (unsigned long long)evs[k].old_val, (unsigned long long)evs[k].new_val,
                           evs[k].pc, evs[k].file_id, evs[k].line);
            sim_buf_json_str(b, evs[k].func ? evs[k].func : "");
            sim_buf_addc(b, '}');
            if (evs[k].seq > latest) latest = evs[k].seq;
        }
        free(evs);
    }
    sim_buf_printf(b, "],\"latestSeq\":%llu}", (unsigned long long)latest);
}

static void api_write_watch_detail(sim_sock s, req_t *r)
{
    char seq_s[32] = "";
    uint64_t seq = 0;
    sim_call_frame frames[32];
    sim_path_step steps[256];
    sim_path_step *clines = NULL;
    size_t nf = 0, ns = 0, nc = 0, i;
    int rc;
    sim_buf b;
    if (!query_param(r->query, "seq", seq_s, sizeof seq_s) || sim_parse_uint(seq_s, UINT64_MAX, &seq) || seq == 0) {
        send_error(s, 400, "seq は 1 以上の整数にしてください");
        return;
    }
    clines = sim_xmalloc(4096 * sizeof *clines);
    sim_mutex_lock(G.mu);
    if (!G.b->write_watch_detail) {
        sim_mutex_unlock(G.mu);
        free(clines);
        send_error(s, 400, "このバックエンドは書き換え詳細に対応していません");
        return;
    }
    rc = G.b->write_watch_detail(G.b, seq, frames, 32, &nf, steps, 256, &ns, clines, 4096, &nc);
    if (rc != 0) {
        sim_mutex_unlock(G.mu);
        free(clines);
        send_error(s, 404, "指定された seq の書き換え履歴が見つかりません");
        return;
    }
    if (nf > 32) nf = 32;
    if (ns > 256) ns = 256;
    if (nc > 4096) nc = 4096;
    sim_buf_init(&b);
    sim_buf_printf(&b, "{\"seq\":%llu,\"frames\":[", (unsigned long long)seq);
    for (i = 0; i < nf; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_printf(&b, "{\"fileId\":%d,\"line\":%u,\"pc\":%u,\"func\":",
                       frames[i].file_id, frames[i].line, frames[i].pc);
        sim_buf_json_str(&b, frames[i].func ? frames[i].func : "");
        sim_buf_addc(&b, '}');
    }
    sim_buf_adds(&b, "],\"steps\":[");
    for (i = 0; i < ns; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_printf(&b, "{\"fileId\":%d,\"line\":%u,\"func\":", steps[i].file_id, steps[i].line);
        sim_buf_json_str(&b, steps[i].func ? steps[i].func : "");
        sim_buf_addc(&b, '}');
    }
    sim_buf_adds(&b, "],\"cycleLines\":[");
    for (i = 0; i < nc; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_printf(&b, "{\"fileId\":%d,\"line\":%u,\"func\":", clines[i].file_id, clines[i].line);
        sim_buf_json_str(&b, clines[i].func ? clines[i].func : "");
        sim_buf_addc(&b, '}');
    }
    sim_buf_adds(&b, "]}");
    sim_mutex_unlock(G.mu);
    free(clines);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_write_watch(sim_sock s, req_t *r)
{
    sim_buf b;
    if (strcmp(r->method, "GET") == 0) {
        char seq_s[32] = "";
        uint64_t after_seq = 0;
        if (query_param(r->query, "afterSeq", seq_s, sizeof seq_s) && seq_s[0])
            sim_parse_uint(seq_s, UINT64_MAX, &after_seq);
        sim_buf_init(&b);
        sim_mutex_lock(G.mu);
        json_write_watch(&b, after_seq);
        sim_mutex_unlock(G.mu);
        send_json(s, 200, &b);
        sim_buf_free(&b);
        return;
    }
    {
        sj_value *doc = sj_parse(r->body ? r->body : "", r->body_len, NULL, 0);
        const char *act, *nm;
        char err[512];
        if (!doc || doc->type != SJ_OBJ) { sj_free(doc); send_error(s, 400, "JSON が不正です"); return; }
        act = sj_get_str(doc, "action", "");
        nm = sj_get_str(doc, "name", "");
        sim_mutex_lock(G.mu);
        if (!G.b->write_watch_add || !G.b->write_watch_remove) {
            sim_mutex_unlock(G.mu);
            sj_free(doc);
            send_error(s, 400, "このバックエンドは変数書き換え元の逆引きに対応していません");
            return;
        }
        if (!strcmp(act, "add")) {
            sim_ref *ref;
            uint64_t addr = 0;
            uint32_t sz = 0;
            int i, dup = 0;
            if (!nm[0]) { sim_mutex_unlock(G.mu); sj_free(doc); send_error(s, 400, "変数名を指定してください"); return; }
            ref = sim_ref_parse(G.c, nm, err, sizeof err);
            if (!ref) { sim_mutex_unlock(G.mu); sj_free(doc); send_error(s, 400, err); return; }
            if (sim_ref_locate(G.c, ref, &addr, &sz, err, sizeof err)) {
                sim_ref_free(ref); sim_mutex_unlock(G.mu); sj_free(doc); send_error(s, 400, err); return;
            }
            sim_ref_free(ref);
            for (i = 0; i < G.nww; i++) if (!strcmp(G.ww_names[i], nm)) dup = 1;
            if (!dup) {
                if (G.b->write_watch_add(G.b, nm, addr, sz)) {
                    sim_mutex_unlock(G.mu); sj_free(doc); send_error(s, 400, "書き換え監視を登録できません（上限超過または範囲外）"); return;
                }
                G.ww_names = sim_xrealloc(G.ww_names, (size_t)(G.nww + 1) * sizeof *G.ww_names);
                G.ww_addrs = sim_xrealloc(G.ww_addrs, (size_t)(G.nww + 1) * sizeof *G.ww_addrs);
                G.ww_sizes = sim_xrealloc(G.ww_sizes, (size_t)(G.nww + 1) * sizeof *G.ww_sizes);
                G.ww_names[G.nww] = sim_xstrdup(nm);
                G.ww_addrs[G.nww] = addr;
                G.ww_sizes[G.nww] = sz;
                G.nww++;
            }
        } else if (!strcmp(act, "remove")) {
            int i, j, other = -1;
            for (i = 0; i < G.nww; i++) {
                if (!strcmp(G.ww_names[i], nm)) {
                    uint64_t rem_addr = G.ww_addrs[i];
                    uint32_t rem_size = G.ww_sizes[i];
                    free(G.ww_names[i]);
                    for (; i + 1 < G.nww; i++) {
                        G.ww_names[i] = G.ww_names[i + 1];
                        G.ww_addrs[i] = G.ww_addrs[i + 1];
                        G.ww_sizes[i] = G.ww_sizes[i + 1];
                    }
                    G.nww--;
                    for (j = 0; j < G.nww; j++) {
                        if (G.ww_addrs[j] == rem_addr && G.ww_sizes[j] == rem_size) { other = j; break; }
                    }
                    G.b->write_watch_remove(G.b, rem_addr, rem_size);
                    if (other >= 0) G.b->write_watch_add(G.b, G.ww_names[other], rem_addr, rem_size);
                    break;
                }
            }
        } else if (!strcmp(act, "clear")) {
            if (G.b->write_watch_clear) G.b->write_watch_clear(G.b);
        } else {
            sim_mutex_unlock(G.mu); sj_free(doc); send_error(s, 400, "action は add / remove / clear のいずれかにしてください"); return;
        }
        G.trace_ver++;
        sim_buf_init(&b);
        json_write_watch(&b, 0);
        sim_mutex_unlock(G.mu);
        sj_free(doc);
        send_json(s, 200, &b);
        sim_buf_free(&b);
    }
}

static void api_triggers(sim_sock s, req_t *r)
{
    sim_buf b;
    if (strcmp(r->method, "GET") == 0) {
        sim_buf_init(&b);
        sim_mutex_lock(G.mu);
        json_triggers(&b);
        sim_mutex_unlock(G.mu);
        send_json(s, 200, &b);
        sim_buf_free(&b);
        return;
    }
    {
        sj_value *doc = sj_parse(r->body ? r->body : "", r->body_len, NULL, 0);
        sj_value *v, *arr, *el;
        int en, is_or;
        uint32_t post_steps;
        trig_cond_t *list = NULL;
        int nlist = 0, i;
        char err[512];
        if (!doc || doc->type != SJ_OBJ) { sj_free(doc); send_error(s, 400, "JSON が不正です"); return; }
        sim_mutex_lock(G.mu);
        en = G.trig_enabled;
        is_or = G.trig_or;
        post_steps = G.trig_post_steps;
        if ((v = sj_get(doc, "enabled")) && v->type == SJ_BOOL) en = v->num ? 1 : 0;
        if ((v = sj_get(doc, "mode")) && v->type == SJ_STR) {
            if (!strcmp(v->str, "and")) is_or = 0;
            else if (!strcmp(v->str, "or")) is_or = 1;
            else { sim_mutex_unlock(G.mu); sj_free(doc); send_error(s, 400, "mode は and / or にしてください"); return; }
        }
        if ((v = sj_get(doc, "postSteps")) && v->type == SJ_NUM && v->num >= 0 && v->num <= 100000)
            post_steps = (uint32_t)v->num;
        arr = sj_get(doc, "conditions");
        if (arr && arr->type == SJ_ARR) {
            list = sim_xcalloc(arr->nchild ? arr->nchild : 1, sizeof *list);
            for (el = arr->child; el; el = el->next) {
                const char *nm = sj_get_str(el, "name", "");
                const char *ops = sj_get_str(el, "op", "==");
                double val = sj_get_num(el, "value", 0);
                trig_op_t op;
                sim_ref *ref;
                if (!nm[0] || parse_trig_op(ops, &op) != 0) {
                    for (i = 0; i < nlist; i++) { free(list[i].name); sim_ref_free(list[i].ref); }
                    free(list);
                    sim_mutex_unlock(G.mu);
                    sj_free(doc);
                    send_error(s, 400, "トリガ条件の name または op が不正です");
                    return;
                }
                ref = sim_ref_parse(G.c, nm, err, sizeof err);
                if (!ref || sim_ref_prefix(ref) == '$') {
                    if (ref) {
                        sim_ref_free(ref);
                        snprintf(err, sizeof err, "'%s' はトリガ条件として読み取れません", nm);
                    }
                    for (i = 0; i < nlist; i++) { free(list[i].name); sim_ref_free(list[i].ref); }
                    free(list);
                    sim_mutex_unlock(G.mu);
                    sj_free(doc);
                    send_error(s, 400, err);
                    return;
                }
                list[nlist].name = sim_xstrdup(nm);
                list[nlist].ref = ref;
                list[nlist].op = op;
                list[nlist].value = val;
                nlist++;
            }
            for (i = 0; i < G.ntrigs; i++) { free(G.trigs[i].name); sim_ref_free(G.trigs[i].ref); }
            free(G.trigs);
            G.trigs = list;
            G.ntrigs = nlist;
        }
        G.trig_enabled = en;
        G.trig_or = is_or;
        G.trig_post_steps = post_steps;
        G.trig_armed = 0;
        G.trig_countdown = 0;
        G.trig_fired = 0;
        G.trig_fired_step = 0;
        G.trig_summary[0] = 0;
        state_changed();
        sim_buf_init(&b);
        json_triggers(&b);
        sim_mutex_unlock(G.mu);
        sj_free(doc);
        send_json(s, 200, &b);
        sim_buf_free(&b);
    }
}

static void api_debug_breakpoints(sim_sock s)
{
    sim_buf b;
    sim_buf_init(&b);
    sim_mutex_lock(G.mu);
    sim_buf_adds(&b, "{\"breakpoints\":");
    json_breakpoints(&b);
    sim_buf_adds(&b, ",\"debug\":");
    json_debug_state(&b);
    sim_buf_addc(&b, '}');
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_debug_breakpoint(sim_sock s, req_t *r)
{
    sj_value *doc, *vf, *vl, *ve;
    int file_id, en, rc;
    uint32_t line;
    sim_buf b;
    doc = sj_parse(r->body ? r->body : "", r->body_len, NULL, 0);
    if (!doc || doc->type != SJ_OBJ) { sj_free(doc); send_error(s, 400, "JSON が不正です"); return; }
    vf = sj_get(doc, "fileId");
    vl = sj_get(doc, "line");
    ve = sj_get(doc, "enabled");
    if (!vf || vf->type != SJ_NUM || !vl || vl->type != SJ_NUM || vl->num < 1 || !ve || ve->type != SJ_BOOL) {
        sj_free(doc);
        send_error(s, 400, "fileId, line, enabled を正しく指定してください");
        return;
    }
    file_id = (int)vf->num;
    line = (uint32_t)vl->num;
    en = ve->num ? 1 : 0;
    sj_free(doc);
    sim_mutex_lock(G.mu);
    if (!G.b->bp_set || !G.b->bp_remove) {
        sim_mutex_unlock(G.mu);
        send_error(s, 400, "このバックエンドは行ブレークポイントに対応していません");
        return;
    }
    rc = en ? G.b->bp_set(G.b, file_id, line) : G.b->bp_remove(G.b, file_id, line);
    if (rc != 0) {
        sim_mutex_unlock(G.mu);
        send_error(s, 400, "指定した行には実行可能なコードがありません");
        return;
    }
    G.trace_ver++;
    sim_cond_broadcast(G.cv);
    sim_buf_init(&b);
    sim_buf_adds(&b, "{\"breakpoints\":");
    json_breakpoints(&b);
    sim_buf_adds(&b, ",\"debug\":");
    json_debug_state(&b);
    sim_buf_addc(&b, '}');
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_debug_action(sim_sock s, req_t *r)
{
    sj_value *doc;
    const char *act_s;
    int act = -2;
    sim_buf b;
    doc = sj_parse(r->body ? r->body : "", r->body_len, NULL, 0);
    if (!doc || doc->type != SJ_OBJ) { sj_free(doc); send_error(s, 400, "JSON が不正です"); return; }
    act_s = sj_get_str(doc, "action", "");
    if (!strcmp(act_s, "continue")) act = SIM_DBG_RUN;
    else if (!strcmp(act_s, "step_into")) act = SIM_DBG_STEP_INTO;
    else if (!strcmp(act_s, "step_over")) act = SIM_DBG_STEP_OVER;
    else if (!strcmp(act_s, "step_out")) act = SIM_DBG_STEP_OUT;
    else if (!strcmp(act_s, "pause")) act = SIM_DBG_PAUSE;
    sj_free(doc);
    if (act == -2) { send_error(s, 400, "action は continue / step_into / step_over / step_out / pause のいずれかにしてください"); return; }
    /* 長いループ実行中でも sim_loop が G.mu を解放して行停止に入れるよう、ロック前に停止要求を通知する */
    if (act == SIM_DBG_PAUSE && G.b->dbg_request_pause) G.b->dbg_request_pause(G.b);
    sim_mutex_lock(G.mu);
    if (G.dbg_paused) {
        if (act != SIM_DBG_PAUSE) {
            G.dbg_next_action = act;
            sim_cond_broadcast(G.cv);
        }
    } else if (act == SIM_DBG_PAUSE && G.b->dbg_request_pause) {
        G.b->dbg_request_pause(G.b);
        G.trace_ver++;
        sim_cond_broadcast(G.cv);
    }
    sim_buf_init(&b);
    sim_buf_adds(&b, "{\"ok\":true,\"debug\":");
    json_debug_state(&b);
    sim_buf_addc(&b, '}');
    sim_mutex_unlock(G.mu);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_locals(sim_sock s)
{
    sim_buf b;
    sim_local_val locs[64];
    size_t n = 0, i;
    int supported = 0, paused = 0;
    char func[256] = "";
    sim_mutex_lock(G.mu);
    supported = (G.b->read_locals != NULL);
    paused = G.dbg_paused ? 1 : 0;
    if (paused) snprintf(func, sizeof func, "%s", G.dbg_func);
    if (paused && G.b->read_locals) {
        n = G.b->read_locals(G.b, locs, 64);
        if (n > 64) n = 64;
    }
    sim_mutex_unlock(G.mu);

    sim_buf_init(&b);
    sim_buf_printf(&b, "{\"supported\":%s,\"paused\":%s,\"func\":",
                   supported ? "true" : "false", paused ? "true" : "false");
    sim_buf_json_str(&b, func);
    sim_buf_adds(&b, ",\"locals\":[");
    for (i = 0; i < n; i++) {
        char txt[64], hex[32];
        double dval;
        if (i) sim_buf_addc(&b, ',');
        if (locs[i].is_float) {
            dval = locs[i].value;
            snprintf(txt, sizeof txt, "%.6g", dval);
            hex[0] = 0;
        } else if (locs[i].is_signed) {
            uint64_t mask = locs[i].size >= 8 ? UINT64_MAX : ((1ULL << (locs[i].size * 8)) - 1ULL);
            uint64_t uval = locs[i].raw & mask;
            int64_t sv;
            if (locs[i].size == 1) sv = (int8_t)uval;
            else if (locs[i].size == 2) sv = (int16_t)uval;
            else if (locs[i].size == 4) sv = (int32_t)uval;
            else if (locs[i].size < 8 && locs[i].size > 0) {
                uint64_t sign_bit = 1ULL << (locs[i].size * 8 - 1);
                sv = (int64_t)((uval ^ sign_bit) - sign_bit);
            } else {
                sv = (int64_t)uval;
            }
            dval = (double)sv;
            snprintf(txt, sizeof txt, "%lld", (long long)sv);
            snprintf(hex, sizeof hex, "0x%llX", (unsigned long long)uval);
        } else {
            dval = (double)locs[i].raw;
            snprintf(txt, sizeof txt, "%llu", (unsigned long long)locs[i].raw);
            snprintf(hex, sizeof hex, "0x%llX", (unsigned long long)locs[i].raw);
        }
        sim_buf_adds(&b, "{\"name\":");
        sim_buf_json_str(&b, locs[i].name ? locs[i].name : "");
        sim_buf_adds(&b, ",\"type\":");
        sim_buf_json_str(&b, locs[i].type_name ? locs[i].type_name : "");
        sim_buf_printf(&b, ",\"isParam\":%s,\"isFloat\":%s,\"isSigned\":%s,\"size\":%u,\"value\":",
                       locs[i].is_param ? "true" : "false",
                       locs[i].is_float ? "true" : "false",
                       locs[i].is_signed ? "true" : "false",
                       (unsigned)locs[i].size);
        sim_buf_json_num(&b, dval);
        sim_buf_adds(&b, ",\"text\":");
        sim_buf_json_str(&b, txt);
        sim_buf_adds(&b, ",\"hex\":");
        sim_buf_json_str(&b, hex);
        sim_buf_addc(&b, '}');
    }
    sim_buf_adds(&b, "]}");
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static int src_path_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = *a == '\\' ? '/' : *a;
        char cb = *b == '\\' ? '/' : *b;
#ifdef _WIN32
        ca = (char)tolower((unsigned char)ca);
        cb = (char)tolower((unsigned char)cb);
#endif
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* 実ファイルパス (sf->path) に対応するデバッグ情報上の所属パス (sf->name) を返す */
static const char *map_src_path_to_sym_file(const char *path)
{
    size_t i, n;
    if (!path || !path[0] || !G.b || !G.b->src_file_count || !G.b->src_file_at) return NULL;
    n = G.b->src_file_count(G.b);
    for (i = 0; i < n; i++) {
        const sim_src_file *sf = G.b->src_file_at(G.b, i);
        if (!sf || !sf->path || !sf->path[0] || !sf->name || !sf->name[0]) continue;
        if (src_path_eq(sf->path, path) && !src_path_eq(sf->name, path)) return sf->name;
    }
    return NULL;
}

static void api_peek(sim_sock s, req_t *r)
{
    sj_value *doc, *arr, *el;
    const char *scope_file, *scope_func, *mapped_scope_file;
    sim_buf b;
    int first = 1, count = 0;
    doc = sj_parse(r->body ? r->body : "", r->body_len, NULL, 0);
    if (!doc || doc->type != SJ_OBJ) { sj_free(doc); send_error(s, 400, "JSON が不正です"); return; }
    arr = sj_get(doc, "names");
    if (!arr || arr->type != SJ_ARR) { sj_free(doc); send_error(s, 400, "names 配列を指定してください"); return; }
    scope_file = sj_get_str(doc, "file", "");
    scope_func = sj_get_str(doc, "func", "");
    sim_buf_init(&b);
    sim_mutex_lock(G.mu);
    mapped_scope_file = scope_file[0] ? map_src_path_to_sym_file(scope_file) : NULL;
    sim_buf_printf(&b, "{\"step\":%llu,\"values\":{", (unsigned long long)G.step);
    for (el = arr->child; el && count < 128; el = el->next) {
        const char *nm;
        char err[256], tn[256], cand[512];
        sim_ref *ref = NULL;
        const sim_type *t;
        double v = 0;
        if (el->type != SJ_STR || !el->str || !el->str[0] || strlen(el->str) > 256) continue;
        nm = el->str;
        count++;
        /* スコープ優先順: 関数内 static (file/func@name -> func@name) -> ファイル内 static (file/name) -> 無修飾 (グローバル/SFR)
         * 実ファイルパス (sf->path) で見つからない場合は、対応するデバッグ情報上の所属パス (sf->name) にもフォールバックする。 */
        if (!strchr(nm, '@') && !strchr(nm, '/')) {
            if (scope_func[0]) {
                if (scope_file[0] && snprintf(cand, sizeof cand, "%s/%s@%s", scope_file, scope_func, nm) < (int)sizeof cand) {
                    ref = sim_ref_parse_symbol(G.c, cand, err, sizeof err);
                }
                if (!ref && mapped_scope_file &&
                    snprintf(cand, sizeof cand, "%s/%s@%s", mapped_scope_file, scope_func, nm) < (int)sizeof cand) {
                    ref = sim_ref_parse_symbol(G.c, cand, err, sizeof err);
                }
                if (!ref && snprintf(cand, sizeof cand, "%s@%s", scope_func, nm) < (int)sizeof cand) {
                    ref = sim_ref_parse_symbol(G.c, cand, err, sizeof err);
                }
            }
            if (!ref && scope_file[0] && snprintf(cand, sizeof cand, "%s/%s", scope_file, nm) < (int)sizeof cand) {
                ref = sim_ref_parse_symbol(G.c, cand, err, sizeof err);
            }
            if (!ref && mapped_scope_file && snprintf(cand, sizeof cand, "%s/%s", mapped_scope_file, nm) < (int)sizeof cand) {
                ref = sim_ref_parse_symbol(G.c, cand, err, sizeof err);
            }
        }
        if (!ref) ref = sim_ref_parse_symbol(G.c, nm, err, sizeof err);
        if (!ref) {
            const char *slash = strrchr(nm, '/');
            if (slash && slash > nm && slash[1]) {
                size_t plen = (size_t)(slash - nm);
                if (plen < sizeof cand) {
                    char pbuf[512];
                    const char *mapped;
                    memcpy(pbuf, nm, plen);
                    pbuf[plen] = 0;
                    mapped = map_src_path_to_sym_file(pbuf);
                    if (mapped && snprintf(cand, sizeof cand, "%s/%s", mapped, slash + 1) < (int)sizeof cand) {
                        ref = sim_ref_parse_symbol(G.c, cand, err, sizeof err);
                    }
                }
            }
        }
        if (!ref) continue;
        if (sim_ref_prefix(ref) != 0 || !scalar_t(sim_ref_type(ref))) {
            sim_ref_free(ref);
            continue;
        }
        if (sim_ref_read_double(G.c, ref, &v) != 0) {
            sim_ref_free(ref);
            continue;
        }
        t = sim_ref_type(ref);
        sim_type_display(t, tn, sizeof tn);
        if (!first) sim_buf_addc(&b, ',');
        first = 0;
        sim_buf_json_str(&b, nm);
        sim_buf_adds(&b, ":{\"value\":");
        sim_buf_json_num(&b, v);
        sim_buf_adds(&b, ",\"type\":");
        sim_buf_json_str(&b, tn);
        sim_buf_addc(&b, '}');
        sim_ref_free(ref);
    }
    sim_buf_adds(&b, "}}");
    sim_mutex_unlock(G.mu);
    sj_free(doc);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_trace_state(sim_sock s, req_t *r)
{
    char seq_s[32] = "", last_s[16] = "";
    uint64_t after_seq = 0, latest_seq = 0;
    int only_last = 0;
    sim_buf b;
    sim_trace_hit *hits = NULL;
    sim_trace_event *evs = NULL;
    size_t nhits = 0, nevs = 0, i;
    if (query_param(r->query, "afterSeq", seq_s, sizeof seq_s) && seq_s[0])
        sim_parse_uint(seq_s, UINT64_MAX, &after_seq);
    if (query_param(r->query, "onlyLast", last_s, sizeof last_s) && !strcmp(last_s, "1"))
        only_last = 1;
    sim_buf_init(&b);
    sim_mutex_lock(G.mu);
    if (G.b->trace_read_hits) {
        size_t cnt = G.b->trace_read_hits(G.b, NULL, 0, only_last);
        if (cnt > 0) {
            hits = sim_xmalloc(cnt * sizeof *hits);
            nhits = G.b->trace_read_hits(G.b, hits, cnt, only_last);
            if (nhits > cnt) nhits = cnt;
        }
    }
    if (G.b->trace_read_events) {
        size_t cap = 500;
        evs = sim_xmalloc(cap * sizeof *evs);
        nevs = G.b->trace_read_events(G.b, after_seq, evs, cap);
        if (nevs > cap) nevs = cap;
    }
    sim_buf_printf(&b, "{\"enabled\":%s,\"step\":%llu,\"funcFilter\":",
                   G.trace_enabled ? "true" : "false", (unsigned long long)G.step);
    sim_buf_json_str(&b, G.trace_func_filter);
    sim_buf_adds(&b, ",\"hits\":[");
    for (i = 0; i < nhits; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_printf(&b, "{\"fileId\":%d,\"line\":%u,\"hits\":%u,\"totalHits\":%u,\"lastCycle\":%u}",
                       hits[i].file_id, hits[i].line, hits[i].hits, hits[i].total_hits, hits[i].last_cycle);
    }
    sim_buf_adds(&b, "],\"events\":[");
    for (i = 0; i < nevs; i++) {
        if (i) sim_buf_addc(&b, ',');
        sim_buf_printf(&b, "{\"seq\":%llu,\"cycle\":%u,\"fileId\":%d,\"line\":%u,\"func\":",
                       (unsigned long long)evs[i].seq, evs[i].cycle, evs[i].file_id, evs[i].line);
        sim_buf_json_str(&b, evs[i].func ? evs[i].func : "");
        sim_buf_addc(&b, '}');
        if (evs[i].seq > latest_seq) latest_seq = evs[i].seq;
    }
    sim_buf_printf(&b, "],\"latestSeq\":%llu,\"debug\":", (unsigned long long)(latest_seq ? latest_seq : after_seq));
    json_debug_state(&b);
    sim_buf_adds(&b, ",\"breakpoints\":");
    json_breakpoints(&b);
    sim_buf_addc(&b, '}');
    sim_mutex_unlock(G.mu);
    free(hits);
    free(evs);
    send_json(s, 200, &b);
    sim_buf_free(&b);
}

static void api_stream(sim_sock s)
{
    const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"
                      "Cache-Control: no-store\r\nConnection: keep-alive\r\n\r\n";
    uint64_t my_watch = (uint64_t)-1, my_state = (uint64_t)-1, my_values = (uint64_t)-1, my_trace = (uint64_t)-1, my_epoch, cursor, last_state_sent = 0;
    if (sim_send_all(s, hdr, strlen(hdr))) return;
    sim_mutex_lock(G.mu);
    my_epoch = G.epoch;
    cursor = G.total > SSE_MAX_ROWS ? G.total - SSE_MAX_ROWS : 0;
    if (G.total > G.cap && cursor < G.total - G.cap) cursor = G.total - G.cap;
    sim_mutex_unlock(G.mu);
    for (;;) {
        sim_buf b;
        uint64_t now = sim_now_ns();
        sim_buf_init(&b);
        sim_mutex_lock(G.mu);
        if (G.epoch != my_epoch) { my_epoch = G.epoch; cursor = 0; my_watch = (uint64_t)-1; }
        if (G.watch_ver != my_watch) {
            my_watch = G.watch_ver;
            sim_buf_adds(&b, "event: hello\ndata: ");
            json_hello(&b);
            sim_buf_adds(&b, "\n\n");
        }
        if (G.total > cursor) {
            uint64_t i, first = cursor;
            int k;
            if (G.total - first > SSE_MAX_ROWS) first = G.total - SSE_MAX_ROWS;
            if (G.total > G.cap && first < G.total - G.cap) first = G.total - G.cap;
            sim_buf_printf(&b, "event: samples\ndata: {\"step0\":%llu,\"names\":",
                           (unsigned long long)G.ring[first % G.cap].step);
            json_watch_names(&b);
            sim_buf_adds(&b, ",\"rows\":[");
            for (i = first; i < G.total; i++) {
                rec_row *r = &G.ring[i % G.cap];
                if (i > first) sim_buf_addc(&b, ',');
                sim_buf_addc(&b, '[');
                for (k = 0; k < G.nwatch; k++) {
                    int col = G.watch[k].col;
                    if (k) sim_buf_addc(&b, ',');
                    if (col < r->nout) sim_buf_json_num(&b, r->v[col]);
                    else sim_buf_adds(&b, "null");
                }
                sim_buf_addc(&b, ']');
            }
            sim_buf_adds(&b, "]}\n\n");
            cursor = G.total;
        }
        if (G.values_ver != my_values) {
            my_values = G.values_ver;
            sim_buf_adds(&b, "event: values\ndata: ");
            json_values(&b);
            sim_buf_adds(&b, "\n\n");
        }
        if (G.state_ver != my_state || now - last_state_sent > 1000000000ULL) {
            my_state = G.state_ver;
            last_state_sent = now;
            sim_buf_adds(&b, "event: state\ndata: ");
            json_state(&b);
            sim_buf_adds(&b, "\n\n");
        }
        if (G.trace_ver != my_trace) {
            my_trace = G.trace_ver;
            sim_buf_printf(&b, "event: trace\ndata: {\"ver\":%llu,\"step\":%llu,\"enabled\":%s,\"debug\":",
                           (unsigned long long)my_trace, (unsigned long long)G.step,
                           G.trace_enabled ? "true" : "false");
            json_debug_state(&b);
            sim_buf_adds(&b, "}\n\n");
        }
        sim_mutex_unlock(G.mu);
        if (b.len && sim_send_all(s, b.p, b.len)) { sim_buf_free(&b); return; }
        sim_buf_free(&b);
        sim_sleep_ms(SSE_INTERVAL_MS);
    }
}

static const char PLACEHOLDER[] =
    "<!doctype html><html lang=\"ja\"><head><meta charset=\"utf-8\"><title>sim GUI 未ビルド</title>"
    "<style>body{font-family:sans-serif;max-width:40em;margin:3em auto;padding:0 1em;line-height:1.6}"
    "code{background:#eee;padding:0 .3em}</style></head><body>"
    "<h1>GUI が未ビルドです</h1>"
    "<p>実行ファイルの隣に <code>sim_gui.html</code> がありません。"
    "<code>gui/dist/sim_gui.html</code> を用意してから、もう一度ビルドしてください。</p>"
    "<p>サーバは動いています。API（<code>/api/info</code>、<code>/api/stream</code> など）は使えます。</p>"
    "</body></html>";

static void serve_index(sim_sock s)
{
    size_t n;
    char *html = sim_read_file(G.html_path, &n);
    if (html) {
        send_resp(s, 200, "text/html; charset=utf-8", html, n, NULL);
        free(html);
    } else {
        send_resp(s, 200, "text/html; charset=utf-8", PLACEHOLDER, sizeof PLACEHOLDER - 1, NULL);
    }
}

static void handle_conn(void *arg)
{
    sim_sock s = (sim_sock)(intptr_t)arg;
    req_t r;
    int rc;
    sim_sock_set_timeout(s, 10000);
    rc = read_request(s, &r);
    if (rc == -2) { send_error(s, 413, "本文が大きすぎます"); sim_close_sock(s); return; }
    if (rc == -3) { send_error(s, 400, "Content-Length が数値ではありません"); sim_close_sock(s); return; }
    if (rc) { sim_close_sock(s); return; }
    if (strcmp(r.method, "OPTIONS") == 0) send_resp(s, 204, "text/plain", "", 0, NULL);
    else if (strcmp(r.method, "GET") == 0 && (strcmp(r.path, "/") == 0 || strcmp(r.path, "/index.html") == 0 || strcmp(r.path, "/sim_gui.html") == 0)) serve_index(s);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/info") == 0) api_info(s);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/symbols") == 0) api_symbols(s, &r);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/stream") == 0) api_stream(s);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/export.csv") == 0) api_export(s);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/control") == 0) api_control(s, &r);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/watch") == 0) api_watch(s, &r);
    else if ((!strcmp(r.method, "GET") || !strcmp(r.method, "POST")) && !strcmp(r.path, "/api/variants")) api_variants(s, &r);
    else if ((!strcmp(r.method, "GET") || !strcmp(r.method, "POST")) && !strcmp(r.path, "/api/signals")) api_signals(s, &r);
    else if (!strcmp(r.method, "POST") && !strcmp(r.path, "/api/init")) api_init(s, &r);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/write") == 0) api_write(s, &r);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/load-csv") == 0) api_load_csv(s, &r);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/source-files") == 0) api_source_files(s);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/source") == 0) api_source(s, &r);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/trace/config") == 0) api_trace_config(s, &r);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/trace/state") == 0) api_trace_state(s, &r);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/debug/breakpoints") == 0) api_debug_breakpoints(s);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/debug/breakpoint") == 0) api_debug_breakpoint(s, &r);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/debug/action") == 0) api_debug_action(s, &r);
    else if ((!strcmp(r.method, "GET") || !strcmp(r.method, "POST")) && !strcmp(r.path, "/api/triggers")) api_triggers(s, &r);
    else if ((!strcmp(r.method, "GET") || !strcmp(r.method, "POST")) && !strcmp(r.path, "/api/write-watch")) api_write_watch(s, &r);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/write-watch/detail") == 0) api_write_watch_detail(s, &r);
    else if (strcmp(r.method, "GET") == 0 && strcmp(r.path, "/api/locals") == 0) api_locals(s);
    else if (strcmp(r.method, "POST") == 0 && strcmp(r.path, "/api/peek") == 0) api_peek(s, &r);
    else if (strncmp(r.path, "/api/", 5) == 0) {
        char m[2200];
        snprintf(m, sizeof m, "%s %s はありません", r.method, r.path);
        send_error(s, 404, m);
    } else {
        send_resp(s, 404, "text/plain; charset=utf-8", "not found", 9, NULL);
    }
    free(r.body);
    sim_close_sock(s);
}

int sim_gui_run(sim_ctx *c, const sim_gui_opts *o)
{
    char err[1024], url[128];
    sim_sock ls;
    memset(&G, 0, sizeof G);
    G.c = c;
    G.signals_path = o->signals_path ? o->signals_path : "sim_gui_signals.yaml";
    G.variants_path = o->variants_path ? o->variants_path : "sim_gui_variants.json";
    G.b = sim_ctx_backend(c);
    G.dbg_next_action = -2;
    if (G.b->dbg_set_pause_cb) G.b->dbg_set_pause_cb(G.b, gui_dbg_pause_cb, NULL);
    G.mu = sim_mutex_new();
    G.cv = sim_cond_new();
    G.period_ms = o->period_ms > 0 ? o->period_ms : 5;
    G.speed = o->speed >= 0 ? o->speed : 1;
    G.cap = o->record_max > 0 ? (size_t)o->record_max : 200000;
    G.ring = sim_xcalloc(G.cap, sizeof *G.ring);
    G.port = o->port;
    {
        char *p = sim_path_join(o->html_dir ? o->html_dir : sim_exe_dir(), "sim_gui.html");
        snprintf(G.html_path, sizeof G.html_path, "%s", p);
        free(p);
    }
    {
        const char *fn = o->func ? o->func : G.b->default_func;
        if (fn && fn[0] && set_func_locked(fn, err, sizeof err)) {
            fprintf(stderr, "sim gui: 警告: %s\n", err);
            if (o->func) return 2;
        }
    }
    if (!sim_ctx_func(c)) fprintf(stderr, "sim gui: 対象関数が未設定です。画面で選ぶか --func で指定してください\n");
    /* Windows は既定の刻みが約 15.6 ms で、Sleep(1) と条件変数の待ちがその単位に
     * 切り上げられ、周期 5 ms では遅れが積み上がってオーバーランになる。
     * スレッド開始前に 1 ms にし、正常終了時は atexit、起動失敗時は明示的に戻す */
    if (atexit(sim_timer_fine_end) == 0) sim_timer_fine_begin();
    if (sim_net_init()) { fprintf(stderr, "sim gui: ネットワークの初期化に失敗しました\n"); sim_timer_fine_end(); return 2; }
    ls = sim_listen_local(o->port, err, sizeof err);
    if (ls == SIM_SOCK_INVALID) { fprintf(stderr, "sim gui: %s\n", err); sim_timer_fine_end(); return 2; }
    if (sim_thread_start(sim_loop, NULL)) { fprintf(stderr, "sim gui: スレッドを作れません\n"); sim_timer_fine_end(); return 2; }
    snprintf(url, sizeof url, "http://127.0.0.1:%d/", o->port);
    fprintf(stdout, "sim gui: %s で待ち受けています（周期 %g ms、関数 %s）。止めるには Ctrl+C\n", url, G.period_ms,
            G.func[0] ? G.func : "未設定");
    {
        FILE *probe = sim_fopen(G.html_path, "rb");
        if (probe) fclose(probe);
        else fprintf(stdout, "sim gui: %s がないので「GUI が未ビルド」のページを返します\n", G.html_path);
    }
    fflush(stdout);
    if (o->open_browser) sim_open_browser(url);
    for (;;) {
        sim_sock cs = sim_accept(ls);
        if (cs == SIM_SOCK_INVALID) { sim_sleep_ms(10); continue; }
        if (sim_thread_start(handle_conn, (void *)(intptr_t)cs)) sim_close_sock(cs);
    }
}
