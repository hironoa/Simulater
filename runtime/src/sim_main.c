/*
 * sim_main.c - コマンドライン
 *
 *   sim run [--abs X.abs] [--cfg sim.cfg] <テスト.csv>... [-o 出力フォルダ] [--expect-actual] [--fixed-time] [--quiet]
 *   sim gui [--abs X.abs] [--cfg sim.cfg] [--port 8765] [--period-ms 5] [--func 関数名] [--speed 1] [--no-browser] [--record-max N]
 *   sim list [--abs X.abs] [--cfg sim.cfg] [--where] [文字列]
 *   sim info [--abs X.abs] [--cfg sim.cfg]
 *   sim --version
 *   共通: --verbose（-v）で読み込み中の警告と詳細を出す
 *         --defines パス、--cdef 名前[=値]、--mtpj X.mtpj（ヘッダの直アドレス定義とコンパイルスイッチ）
 *
 * 終了コード: 0 = すべて OK、1 = NG あり、2 = 実行できないエラー
 */
#define _CRT_SECURE_NO_WARNINGS
#include "sim_backend.h"
#include "sim_csv.h"
#include "sim_defines.h"
#include "sim_expr.h"
#include "sim_gui.h"
#include "sim_cfg.h"
#include "sim_platform.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIM_VERSION "0.1.0"

static void usage(void)
{
    fprintf(stderr,
            "使い方:\n"
            "  sim run --abs <X.abs> [--cfg sim.cfg] <テスト.csv>... [-o 出力フォルダ] [--coverage 出力先] [--expect-actual] [--fixed-time] [--quiet]\n"
            "  sim diff [--a-abs <A.abs>] [--a-cfg <A.cfg>] [--a-exec ...] [--b-abs <B.abs>] [--b-cfg <B.cfg>] [--b-exec ...] [--max-diffs N] <テスト.csv>...\n"
            "  sim gui --abs <X.abs> [--cfg sim.cfg] [--port 8765] [--period-ms 5] [--func 関数名] [--speed 1] [--no-browser] [--record-max N]\n"
            "  sim list --abs <X.abs> [--cfg sim.cfg] [--where] [文字列]\n"
            "  sim info --abs <X.abs> [--cfg sim.cfg] [--trace-startup] [--trace-head N] [--trace-tail N]\n"
            "  sim xlate --abs <X.abs> [--cfg sim.cfg]    すべての関数を C に変換してコンパイルしておく（exec = xlate の準備）\n"
            "  sim --version\n"
            "  共通: --verbose（-v）で読み込みの警告と詳細を出す。--abs を省くと設定ファイルの abs= を使う\n"
            "        --exec interp|xlate|verify|native で実行方式を選ぶ（解釈実行 / C に変換して実行 / 両方で実行して照合 /\n"
            "        製品の C のソースを PC 用にコンパイルした DLL で実行。既定は interp）\n"
            "        --defines <パス> でヘッダの直アドレス定義を読む。--cdef <名前[=値]>（複数可）と --mtpj <X.mtpj> は\n"
            "        その #if / #ifdef の評価に使う定義マクロ。sim list --where は定義元のファイル名と行番号を表示する\n");
}

static sim_open_opts g_open;

/* 共通オプション（--abs、--cfg、--verbose）を取り除く。不正なら -1 */
static int take_common(int *argc, char **argv)
{
    int i, k = 0;
    for (i = 0; i < *argc; i++) {
        if ((strcmp(argv[i], "--abs") == 0 || strcmp(argv[i], "--cfg") == 0) && i + 1 >= *argc) {
            fprintf(stderr, "エラー: %s の後にファイル名がありません\n", argv[i]);
            return -1;
        }
        if (strcmp(argv[i], "--abs") == 0) g_open.abs_path = argv[++i];
        else if (strcmp(argv[i], "--cfg") == 0) g_open.cfg_path = argv[++i];
        else if (!strcmp(argv[i], "--lmf-names")) g_open.lmf_names = 1;
        else if (!strcmp(argv[i], "--defines")) {
            if (i+1 >= *argc) { fprintf(stderr, "エラー: --defines の後にパスがありません\n"); return -1; }
            g_open.defines = sim_xrealloc(g_open.defines, (size_t)(g_open.ndefines+1)*sizeof *g_open.defines);
            g_open.defines[g_open.ndefines++] = argv[++i];
        }
        else if (!strcmp(argv[i], "--cdef")) {
            if (i+1 >= *argc) { fprintf(stderr, "エラー: --cdef の後に 名前[=値] がありません\n"); return -1; }
            g_open.cdefs = sim_xrealloc(g_open.cdefs, (size_t)(g_open.ncdefs+1)*sizeof *g_open.cdefs);
            g_open.cdefs[g_open.ncdefs++] = argv[++i];
        }
        else if (!strcmp(argv[i], "--mtpj")) {
            if (i+1 >= *argc) { fprintf(stderr, "エラー: --mtpj の後にファイル名がありません\n"); return -1; }
            g_open.mtpj_path = argv[++i];
        }
        else if (!strncmp(argv[i], "--csv-init=", 11)) g_open.csv_init = argv[i] + 11;
        else if (!strcmp(argv[i], "--exec")) {
            if (i + 1 >= *argc) { fprintf(stderr, "エラー: --exec には interp / xlate / verify を指定してください\n"); return -1; }
            g_open.exec = argv[++i];
        }
        else if (strcmp(argv[i], "--trace-startup") == 0) g_open.trace_startup = 1;
        else if (!strcmp(argv[i], "--trace-head") || !strcmp(argv[i], "--trace-tail")) {
            uint64_t n;
            int head = !strcmp(argv[i], "--trace-head");
            if (i + 1 >= *argc || sim_parse_uint(argv[++i], 10000, &n) || !n) {
                fprintf(stderr, "エラー: 診断の表示件数は 1〜10000 にしてください\n");
                return -1;
            }
            if (head) g_open.trace_head = (unsigned)n; else g_open.trace_tail = (unsigned)n;
        }
        else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) g_open.verbose++;
        else argv[k++] = argv[i];
    }
    *argc = k;
    return 0;
}

static sim_ctx *open_ctx(void)
{
    char err[2048];
    sim_backend *b;
    g_open.exe_dir = sim_exe_dir();
    b = sim_backend_open(&g_open, err, sizeof err);
    if (!b) {
        fprintf(stderr, "エラー: ターゲットを開けません: %s\n", err);
        return NULL;
    }
    {
        sim_ctx *c = sim_ctx_new(b);
        if (sim_defines_load(c, &g_open, err, sizeof err)) {
            fprintf(stderr, "エラー: 定義を読めません: %s\n", err);
            sim_ctx_free(c); b->close(b); return NULL;
        }
        return c;
    }
}

typedef struct {
    char *name;
    uint64_t count;
    double min_v, max_v;
    double uniq[16];
    int nuniq;
    int uniq_overflow;
} val_range_t;

typedef struct {
    val_range_t *a;
    size_t n, cap;
} val_ranges_t;

static void val_ranges_free(val_ranges_t *vr)
{
    size_t i;
    for (i = 0; i < vr->n; i++) free(vr->a[i].name);
    free(vr->a);
    memset(vr, 0, sizeof *vr);
}

static void on_cov_row_end(void *ctx, sim_ctx *c, const char *func, int row_index,
                           sim_ref *const *out_refs, int nout)
{
    val_ranges_t *vr = ctx;
    int k;
    (void)func; (void)row_index;
    for (k = 0; k < nout; k++) {
        double v = 0;
        const char *nm;
        size_t i;
        val_range_t *e = NULL;
        int j, seen = 0;
        if (!out_refs[k] || sim_ref_read_double(c, out_refs[k], &v) != 0) continue;
        nm = sim_ref_text(out_refs[k]);
        for (i = 0; i < vr->n; i++) {
            if (!strcmp(vr->a[i].name, nm)) { e = &vr->a[i]; break; }
        }
        if (!e) {
            if (vr->n == vr->cap) {
                vr->cap = vr->cap ? vr->cap * 2 : 32;
                vr->a = sim_xrealloc(vr->a, vr->cap * sizeof *vr->a);
            }
            e = &vr->a[vr->n++];
            memset(e, 0, sizeof *e);
            e->name = sim_xstrdup(nm);
            e->min_v = e->max_v = v;
        }
        e->count++;
        if (v < e->min_v) e->min_v = v;
        if (v > e->max_v) e->max_v = v;
        for (j = 0; j < e->nuniq; j++) if (e->uniq[j] == v) { seen = 1; break; }
        if (!seen) {
            if (e->nuniq < 16) e->uniq[e->nuniq++] = v;
            else e->uniq_overflow = 1;
        }
    }
}

static int ends_with_ci_str(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf), i;
    if (n < m) return 0;
    for (i = 0; i < m; i++) {
        char a = s[n - m + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static void write_coverage_report(sim_backend *b, const val_ranges_t *vr, const char *path)
{
    sim_buf out;
    sim_trace_hit *hits = NULL;
    size_t total_lines = 0, hit_lines = 0, i;
    int as_json = ends_with_ci_str(path, ".json");
    sim_buf_init(&out);
    if (b->trace_read_hits) {
        total_lines = b->trace_read_hits(b, NULL, 0, -1);
        if (total_lines > 0) {
            hits = sim_xmalloc(total_lines * sizeof *hits);
            total_lines = b->trace_read_hits(b, hits, total_lines, -1);
            for (i = 0; i < total_lines; i++) if (hits[i].total_hits > 0) hit_lines++;
        }
    }
    if (as_json) {
        double pct = total_lines ? (double)hit_lines * 100.0 / (double)total_lines : 0.0;
        sim_buf_printf(&out, "{\"c0\":{\"totalLines\":%zu,\"hitLines\":%zu,\"percent\":%.2f,\"unreached\":[",
                       total_lines, hit_lines, pct);
        {
            int first = 1;
            for (i = 0; i < total_lines; i++) {
                const sim_src_file *sf;
                if (hits[i].total_hits > 0) continue;
                sf = b->src_file_at ? b->src_file_at(b, (size_t)hits[i].file_id) : NULL;
                if (!first) sim_buf_addc(&out, ',');
                first = 0;
                sim_buf_adds(&out, "{\"file\":");
                sim_buf_json_str(&out, sf && sf->name ? sf->name : "");
                sim_buf_printf(&out, ",\"line\":%u,\"func\":", hits[i].line);
                sim_buf_json_str(&out, hits[i].func ? hits[i].func : "");
                sim_buf_addc(&out, '}');
            }
        }
        sim_buf_adds(&out, "]},\"valueRanges\":[");
        for (i = 0; i < vr->n; i++) {
            int j;
            if (i) sim_buf_addc(&out, ',');
            sim_buf_adds(&out, "{\"name\":");
            sim_buf_json_str(&out, vr->a[i].name);
            sim_buf_printf(&out, ",\"count\":%llu,\"min\":", (unsigned long long)vr->a[i].count);
            sim_buf_json_num(&out, vr->a[i].min_v);
            sim_buf_adds(&out, ",\"max\":");
            sim_buf_json_num(&out, vr->a[i].max_v);
            sim_buf_adds(&out, ",\"unique\":[");
            for (j = 0; j < vr->a[i].nuniq; j++) {
                if (j) sim_buf_addc(&out, ',');
                sim_buf_json_num(&out, vr->a[i].uniq[j]);
            }
            sim_buf_printf(&out, "],\"moreUnique\":%s}", vr->a[i].uniq_overflow ? "true" : "false");
        }
        sim_buf_adds(&out, "]}\n");
    } else {
        double pct = total_lines ? (double)hit_lines * 100.0 / (double)total_lines : 0.0;
        sim_buf_printf(&out, "=== C0 行カバレッジ ===\n合計: %zu / %zu 行 (%.1f%%)\n\n", hit_lines, total_lines, pct);
        if (total_lines > hit_lines) {
            sim_buf_adds(&out, "未到達行:\n");
            for (i = 0; i < total_lines; i++) {
                const sim_src_file *sf;
                if (hits[i].total_hits > 0) continue;
                sf = b->src_file_at ? b->src_file_at(b, (size_t)hits[i].file_id) : NULL;
                sim_buf_printf(&out, "  %s:%u (%s)\n", sf && sf->name ? sf->name : "?",
                               hits[i].line, hits[i].func && hits[i].func[0] ? hits[i].func : "-");
            }
            sim_buf_addc(&out, '\n');
        }
        sim_buf_adds(&out, "=== 変数値域サマリ ===\n");
        for (i = 0; i < vr->n; i++) {
            int j;
            sim_buf_printf(&out, "  %-32s 件数=%llu min=%g max=%g 出現値=[",
                           vr->a[i].name, (unsigned long long)vr->a[i].count, vr->a[i].min_v, vr->a[i].max_v);
            for (j = 0; j < vr->a[i].nuniq; j++) {
                if (j) sim_buf_adds(&out, ", ");
                sim_buf_printf(&out, "%g", vr->a[i].uniq[j]);
            }
            if (vr->a[i].uniq_overflow) sim_buf_adds(&out, ", ...");
            sim_buf_adds(&out, "]\n");
        }
    }
    if (sim_write_file(path, sim_buf_cstr(&out), out.len)) {
        fprintf(stderr, "エラー: カバレッジレポート %s を書けません\n", path);
    } else {
        fprintf(stdout, "C0 行カバレッジ: %zu / %zu 行 (%.1f%%)、変数値域: %zu 件 -> %s\n",
                hit_lines, total_lines, total_lines ? (double)hit_lines * 100.0 / (double)total_lines : 0.0,
                vr->n, path);
    }
    free(hits);
    sim_buf_free(&out);
}

static int cmd_run(int argc, char **argv)
{
    sim_csv_opts o;
    sim_csv_stats st;
    const char **files;
    const char *cov_path = NULL;
    val_ranges_t vr;
    int nfiles = 0, i;
    sim_ctx *c;
    uint64_t t0;
    memset(&o, 0, sizeof o);
    memset(&st, 0, sizeof st);
    memset(&vr, 0, sizeof vr);
    o.outdir = "result";
    files = calloc((size_t)argc + 1, sizeof *files);
    if (!files) return 2;
    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) o.outdir = argv[++i];
        else if (strcmp(argv[i], "--coverage") == 0 && i + 1 < argc) cov_path = argv[++i];
        else if (strcmp(argv[i], "--expect-actual") == 0) o.expect_actual = 1;
        else if (strcmp(argv[i], "--fixed-time") == 0) o.fixed_time = 1;
        else if (strcmp(argv[i], "--quiet") == 0) { o.quiet = 1; g_open.quiet_xlate = 1; }
        else if (argv[i][0] == '-' && argv[i][1]) { fprintf(stderr, "エラー: 不明なオプション %s\n", argv[i]); usage(); free(files); return 2; }
        else files[nfiles++] = argv[i];
    }
    if (nfiles == 0) { fprintf(stderr, "エラー: テスト CSV を指定してください\n"); usage(); free(files); return 2; }
    o.inputs = files;
    o.ninputs = nfiles;
    if (sim_csv_check_outputs(&o)) { free(files); return 2; }
    if (cov_path) g_open.enable_trace = 1;
    c = open_ctx();
    if (!c) { free(files); return 2; }
    if (cov_path) {
        sim_backend *b = sim_ctx_backend(c);
        if (b->trace_configure) {
            sim_trace_cfg tcfg;
            memset(&tcfg, 0, sizeof tcfg);
            tcfg.enabled = 1;
            tcfg.max_events = 100;
            tcfg.keep_on_reset = 1;
            b->trace_configure(b, &tcfg);
        }
        o.on_row_end = on_cov_row_end;
        o.on_row_ctx = &vr;
    }
    t0 = sim_now_ns();
    for (i = 0; i < nfiles; i++) sim_csv_run_file(c, files[i], &o, &st);
    fprintf(stdout, "合計: 総数 %ld, OK %ld, NG %ld, NO Check %ld", st.total, st.ok, st.ng, st.nocheck);
    if (st.errors) fprintf(stdout, ", エラー %d", st.errors);
    fprintf(stdout, "\n実行時間: %.3f 秒（対象関数 %.3f 秒）\n", (double)(sim_now_ns() - t0) / 1e9, st.seconds);
    free(files);
    {
        sim_backend *b = sim_ctx_backend(c);
        if (cov_path) write_coverage_report(b, &vr, cov_path);
        val_ranges_free(&vr);
        if (b->exec_stats) {
            sim_exec_stats es;
            double sec = st.seconds;
            uint64_t n;
            b->exec_stats(b, &es);
            n = es.insns >= es.startup_insns ? es.insns - es.startup_insns : es.insns;
            fprintf(stdout, "実行命令数: %llu（スタートアップ %llu を除く）、呼び出し %llu 回、所要時間 %.3f 秒、%.1f 百万命令/秒\n",
                    (unsigned long long)n, (unsigned long long)es.startup_insns, (unsigned long long)es.calls, sec,
                    sec > 0 ? (double)n / sec / 1e6 : 0.0);
            if (es.xl_mode)
                fprintf(stdout, "変換したコードで実行: %llu 命令（%.1f%%）。残りは解釈実行\n", (unsigned long long)es.xl_insns,
                        n > 0 ? (double)es.xl_insns * 100.0 / (double)n : 0.0);
        }
        sim_ctx_free(c);
        b->close(b);
    }
    if (st.errors) return 2;
    return st.ng ? 1 : 0;
}

static int cmd_gui(int argc, char **argv)
{
    sim_gui_opts o;
    sim_ctx *c;
    int i;
    memset(&o, 0, sizeof o);
    o.port = 8765;
    o.period_ms = 5;
    o.speed = 1;
    o.open_browser = 1;
    o.record_max = 200000;
    /* 数値は文字列全体を読み、範囲外や末尾のごみ（8765x、1e400、nan）を別の値にせずエラーにする */
    for (i = 0; i < argc; i++) {
        uint64_t u;
        double d;
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            i++;
            if (sim_parse_uint(argv[i], 65535, &u) || u == 0) {
                fprintf(stderr, "エラー: --port %s は 1〜65535 の整数にしてください\n", argv[i]);
                return 2;
            }
            o.port = (int)u;
        } else if (strcmp(argv[i], "--period-ms") == 0 && i + 1 < argc) {
            i++;
            if (sim_parse_double(argv[i], &d) || !(d >= 0.01 && d <= 60000)) {
                fprintf(stderr, "エラー: --period-ms %s は 0.01〜60000 の数にしてください\n", argv[i]);
                return 2;
            }
            o.period_ms = d;
        } else if (strcmp(argv[i], "--func") == 0 && i + 1 < argc) o.func = argv[++i];
        else if (strcmp(argv[i], "--speed") == 0 && i + 1 < argc) {
            i++;
            if (sim_parse_double(argv[i], &d) || !(d == 0 || (d >= 0.1 && d <= 100))) {
                fprintf(stderr, "エラー: --speed %s は 0（最速）か 0.1〜100 の数にしてください\n", argv[i]);
                return 2;
            }
            o.speed = d;
        } else if (strcmp(argv[i], "--record-max") == 0 && i + 1 < argc) {
            i++;
            if (sim_parse_uint(argv[i], INT_MAX, &u) || u == 0) {
                fprintf(stderr, "エラー: --record-max %s は 1〜%d の整数にしてください\n", argv[i], INT_MAX);
                return 2;
            }
            o.record_max = (int)u;
        }
        else if (strcmp(argv[i], "--html-dir") == 0 && i + 1 < argc) o.html_dir = argv[++i];
        else if (strcmp(argv[i], "--no-browser") == 0) o.open_browser = 0;
        else { fprintf(stderr, "エラー: 不明なオプション %s\n", argv[i]); usage(); return 2; }
    }
    g_open.enable_trace = 1;
    c = open_ctx();
    if (!c) return 2;
    sim_cfg cfg;
    char err[1024];
    char *cfgpath = sim_cfg_locate(g_open.cfg_path, g_open.abs_path);
    sim_cfg_init(&cfg);
    sim_cfg_load(&cfg, cfgpath, err, sizeof err);
    const char *path = sim_cfg_get(&cfg, "gui_variants");
    o.variants_path = sim_cfg_path(&cfg, path ? path : "sim_gui_variants.json");
    path = sim_cfg_get(&cfg, "gui_signals");
    o.signals_path = sim_cfg_path(&cfg, path ? path : "sim_gui_signals.yaml");
    sim_cfg_free(&cfg); free(cfgpath);
    return sim_gui_run(c, &o);
}

static int cmd_list(int argc, char **argv)
{
    sim_ctx *c;
    const char *q = "";
    size_t i, n;
    int where = 0, a;
    sim_backend *b;
    for (a = 0; a < argc; a++) {
        if (!strcmp(argv[a], "--where")) where = 1;
        else if (argv[a][0] == '-' && argv[a][1] == '-') { fprintf(stderr, "エラー: 不明なオプション %s\n", argv[a]); usage(); return 2; }
        else q = argv[a];
    }
    g_open.quiet_xlate = 1;
    c = open_ctx();
    if (!c) return 2;
    b = sim_ctx_backend(c);
    n = sim_ctx_sym_count(c);
    for (i = 0; i < n; i++) {
        char tn[256];
        const sim_var *v = sim_ctx_sym_var(c, i);
        if (!sim_strcasestr_found(sim_ctx_sym_name(c, i), q)) continue;
        sim_type_display(sim_ctx_sym_type(c, i), tn, sizeof tn);
        printf("var  0x%05llX %-40s %s%s  [%s", (unsigned long long)v->addr, sim_ctx_sym_name(c, i), tn,
               sim_ctx_sym_const(c, i) ? " (const)" : "", v->file ? v->file : "");
        /* --where: ヘッダ（defines）や var / varfile から取り込んだ定義は、定義元の行番号も表示する */
        if (where && sim_ctx_sym_line(c, i)) printf(":%u", sim_ctx_sym_line(c, i));
        printf("]\n");
    }
    n = b->func_count(b);
    for (i = 0; i < n; i++) {
        const sim_func *f = b->func_at(b, i);
        int k;
        if (!sim_strcasestr_found(f->name, q)) continue;
        printf("func 0x%05llX %s%s(", (unsigned long long)f->addr, f->is_external ? "" : "static ", f->name);
        for (k = 0; k < f->nparams; k++) {
            char tn[256];
            sim_type_display(f->param_types[k], tn, sizeof tn);
            printf("%s%s %s", k ? ", " : "", tn, f->param_names[k] ? f->param_names[k] : "");
        }
        {
            char tn[256];
            sim_type_display(f->ret, tn, sizeof tn);
            printf("%s) -> %s  [%s]\n", f->variadic ? ", ..." : "", tn, f->file ? f->file : "");
        }
    }
    sim_ctx_free(c);
    b->close(b);
    return 0;
}

/* すべての関数を C に変換してコンパイルしておく（exec = xlate の準備。初回の実行から速い方式で動く） */
static int cmd_xlate(int argc, char **argv)
{
    sim_ctx *c;
    sim_backend *b;
    char err[512];
    int rc = 0;
    (void)argv;
    if (argc > 0) { fprintf(stderr, "エラー: 不明な引数 %s\n", argv[0]); usage(); return 2; }
    if (!g_open.exec) g_open.exec = "xlate";
    if (!strcmp(g_open.exec, "interp")) { fprintf(stderr, "エラー: sim xlate に --exec interp は指定できません\n"); return 2; }
    c = open_ctx();
    if (!c) return 2;
    b = sim_ctx_backend(c);
    if (!b->xlate_all) {
        fprintf(stderr, "エラー: このバックエンドは C への変換に対応していません\n");
        rc = 2;
    } else if (b->xlate_all(b, err, sizeof err)) {
        fprintf(stderr, "エラー: %s\n", err);
        rc = 2;
    }
    sim_ctx_free(c);
    b->close(b);
    return rc;
}

static int cmd_info(int argc, char **argv)
{
    sim_ctx *c;
    sim_backend *b;
    (void)argv;
    if (argc > 0) { fprintf(stderr, "エラー: 不明な引数 %s\n", argv[0]); usage(); return 2; }
    g_open.quiet_xlate = 1;
    c = open_ctx();
    if (!c) return 2;
    b = sim_ctx_backend(c);
    printf("バックエンド: %s\n", b->name);
    if (b->print_info) b->print_info(b, stdout);
    sim_ctx_print_definition_info(c, stdout);
    printf("変数: %zu 個、関数: %zu 個\n", sim_ctx_sym_count(c), b->func_count(b));
    sim_ctx_free(c);
    b->close(b);
    return 0;
}

/* ---- sim diff: 2 つの構成で全変数の「最初のズレ」を自動検出 ---- */

typedef struct {
    char *name;
    char *file;
    int is_float;
    int is_signed;
    uint32_t size;
    uint64_t raw;
} diff_var_snap_t;

typedef struct {
    char *func;
    int row_index;
    diff_var_snap_t *vars;
    size_t nvars;
} diff_row_snap_t;

typedef struct {
    diff_row_snap_t *rows;
    size_t nrows, cap;
    /* B 側比較用 */
    int comparing;
    size_t cur_row;
    int max_diffs;
    int first_diff_found;
    size_t diff_rows;
    size_t compared_vars;
} diff_ctx_t;

static int diff_var_eligible(const sim_type *t, int is_const)
{
    if (is_const || !t) return 0;
    if (t->kind != SIM_T_INT && t->kind != SIM_T_UINT && t->kind != SIM_T_BOOL && t->kind != SIM_T_FLOAT) return 0;
    return t->size >= 1 && t->size <= 8;
}

static int read_sym_raw(sim_backend *b, const sim_var *v, uint64_t *out)
{
    uint8_t buf[8] = {0};
    char err[64];
    uint32_t i, sz = v->type->size;
    uint64_t val = 0;
    if (b->read(b, v->addr, buf, sz, err, sizeof err)) return -1;
    for (i = sz; i > 0; i--) val = (val << 8) | buf[i - 1];
    *out = val;
    return 0;
}

static void format_diff_val(const diff_var_snap_t *s, uint64_t raw, char *out, size_t cap)
{
    if (s->is_float) {
        if (s->size == 4) {
            uint32_t u = (uint32_t)raw;
            float f;
            memcpy(&f, &u, sizeof f);
            snprintf(out, cap, "%g", (double)f);
        } else {
            double d;
            memcpy(&d, &raw, sizeof d);
            snprintf(out, cap, "%g", d);
        }
    } else if (s->is_signed) {
        int bits = (int)(s->size * 8);
        int64_t sv = (bits < 64 && (raw & (1ULL << (bits - 1))))
                         ? (int64_t)(raw | (~0ULL << bits))
                         : (int64_t)raw;
        snprintf(out, cap, "%lld", (long long)sv);
    } else {
        snprintf(out, cap, "%llu", (unsigned long long)raw);
    }
}

static void on_diff_row_a(void *ctx, sim_ctx *c, const char *func, int row_index,
                          sim_ref *const *out_refs, int nout)
{
    diff_ctx_t *dc = ctx;
    sim_backend *b = sim_ctx_backend(c);
    size_t i, n = sim_ctx_sym_count(c), cnt = 0;
    diff_row_snap_t *rs;
    (void)out_refs; (void)nout;
    if (dc->nrows == dc->cap) {
        dc->cap = dc->cap ? dc->cap * 2 : 64;
        dc->rows = sim_xrealloc(dc->rows, dc->cap * sizeof *dc->rows);
    }
    rs = &dc->rows[dc->nrows++];
    memset(rs, 0, sizeof *rs);
    rs->func = sim_xstrdup(func ? func : "");
    rs->row_index = row_index;
    rs->vars = sim_xcalloc(n ? n : 1, sizeof *rs->vars);
    for (i = 0; i < n; i++) {
        const sim_var *v = sim_ctx_sym_var(c, i);
        const sim_type *t = sim_ctx_sym_type(c, i);
        uint64_t raw = 0;
        if (!v || !diff_var_eligible(t, sim_ctx_sym_const(c, i))) continue;
        if (read_sym_raw(b, v, &raw)) continue;
        rs->vars[cnt].name = sim_xstrdup(sim_ctx_sym_name(c, i));
        rs->vars[cnt].file = sim_xstrdup(v->file ? v->file : "");
        rs->vars[cnt].is_float = (t->kind == SIM_T_FLOAT);
        rs->vars[cnt].is_signed = (t->kind == SIM_T_INT);
        rs->vars[cnt].size = t->size;
        rs->vars[cnt].raw = raw;
        cnt++;
    }
    rs->nvars = cnt;
}

static void on_diff_row_b(void *ctx, sim_ctx *c, const char *func, int row_index,
                          sim_ref *const *out_refs, int nout)
{
    diff_ctx_t *dc = ctx;
    sim_backend *b = sim_ctx_backend(c);
    size_t idx = dc->cur_row++, i, j, nb = sim_ctx_sym_count(c);
    const diff_row_snap_t *ra;
    int shown = 0, row_diffs = 0;
    (void)out_refs; (void)nout;
    if (idx >= dc->nrows) return;
    ra = &dc->rows[idx];
    for (i = 0; i < ra->nvars; i++) {
        const diff_var_snap_t *va = &ra->vars[i];
        for (j = 0; j < nb; j++) {
            const sim_var *vb = sim_ctx_sym_var(c, j);
            const sim_type *tb = sim_ctx_sym_type(c, j);
            uint64_t raw_b = 0;
            if (!vb || strcmp(sim_ctx_sym_name(c, j), va->name) != 0) continue;
            if (!diff_var_eligible(tb, sim_ctx_sym_const(c, j))) break;
            if (read_sym_raw(b, vb, &raw_b)) break;
            dc->compared_vars++;
            if (raw_b != va->raw) {
                row_diffs++;
                if (!dc->first_diff_found) {
                    dc->first_diff_found = 1;
                    fprintf(stdout, "最初のズレを検出: 実行 #%zu（関数 %s、ブロック内 %d 行目）\n",
                            idx + 1, func && func[0] ? func : ra->func, row_index);
                }
                if (dc->diff_rows == 0 && shown < dc->max_diffs) {
                    char sa[64], sb[64];
                    format_diff_val(va, va->raw, sa, sizeof sa);
                    format_diff_val(va, raw_b, sb, sizeof sb);
                    fprintf(stdout, "  %-36s A=%-16s B=%-16s [%s]\n",
                            va->name, sa, sb, va->file);
                    shown++;
                }
            }
            break;
        }
    }
    if (row_diffs > 0) {
        if (dc->diff_rows == 0 && row_diffs > shown)
            fprintf(stdout, "  ...ほか %d 変数で差分\n", row_diffs - shown);
        dc->diff_rows++;
    }
}

static void diff_ctx_free(diff_ctx_t *dc)
{
    size_t i, j;
    for (i = 0; i < dc->nrows; i++) {
        free(dc->rows[i].func);
        for (j = 0; j < dc->rows[i].nvars; j++) {
            free(dc->rows[i].vars[j].name);
            free(dc->rows[i].vars[j].file);
        }
        free(dc->rows[i].vars);
    }
    free(dc->rows);
    memset(dc, 0, sizeof *dc);
}

static int cmd_diff(int argc, char **argv)
{
    sim_open_opts oa, ob;
    const char **files;
    int nfiles = 0, i, max_diffs = 20;
    sim_csv_opts co;
    sim_csv_stats sta, stb;
    diff_ctx_t dc;
    sim_ctx *ca, *cb;
    memset(&oa, 0, sizeof oa);
    memset(&ob, 0, sizeof ob);
    memset(&co, 0, sizeof co);
    memset(&sta, 0, sizeof sta);
    memset(&stb, 0, sizeof stb);
    memset(&dc, 0, sizeof dc);
    oa.quiet_xlate = 1;
    ob.quiet_xlate = 1;
    files = calloc((size_t)argc + 1, sizeof *files);
    if (!files) return 2;
    for (i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--a-abs") && i + 1 < argc) oa.abs_path = argv[++i];
        else if (!strcmp(argv[i], "--a-cfg") && i + 1 < argc) oa.cfg_path = argv[++i];
        else if (!strcmp(argv[i], "--a-exec") && i + 1 < argc) oa.exec = argv[++i];
        else if (!strcmp(argv[i], "--b-abs") && i + 1 < argc) ob.abs_path = argv[++i];
        else if (!strcmp(argv[i], "--b-cfg") && i + 1 < argc) ob.cfg_path = argv[++i];
        else if (!strcmp(argv[i], "--b-exec") && i + 1 < argc) ob.exec = argv[++i];
        else if (!strcmp(argv[i], "--max-diffs") && i + 1 < argc) {
            uint64_t u;
            i++;
            if (sim_parse_uint(argv[i], 10000, &u) || u == 0) {
                fprintf(stderr, "エラー: --max-diffs は 1〜10000 の整数にしてください\n");
                free(files);
                return 2;
            }
            max_diffs = (int)u;
        } else if (argv[i][0] == '-' && argv[i][1]) {
            fprintf(stderr, "エラー: 不明なオプション %s\n", argv[i]);
            usage();
            free(files);
            return 2;
        } else {
            files[nfiles++] = argv[i];
        }
    }
    if (nfiles == 0) {
        fprintf(stderr, "エラー: 比較に使うテスト CSV を指定してください\n");
        usage();
        free(files);
        return 2;
    }
    dc.max_diffs = max_diffs;
    co.quiet = 1;
    co.no_write = 1;
    co.inputs = files;
    co.ninputs = nfiles;

    /* 構成 A を実行して各行の全変数スナップショットを採取 */
    g_open = oa;
    ca = open_ctx();
    if (!ca) { free(files); return 2; }
    co.on_row_end = on_diff_row_a;
    co.on_row_ctx = &dc;
    for (i = 0; i < nfiles; i++) sim_csv_run_file(ca, files[i], &co, &sta);
    {
        sim_backend *ba = sim_ctx_backend(ca);
        sim_ctx_free(ca);
        ba->close(ba);
    }
    if (sta.errors) {
        fprintf(stderr, "エラー: 構成 A の実行で %d 件のエラーが起きました\n", sta.errors);
        diff_ctx_free(&dc);
        free(files);
        return 2;
    }

    /* 構成 B を実行して各行の全変数を構成 A と比較 */
    g_open = ob;
    cb = open_ctx();
    if (!cb) { diff_ctx_free(&dc); free(files); return 2; }
    co.on_row_end = on_diff_row_b;
    co.on_row_ctx = &dc;
    for (i = 0; i < nfiles; i++) sim_csv_run_file(cb, files[i], &co, &stb);
    {
        sim_backend *bb = sim_ctx_backend(cb);
        sim_ctx_free(cb);
        bb->close(bb);
    }
    free(files);
    if (stb.errors) {
        fprintf(stderr, "エラー: 構成 B の実行で %d 件のエラーが起きました\n", stb.errors);
        diff_ctx_free(&dc);
        return 2;
    }
    if (!dc.first_diff_found) {
        fprintf(stdout, "差分なし（全 %zu 実行行・延べ %zu 変数が完全一致）\n", dc.nrows, dc.compared_vars);
        diff_ctx_free(&dc);
        return 0;
    }
    fprintf(stdout, "差分あり: 全 %zu 実行行のうち %zu 行で変数の食い違いを検出しました\n", dc.nrows, dc.diff_rows);
    diff_ctx_free(&dc);
    return 1;
}

int main(int argc, char **argv)
{
    sim_console_utf8();
    sim_utf8_args(&argc, &argv);
#ifdef _WIN32
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 4096);
#endif
    if (argc < 2) { usage(); return 2; }
    {
        int n = argc - 2;
        if (strcmp(argv[1], "run") == 0 || strcmp(argv[1], "gui") == 0 || strcmp(argv[1], "list") == 0 ||
            strcmp(argv[1], "info") == 0 || strcmp(argv[1], "xlate") == 0) {
            if (take_common(&n, argv + 2)) { usage(); return 2; }
        }
        if (strcmp(argv[1], "run") == 0) return cmd_run(n, argv + 2);
        if (strcmp(argv[1], "gui") == 0) return cmd_gui(n, argv + 2);
        if (strcmp(argv[1], "list") == 0) return cmd_list(n, argv + 2);
        if (strcmp(argv[1], "info") == 0) return cmd_info(n, argv + 2);
        if (strcmp(argv[1], "xlate") == 0) return cmd_xlate(n, argv + 2);
        if (strcmp(argv[1], "diff") == 0) return cmd_diff(n, argv + 2);
    }
    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "version") == 0) {
        printf("sim %s\n", SIM_VERSION);
        return 0;
    }
    usage();
    return 2;
}
