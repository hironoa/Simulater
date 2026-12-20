/*
 * rl78_backend.c - RL78 の本物のバックエンド
 *
 * .abs（ELF + DWARF）を読み、RL78 CPU コア（rl78/）でスタートアップを実行して、初期設定終了アドレス
 * （既定 main の先頭）で止めた状態を「初期状態」として控える。対象関数は CC-RL の呼び出し規約で呼ぶ。
 *
 * 呼び出し規約（CC-RL）:
 *   引数は左から順に、空いている最優先のレジスタへ。入らなければスタック（低いアドレスから、2 バイト境界）
 *     1 バイト: A, X, C, B, E, D      2 バイト: AX, BC, DE
 *     4 バイト far ポインタ: A-DE, X-DE, C-DE, B-DE, X-BC（上位レジスタの下位 4 ビットがページ）
 *     4 バイトその他: BC-AX, DE-BC     5 バイト以上・8 バイト型: スタック
 *   戻り値: 1 バイト A、2 バイト AX、3 バイト C-AX、far ポインタ A-DE、4 バイト BC-AX、
 *           5 バイト以上は呼び出し側が用意した領域への near ポインタを第 1 引数として渡す
 *   戻り番地は 4 バイト（PC の下位、中位、上位、もう 1 バイト）。ここに番兵アドレスを積み、
 *   そこに置いたブレークポイントで戻りを検出する。もう 1 バイトには PSW を入れておく（RETI でも戻れるように）
 */
#define _CRT_SECURE_NO_WARNINGS
#include "rl78_be.h"
#include "rl78_xl.h"
#include "native_backend.h"
#include "rl78.h"
#include "rl78_abi.h"
#include "sim_cfg.h"
#include "sim_platform.h"
#include "sim_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_STUBS 256
#define SIM_MAX_ARGS_RL78 8

typedef struct {
    uint32_t orig, stub;
    const char *oname, *sname;
    int skip, has_value;
    uint64_t value;
    const sim_type *ret;
    int patched;            /* ブレークポイントが足りず、元の関数の先頭を BR !!stub に書き換えた */
} stub_t;

#define MAX_WRITE_WATCHES 32
#define WRITE_EVENT_CAP 256
#define WW_STACK_CAP 32
#define WW_PATH_CAP 256

typedef struct {
    char *name;
    uint64_t addr;
    uint32_t size;
} rl78_ww_t;

typedef struct {
    uint32_t caller_sp;
    uint32_t caller_pc;
    int32_t caller_lid;
    const char *func;
} rl78_shadow_frame_t;

typedef struct {
    char *owned_name;
    sim_call_frame frames[WW_STACK_CAP];
    size_t nframes;
    int32_t path_lids[WW_PATH_CAP];
    size_t npath;
    int32_t *cycle_lids;
    size_t ncycle;
} rl78_wev_detail_t;

typedef struct {
    int file_id;
    uint32_t line;
    const char *func;
} rl78_src_line_t;

typedef struct {
    rl78_elf elf;
    rl78_symtab st;
    rl78_map map;
    int have_map;
    int is_lmf, ca78k0r, csv_init;
    rl78_warns w;
    sim_cfg cfg;
    char *abs_path, *map_path;

    rl78_cpu *cpu;
    rl78_config cc;
    char core_desc[96];
    rl78_snapshot *snap;

    uint32_t init_end;
    const char *init_end_name;
    uint32_t sentinel;
    uint32_t call_sp;
    uint32_t ram_lo, ram_hi;            /* [lo, hi) */
    uint32_t stack_lo, stack_hi;
    int have_stack;
    uint32_t heap_lo, heap_hi, heap_cur;
    char heap_desc[96];

    stub_t stubs[MAX_STUBS];
    int nstubs;
    stub_t csv_stubs[MAX_STUBS];        /* CSV の % 行による置換（ブロックごとに入れ替える。stubs より優先） */
    unsigned char csv_bp[MAX_STUBS];    /* この置換のために足したブレークポイントなら 1 */
    int ncsv;

    uint64_t max_insns, startup_max;
    uint64_t tot_insns, tot_clocks, ncalls, startup_insns, startup_clocks;

    struct startup_trace *trace;

    int map_sect_ok, map_sect_ng, map_sym_ok, map_sym_ng;

    /* C への変換方式（exec = xlate / verify） */
    int xl_mode;                /* RL78_XL_OFF / ON / VERIFY */
    int xl_quiet;
    int rom_auto;               /* rom_size を読み込む範囲から決めた */
    rl78_xl *xl;
    rl78_snapshot *vsnap;       /* 照合: 呼び出しの直前の状態 */
    uint8_t *vmem, *vmem2;      /* 照合: 変換したコードで実行した後のメモリ、解釈実行の後のメモリ */
    uint64_t verified;          /* 照合した呼び出しの数 */

    /* ソース行・リアルタイムトレース */
    sim_src_file *src_files;
    char **src_paths;
    size_t nsrc_files;
    rl78_src_line_t *src_lines;
    size_t nsrc_lines;
    int32_t *pc_to_line;        /* 0x100000 要素。-1 は未登録 */
    uint32_t *line_hits;        /* 直近周期の通過回数 */
    uint32_t *line_total_hits;  /* 累積通過回数 */
    uint32_t *line_last_cycle;  /* 最後に通過した周期番号 */
    int trace_enabled;
    int trace_keep_on_reset;
    char *trace_func_filter;
    sim_trace_event *trace_ring;
    size_t trace_cap, trace_head, trace_count;
    uint64_t trace_seq;
    uint32_t trace_cycle;
    int32_t trace_last_lid;

    /* 行ブレークポイント・ステップ実行 */
    uint8_t *line_bp;           /* nsrc_lines 要素。1 = ブレーク設定済み */
    size_t nline_bps;
    sim_dbg_pause_cb dbg_cb;
    void *dbg_ctx;
    volatile int dbg_mode;      /* SIM_DBG_* */
    uint32_t dbg_step_sp;
    int32_t dbg_step_lid;
    int32_t dbg_last_lid;

    /* 変数書き換え元の逆引き（データ・ウォッチポイント） */
    rl78_ww_t wwatches[MAX_WRITE_WATCHES];
    int nwwatches;
    sim_write_event *wevents;
    rl78_wev_detail_t *wdetails;
    size_t wev_head, wev_count;
    uint64_t wev_seq;
    rl78_shadow_frame_t ww_stack[WW_STACK_CAP];
    size_t ww_depth;
    int32_t ww_path[WW_PATH_CAP];
    size_t ww_path_head, ww_path_count;
    int32_t ww_path_last_lid;
    uint8_t *ww_cycle_seen;
} be_t;

/* ================================================================ 設定の値 */

/* 10 進、0x 16 進、末尾 H の 16 進（0FFF0H のようなルネサス流）。文字列全体が数値でなければ -1。
 * 符号（-1 が 2^64-1 になる）、64 ビットを超える値（飽和する）、8 進と紛れる 0 始まりの 10 進（010）、末尾のごみは読めない */
static int parse_u64(const char *s, uint64_t *out)
{
    size_t n;
    char tmp[80];
    if (!s) return -1;
    while (*s == ' ') s++;
    n = strlen(s);
    while (n > 0 && s[n - 1] == ' ') n--;
    if (!n) return -1;
    if (n > 1 && (s[n - 1] == 'h' || s[n - 1] == 'H')) {
        size_t i;
        if (n + 1 >= sizeof tmp) return -1;
        for (i = 0; i + 1 < n; i++) if (!isxdigit((unsigned char)s[i])) return -1;
        tmp[0] = '0';
        tmp[1] = 'x';
        memcpy(tmp + 2, s, n - 1);
        tmp[n + 1] = 0;
        return sim_parse_uint(tmp, UINT64_MAX, out) ? -1 : 0;
    }
    return sim_parse_uint_n(s, n, UINT64_MAX, out) ? -1 : 0;
}

/* RL78 のアドレス（0x00000〜0xFFFFF）。上位ビットを捨てて別のアドレスにしない */
static int parse_addr(const char *s, uint32_t *out)
{
    uint64_t v;
    if (parse_u64(s, &v) || v > 0xFFFFFu) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_onoff(const char *s, int *out)
{
    if (!s) return -1;
    if (!strcmp(s, "on") || !strcmp(s, "1") || !strcmp(s, "yes") || !strcmp(s, "true") || !strcmp(s, "ON")) { *out = 1; return 0; }
    if (!strcmp(s, "off") || !strcmp(s, "0") || !strcmp(s, "no") || !strcmp(s, "false") || !strcmp(s, "OFF")) { *out = 0; return 0; }
    return -1;
}

/* "START-END" または "START:SIZE"（16 進） */
static int parse_range(const char *s, uint32_t *lo, uint32_t *hi)
{
    char a[64], b[64];
    const char *sep = strchr(s, '-');
    int is_size = 0;
    uint64_t x, y;
    size_t n;
    if (!sep) { sep = strchr(s, ':'); is_size = 1; }
    if (!sep) return -1;
    n = (size_t)(sep - s);
    if (n >= sizeof a || strlen(sep + 1) >= sizeof b) return -1;
    memcpy(a, s, n);
    a[n] = 0;
    strcpy(b, sep + 1);
    while (n > 0 && a[n - 1] == ' ') a[--n] = 0;
    if (parse_u64(a, &x) || parse_u64(b, &y)) return -1;
    /* RL78 のアドレス空間（0x00000〜0xFFFFF）に収まらない範囲は読めない設定にする（32 ビットへの切り詰めや加算のあふれも含む） */
    if (x >= 0x100000u || y > 0x100000u) return -1;
    y = is_size ? x + y : y + 1;
    if (y <= x || y > 0x100000u) return -1;
    *lo = (uint32_t)x;
    *hi = (uint32_t)y;
    return 0;
}

/* ================================================================ シンボル */

static const rl78_funcinfo *find_func(be_t *z, const char *name)
{
    size_t i;
    const rl78_funcinfo *hit = NULL;
    for (i = 0; i < z->st.nfuncs; i++) {
        if (strcmp(z->st.funcs[i].f.name, name) == 0) {
            if (z->st.funcs[i].f.is_external) return &z->st.funcs[i];
            if (!hit) hit = &z->st.funcs[i];
        }
    }
    return hit;
}

/* ファイル名の照合（大文字小文字と \ / の違いを無視）。path の末尾が file と一致し、その手前がパスの区切りなら一致 */
static int file_tail_match(const char *path, const char *file)
{
    size_t lp = strlen(path), lf = strlen(file), i;
    if (!lf || lf > lp) return 0;
    for (i = 0; i < lf; i++) {
        char a = path[lp - lf + i], c = file[i];
        if (a == '\\') a = '/';
        if (c == '\\') c = '/';
        if (tolower((unsigned char)a) != tolower((unsigned char)c)) return 0;
    }
    return lp == lf || path[lp - lf - 1] == '/' || path[lp - lf - 1] == '\\';
}

/* 「ファイル名/関数名」（WinAMS の static 関数の書き方）。ファイルが一致する関数を優先し、
 * なければ、定義ファイルが分からない同名の関数（デバッグ情報のないシンボルなど）を返す。
 * 同名の関数が別のファイルにしかなければ NULL（別の関数を置き換えない） */
static const rl78_funcinfo *find_func_in(be_t *z, const char *file, const char *name)
{
    size_t i;
    const rl78_funcinfo *nofile = NULL;
    for (i = 0; i < z->st.nfuncs; i++) {
        const rl78_funcinfo *f = &z->st.funcs[i];
        if (strcmp(f->f.name, name)) continue;
        if (f->f.file && f->f.file[0]) { if (file_tail_match(f->f.file, file)) return f; }
        else if (!nofile) nofile = f;
    }
    return nofile;
}

#define ADDR_BAD "アドレスとして読めません（10 進か 0x / 末尾 H の 16 進で 0x00000〜0xFFFFF）"

/* 関数名、「ファイル名/関数名」、ELF のシンボル名、アドレスのどれかを解決する。見つからなければ -1、数字で始まりアドレスとして読めなければ -2 */
static int resolve_code(be_t *z, const char *s, uint32_t *addr, const char **name)
{
    uint64_t v;
    const rl78_funcinfo *f;
    const rl78_sym *y;
    if (!s || !*s) return -1;
    /* 「ファイル名/関数名」は、数字で始まるファイル名（1ngine.c/func）をアドレスと取り違えないよう先に見る */
    {
        const char *sl = strrchr(s, '/');
        if (sl) {
            char file[512];
            size_t n = (size_t)(sl - s);
            if (!n || n >= sizeof file || !sl[1]) return -1;
            memcpy(file, s, n);
            file[n] = 0;
            f = find_func_in(z, file, sl + 1);
            if (!f) return -1;
            *addr = (uint32_t)f->f.addr;
            *name = f->f.name;
            return 0;
        }
    }
    if (isdigit((unsigned char)s[0])) {
        /* 数字で始まる名前はないので、アドレスとして読めなければ -2（別のアドレスや名前にしない） */
        if (parse_u64(s, &v) || v > 0xFFFFFu) return -2;
        *addr = (uint32_t)v;
        *name = s;
        return 0;
    }
    f = find_func(z, s);
    if (f) { *addr = (uint32_t)f->f.addr; *name = f->f.name; return 0; }
    y = rl78_elf_symbol(&z->elf, s);
    if (y) { *addr = y->value; *name = s; return 0; }
    {
        char tmp[512];
        snprintf(tmp, sizeof tmp, "_%s", s);
        y = rl78_elf_symbol(&z->elf, tmp);
        if (y) { *addr = y->value; *name = s; return 0; }
    }
    return -1;
}

static uint32_t sym_value(be_t *z, const char *name, int *found)
{
    const rl78_sym *y = rl78_elf_symbol(&z->elf, name);
    *found = y != NULL;
    return y ? y->value : 0;
}

/* ================================================================ メモリ配置 */

typedef struct { uint32_t lo, hi; } span_t;

static int span_cmp(const void *a, const void *b)
{
    const span_t *x = a, *y = b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

static int overlaps_section(be_t *z, uint32_t lo, uint32_t hi)
{
    int i;
    for (i = 0; i < z->elf.nsect; i++) {
        const rl78_sect *s = &z->elf.sect[i];
        if (!(s->flags & RL78_SHF_ALLOC) || !s->size) continue;
        if (s->addr < hi && s->addr + s->size > lo) return 1;
    }
    return 0;
}

static int layout(be_t *z, char *err, size_t errlen)
{
    int found1, found2, i;
    uint32_t v1, v2;
    const char *s;
    /* RAM */
    v1 = sym_value(z, "__RAM_ADDR_START", &found1);
    v2 = sym_value(z, "__RAM_ADDR_END", &found2);
    if (found1 && v1 >= 0xF0000u && v1 < 0xFFEE0u) {
        z->ram_lo = v1;
        z->ram_hi = found2 && v2 > v1 && v2 <= 0xFFEE0u ? v2 : 0xFFEE0u;
    } else {
        uint32_t lo = 0xFFFFFFFFu;
        for (i = 0; i < z->elf.nsect; i++) {
            const rl78_sect *x = &z->elf.sect[i];
            if ((x->flags & RL78_SHF_ALLOC) && (x->flags & RL78_SHF_WRITE) && x->addr >= 0xF0000u && x->addr < 0xFFEE0u && x->addr < lo) lo = x->addr;
        }
        z->ram_lo = lo != 0xFFFFFFFFu ? (lo & ~0xFFu) : 0xFE900u;
        z->ram_hi = 0xFFEE0u;
    }
    if ((s = sim_cfg_get(&z->cfg, "ram")) && parse_range(s, &z->ram_lo, &z->ram_hi)) {
        snprintf(err, errlen, "sim.cfg: ram = %s を読めません（例: ram = 0xFBF00-0xFFEDF。0x00000〜0xFFFFF の範囲）", s);
        return -1;
    }
    /* スタック */
    if (z->is_lmf) {
        v1 = sym_value(z, "_@STBEG", &found1);
        v2 = sym_value(z, "_@STEND", &found2);
        if (found1 && found2 && v1 > v2 && v1 <= z->ram_hi && v2 >= z->ram_lo) {
            z->stack_lo = v2; z->stack_hi = v1; z->have_stack = 1;
        }
        return 0;
    }
    v1 = sym_value(z, "__STACK_ADDR_START", &found1);
    v2 = sym_value(z, "__STACK_ADDR_END", &found2);
    if (found1 && found2 && v1 > v2) { z->stack_lo = v2; z->stack_hi = v1; z->have_stack = 1; }
    else {
        const rl78_sect *x = rl78_elf_section(&z->elf, ".stack_bss");
        if (x && x->size) { z->stack_lo = x->addr; z->stack_hi = x->addr + x->size; z->have_stack = 1; }
    }
    return 0;
}

static int choose_heap(be_t *z, char *err, size_t errlen)
{
    const char *s = sim_cfg_get(&z->cfg, "heap");
    span_t sp[512];
    int n = 0, i;
    uint32_t best_lo = 0, best_len = 0, cur;
    if (s) {
        if (parse_range(s, &z->heap_lo, &z->heap_hi) == 0) {
            snprintf(z->heap_desc, sizeof z->heap_desc, "sim.cfg の heap");
            return 0;
        }
        snprintf(err, errlen, "sim.cfg: heap = %s を読めません（例: heap = 0xFB000-0xFB3FF または heap = 0xFB000:0x400。0x00000〜0xFFFFF の範囲）", s);
        return -1;
    }
    for (i = 0; i < z->elf.nsect && n < 500; i++) {
        const rl78_sect *x = &z->elf.sect[i];
        if (!(x->flags & RL78_SHF_ALLOC) || !x->size) continue;
        if (x->addr + x->size <= z->ram_lo || x->addr >= z->ram_hi) continue;
        sp[n].lo = x->addr;
        sp[n].hi = x->addr + x->size;
        n++;
    }
    if (z->have_stack) { sp[n].lo = z->stack_lo; sp[n].hi = z->stack_hi; n++; }
    qsort(sp, (size_t)n, sizeof sp[0], span_cmp);
    cur = z->ram_lo;
    for (i = 0; i <= n; i++) {
        uint32_t lo = i < n ? sp[i].lo : z->ram_hi;
        if (lo > cur && lo - cur > best_len) { best_lo = cur; best_len = lo - cur; }
        if (i < n && sp[i].hi > cur) cur = sp[i].hi;
    }
    if (best_len >= 256) {
        /* 開始を偶数に上げた分だけ短くする（隙間の終端を越えて次のセクションに 1 バイト重ねない） */
        uint32_t end = best_lo + best_len;
        best_lo = (best_lo + 1u) & ~1u;
        z->heap_lo = best_lo;
        z->heap_hi = best_lo + ((end - best_lo) & ~1u);
        snprintf(z->heap_desc, sizeof z->heap_desc, "自動: 使われていない RAM");
        return 0;
    }
    if (z->have_stack && z->stack_hi - z->stack_lo >= 512) {
        uint32_t len = (z->stack_hi - z->stack_lo) / 4;
        if (len > 2048) len = 2048;
        z->heap_lo = (z->stack_lo + 1u) & ~1u;
        z->heap_hi = z->heap_lo + (len & ~1u);
        snprintf(z->heap_desc, sizeof z->heap_desc, "自動: スタックの底（使われていない RAM がないため）");
        return 0;
    }
    z->heap_lo = z->heap_hi = 0;
    snprintf(z->heap_desc, sizeof z->heap_desc, "なし（sim.cfg の heap で指定してください）");
    return 0;
}

static int choose_sentinel(be_t *z, char *err, size_t errlen)
{
    const char *s = sim_cfg_get(&z->cfg, "sentinel");
    uint32_t a;
    if (s) {
        /* 番兵には 2 バイト（BR $$）を置くので偶数のアドレス */
        if (parse_addr(s, &a) || (a & 1u) || a > 0xFFFFEu) {
            snprintf(err, errlen, "sim.cfg: sentinel = %s を読めません（0x00000〜0xFFFFE の偶数のアドレス）", s);
            return -1;
        }
        z->sentinel = a;
        return 0;
    }
    for (a = 0xEFFF0u; a > 0x10000u; a -= 0x100u)
        if (!overlaps_section(z, a, a + 16u)) { z->sentinel = a; return 0; }
    z->sentinel = 0xEFFF0u;
    return 0;
}

/* ================================================================ 実行 */

static void disasm_at(be_t *z, uint32_t pc, char *out, size_t n)
{
    char t[96];
    uint8_t b[6];
    int len, i;
    sim_buf sb;
    len = rl78_disasm(z->cpu, pc, t, sizeof t);
    rl78_peek(z->cpu, pc, b, sizeof b);
    sim_buf_init(&sb);
    for (i = 0; i < (len > 0 ? len : 4); i++) sim_buf_printf(&sb, "%s%02X", i ? " " : "", b[i]);
    snprintf(out, n, "%s  %s", sim_buf_cstr(&sb), t);
    sim_buf_free(&sb);
}

static const char *func_name_at(be_t *z, uint32_t pc)
{
    size_t i;
    const char *best = NULL;
    uint32_t ba = 0;
    for (i = 0; i < z->st.nfuncs; i++) {
        const rl78_funcinfo *f = &z->st.funcs[i];
        uint32_t a = (uint32_t)f->f.addr;
        if (a <= pc && a >= ba && (!f->size || pc < a + f->size)) { ba = a; best = f->f.name; }
    }
    return best;
}

static void where(be_t *z, uint32_t pc, char *out, size_t n)
{
    char d[160];
    const char *fn = func_name_at(z, pc);
    disasm_at(z, pc, d, sizeof d);
    if (fn) snprintf(out, n, "PC=0x%05X（%s 内）: %s", pc, fn, d);
    else snprintf(out, n, "PC=0x%05X: %s", pc, d);
}

static const stub_t *stub_at(be_t *z, uint32_t pc)
{
    int i;
    for (i = 0; i < z->ncsv; i++) if (z->csv_stubs[i].orig == pc) return &z->csv_stubs[i];
    for (i = 0; i < z->nstubs; i++) if (z->stubs[i].orig == pc && !z->stubs[i].patched) return &z->stubs[i];
    return NULL;
}

#include "rl78_startup.h"

/* stop_at に着くまで実行する。成功 0 */
static void append_fault_context(be_t *z, const rl78_fault *f, char *err, size_t cap)
{
    sim_buf b;
    const stub_t *stub = stub_at(z, f->pc);
    const char *fn = func_name_at(z, f->pc);
    uint32_t base = 0;
    size_t i, n = strlen(err);
    for (i = 0; fn && i < z->st.nfuncs; i++)
        if (!strcmp(fn, z->st.funcs[i].f.name) && z->st.funcs[i].f.addr <= f->pc && z->st.funcs[i].f.addr >= base)
            base = (uint32_t)z->st.funcs[i].f.addr;
    sim_buf_init(&b);
    sim_buf_printf(&b, " [original bytes=%02X %02X %02X %02X; breakpoint=", f->bytes[0], f->bytes[1], f->bytes[2], f->bytes[3]);
    if (!rl78_has_breakpoint(z->cpu, f->pc)) sim_buf_adds(&b, "none");
    else {
        sim_buf_adds(&b, "registered");
        if (stub) sim_buf_printf(&b, ",%s", stub->skip ? "skip" : "stub");
        if (f->pc == z->init_end) sim_buf_adds(&b, ",init_end");
        if (f->pc == z->sentinel) sim_buf_adds(&b, ",sentinel");
    }
    sim_buf_printf(&b, "; function=%s+0x%X]", fn ? fn : "?", fn ? f->pc - base : 0);
    if (n < cap) snprintf(err + n, cap - n, "%s", sim_buf_cstr(&b));
    sim_buf_free(&b);
}

static void record_src_line(be_t *z, uint32_t pc)
{
    int32_t lid;
    const rl78_src_line_t *sl;
    if (pc >= 0x100000u || !z->pc_to_line) return;
    lid = z->pc_to_line[pc];
    if (lid < 0 || lid == z->trace_last_lid) return;
    z->trace_last_lid = lid;
    z->line_hits[lid]++;
    z->line_total_hits[lid]++;
    z->line_last_cycle[lid] = z->trace_cycle;
    sl = &z->src_lines[lid];
    if (z->trace_func_filter && z->trace_func_filter[0] &&
        !sim_strcasestr_found(sl->func ? sl->func : "", z->trace_func_filter))
        return;
    if (z->trace_ring && z->trace_cap > 0) {
        size_t pos;
        if (z->trace_count < z->trace_cap) {
            pos = (z->trace_head + z->trace_count) % z->trace_cap;
            z->trace_count++;
        } else {
            pos = z->trace_head;
            z->trace_head = (z->trace_head + 1) % z->trace_cap;
        }
        z->trace_ring[pos].seq = ++z->trace_seq;
        z->trace_ring[pos].cycle = z->trace_cycle;
        z->trace_ring[pos].file_id = sl->file_id;
        z->trace_ring[pos].line = sl->line;
        z->trace_ring[pos].func = sl->func ? sl->func : "";
    }
}

static int32_t find_line_at_or_before(const be_t *z, uint32_t pc);

static int check_line_debug(be_t *z, uint32_t pc, char *err, size_t errlen)
{
    int32_t lid;
    uint32_t sp;
    int hit = 0;
    const char *reason = NULL;
    if (!z->dbg_cb || !z->pc_to_line || pc >= 0x100000u) return 0;
    lid = z->pc_to_line[pc];
    if (lid < 0 && z->dbg_mode == SIM_DBG_PAUSE) lid = find_line_at_or_before(z, pc);
    if (lid < 0 || (lid == z->dbg_last_lid && z->dbg_mode != SIM_DBG_PAUSE)) return 0;
    z->dbg_last_lid = lid;
    sp = rl78_get_reg(z->cpu, RL78_REG_SP);
    if (z->line_bp && z->line_bp[lid]) {
        hit = 1;
        reason = "breakpoint";
    } else if (z->dbg_mode == SIM_DBG_PAUSE) {
        hit = 1;
        reason = "pause";
    } else if (z->dbg_mode == SIM_DBG_STEP_INTO) {
        if (lid != z->dbg_step_lid) { hit = 1; reason = "step"; }
    } else if (z->dbg_mode == SIM_DBG_STEP_OVER) {
        if (lid != z->dbg_step_lid && sp >= z->dbg_step_sp) { hit = 1; reason = "step"; }
    } else if (z->dbg_mode == SIM_DBG_STEP_OUT) {
        if (sp > z->dbg_step_sp) { hit = 1; reason = "step"; }
    }
    if (!hit) return 0;
    {
        const rl78_src_line_t *sl = &z->src_lines[lid];
        sim_dbg_state st;
        int act;
        st.paused = 1;
        st.file_id = sl->file_id;
        st.line = sl->line;
        st.func = sl->func ? sl->func : "";
        st.reason = reason;
        act = z->dbg_cb(z->dbg_ctx, &st);
        if (act == SIM_DBG_ABORT) {
            z->dbg_mode = SIM_DBG_RUN;
            snprintf(err, errlen, "デバッグ実行が中断されました");
            return -1;
        }
        z->dbg_mode = act;
        z->dbg_step_sp = sp;
        z->dbg_step_lid = lid;
    }
    return 0;
}

static int32_t find_line_at_or_before(const be_t *z, uint32_t pc);

static void ww_record_line(be_t *z, uint32_t pc)
{
    int32_t lid;
    if (!z->pc_to_line || pc >= 0x100000u) return;
    lid = z->pc_to_line[pc];
    if (lid < 0) return;
    if (z->ww_cycle_seen && (size_t)lid < z->nsrc_lines) z->ww_cycle_seen[lid] = 1;
    if (lid == z->ww_path_last_lid) return;
    z->ww_path_last_lid = lid;
    {
        size_t pos;
        if (z->ww_path_count < WW_PATH_CAP) {
            pos = (z->ww_path_head + z->ww_path_count) % WW_PATH_CAP;
            z->ww_path_count++;
        } else {
            pos = z->ww_path_head;
            z->ww_path_head = (z->ww_path_head + 1) % WW_PATH_CAP;
        }
        z->ww_path[pos] = lid;
    }
}

static int run_to(be_t *z, uint32_t stop_at, uint64_t limit, const char *what, char *err, size_t errlen)
{
    uint64_t remaining = limit;
    for (;;) {
        uint64_t i0 = rl78_insn_count(z->cpu), c0 = rl78_clock_count(z->cpu), di;
        rl78_stop_reason r;
        uint32_t entry = rl78_get_reg(z->cpu, RL78_REG_PC);
        uint32_t sp_before = z->nwwatches > 0 ? rl78_get_reg(z->cpu, RL78_REG_SP) : 0;
        const stub_t *entry_stub;
        int has_line_dbg = (z->dbg_cb != NULL) && (z->nline_bps > 0 || z->dbg_mode != SIM_DBG_RUN);
        int has_ww = z->nwwatches > 0;
        int step1 = z->trace != NULL || has_ww || ((z->trace_enabled || has_line_dbg) && z->pc_to_line != NULL);
        if (entry == stop_at) return 0;
        if (!remaining) {
            char wh[300];
            where(z, entry, wh, sizeof wh);
            snprintf(err, errlen, "%s: 命令数の上限 %llu を超えました（%s）", what, (unsigned long long)limit, wh);
            return -1;
        }
        if (has_ww) {
            while (z->ww_depth > 1 && sp_before >= z->ww_stack[z->ww_depth - 1].caller_sp) z->ww_depth--;
            ww_record_line(z, entry);
        }
        if (z->trace) trace_before(z, entry);
        if (z->trace_enabled && z->pc_to_line) record_src_line(z, entry);
        if (has_line_dbg && z->pc_to_line && check_line_debug(z, entry, err, errlen)) return -1;
        entry_stub = stub_at(z, entry);
        if (entry_stub) {
            if (redirect(z, entry_stub, err, errlen)) return -1;
            /* 置換だけの循環でも命令予算を消費し、無限にホストで回らない。 */
            remaining--;
            continue;
        }
        r = rl78_run(z->cpu, step1 ? 1 : remaining);
        uint32_t pc;
        char wh[300];
        di = rl78_insn_count(z->cpu) - i0;
        if (z->trace && di) trace_after(z, rl78_get_reg(z->cpu, RL78_REG_PC));
        z->tot_insns += di;
        z->tot_clocks += rl78_clock_count(z->cpu) - c0;
        remaining = di >= remaining ? 0 : remaining - di;
        pc = rl78_get_reg(z->cpu, RL78_REG_PC);
        if (has_ww && di > 0) {
            uint32_t sp_after = rl78_get_reg(z->cpu, RL78_REG_SP);
            if (sp_before >= 4 && sp_after == sp_before - 4 && (pc < entry || pc > entry + 5) &&
                z->ww_depth < WW_STACK_CAP) {
                rl78_shadow_frame_t *fr = &z->ww_stack[z->ww_depth++];
                fr->caller_sp = sp_before;
                fr->caller_pc = entry;
                fr->caller_lid = find_line_at_or_before(z, entry);
                fr->func = func_name_at(z, pc);
            }
        }
        switch (r) {
        case RL78_STOP_BREAKPOINT: {
            const stub_t *s;
            if (pc == stop_at) return 0;
            s = stub_at(z, pc);
            if (s) { continue; }
            where(z, pc, wh, sizeof wh);
            snprintf(err, errlen, "%s: 予期しないブレークポイント（%s）", what, wh);
            return -1;
        }
        case RL78_STOP_LIMIT:
            if (step1 && remaining) continue;
            if (pc == stop_at) return 0;
            where(z, pc, wh, sizeof wh);
            snprintf(err, errlen, "%s: 命令数の上限 %llu を超えました。無限ループか暴走の可能性があります（%s）。"
                     "周辺機能の待ちならスタブ（sim.cfg の stub =）で置き換えてください",
                     what, (unsigned long long)limit, wh);
            return -1;
        case RL78_STOP_UNDEFINED: {
            const rl78_fault *f = rl78_last_fault(z->cpu);
            const char *fn = func_name_at(z, f->pc);
            if (z->trace) z->trace->ff_fault = f->bytes[0] == 0xFF;
            if (f->bytes[0] == 0xFF) {
                snprintf(err, errlen, "%s: 命令コード FFH を実行しました。実機では不正命令による内部リセットがかかります（ソフトが意図的にリセットをかけた可能性があります）（PC=0x%05X%s%s%s、バイト列 %02X %02X %02X %02X）",
                         what, f->pc, fn ? "、" : "", fn ? fn : "", fn ? " 内" : "",
                         f->bytes[0], f->bytes[1], f->bytes[2], f->bytes[3]);
                append_fault_context(z, f, err, errlen);
                return -1;
            }
            snprintf(err, errlen, "%s: 未定義命令を実行しようとしました（PC=0x%05X%s%s%s、バイト列 %02X %02X %02X %02X）。暴走の可能性があります",
                     what, f->pc, fn ? "、" : "", fn ? fn : "", fn ? " 内" : "", f->bytes[0], f->bytes[1], f->bytes[2], f->bytes[3]);
            append_fault_context(z, f, err, errlen);
            return -1;
        }
        case RL78_STOP_HALT: case RL78_STOP_STOPMODE:
            where(z, pc, wh, sizeof wh);
            snprintf(err, errlen, "%s: %s 命令で止まりました（%s）。sim.cfg の %s = ignore で読み飛ばせます", what,
                     r == RL78_STOP_HALT ? "HALT" : "STOP", wh, r == RL78_STOP_HALT ? "halt" : "stop");
            return -1;
        case RL78_STOP_REQUEST:
            if (z->dbg_cb && z->dbg_mode == SIM_DBG_PAUSE) continue;
            where(z, pc, wh, sizeof wh);
            snprintf(err, errlen, "%s: 実行が止まりました（%s、%s）", what, rl78_stop_reason_name(r), wh);
            return -1;
        default:
            where(z, pc, wh, sizeof wh);
            snprintf(err, errlen, "%s: 実行が止まりました（%s、%s）", what, rl78_stop_reason_name(r), wh);
            return -1;
        }
    }
}

/* ================================================================ 呼び出し */

/* 対象関数を番兵まで実行する。照合（exec = verify）では、同じ呼び出しを「変換したコード」と「解釈実行」の両方で
 * 実行して、レジスタ・命令数・クロック数・メモリ全体が一致することを確かめる。残す状態は解釈実行のもの */
static int run_call(be_t *z, const char *what, char *err, size_t errlen)
{
    uint64_t ti, tc, i0, c0, xi, xc;
    uint32_t regs[RL78_REG_COUNT];
    char e1[1024];
    int rc1, rc2, r;
    if (z->xl_mode != RL78_XL_VERIFY || !z->xl || !rl78_xl_loaded(z->xl))
        return run_to(z, z->sentinel, z->max_insns, what, err, errlen);
    ti = z->tot_insns;
    tc = z->tot_clocks;
    rl78_snapshot_update(z->cpu, z->vsnap);
    i0 = rl78_insn_count(z->cpu);
    c0 = rl78_clock_count(z->cpu);
    e1[0] = 0;
    rc1 = run_to(z, z->sentinel, z->max_insns, what, e1, sizeof e1);
    for (r = 0; r < RL78_REG_COUNT; r++) regs[r] = rl78_get_reg(z->cpu, (rl78_reg)r);
    xi = rl78_insn_count(z->cpu) - i0;
    xc = rl78_clock_count(z->cpu) - c0;
    rl78_peek(z->cpu, 0, z->vmem, 0x100000);
    /* 呼び出しの直前に戻し、解釈実行でやり直す */
    rl78_snapshot_restore(z->cpu, z->vsnap);
    z->tot_insns = ti;
    z->tot_clocks = tc;
    rl78_xl_set_enabled(z->cpu, 0);
    rc2 = run_to(z, z->sentinel, z->max_insns, what, err, errlen);
    rl78_xl_resume(z->xl);
    {
        static const char *const RN[RL78_REG_COUNT] = {"X", "A", "C", "B", "E", "D", "L", "H", "AX", "BC", "DE", "HL", "PC", "SP", "PSW", "ES", "CS", "PMC"};
        char diff[400];
        uint32_t a;
        diff[0] = 0;
        if (rc1 != rc2) snprintf(diff, sizeof diff, "片方だけ実行エラーになりました（変換したコード: %s）", rc1 ? e1 : "成功");
        for (r = 0; r < RL78_REG_COUNT && !diff[0]; r++)
            if (regs[r] != rl78_get_reg(z->cpu, (rl78_reg)r))
                snprintf(diff, sizeof diff, "レジスタ %s が 0x%X（解釈実行は 0x%X）", RN[r], (unsigned)regs[r], (unsigned)rl78_get_reg(z->cpu, (rl78_reg)r));
        if (!diff[0] && xi != rl78_insn_count(z->cpu) - i0)
            snprintf(diff, sizeof diff, "命令数が %llu（解釈実行は %llu）", (unsigned long long)xi, (unsigned long long)(rl78_insn_count(z->cpu) - i0));
        if (!diff[0] && xc != rl78_clock_count(z->cpu) - c0)
            snprintf(diff, sizeof diff, "クロック数が %llu（解釈実行は %llu）", (unsigned long long)xc, (unsigned long long)(rl78_clock_count(z->cpu) - c0));
        if (!diff[0]) {
            rl78_peek(z->cpu, 0, z->vmem2, 0x100000);
            if (memcmp(z->vmem, z->vmem2, 0x100000)) {
                for (a = 0; a < 0x100000u && z->vmem[a] == z->vmem2[a]; a++) {}
                snprintf(diff, sizeof diff, "メモリ 0x%05X が 0x%02X（解釈実行は 0x%02X）", (unsigned)a, z->vmem[a], z->vmem2[a]);
            }
        }
        if (diff[0]) {
            snprintf(err, errlen, "%s: 照合で不一致。変換したコードの結果は%s。解釈実行の結果を残しました。sim の不具合なので、"
                     "exec = interp で使い、この内容を知らせてください", what, diff);
            return -1;
        }
    }
    z->verified++;
    return rc2;
}

static int is_far_ptr(const sim_type *t) { return t && t->kind == SIM_T_PTR && t->size >= 3; }

static void poke(be_t *z, uint32_t a, const uint8_t *p, size_t n) { rl78_load(z->cpu, a, p, n); }

static int b_call(sim_backend *b, const sim_func *f, const int64_t *args, int nargs, uint64_t *ret_raw,
                  char *err, size_t errlen)
{
    be_t *z = b->impl;
    regs_t g;
    uint32_t sp, base, stack_bytes = 0, retbuf = 0, off;
    uint32_t sizes[SIM_MAX_ARGS_RL78 + 1];
    int onstack[SIM_MAX_ARGS_RL78 + 1];
    int i, has_hidden = 0;
    uint32_t rsize = f->ret ? f->ret->size : 0;
    uint8_t blk[8];
    char what[300];
    const stub_t *st;
    if (nargs > SIM_MAX_ARGS_RL78) { snprintf(err, errlen, "引数が多すぎます"); return -1; }
    if (z->ca78k0r && rl78_ca78k0r_check(f, err, errlen)) return -1;
    memset(&g, 0, sizeof g);
    z->ncalls++;
    z->trace_last_lid = -1;
    z->dbg_last_lid = -1;
    z->ww_depth = 1;
    z->ww_stack[0].caller_sp = 0xFFFFFFFFu;
    z->ww_stack[0].caller_pc = (uint32_t)f->addr;
    z->ww_stack[0].caller_lid = find_line_at_or_before(z, (uint32_t)f->addr);
    z->ww_stack[0].func = f->name;
    z->ww_path_head = 0;
    z->ww_path_count = 0;
    z->ww_path_last_lid = -1;
    if (z->ww_cycle_seen && z->nsrc_lines) memset(z->ww_cycle_seen, 0, z->nsrc_lines);
    /* レジスタを決まった値から始める（呼び出し後のレジスタは CC-RL では保証されない） */
    rl78_set_reg(z->cpu, RL78_REG_AX, 0);
    rl78_set_reg(z->cpu, RL78_REG_BC, 0);
    rl78_set_reg(z->cpu, RL78_REG_DE, 0);
    rl78_set_reg(z->cpu, RL78_REG_HL, 0);
    sp = z->call_sp & ~1u;
    if (!z->ca78k0r && f->ret && rsize > 4) {
        /* 5 バイト以上の戻り値: 呼び出し側の領域へのポインタを第 1 引数にする */
        sp = (sp - ((rsize + 1u) & ~1u)) & ~1u;
        retbuf = sp;
        has_hidden = 1;
        memset(blk, 0, sizeof blk);
        poke(z, retbuf, blk, rsize > 8 ? 8 : rsize);
        rl78_ccrl_arg(z->cpu, &g, 2, 0, retbuf & 0xFFFFu);
    }
    for (i = 0; i < nargs; i++) {
        const sim_type *t = f->param_types[i];
        uint32_t sz = t ? t->size : 2;
        if (sz == 0) sz = 2;
        sizes[i] = sz;
        if (z->ca78k0r) {
            onstack[i] = i != 0;
            if (i == 0) {
                rl78_set_reg(z->cpu, RL78_REG_AX, (uint32_t)args[i] & (sz == 1 ? 0xFFu : 0xFFFFu));
                if (sz == 4) rl78_set_reg(z->cpu, RL78_REG_BC, ((uint32_t)((uint64_t)args[i] >> 16)) & 0xFFFFu);
            }
        } else onstack[i] = !rl78_ccrl_arg(z->cpu, &g, sz > 4 ? 99 : sz, is_far_ptr(t), (uint64_t)args[i]);
        if (onstack[i]) stack_bytes += (sz + 1u) & ~1u;
    }
    base = (sp - stack_bytes) & ~1u;
    off = 0;
    for (i = 0; i < nargs; i++) {
        uint32_t k, sz = sizes[i];
        if (!onstack[i]) continue;
        for (k = 0; k < 8; k++) blk[k] = (uint8_t)((uint64_t)args[i] >> (8 * k));
        if (is_far_ptr(f->param_types[i])) blk[3] = 0;
        poke(z, base + off, blk, sz > 8 ? 8 : sz);
        if (sz & 1u) { uint8_t zero = 0; poke(z, base + off + sz, &zero, 1); }
        off += (sz + 1u) & ~1u;
    }
    /* 戻り番地（番兵）と PSW */
    blk[0] = (uint8_t)z->sentinel;
    blk[1] = (uint8_t)(z->sentinel >> 8);
    blk[2] = (uint8_t)(z->sentinel >> 16);
    blk[3] = (uint8_t)rl78_get_reg(z->cpu, RL78_REG_PSW);
    poke(z, base - 4u, blk, 4);
    rl78_set_reg(z->cpu, RL78_REG_SP, base - 4u);
    st = stub_at(z, (uint32_t)f->addr);
    rl78_set_reg(z->cpu, RL78_REG_PC, st && !st->skip ? st->stub : (uint32_t)f->addr);
    snprintf(what, sizeof what, "関数 %s", f->name);
    if (z->xl) rl78_xl_note_entry(z->xl, rl78_get_reg(z->cpu, RL78_REG_PC));
    if (run_call(z, what, err, errlen)) {
        /* 次の呼び出しに備えて、CPU を止まった場所から引き離す */
        rl78_set_reg(z->cpu, RL78_REG_SP, z->call_sp);
        return -1;
    }
    *ret_raw = 0;
    if (!f->ret || f->ret->kind == SIM_T_VOID) return 0;
    if (z->ca78k0r) {
        *ret_raw = rl78_ca78k0r_ret(z->cpu, f->ret);
    } else if (has_hidden) {
        uint8_t r[8];
        uint64_t v = 0;
        int k;
        rl78_peek(z->cpu, retbuf, r, rsize > 8 ? 8 : rsize);
        for (k = (int)(rsize > 8 ? 8 : rsize) - 1; k >= 0; k--) v = (v << 8) | r[k];
        *ret_raw = v;
    } else if (rsize == 1) {
        *ret_raw = rl78_get_reg(z->cpu, RL78_REG_A);
    } else if (rsize == 2) {
        *ret_raw = rl78_get_reg(z->cpu, RL78_REG_AX);
    } else if (rsize == 3) {
        *ret_raw = ((uint64_t)rl78_get_reg(z->cpu, RL78_REG_C) << 16) | rl78_get_reg(z->cpu, RL78_REG_AX);
    } else if (is_far_ptr(f->ret)) {
        *ret_raw = ((uint64_t)(rl78_get_reg(z->cpu, RL78_REG_A) & 0x0Fu) << 16) | rl78_get_reg(z->cpu, RL78_REG_DE);
    } else {
        *ret_raw = ((uint64_t)rl78_get_reg(z->cpu, RL78_REG_BC) << 16) | rl78_get_reg(z->cpu, RL78_REG_AX);
    }
    (void)i;
    return 0;
}

/* ================================================================ sim_backend の実装 */

static size_t b_var_count(sim_backend *b) { return ((be_t *)b->impl)->st.nvars; }
static const sim_var *b_var_at(sim_backend *b, size_t i)
{
    be_t *z = b->impl;
    return i < z->st.nvars ? &z->st.vars[i] : NULL;
}
static size_t b_func_count(sim_backend *b) { return ((be_t *)b->impl)->st.nfuncs; }
static const sim_func *b_func_at(sim_backend *b, size_t i)
{
    be_t *z = b->impl;
    return i < z->st.nfuncs ? &z->st.funcs[i].f : NULL;
}

static int range_ok(uint64_t addr, size_t n, char *err, size_t errlen)
{
    if (addr >= 0x100000u || n > 0x100000u || addr + n > 0x100000u) {
        snprintf(err, errlen, "アドレス 0x%llX（%zu バイト）は RL78 のアドレス空間（0x00000〜0xFFFFF）の外です", (unsigned long long)addr, n);
        return 0;
    }
    return 1;
}

static int b_read(sim_backend *b, uint64_t addr, void *buf, size_t n, char *err, size_t errlen)
{
    be_t *z = b->impl;
    if (!range_ok(addr, n, err, errlen)) return -1;
    rl78_peek(z->cpu, (uint32_t)addr, buf, n);
    return 0;
}

static int b_write(sim_backend *b, uint64_t addr, const void *buf, size_t n, char *err, size_t errlen)
{
    be_t *z = b->impl;
    size_t i;
    const uint8_t *p = buf;
    if (!range_ok(addr, n, err, errlen)) return -1;
    for (i = 0; i < n; i++) {
        uint32_t a = (uint32_t)addr + (uint32_t)i;
        /* SP/PSW/CS/ES/PMC は CPU のレジスタなのでバス経由で書く */
        if (a >= 0xFFFF8u) rl78_write8(z->cpu, a, p[i]);
        else {
            rl78_load(z->cpu, a, p + i, 1);
            if (z->xl) rl78_xl_host_wrote(z->xl, a, p[i]);
        }
    }
    return 0;
}

static int b_alloc(sim_backend *b, size_t size, uint64_t *addr, char *err, size_t errlen)
{
    be_t *z = b->impl;
    uint32_t a = (z->heap_cur + 1u) & ~1u;
    static const uint8_t zero[256];
    size_t k;
    /* 終端が奇数なら、最後のバイトまで使った後の整列で a が終端を越える。引き算の前に確かめる */
    if (!z->heap_hi || a > z->heap_hi || size > (size_t)(z->heap_hi - a)) {
        if (!z->heap_hi) snprintf(err, errlen, "$ptr 用のヒープがありません。sim.cfg の heap = 開始-終了 で RAM の空きを指定してください");
        else snprintf(err, errlen, "$ptr 用のヒープ（0x%05X〜0x%05X）が足りません（%zu バイト要求）。sim.cfg の heap で広げられます",
                      z->heap_lo, z->heap_hi - 1, size);
        return -1;
    }
    for (k = 0; k < size; k += sizeof zero) rl78_load(z->cpu, a + (uint32_t)k, zero, size - k < sizeof zero ? size - k : sizeof zero);
    z->heap_cur = a + (uint32_t)size;
    *addr = a;
    return 0;
}

static void b_trace_clear(sim_backend *b)
{
    be_t *z = b->impl;
    if (z->line_hits && z->nsrc_lines) memset(z->line_hits, 0, z->nsrc_lines * sizeof *z->line_hits);
    if (z->line_total_hits && z->nsrc_lines) memset(z->line_total_hits, 0, z->nsrc_lines * sizeof *z->line_total_hits);
    if (z->line_last_cycle && z->nsrc_lines) memset(z->line_last_cycle, 0, z->nsrc_lines * sizeof *z->line_last_cycle);
    z->trace_head = 0;
    z->trace_count = 0;
    z->trace_cycle = 0;
    z->trace_last_lid = -1;
}

static size_t b_src_file_count(sim_backend *b) { return ((be_t *)b->impl)->nsrc_files; }

static const sim_src_file *b_src_file_at(sim_backend *b, size_t i)
{
    be_t *z = b->impl;
    return i < z->nsrc_files ? &z->src_files[i] : NULL;
}

static int b_trace_configure(sim_backend *b, const sim_trace_cfg *cfg)
{
    be_t *z = b->impl;
    size_t want_cap;
    if (!cfg) return -1;
    z->trace_enabled = cfg->enabled ? 1 : 0;
    z->trace_keep_on_reset = cfg->keep_on_reset ? 1 : 0;
    free(z->trace_func_filter);
    z->trace_func_filter = (cfg->func_filter && cfg->func_filter[0]) ? sim_xstrdup(cfg->func_filter) : NULL;
    want_cap = cfg->max_events ? cfg->max_events : 2000;
    if (want_cap > 100000) want_cap = 100000;
    if (z->trace_enabled && (!z->trace_ring || z->trace_cap != want_cap)) {
        free(z->trace_ring);
        z->trace_ring = sim_xcalloc(want_cap, sizeof *z->trace_ring);
        z->trace_cap = want_cap;
        z->trace_head = 0;
        z->trace_count = 0;
    }
    return 0;
}

static void b_trace_begin_cycle(sim_backend *b, uint32_t cycle)
{
    be_t *z = b->impl;
    z->trace_cycle = cycle;
    z->trace_last_lid = -1;
    if (z->line_hits && z->nsrc_lines) memset(z->line_hits, 0, z->nsrc_lines * sizeof *z->line_hits);
}

static size_t b_trace_read_hits(sim_backend *b, sim_trace_hit *out, size_t cap, int only_last_cycle)
{
    be_t *z = b->impl;
    size_t i, n = 0;
    for (i = 0; i < z->nsrc_lines; i++) {
        uint32_t cnt = only_last_cycle > 0 ? z->line_hits[i] : z->line_total_hits[i];
        if (only_last_cycle >= 0 && !cnt) continue;
        if (out && n < cap) {
            out[n].file_id = z->src_lines[i].file_id;
            out[n].line = z->src_lines[i].line;
            out[n].hits = z->line_hits[i];
            out[n].total_hits = z->line_total_hits[i];
            out[n].last_cycle = z->line_last_cycle[i];
            out[n].func = z->src_lines[i].func ? z->src_lines[i].func : "";
        }
        n++;
    }
    return n;
}

static size_t b_trace_read_events(sim_backend *b, uint64_t after_seq, sim_trace_event *out, size_t cap)
{
    be_t *z = b->impl;
    size_t i, n = 0;
    if (!z->trace_ring || !z->trace_count) return 0;
    for (i = 0; i < z->trace_count; i++) {
        const sim_trace_event *ev = &z->trace_ring[(z->trace_head + i) % z->trace_cap];
        if (ev->seq <= after_seq) continue;
        if (out && n < cap) out[n] = *ev;
        n++;
    }
    return n;
}

static int b_bp_set(sim_backend *b, int file_id, uint32_t line)
{
    be_t *z = b->impl;
    size_t i;
    if (!z->line_bp || !z->nsrc_lines) return -1;
    for (i = 0; i < z->nsrc_lines; i++) {
        if (z->src_lines[i].file_id == file_id && z->src_lines[i].line == line) {
            if (!z->line_bp[i]) {
                z->line_bp[i] = 1;
                z->nline_bps++;
            }
            return 0;
        }
    }
    return -1;
}

static int b_bp_remove(sim_backend *b, int file_id, uint32_t line)
{
    be_t *z = b->impl;
    size_t i;
    if (!z->line_bp || !z->nsrc_lines) return -1;
    for (i = 0; i < z->nsrc_lines; i++) {
        if (z->src_lines[i].file_id == file_id && z->src_lines[i].line == line) {
            if (z->line_bp[i]) {
                z->line_bp[i] = 0;
                if (z->nline_bps) z->nline_bps--;
            }
            return 0;
        }
    }
    return -1;
}

static size_t b_bp_list(sim_backend *b, sim_bp_loc *out, size_t cap)
{
    be_t *z = b->impl;
    size_t i, n = 0;
    if (!z->line_bp) return 0;
    for (i = 0; i < z->nsrc_lines; i++) {
        if (!z->line_bp[i]) continue;
        if (out && n < cap) {
            out[n].file_id = z->src_lines[i].file_id;
            out[n].line = z->src_lines[i].line;
        }
        n++;
    }
    return n;
}

static void b_dbg_set_pause_cb(sim_backend *b, sim_dbg_pause_cb cb, void *ctx)
{
    be_t *z = b->impl;
    z->dbg_cb = cb;
    z->dbg_ctx = ctx;
}

static void b_dbg_request_pause(sim_backend *b)
{
    be_t *z = b->impl;
    z->dbg_mode = SIM_DBG_PAUSE;
    if (z->cpu) rl78_request_stop(z->cpu);
}

static uint64_t peek_u64_le(rl78_cpu *cpu, uint32_t addr, uint32_t size)
{
    uint64_t v = 0;
    uint32_t n = size > 8 ? 8 : size, i;
    for (i = n; i > 0; i--) v = (v << 8) | rl78_bus_read8(cpu, addr + (i - 1));
    return v;
}

static int32_t find_line_at_or_before(const be_t *z, uint32_t pc)
{
    uint32_t back;
    if (!z->pc_to_line || pc >= 0x100000u) return -1;
    for (back = 0; back < 64 && pc >= back; back++) {
        int32_t lid = z->pc_to_line[pc - back];
        if (lid >= 0) return lid;
    }
    return -1;
}

static void on_watch_write(void *ctx, rl78_cpu *cpu, uint32_t addr, uint32_t val, int size)
{
    be_t *z = ctx;
    uint64_t old_vals[MAX_WRITE_WATCHES];
    int hit_idx[MAX_WRITE_WATCHES];
    int nhit = 0, i;
    uint32_t wend = addr + (uint32_t)(size > 0 ? size : 1);
    for (i = 0; i < z->nwwatches; i++) {
        const rl78_ww_t *w = &z->wwatches[i];
        if (addr < w->addr + w->size && wend > w->addr) {
            old_vals[nhit] = peek_u64_le(cpu, (uint32_t)w->addr, w->size);
            hit_idx[nhit++] = i;
        }
    }
    rl78_bus_write(cpu, addr, val, size == 2 ? 2 : 1);
    if (!nhit || !z->wevents) return;
    {
        uint32_t pc = rl78_get_reg(cpu, RL78_REG_PC);
        int32_t lid = find_line_at_or_before(z, pc);
        int fid = lid >= 0 ? z->src_lines[lid].file_id : -1;
        uint32_t ln = lid >= 0 ? z->src_lines[lid].line : 0;
        const char *fn = (lid >= 0 && z->src_lines[lid].func && z->src_lines[lid].func[0])
                             ? z->src_lines[lid].func : func_name_at(z, pc);
        for (i = 0; i < nhit; i++) {
            const rl78_ww_t *w = &z->wwatches[hit_idx[i]];
            uint64_t new_val = peek_u64_le(cpu, (uint32_t)w->addr, w->size);
            size_t pos;
            if (z->wev_count < WRITE_EVENT_CAP) {
                pos = (z->wev_head + z->wev_count) % WRITE_EVENT_CAP;
                z->wev_count++;
            } else {
                pos = z->wev_head;
                z->wev_head = (z->wev_head + 1) % WRITE_EVENT_CAP;
            }
            z->wevents[pos].seq = ++z->wev_seq;
            z->wevents[pos].cycle = z->trace_cycle ? z->trace_cycle : (uint32_t)z->ncalls;
            z->wevents[pos].var_name = w->name;
            z->wevents[pos].addr = w->addr;
            z->wevents[pos].size = w->size;
            z->wevents[pos].old_val = old_vals[i];
            z->wevents[pos].new_val = new_val;
            z->wevents[pos].pc = pc;
            z->wevents[pos].file_id = fid;
            z->wevents[pos].line = ln;
            z->wevents[pos].func = fn ? fn : "";
            if (z->wdetails) {
                rl78_wev_detail_t *dt = &z->wdetails[pos];
                size_t k, nf = 0, nc = 0;
                free(dt->owned_name);
                dt->owned_name = sim_xstrdup(w->name ? w->name : "");
                z->wevents[pos].var_name = dt->owned_name;
                free(dt->cycle_lids);
                dt->cycle_lids = NULL;
                /* コールスタック: [0]=書き換え地点, [1..]=呼び出し元を浅い方へ */
                dt->frames[nf].file_id = fid;
                dt->frames[nf].line = ln;
                dt->frames[nf].pc = pc;
                dt->frames[nf].func = fn ? fn : "";
                nf++;
                for (k = z->ww_depth; k > 1 && nf < WW_STACK_CAP; k--) {
                    const rl78_shadow_frame_t *fr = &z->ww_stack[k - 1];
                    const rl78_shadow_frame_t *parent = &z->ww_stack[k - 2];
                    int32_t clid = fr->caller_lid;
                    dt->frames[nf].file_id = (clid >= 0 && (size_t)clid < z->nsrc_lines) ? z->src_lines[clid].file_id : -1;
                    dt->frames[nf].line = (clid >= 0 && (size_t)clid < z->nsrc_lines) ? z->src_lines[clid].line : 0;
                    dt->frames[nf].pc = fr->caller_pc;
                    dt->frames[nf].func = (clid >= 0 && (size_t)clid < z->nsrc_lines && z->src_lines[clid].func && z->src_lines[clid].func[0])
                                              ? z->src_lines[clid].func : (parent->func ? parent->func : "");
                    nf++;
                }
                dt->nframes = nf;
                /* 直前 256 行の時系列パス */
                dt->npath = z->ww_path_count;
                for (k = 0; k < z->ww_path_count; k++)
                    dt->path_lids[k] = z->ww_path[(z->ww_path_head + k) % WW_PATH_CAP];
                /* この周期の開始〜書き換え瞬間までの全ユニーク通過行 */
                if (z->ww_cycle_seen) {
                    for (k = 0; k < z->nsrc_lines; k++) if (z->ww_cycle_seen[k]) nc++;
                    if (nc > 0) {
                        dt->cycle_lids = sim_xmalloc(nc * sizeof *dt->cycle_lids);
                        nc = 0;
                        for (k = 0; k < z->nsrc_lines; k++) if (z->ww_cycle_seen[k]) dt->cycle_lids[nc++] = (int32_t)k;
                    }
                }
                dt->ncycle = nc;
            }
        }
    }
}

static void rebuild_watch_hooks(be_t *z)
{
    int i;
    rl78_clear_hooks(z->cpu);
    for (i = 0; i < z->nwwatches; i++) {
        uint32_t s = (uint32_t)z->wwatches[i].addr;
        uint32_t e = s + z->wwatches[i].size;
        if (e > 0x100000u) e = 0x100000u;
        rl78_add_hook(z->cpu, s, e, NULL, on_watch_write, z);
    }
}

static int b_write_watch_add(sim_backend *b, const char *name, uint64_t addr, uint32_t size)
{
    be_t *z = b->impl;
    int i;
    if (!name || !size || addr >= 0x100000u || addr + size > 0x100000u) return -1;
    for (i = 0; i < z->nwwatches; i++) {
        if (z->wwatches[i].addr == addr && z->wwatches[i].size == size) return 0;
    }
    if (z->nwwatches >= MAX_WRITE_WATCHES) return -1;
    if (!z->wevents) z->wevents = sim_xcalloc(WRITE_EVENT_CAP, sizeof *z->wevents);
    if (!z->wdetails) z->wdetails = sim_xcalloc(WRITE_EVENT_CAP, sizeof *z->wdetails);
    if (!z->ww_cycle_seen && z->nsrc_lines) z->ww_cycle_seen = sim_xcalloc(z->nsrc_lines, 1);
    z->wwatches[z->nwwatches].name = sim_xstrdup(name);
    z->wwatches[z->nwwatches].addr = addr;
    z->wwatches[z->nwwatches].size = size;
    z->nwwatches++;
    rebuild_watch_hooks(z);
    return 0;
}

static int b_write_watch_remove(sim_backend *b, uint64_t addr, uint32_t size)
{
    be_t *z = b->impl;
    int i;
    for (i = 0; i < z->nwwatches; i++) {
        if (z->wwatches[i].addr == addr && z->wwatches[i].size == size) {
            free(z->wwatches[i].name);
            for (; i + 1 < z->nwwatches; i++) z->wwatches[i] = z->wwatches[i + 1];
            z->nwwatches--;
            rebuild_watch_hooks(z);
            return 0;
        }
    }
    return -1;
}

static size_t b_write_watch_read(sim_backend *b, uint64_t after_seq, sim_write_event *out, size_t cap)
{
    be_t *z = b->impl;
    size_t i, n = 0;
    if (!z->wevents || !z->wev_count) return 0;
    for (i = 0; i < z->wev_count; i++) {
        const sim_write_event *ev = &z->wevents[(z->wev_head + i) % WRITE_EVENT_CAP];
        if (ev->seq <= after_seq) continue;
        if (out && n < cap) out[n] = *ev;
        n++;
    }
    return n;
}

static int b_write_watch_detail(sim_backend *b, uint64_t seq,
                                sim_call_frame *frames, size_t fcap, size_t *nf,
                                sim_path_step *steps, size_t scap, size_t *ns,
                                sim_path_step *cycle_lines, size_t ccap, size_t *nc)
{
    be_t *z = b->impl;
    size_t i, k;
    if (nf) *nf = 0;
    if (ns) *ns = 0;
    if (nc) *nc = 0;
    if (!z->wevents || !z->wdetails || !z->wev_count) return -1;
    for (i = 0; i < z->wev_count; i++) {
        size_t pos = (z->wev_head + i) % WRITE_EVENT_CAP;
        if (z->wevents[pos].seq != seq) continue;
        {
            const rl78_wev_detail_t *dt = &z->wdetails[pos];
            if (nf) *nf = dt->nframes;
            if (frames) {
                for (k = 0; k < dt->nframes && k < fcap; k++) frames[k] = dt->frames[k];
            }
            if (ns) *ns = dt->npath;
            if (steps) {
                for (k = 0; k < dt->npath && k < scap; k++) {
                    int32_t lid = dt->path_lids[k];
                    steps[k].file_id = z->src_lines[lid].file_id;
                    steps[k].line = z->src_lines[lid].line;
                    steps[k].func = z->src_lines[lid].func ? z->src_lines[lid].func : "";
                }
            }
            if (nc) *nc = dt->ncycle;
            if (cycle_lines) {
                for (k = 0; k < dt->ncycle && k < ccap; k++) {
                    int32_t lid = dt->cycle_lids[k];
                    cycle_lines[k].file_id = z->src_lines[lid].file_id;
                    cycle_lines[k].line = z->src_lines[lid].line;
                    cycle_lines[k].func = z->src_lines[lid].func ? z->src_lines[lid].func : "";
                }
            }
            return 0;
        }
    }
    return -1;
}

/* 命令の SP 変化量（+ は解放/復元、- は確保）を返す。
 * RET/RETI/RETB のときは *is_ret = 1、分岐・CALL・スキップ・直接 SP 代入のときは *stops_flow = 1。 */
static int rl78_insn_sp_delta(rl78_cpu *cpu, uint32_t addr, int *out_delta,
                              int *is_ret, int *stops_flow)
{
    char d[64];
    int len = rl78_disasm(cpu, addr, d, sizeof d);
    uint8_t op0, op1;
    *out_delta = 0;
    *is_ret = 0;
    *stops_flow = 0;
    if (len <= 0) { *stops_flow = 1; return 0; }
    op0 = rl78_bus_read8(cpu, addr);
    op1 = len >= 2 ? rl78_bus_read8(cpu, addr + 1u) : 0;
    if (op0 == 0xD7u || (op0 == 0x61u && (op1 == 0xECu || op1 == 0xFCu))) {
        *is_ret = 1;
        return len;
    }
    if (op0 == 0x10u) { *out_delta = (int)op1; return len; }          /* ADDW SP, #imm8 */
    if (op0 == 0x20u) { *out_delta = -(int)op1; return len; }         /* SUBW SP, #imm8 */
    if (op0 == 0xC0u || op0 == 0xC2u || op0 == 0xC4u || op0 == 0xC6u) {
        *out_delta = 2; return len;                                   /* POP rp */
    }
    if (op0 == 0xC1u || op0 == 0xC3u || op0 == 0xC5u || op0 == 0xC7u) {
        *out_delta = -2; return len;                                  /* PUSH rp */
    }
    if (op0 == 0x61u && op1 == 0xCDu) { *out_delta = 2; return len; } /* POP PSW */
    if (op0 == 0x61u && op1 == 0xDDu) { *out_delta = -2; return len; }/* PUSH PSW */
    if (d[0] == 'B' || strncmp(d, "CALL", 4) == 0 || strncmp(d, "SK", 2) == 0 ||
        strncmp(d, "MOVW SP,", 8) == 0 || strncmp(d, "MOV SP", 6) == 0) {
        *stops_flow = 1;
    }
    return len;
}

static size_t b_read_locals(sim_backend *b, sim_local_val *out, size_t cap)
{
    be_t *z = b->impl;
    uint32_t pc, sp;
    const rl78_funcinfo *fi = NULL;
    size_t i, n = 0;
    if (!z || !z->cpu) return 0;
    pc = rl78_get_reg(z->cpu, RL78_REG_PC);
    sp = rl78_get_reg(z->cpu, RL78_REG_SP);
    for (i = 0; i < z->st.nfuncs; i++) {
        const rl78_funcinfo *f = &z->st.funcs[i];
        if (!f->nlocals) continue;
        if (pc >= f->f.addr && f->size && pc < f->f.addr + f->size) { fi = f; break; }
    }
    if (!fi) return 0;
    /* CA78K0R の LMF はスタック変数・レジスタ引数ともプロローグ完了後の格納先を記録する。
     * 行番号表で関数入口より後ろにある最小のアドレスを本体開始とみなし、
     * プロローグ未完了の位置では変数を返さない。さらにエピローグで SP 復元・フレーム破棄が
     * 始まった位置（RET 到達や、残り解放量がプロローグ確保量と一致しない位置）でも返さない。 */
    {
        uint32_t body_addr = 0, fn_end = fi->f.addr + fi->size;
        int frame_bytes = 0, prologue_ok = 0;
        int cur_delta = 0, cur_ret = 0, cur_stop = 0;
        for (i = 0; i < z->st.nlines; i++) {
            uint32_t la = z->st.lines[i].addr;
            if (la > fi->f.addr && la < fn_end) {
                if (body_addr == 0 || la < body_addr) body_addr = la;
            }
        }
        if (pc <= fi->f.addr || (body_addr > 0 && pc < body_addr)) return 0;
        rl78_insn_sp_delta(z->cpu, pc, &cur_delta, &cur_ret, &cur_stop);
        if (cur_ret) return 0;
        if (body_addr > fi->f.addr) {
            uint32_t a = fi->f.addr;
            int steps = 0;
            prologue_ok = 1;
            while (a < body_addr && steps++ < 64) {
                int delta = 0, is_ret = 0, stop = 0;
                int len = rl78_insn_sp_delta(z->cpu, a, &delta, &is_ret, &stop);
                if (len <= 0 || is_ret || stop) { prologue_ok = 0; break; }
                frame_bytes -= delta;
                a += (uint32_t)len;
            }
            if (a != body_addr) prologue_ok = 0;
        }
        if (prologue_ok) {
            uint32_t a = pc;
            int rem_free = 0, steps = 0;
            while (a < fn_end && steps++ < 64) {
                int delta = 0, is_ret = 0, stop = 0;
                int len = rl78_insn_sp_delta(z->cpu, a, &delta, &is_ret, &stop);
                if (len <= 0 || stop) break;
                if (is_ret) {
                    if (rem_free != frame_bytes) return 0;
                    break;
                }
                rem_free += delta;
                a += (uint32_t)len;
            }
        }
        for (i = 0; i < (size_t)fi->nlocals; i++) {
            const rl78_localinfo *lv = &fi->locals[i];
            const sim_type *t = lv->type;
            uint64_t raw = 0;
            double val = 0;
            if (!t || !lv->name || !lv->name[0]) continue;
            if (t->kind != SIM_T_INT && t->kind != SIM_T_UINT && t->kind != SIM_T_BOOL &&
                t->kind != SIM_T_FLOAT && t->kind != SIM_T_PTR) continue;
            if (t->size < 1 || t->size > 8) continue;
            if (lv->is_reg) {
                if (lv->loc <= 7u) {
                    raw = rl78_get_reg(z->cpu, (rl78_reg)(RL78_REG_X + lv->loc)) & 0xFFu;
                } else if (lv->loc >= 0x100u && lv->loc <= 0x103u) {
                    raw = rl78_get_reg(z->cpu, (rl78_reg)(RL78_REG_AX + (lv->loc - 0x100u))) & 0xFFFFu;
                } else {
                    continue;
                }
            } else {
                uint32_t addr = 0xF0000u + ((sp + lv->loc) & 0xFFFFu);
                raw = peek_u64_le(z->cpu, addr, t->size);
            }
            if (t->kind == SIM_T_FLOAT) {
                if (t->size == 4) {
                    uint32_t u = (uint32_t)raw;
                    float fv;
                    memcpy(&fv, &u, sizeof fv);
                    val = (double)fv;
                } else {
                    double dv;
                    memcpy(&dv, &raw, sizeof dv);
                    val = dv;
                }
            } else if (t->kind == SIM_T_INT) {
                int bits = (int)(t->size * 8);
                int64_t sv = (bits < 64 && (raw & (1ULL << (bits - 1))))
                                 ? (int64_t)(raw | (~0ULL << bits))
                                 : (int64_t)raw;
                val = (double)sv;
            } else {
                val = (double)raw;
            }
            if (out && n < cap) {
                out[n].name = lv->name;
                out[n].type_name = t->name ? t->name : "";
                out[n].is_param = lv->is_param;
                out[n].is_float = (t->kind == SIM_T_FLOAT);
                out[n].is_signed = (t->kind == SIM_T_INT);
                out[n].size = t->size;
                out[n].raw = raw;
                out[n].value = val;
            }
            n++;
        }
    }
    return n;
}

static void b_write_watch_clear(sim_backend *b)
{
    be_t *z = b->impl;
    size_t i;
    if (z->wdetails) {
        for (i = 0; i < WRITE_EVENT_CAP; i++) {
            free(z->wdetails[i].owned_name);
            z->wdetails[i].owned_name = NULL;
            free(z->wdetails[i].cycle_lids);
            z->wdetails[i].cycle_lids = NULL;
            z->wdetails[i].ncycle = 0;
        }
    }
    z->wev_head = 0;
    z->wev_count = 0;
}

static int b_reset(sim_backend *b, char *err, size_t errlen)
{
    be_t *z = b->impl;
    (void)err;
    (void)errlen;
    rl78_snapshot_restore(z->cpu, z->snap);
    if (z->xl) rl78_xl_memory_restored(z->xl);
    z->heap_cur = z->heap_lo;
    z->dbg_mode = SIM_DBG_RUN;
    z->dbg_last_lid = -1;
    if (!z->trace_keep_on_reset) b_trace_clear(b);
    b_write_watch_clear(b);
    return 0;
}

static int b_set_csv_stubs(sim_backend *b, const char *const *origs, const char *const *stubs, int n,
                           char *err, size_t errlen)
{
    be_t *z = b->impl;
    int i, k;
    for (i = 0; i < z->ncsv; i++) if (z->csv_bp[i]) rl78_remove_breakpoint(z->cpu, z->csv_stubs[i].orig);
    z->ncsv = 0;
    for (i = 0; i < n; i++) {
        stub_t t;
        int rc;
        memset(&t, 0, sizeof t);
        if ((rc = resolve_code(z, origs[i], &t.orig, &t.oname))) {
            snprintf(err, errlen, "%% 行: 置き換え元の関数 '%s' が%s", origs[i], rc == -2 ? ADDR_BAD : "ロードモジュールに見つかりません");
            goto fail;
        }
        if ((rc = resolve_code(z, stubs[i], &t.stub, &t.sname))) {
            snprintf(err, errlen, "%% 行: スタブ関数 '%s' が%s", stubs[i], rc == -2 ? ADDR_BAD : "ロードモジュールに見つかりません");
            goto fail;
        }
        if (t.orig == t.stub) continue;
        for (k = 0; k < z->ncsv && z->csv_stubs[k].orig != t.orig; k++) {}
        if (k < z->ncsv) { z->csv_stubs[k].stub = t.stub; z->csv_stubs[k].sname = t.sname; continue; }
        if (z->ncsv >= MAX_STUBS) { snprintf(err, errlen, "%% 行の置換が多すぎます（%d 個まで）", MAX_STUBS); goto fail; }
        z->csv_bp[z->ncsv] = 0;
        if (!rl78_has_breakpoint(z->cpu, t.orig)) {
            if (rl78_add_breakpoint(z->cpu, t.orig)) { snprintf(err, errlen, "%% 行: ブレークポイントを登録できません（メモリ不足）"); goto fail; }
            z->csv_bp[z->ncsv] = 1;
        }
        z->csv_stubs[z->ncsv++] = t;
    }
    return 0;
fail:
    for (i = 0; i < z->ncsv; i++) if (z->csv_bp[i]) rl78_remove_breakpoint(z->cpu, z->csv_stubs[i].orig);
    z->ncsv = 0;
    return -1;
}

static uint64_t b_ptr_to_addr(sim_backend *b, const sim_type *pt, uint64_t v)
{
    (void)b;
    if (pt && pt->size <= 2) {
        if (pt->target && pt->target->kind == SIM_T_FUNC) return v & 0xFFFFu;  /* near 関数ポインタ */
        return 0xF0000u | (v & 0xFFFFu);                                       /* near データポインタ */
    }
    return v & 0xFFFFFu;                                                       /* far */
}

static void b_exec_stats(sim_backend *b, sim_exec_stats *s)
{
    be_t *z = b->impl;
    s->insns = z->tot_insns;
    s->clocks = z->tot_clocks;
    s->calls = z->ncalls;
    s->startup_insns = z->startup_insns;
    s->xl_insns = rl78_xl_insn_count(z->cpu);
    s->xl_mode = z->xl_mode;
}

static const char *sect_type_name(uint32_t t)
{
    switch (t) {
    case 0: return "NULL";
    case RL78_SHT_PROGBITS: return "PROGBITS";
    case RL78_SHT_SYMTAB: return "SYMTAB";
    case RL78_SHT_STRTAB: return "STRTAB";
    case RL78_SHT_NOBITS: return "NOBITS";
    default: return "?";
    }
}

static void b_print_info(sim_backend *b, FILE *out)
{
    be_t *z = b->impl;
    int i, v;
    fprintf(out, "ファイル: %s\n", z->abs_path);
    fprintf(out, "ファイル種類: %s、ABI: %s\n", z->is_lmf ? "LMF" : "ELF", z->ca78k0r ? "ca78k0r" : "ccrl");
    if (!z->is_lmf) fprintf(out, "ELF: 32 ビット リトルエンディアン、e_machine %u%s、種類 %u（%s）、エントリ 0x%05X、e_flags 0x%X\n",
            z->elf.machine, z->elf.machine == 197 ? "（RL78）" : "（RL78 ではない）", z->elf.etype,
            z->elf.etype == 2 ? "EXEC" : "?", z->elf.entry, z->elf.flags);
    fprintf(out, "設定ファイル: %s\n", z->cfg.path ? z->cfg.path : "なし");
    if (!z->is_lmf) {
        fprintf(out, "DWARF: CU %d 個（", z->st.ncu);
        for (v = 2, i = 0; v <= 5; v++) if (z->st.cu_versions[v]) fprintf(out, "%sバージョン %d: %d", i++ ? "、" : "", v, z->st.cu_versions[v]);
        fprintf(out, "%s）、飛ばした CU %d 個%s%s%s\n", i ? "" : "なし", z->st.nskipped_cu, z->st.producer ? "、" : "",
                z->st.producer ? z->st.producer : "", z->st.dwarf_ok ? "" : "。デバッグ情報がないので .symtab / .map のアドレスだけ使います");
    }
    fprintf(out, "コア: %s、HALT: %s、STOP: %s\n", z->core_desc,
            z->cc.halt_policy == RL78_SLEEP_IGNORE ? "読み飛ばす" : "止める", z->cc.stop_policy == RL78_SLEEP_IGNORE ? "読み飛ばす" : "止める");
    if (z->cc.mirror_end) fprintf(out, "ミラー: 0x%05X〜0x%05X <- 0x%05X〜（PMC.MAA=1 で +0x10000）\n", z->cc.mirror_start, z->cc.mirror_end - 1, z->cc.mirror_src);
    else fprintf(out, "ミラー: なし\n");
    fprintf(out, "RAM: 0x%05X〜0x%05X", z->ram_lo, z->ram_hi - 1);
    if (z->have_stack) fprintf(out, "、スタック: 0x%05X〜0x%05X", z->stack_lo, z->stack_hi - 1);
    fprintf(out, "、呼び出し時の SP: 0x%05X\n", z->call_sp);
    if (z->heap_hi) fprintf(out, "ヒープ（$ptr）: 0x%05X〜0x%05X（%s）\n", z->heap_lo, z->heap_hi - 1, z->heap_desc);
    else fprintf(out, "ヒープ（$ptr）: %s\n", z->heap_desc);
    fprintf(out, "戻り番地の番兵: 0x%05X\n", z->sentinel);
    fprintf(out, "初期設定終了: %s（0x%05X）。スタートアップ %llu 命令、%llu クロック（%.3f ms @ %.0f Hz）\n", z->init_end_name,
            z->init_end, (unsigned long long)z->startup_insns, (unsigned long long)z->startup_clocks,
            (double)z->startup_clocks / b->cpu_hz * 1e3, b->cpu_hz);
    fprintf(out, "1 回の呼び出しの命令数の上限: %llu\n", (unsigned long long)z->max_insns);
    if (z->xl_mode == RL78_XL_OFF) fprintf(out, "実行方式: 解釈実行（exec = interp）\n");
    else {
        fprintf(out, "実行方式: %s（exec = %s）、コードフラッシュ 0x00000〜0x%05X%s\n", z->xl_mode == RL78_XL_VERIFY ? "照合" : "変換",
                z->xl_mode == RL78_XL_VERIFY ? "verify" : "xlate", (unsigned)(z->cc.rom_size ? z->cc.rom_size - 1 : 0),
                z->rom_auto ? "（rom_size の指定がないので全体。プログラムからの書き込みは無視）" : "");
        if (z->xl && rl78_xl_why_off(z->xl)[0]) fprintf(out, "  変換できません: %s\n", rl78_xl_why_off(z->xl));
        else if (z->xl) fprintf(out, "  変換済みの関数: %u 個%s、フォルダ: %s\n", (unsigned)rl78_xl_known(z->xl),
                                rl78_xl_loaded(z->xl) ? "" : "（未読み込み）", rl78_xl_dir(z->xl));
    }
    if (!z->nstubs) fprintf(out, "スタブ: なし\n");
    for (i = 0; i < z->nstubs; i++)
        if (!z->stubs[i].skip) fprintf(out, "スタブ: %s（0x%05X）-> %s（0x%05X）%s\n", z->stubs[i].oname, z->stubs[i].orig, z->stubs[i].sname,
                z->stubs[i].stub, z->stubs[i].patched ? "（先頭を BR !! に書き換え）" : "");
    print_startup_settings(z, out);
    if (z->have_map)
        fprintf(out, "リンクマップ: %s（セクション %d 件一致 / %d 件不一致、シンボル %d 件一致 / %d 件不一致）\n", z->map_path,
                z->map_sect_ok, z->map_sect_ng, z->map_sym_ok, z->map_sym_ng);
    else
        fprintf(out, "リンクマップ: なし\n");
    fprintf(out, "セクション:\n");
    for (i = 0; i < z->elf.nsect; i++) {
        const rl78_sect *s = &z->elf.sect[i];
        if (!s->name[0]) continue;
        fprintf(out, "  %-16s %-8s 0x%05X %6u %s%s%s\n", s->name, sect_type_name(s->type), s->addr, s->size,
                (s->flags & RL78_SHF_ALLOC) ? "A" : "", (s->flags & RL78_SHF_WRITE) ? "W" : "", (s->flags & RL78_SHF_EXEC) ? "X" : "");
    }
    if (z->is_lmf) rl78_lmf_print_summary(&z->w, out);
    if (z->nsrc_lines) fprintf(out, "ソース行情報: %zu ファイル、%zu 行\n", z->nsrc_files, z->nsrc_lines);
    if (z->w.n) {
        fprintf(out, "警告: %d 件%s\n", z->w.n, z->w.verbose ? "" : "（--verbose で表示）");
    }
}

static void be_free(be_t *z)
{
    if (!z) return;
    if (z->xl) rl78_xl_close(z->xl);
    if (z->vsnap) rl78_snapshot_free(z->vsnap);
    free(z->vmem);
    free(z->vmem2);
    if (z->snap) rl78_snapshot_free(z->snap);
    if (z->cpu) rl78_destroy(z->cpu);
    rl78_elf_free(&z->elf);
    rl78_symtab_free(&z->st);
    rl78_map_free(&z->map);
    rl78_warns_free(&z->w);
    sim_cfg_free(&z->cfg);
    free(z->abs_path);
    free(z->map_path);
    if (z->src_paths) {
        size_t i;
        for (i = 0; i < z->nsrc_files; i++) free(z->src_paths[i]);
        free(z->src_paths);
    }
    free(z->src_files);
    free(z->src_lines);
    free(z->pc_to_line);
    free(z->line_hits);
    free(z->line_total_hits);
    free(z->line_last_cycle);
    free(z->trace_func_filter);
    free(z->trace_ring);
    free(z->line_bp);
    {
        int i;
        for (i = 0; i < z->nwwatches; i++) free(z->wwatches[i].name);
    }
    if (z->wdetails) {
        size_t i;
        for (i = 0; i < WRITE_EVENT_CAP; i++) {
            free(z->wdetails[i].owned_name);
            free(z->wdetails[i].cycle_lids);
        }
        free(z->wdetails);
    }
    free(z->ww_cycle_seen);
    free(z->wevents);
    free(z);
}

/* sim xlate: ロードモジュールのすべての関数を変換してコンパイルしておく */
static int b_xlate_all(sim_backend *b, char *err, size_t errlen)
{
    be_t *z = b->impl;
    uint32_t *all = sim_xmalloc(sizeof *all * (z->st.nfuncs + 1));
    size_t i, n = 0;
    int rc;
    for (i = 0; i < z->st.nfuncs; i++) all[n++] = (uint32_t)z->st.funcs[i].f.addr;
    rc = rl78_xl_update(z->xl, all, n);
    free(all);
    if (rc < 0) { snprintf(err, errlen, "変換できませんでした"); return -1; }
    return 0;
}

static void b_close(sim_backend *b)
{
    be_t *z = b->impl;
    /* 今回の実行で初めて通った関数があれば、変換してコンパイルしておく（次に開いたときから使う） */
    if (z->xl) rl78_xl_update(z->xl, NULL, 0);
    be_free(b->impl);
    free(b);
}

/* ================================================================ 開く */

static int setup_core(be_t *z, char *err, size_t errlen)
{
    const char *s = sim_cfg_get(&z->cfg, "core");
    rl78_core core = RL78_CORE_AUTO;
    int mdu = 1, on;
    int is_auto = 1;
    if (s && strcmp(s, "auto") != 0) {
        if (!strcmp(s, "S1") || !strcmp(s, "s1")) { core = RL78_CORE_S1; mdu = 0; }
        else if (!strcmp(s, "S2") || !strcmp(s, "s2")) { core = RL78_CORE_S2; mdu = 1; }
        else if (!strcmp(s, "S3") || !strcmp(s, "s3")) { core = RL78_CORE_S3; mdu = 0; }
        else { snprintf(err, errlen, "sim.cfg: core = %s は分かりません（auto / S1 / S2 / S3）", s); return -1; }
        is_auto = 0;
    }
    if ((s = sim_cfg_get(&z->cfg, "mdu"))) {
        if (parse_onoff(s, &on)) { snprintf(err, errlen, "sim.cfg: mdu = %s は on / off にしてください", s); return -1; }
        mdu = on;
    }
    rl78_default_config(&z->cc, core);
    z->cc.mdu = mdu;
    z->cc.halt_policy = RL78_SLEEP_IGNORE;
    z->cc.stop_policy = RL78_SLEEP_IGNORE;
    if ((s = sim_cfg_get(&z->cfg, "halt")) && !strcmp(s, "stop")) z->cc.halt_policy = RL78_SLEEP_RETURN;
    if ((s = sim_cfg_get(&z->cfg, "stop")) && !strcmp(s, "stop")) z->cc.stop_policy = RL78_SLEEP_RETURN;
    if ((s = sim_cfg_get(&z->cfg, "rom_size"))) {
        uint64_t v;
        if (parse_u64(s, &v) || v > 0x100000u) { snprintf(err, errlen, "sim.cfg: rom_size = %s を読めません（0〜0x100000 のバイト数）", s); return -1; }
        z->cc.rom_size = (uint32_t)v;
    } else if (z->xl_mode != RL78_XL_OFF) {
        /* 変換したコードは書き換わらないことが前提なので、コードフラッシュを書き込み禁止にする。
         * 指定がなければ 0xF0000 より下の全体。rom_size = 0 のときも、フラッシュから読むときのクロックの加算は
         * 0xF0000 より下が対象なので、クロック数は解釈実行（既定）と変わらない。変わるのは、プログラムがこの範囲へ
         * 書き込んだときに無視する点だけ（実機でもフラッシュには書けない） */
        z->cc.rom_size = 0xF0000u;
        z->rom_auto = 1;
    }
    snprintf(z->core_desc, sizeof z->core_desc, "%s%s%s", is_auto ? "auto（S3 の命令" : (core == RL78_CORE_S1 ? "S1" : core == RL78_CORE_S2 ? "S2" : "S3"),
             is_auto ? (mdu ? " + 乗除算器 SFR）" : "）") : "", !is_auto && mdu ? " + 乗除算器 SFR" : "");
    /* ミラー */
    s = sim_cfg_get(&z->cfg, "mirror");
    if (s && !strcmp(s, "off")) {
        z->cc.mirror_end = 0;
    } else if (s && strcmp(s, "auto") != 0) {
        uint32_t lo, hi;
        char buf[128];
        const char *src = strchr(s, '@');
        snprintf(buf, sizeof buf, "%.*s", src ? (int)(src - s) : (int)strlen(s), s);
        if (parse_range(buf, &lo, &hi)) { snprintf(err, errlen, "sim.cfg: mirror = %s を読めません（例: mirror = 0xF3000-0xFBEFF または off）", s); return -1; }
        z->cc.mirror_start = lo;
        z->cc.mirror_end = hi;
        z->cc.mirror_src = lo - 0xF0000u;
        if (src) {
            uint32_t v;
            if (parse_addr(src + 1, &v)) { snprintf(err, errlen, "sim.cfg: mirror の @ の後（写し元）を読めません（0x00000〜0xFFFFF）"); return -1; }
            z->cc.mirror_src = v;
        }
    } else if (core == RL78_CORE_S1) {
        z->cc.mirror_start = 0xF8000u;
        z->cc.mirror_end = z->ram_lo < 0xFDF00u && z->ram_lo > 0xF8000u ? z->ram_lo : 0xFDF00u;
        z->cc.mirror_src = 0;
    } else {
        /* .const の置き場所からミラーの先頭を推す（その手前はデータフラッシュ） */
        uint32_t lo = 0xF2000u;
        const rl78_sect *c = rl78_elf_section(&z->elf, z->is_lmf ? "@@CNST" : ".const");
        if (c && c->size && c->addr >= 0x1000u && c->addr < 0x10000u) lo = 0xF0000u + (c->addr & ~0xFFFu);
        if (lo < 0xF1000u) lo = 0xF1000u;
        z->cc.mirror_start = lo;
        z->cc.mirror_end = z->ram_lo > lo ? z->ram_lo : 0;
        z->cc.mirror_src = lo - 0xF0000u;
    }
    z->cpu = rl78_create(&z->cc);
    if (!z->cpu) { snprintf(err, errlen, "メモリが足りません"); return -1; }
    return 0;
}

static int load_image(be_t *z, char *err, size_t errlen)
{
    int i, nload = 0;
    const char *s = sim_cfg_get(&z->cfg, "ram_fill");
    uint64_t fill = 0;
    if (s && (parse_u64(s, &fill) || fill > 0xFFu)) {
        snprintf(err, errlen, "sim.cfg: ram_fill = %s を読めません（0〜0xFF の 1 バイト）", s);
        return -1;
    }
    {
        /* RAM の初期値（実機では不定） */
        static uint8_t buf[4096];
        uint32_t a;
        memset(buf, (int)(fill & 0xFFu), sizeof buf);
        for (a = z->ram_lo; a < z->ram_hi; a += sizeof buf) {
            uint32_t n = z->ram_hi - a < sizeof buf ? z->ram_hi - a : (uint32_t)sizeof buf;
            rl78_load(z->cpu, a, buf, n);
        }
    }
    for (i = 0; i < z->elf.nseg; i++) {
        const rl78_seg *g = &z->elf.seg[i];
        uint32_t dst;
        if (g->type != 1 || !g->filesz) continue; /* PT_LOAD */
        if ((uint64_t)g->offset + g->filesz > z->elf.len) {
            rl78_warn(&z->w, "ELF: プログラムヘッダ %d の内容がファイルの外にあるので読み込みません", i);
            continue;
        }
        dst = g->paddr ? g->paddr : g->vaddr;
        if (dst + g->filesz > 0x100000u) { rl78_warn(&z->w, "ELF: プログラムヘッダ %d（0x%X）が 1MB を超えます", i, dst); continue; }
        rl78_load(z->cpu, dst, z->elf.data + g->offset, g->filesz);
        nload++;
    }
    if (nload == 0) {
        /* プログラムヘッダがなければセクションから */
        for (i = 0; i < z->elf.nsect; i++) {
            const rl78_sect *x = &z->elf.sect[i];
            if (!(x->flags & RL78_SHF_ALLOC) || x->type == RL78_SHT_NOBITS || !x->size) continue;
            if (x->addr + x->size > 0x100000u) continue;
            rl78_load(z->cpu, x->addr, z->elf.data + x->offset, x->size);
        }
    }
    return 0;
}

static int add_stub(be_t *z, const char *orig, const char *stub, char *err, size_t errlen)
{
    uint32_t a1, a2;
    const char *n1, *n2;
    int rc;
    if ((rc = resolve_code(z, orig, &a1, &n1))) {
        snprintf(err, errlen, "sim.cfg: stub の置き換え元 '%s' が%s", orig, rc == -2 ? ADDR_BAD : "見つかりません");
        return -1;
    }
    if ((rc = resolve_code(z, stub, &a2, &n2))) {
        snprintf(err, errlen, "sim.cfg: stub の置き換え先 '%s' が%s", stub, rc == -2 ? ADDR_BAD : "見つかりません");
        return -1;
    }
    if (a1 == a2) return 0;
    {
        int i;
        for (i = 0; i < z->nstubs; i++) if (z->stubs[i].orig == a1) { z->stubs[i].stub = a2; z->stubs[i].sname = n2; return 0; }
    }
    if (z->nstubs >= MAX_STUBS) { snprintf(err, errlen, "スタブが多すぎます（%d 個まで）", MAX_STUBS); return -1; }
    z->stubs[z->nstubs].orig = a1;
    z->stubs[z->nstubs].stub = a2;
    z->stubs[z->nstubs].oname = n1;
    z->stubs[z->nstubs].sname = n2;
    z->stubs[z->nstubs].patched = 0;
    z->nstubs++;
    return 0;
}

static int setup_stubs(be_t *z, char *err, size_t errlen)
{
    int i, on = 0;
    const char *s = sim_cfg_get(&z->cfg, "stub_auto");
    if (s && parse_onoff(s, &on)) { snprintf(err, errlen, "sim.cfg: stub_auto = %s は on / off にしてください", s); return -1; }
    if (on) {
        size_t k;
        for (k = 0; k < z->st.nfuncs; k++) {
            const char *nm = z->st.funcs[k].f.name;
            if (strncmp(nm, "AMSTB_", 6) == 0 && nm[6] && find_func(z, nm + 6))
                if (add_stub(z, nm + 6, nm, err, errlen)) return -1;
        }
    }
    for (i = 0; i < z->cfg.n; i++) {
        sim_cfg_entry *e = &z->cfg.e[i];
        char a[256], b[256];
        const char *colon;
        if (strcmp(e->key, "stub") != 0) continue;
        e->used = 1;
        colon = strchr(e->value, ':');
        if (!colon) { snprintf(err, errlen, "sim.cfg:%d: stub = 元の関数:スタブ関数 の形にしてください", e->line); return -1; }
        snprintf(a, sizeof a, "%.*s", (int)(colon - e->value), e->value);
        snprintf(b, sizeof b, "%s", colon + 1);
        {
            char *p = a + strlen(a);
            while (p > a && p[-1] == ' ') *--p = 0;
            p = b;
            while (*p == ' ') memmove(p, p + 1, strlen(p));
        }
        if (add_stub(z, a, b, err, errlen)) return -1;
    }
    /* ブレークポイント（番兵 1 つと初期設定終了 1 つを残す）。足りなければ BR !!stub を書き込む */
    for (i = 0; i < z->nstubs; i++) {
        stub_t *t = &z->stubs[i];
        if (i < RL78_MAX_BREAKPOINTS - 2) {
            if (rl78_add_breakpoint(z->cpu, t->orig) == 0) continue;
        }
        {
            uint8_t br[4];
            const rl78_funcinfo *fi = NULL;
            size_t k;
            for (k = 0; k < z->st.nfuncs; k++) if (z->st.funcs[k].f.addr == t->orig) fi = &z->st.funcs[k];
            if (!fi || (fi->size && fi->size < 4)) {
                snprintf(err, errlen, "スタブ %s -> %s: ブレークポイントが足りず、元の関数が短いので書き換えもできません", t->oname, t->sname);
                return -1;
            }
            br[0] = 0xEC; /* BR !!addr20 */
            br[1] = (uint8_t)t->stub;
            br[2] = (uint8_t)(t->stub >> 8);
            br[3] = (uint8_t)(t->stub >> 16);
            rl78_load(z->cpu, t->orig, br, 4);
            t->patched = 1;
        }
    }
    return 0;
}

static void check_map(be_t *z)
{
    int i;
    for (i = 0; i < z->map.nsect; i++) {
        const rl78_mapsect *m = &z->map.sect[i];
        const rl78_sect *s = rl78_elf_section(&z->elf, m->name);
        if (!s) continue;
        if (s->addr == m->start && s->size == m->size) z->map_sect_ok++;
        else {
            z->map_sect_ng++;
            rl78_warn(&z->w, "リンクマップと ELF でセクション %s の位置が違います（map 0x%X+%u、ELF 0x%X+%u）", m->name, m->start, m->size, s->addr, s->size);
        }
    }
    for (i = 0; i < z->map.nsym; i++) {
        const rl78_mapsym *m = &z->map.sym[i];
        const char *name, *func;
        int st, found = 0, same = 0;
        size_t k;
        rl78_split_symname(&z->st, m->name, &name, &func, &st);
        for (k = 0; k < z->st.nvars; k++) if (!strcmp(z->st.vars[k].name, name)) { found = 1; if (z->st.vars[k].addr == m->addr) same = 1; }
        for (k = 0; k < z->st.nfuncs; k++) if (!strcmp(z->st.funcs[k].f.name, name)) { found = 1; if (z->st.funcs[k].f.addr == m->addr) same = 1; }
        if (!found) continue;
        if (same) z->map_sym_ok++;
        else {
            z->map_sym_ng++;
            rl78_warn(&z->w, "リンクマップのシンボル %s（0x%X）がデバッグ情報のアドレスと違います", m->name, m->addr);
        }
    }
}

static char *find_src_in_dir(const char *dir, const char *want, int depth);

typedef struct {
    const char *dir;
    const char *want;
    char *found;
    int depth;
} src_walk_t;

static void src_walk_cb(void *ctx, const char *name, int kind)
{
    src_walk_t *w = ctx;
    char *sub;
    if (w->found) return;
    if (kind == 1) {
        sub = sim_path_join(w->dir, name);
        if (sim_path_suffix_match(sub, w->want)) w->found = sub;
        else free(sub);
    } else if (kind == 2 && w->depth < 6) {
        if (!strcmp(name, ".git") || !strcmp(name, ".simxl") || !strcmp(name, ".simnative") ||
            !strcmp(name, "node_modules") || !strcmp(name, "build"))
            return;
        sub = sim_path_join(w->dir, name);
        w->found = find_src_in_dir(sub, w->want, w->depth + 1);
        free(sub);
    }
}

static char *find_src_in_dir(const char *dir, const char *want, int depth)
{
    src_walk_t w;
    w.dir = dir;
    w.want = want;
    w.found = NULL;
    w.depth = depth;
    sim_dir_each(dir, src_walk_cb, &w);
    return w.found;
}

static char *parent_dir_of(const char *path)
{
    const char *s1 = strrchr(path, '/'), *s2 = strrchr(path, '\\');
    const char *s = s1 && s2 ? (s1 > s2 ? s1 : s2) : (s1 ? s1 : s2);
    if (!s) return sim_xstrdup(".");
    if (s == path) return sim_xstrdup("/");
    return sim_xstrndup(path, (size_t)(s - path));
}

static char *resolve_src_path(be_t *z, const char *name, char **dirs, size_t ndirs)
{
    size_t i;
    const char *bn = sim_basename(name);
    if (sim_path_kind(name) == 1) return sim_xstrdup(name);
    for (i = 0; i < ndirs; i++) {
        char *p = sim_path_join(dirs[i], name);
        if (sim_path_kind(p) == 1) return p;
        free(p);
        if (bn != name) {
            p = sim_path_join(dirs[i], bn);
            if (sim_path_kind(p) == 1) return p;
            free(p);
        }
    }
    for (i = 0; i < ndirs; i++) {
        char *p = find_src_in_dir(dirs[i], name, 0);
        if (p) return p;
    }
    (void)z;
    return NULL;
}

static void build_source_trace(be_t *z)
{
    size_t i, j, ndirs = 0, capdirs = 0;
    char **dirs = NULL;
    const char *s;
    if (!z->st.nsrc_files && !z->st.nlines) return;

    /* 候補ディレクトリ: src_dir -> mtpj のフォルダ -> defines -> ロードモジュールのフォルダと親フォルダ */
    for (i = 0; i < (size_t)z->cfg.n; i++) {
        if (!strcmp(z->cfg.e[i].key, "src_dir") || !strcmp(z->cfg.e[i].key, "defines")) {
            char *p = sim_cfg_path(&z->cfg, z->cfg.e[i].value);
            if (!strcmp(z->cfg.e[i].key, "src_dir")) z->cfg.e[i].used = 1;
            if (sim_path_kind(p) == 2) {
                if (ndirs == capdirs) { capdirs = capdirs ? capdirs * 2 : 8; dirs = sim_xrealloc(dirs, capdirs * sizeof *dirs); }
                dirs[ndirs++] = p;
            } else free(p);
        }
    }
    if ((s = sim_cfg_get(&z->cfg, "mtpj"))) {
        char *mp = sim_cfg_path(&z->cfg, s);
        char *md = parent_dir_of(mp);
        free(mp);
        if (sim_path_kind(md) == 2) {
            if (ndirs == capdirs) { capdirs = capdirs ? capdirs * 2 : 8; dirs = sim_xrealloc(dirs, capdirs * sizeof *dirs); }
            dirs[ndirs++] = md;
        } else free(md);
    }
    if (z->abs_path) {
        char *ad = parent_dir_of(z->abs_path);
        char *pd = parent_dir_of(ad);
        if (sim_path_kind(ad) == 2) {
            if (ndirs == capdirs) { capdirs = capdirs ? capdirs * 2 : 8; dirs = sim_xrealloc(dirs, capdirs * sizeof *dirs); }
            dirs[ndirs++] = ad;
        } else free(ad);
        if (sim_path_kind(pd) == 2) {
            if (ndirs == capdirs) { capdirs = capdirs ? capdirs * 2 : 8; dirs = sim_xrealloc(dirs, capdirs * sizeof *dirs); }
            dirs[ndirs++] = pd;
        } else free(pd);
    }

    z->nsrc_files = z->st.nsrc_files;
    if (z->nsrc_files) {
        z->src_files = sim_xcalloc(z->nsrc_files, sizeof *z->src_files);
        z->src_paths = sim_xcalloc(z->nsrc_files, sizeof *z->src_paths);
        for (i = 0; i < z->nsrc_files; i++) {
            z->src_paths[i] = resolve_src_path(z, z->st.src_files[i], dirs, ndirs);
            z->src_files[i].id = (int)i;
            z->src_files[i].name = z->st.src_files[i];
            z->src_files[i].path = z->src_paths[i];
        }
    }
    for (i = 0; i < ndirs; i++) free(dirs[i]);
    free(dirs);

    if (!z->st.nlines) return;
    z->pc_to_line = sim_xmalloc(0x100000u * sizeof *z->pc_to_line);
    for (i = 0; i < 0x100000u; i++) z->pc_to_line[i] = -1;
    z->src_lines = sim_xcalloc(z->st.nlines, sizeof *z->src_lines);
    z->nsrc_lines = 0;
    for (i = 0; i < z->st.nlines; i++) {
        const rl78_line_entry *le = &z->st.lines[i];
        int32_t lid = -1;
        for (j = 0; j < z->nsrc_lines; j++) {
            if (z->src_lines[j].file_id == le->file_id && z->src_lines[j].line == le->line) {
                lid = (int32_t)j;
                break;
            }
        }
        if (lid < 0) {
            lid = (int32_t)z->nsrc_lines++;
            z->src_lines[lid].file_id = le->file_id;
            z->src_lines[lid].line = le->line;
            z->src_lines[lid].func = le->func;
        }
        if (le->addr < 0x100000u && z->pc_to_line[le->addr] < 0)
            z->pc_to_line[le->addr] = lid;
    }
    z->line_hits = sim_xcalloc(z->nsrc_lines ? z->nsrc_lines : 1, sizeof *z->line_hits);
    z->line_total_hits = sim_xcalloc(z->nsrc_lines ? z->nsrc_lines : 1, sizeof *z->line_total_hits);
    z->line_last_cycle = sim_xcalloc(z->nsrc_lines ? z->nsrc_lines : 1, sizeof *z->line_last_cycle);
    z->line_bp = sim_xcalloc(z->nsrc_lines ? z->nsrc_lines : 1, sizeof *z->line_bp);
    z->trace_last_lid = -1;
    z->dbg_last_lid = -1;
}

static const char *const KNOWN_KEYS[] = {
    "gui_variants", "gui_signals", "src_dir", "char_unsigned",
    "var", "varfile", "defines", "defines_recursive", "defines_exclude", "defines_near_base", "defines_guess_bits", "ctype",
    "defines_cond", "defines_auto", "cdef", "cundef", "mtpj", "mtpj_mode", "defines_scope", "defines_include",
    "abs", "abi", "map", "core", "mdu", "mirror", "rom_size", "ram", "heap", "sentinel", "call_sp", "init_end", "func",
    "skip", "poke", "stub", "stub_auto", "cpu_hz", "max_insns", "startup_max_insns", "halt", "stop", "ram_fill", "bitfield_order",
    "exec", "xlate_cc", "xlate_dir", "xlate_jobs",
    "native_cc", "native_dir", "native_jobs", "native_src", "native_include", "native_func", "native_opt", "native_near", "native_trace", "native_timeout_ms", "native_symbolizer", "native_layout", NULL
};

sim_backend *sim_backend_open(const sim_open_opts *o, char *err, size_t errlen)
{
    be_t *z;
    sim_backend *b;
    const char *s;
    char cerr[1024];
    rl78_dwarf_opts dopt;
    double hz = 32000000.0;
    int i;
    {   /* PC 用 DLL の方式（exec = native）は RL78 の命令を再現しないので、ロードモジュールを読む前に分かれる */
        int native = 0;
        b = native_backend_open(o, &native, err, errlen);
        if (native) return b;
    }
    z = sim_xcalloc(1, sizeof *z);
    z->w.verbose = o->verbose;
    z->w.lmf_names = o->lmf_names || o->verbose >= 2;
    sim_cfg_init(&z->cfg);
    /* 設定ファイル: --cfg、ロードモジュールのフォルダ、カレントの順に探す */
    {
        char *cp = sim_cfg_locate(o->cfg_path, o->abs_path);
        int rc;
        rc = sim_cfg_load(&z->cfg, cp, cerr, sizeof cerr);
        if (rc == -2) { snprintf(err, errlen, "%s", cerr); free(cp); be_free(z); return NULL; }
        if (rc == -1 && o->cfg_path) { snprintf(err, errlen, "設定ファイル %s を読めません", cp); free(cp); be_free(z); return NULL; }
        free(cp);
    }
    z->csv_init = sim_cfg_csv_init(&z->cfg, o->csv_init, err, errlen);
    if (z->csv_init < 0) { be_free(z); return NULL; }
    if (o->abs_path) z->abs_path = sim_xstrdup(o->abs_path);
    else if ((s = sim_cfg_get(&z->cfg, "abs"))) z->abs_path = sim_cfg_path(&z->cfg, s);
    else {
        snprintf(err, errlen, "ロードモジュールが指定されていません。--abs <X.abs> を付けるか、sim.cfg に abs = <X.abs> を書いてください");
        be_free(z);
        return NULL;
    }
    {
        unsigned char magic[4] = {0};
        FILE *fp = sim_fopen(z->abs_path, "rb");
        size_t n;
        if (!fp) { snprintf(err, errlen, "%s を読めません", z->abs_path); be_free(z); return NULL; }
        n = fread(magic, 1, 4, fp); fclose(fp);
        z->is_lmf = n >= 2 && magic[0] == 0x48 && magic[1] == 0x11;
        if (z->is_lmf) {
            int char_unsigned = 0;
            s = sim_cfg_get(&z->cfg, "char_unsigned");
            if (s && strcmp(s, "on") && strcmp(s, "off")) {
                snprintf(err, errlen, "sim.cfg: char_unsigned = %s は on / off にしてください", s);
                be_free(z); return NULL;
            }
            char_unsigned = s && !strcmp(s, "on");
            if (rl78_lmf_load(&z->elf, &z->st, &z->w, z->abs_path, char_unsigned, err, errlen)) { be_free(z); return NULL; }
        } else if (n == 4 && !memcmp(magic, "\x7f" "ELF", 4)) {
            if (rl78_elf_load(&z->elf, z->abs_path, err, errlen)) { be_free(z); return NULL; }
        } else {
            snprintf(err, errlen, "未対応のファイル形式（先頭 %zu バイト: %02X %02X %02X %02X。ELF / LMF が必要）", n, magic[0], magic[1], magic[2], magic[3]);
            be_free(z); return NULL;
        }
        z->ca78k0r = z->is_lmf;
        s = sim_cfg_get(&z->cfg, "abi");
        if (s && strcmp(s, "auto")) {
            if (!strcmp(s, "ccrl")) z->ca78k0r = 0;
            else if (!strcmp(s, "ca78k0r")) z->ca78k0r = 1;
            else { snprintf(err, errlen, "sim.cfg: abi = %s は auto / ccrl / ca78k0r にしてください", s); be_free(z); return NULL; }
        }
    }
    if (!z->is_lmf && z->elf.machine != 197)
        rl78_warn(&z->w, "ELF の e_machine が %u です（RL78 は 197）。RL78 として読みます", z->elf.machine);
    /* シンボル */
    memset(&dopt, 0, sizeof dopt);
    if ((s = sim_cfg_get(&z->cfg, "bitfield_order")) && !strcmp(s, "lsb")) dopt.bitfield_lsb = 1;
    for (i = 0; i < z->cfg.n; i++) {
        if (strncmp(z->cfg.e[i].key, "addr_class.", 11) == 0) {
            /* N も値も全体を読む（addr_class.1x = 2abc を addr_class.1 = 2 にしない） */
            uint64_t cls, sz;
            z->cfg.e[i].used = 1;
            if (sim_parse_uint(z->cfg.e[i].key + 11, 15, &cls) || sim_parse_uint(z->cfg.e[i].value, 4, &sz) || (sz != 2 && sz != 4)) {
                snprintf(err, errlen, "sim.cfg:%d: %s = %s を読めません（addr_class.N = 2 か 4、N は 0〜15）", z->cfg.e[i].line,
                         z->cfg.e[i].key, z->cfg.e[i].value);
                be_free(z);
                return NULL;
            }
            dopt.addr_class_size[cls] = (int)sz;
        }
    }
    if (!z->is_lmf) {
        rl78_symtab_init(&z->st);
        rl78_dwarf_read(&z->st, &z->elf, &dopt, &z->w);
        rl78_symtab_from_elf(&z->st, &z->elf, &z->w);
    }
    /* リンクマップ */
    if ((s = sim_cfg_get(&z->cfg, "map"))) z->map_path = sim_cfg_path(&z->cfg, s);
    else {
        size_t n = strlen(z->abs_path);
        const char *dot = strrchr(sim_basename(z->abs_path), '.');
        size_t stem = dot ? (size_t)(dot - z->abs_path) : n;
        z->map_path = sim_xmalloc(stem + 5);
        memcpy(z->map_path, z->abs_path, stem);
        strcpy(z->map_path + stem, ".map");
    }
    if (!z->is_lmf && rl78_map_load(&z->map, z->map_path) == 0) {
        z->have_map = 1;
        check_map(z);
        rl78_symtab_from_map(&z->st, &z->map, &z->w);
    } else if (sim_cfg_get(&z->cfg, "map")) {
        rl78_warn(&z->w, "リンクマップ %s を読めません", z->map_path);
    }
    if (!z->is_lmf && !z->st.dwarf_ok) rl78_warn(&z->w, "デバッグ情報（DWARF）がないか読めませんでした。変数は 'name:バイト数' で指定してください");

    if (z->is_lmf) {
        const char *dot = strrchr(sim_basename(z->abs_path), '.');
        size_t stem = dot ? (size_t)(dot-z->abs_path) : strlen(z->abs_path);
        char *path = sim_xmalloc(stem+5);
        memcpy(path,z->abs_path,stem); strcpy(path+stem,".sym");
        rl78_sym_load(&z->elf,&z->st,&z->w,path);
        free(path);
    }
    if (layout(z, err, errlen)) { be_free(z); return NULL; }
    {
        /* 実行方式。--exec が設定ファイルより優先 */
        const char *ex = o->exec ? o->exec : sim_cfg_get(&z->cfg, "exec");
        if (!ex || !strcmp(ex, "interp")) z->xl_mode = RL78_XL_OFF;
        else if (!strcmp(ex, "xlate")) z->xl_mode = RL78_XL_ON;
        else if (!strcmp(ex, "verify")) z->xl_mode = RL78_XL_VERIFY;
        else {
            snprintf(err, errlen, "%s = %s は使えません（interp: 解釈実行、xlate: C に変換して実行、verify: 両方で実行して照合、native: PC 用にコンパイルした DLL で実行）",
                     o->exec ? "--exec" : "sim.cfg: exec", ex);
            be_free(z);
            return NULL;
        }
        z->xl_quiet = o->quiet_xlate;
    }
    if (setup_core(z, err, errlen)) { be_free(z); return NULL; }
    if (choose_sentinel(z, err, errlen) || choose_heap(z, err, errlen)) { be_free(z); return NULL; }
    z->heap_cur = z->heap_lo;
    if (load_image(z, err, errlen)) { be_free(z); return NULL; }
    rl78_reset(z->cpu);
    {
        uint8_t loop[2] = {0xEF, 0xFE}; /* BR $$（番兵の中身。ここで止めるので実行はされない） */
        rl78_load(z->cpu, z->sentinel, loop, 2);
    }
    z->max_insns = 100000000ULL;
    z->startup_max = 200000000ULL;
    if ((s = sim_cfg_get(&z->cfg, "max_insns")) && (parse_u64(s, &z->max_insns) || !z->max_insns)) {
        snprintf(err, errlen, "sim.cfg: max_insns = %s を読めません（1 以上の整数）", s);
        be_free(z);
        return NULL;
    }
    if ((s = sim_cfg_get(&z->cfg, "startup_max_insns")) && (parse_u64(s, &z->startup_max) || !z->startup_max)) {
        snprintf(err, errlen, "sim.cfg: startup_max_insns = %s を読めません（1 以上の整数）", s);
        be_free(z);
        return NULL;
    }

    if (setup_stubs(z, err, errlen) || setup_startup_settings(z, err, errlen)) { be_free(z); return NULL; }
    /* 初期設定終了アドレス */
    s = sim_cfg_get(&z->cfg, "init_end");
    if ((i = resolve_code(z, s ? s : "main", &z->init_end, &z->init_end_name))) {
        if (s) snprintf(err, errlen, "sim.cfg: init_end = %s が%s", s, i == -2 ? ADDR_BAD : "見つかりません");
        else if (!z->cfg.path) {
            /* 設定なしで開いたことが分かるようにする（--abs を付けるとカレントの sim.cfg を読まなかった頃の取り違えを防ぐ） */
            const char *bn = sim_basename(z->abs_path);
            int n = snprintf(err, errlen, "初期設定終了アドレスが分かりません（main がありません）。sim.cfg の init_end = 関数名 または 0xアドレス で指定してください。設定ファイルは読んでいません（探した場所: ");
            if (n > 0 && (size_t)n < errlen && bn > z->abs_path)
                n += snprintf(err + n, errlen - (size_t)n, "%.*ssim.cfg、", (int)(bn - z->abs_path), z->abs_path);
            if (n > 0 && (size_t)n < errlen) snprintf(err + n, errlen - (size_t)n, "カレントフォルダの sim.cfg。--cfg で指定できます）");
        } else snprintf(err, errlen, "初期設定終了アドレスが分かりません（main がありません）。sim.cfg の init_end = 関数名 または 0xアドレス で指定してください");
        be_free(z);
        return NULL;
    }
    if (rl78_add_breakpoint(z->cpu, z->sentinel) || rl78_add_breakpoint(z->cpu, z->init_end)) {
        snprintf(err, errlen, "ブレークポイントを置けません");
        be_free(z);
        return NULL;
    }
    {
        char what[300];
        snprintf(what, sizeof what, "スタートアップ（リセットから %s まで）", z->init_end_name);
        int rc;
        if (o->trace_startup) {
            rl78_snapshot *initial = rl78_snapshot_create(z->cpu), *plain;
            uint32_t plain_pc, regs[RL78_REG_COUNT];
            uint64_t plain_insns, plain_clocks;
            char plain_err[2048] = {0}, diag_err[2048] = {0};
            uint8_t *plain_mem = sim_xmalloc(0x100000);
            int normal, diagnostic, match, k;
            if (!initial) { free(plain_mem); snprintf(err, errlen, "メモリが足りません"); be_free(z); return NULL; }
            normal = run_to(z, z->init_end, z->startup_max, what, plain_err, sizeof plain_err);
            plain_pc = rl78_get_reg(z->cpu, RL78_REG_PC);
            plain_insns = z->tot_insns; plain_clocks = z->tot_clocks;
            memcpy(plain_mem, rl78_memory(z->cpu), 0x100000);
            for (k = 0; k < RL78_REG_COUNT; k++) regs[k] = rl78_get_reg(z->cpu, (rl78_reg)k);
            plain = rl78_snapshot_create(z->cpu);
            if (!plain) { rl78_snapshot_free(initial); free(plain_mem); snprintf(err, errlen, "メモリが足りません"); be_free(z); return NULL; }
            rl78_snapshot_restore(z->cpu, initial);
            z->tot_insns = z->tot_clocks = 0;
            trace_begin(z, o);
            diagnostic = run_to(z, z->init_end, z->startup_max, what, diag_err, sizeof diag_err);
            match = normal == diagnostic && plain_pc == rl78_get_reg(z->cpu, RL78_REG_PC) &&
                plain_insns == z->tot_insns && plain_clocks == z->tot_clocks &&
                !memcmp(plain_mem, rl78_memory(z->cpu), 0x100000);
            for (k = 0; k < RL78_REG_COUNT; k++)
                if (regs[k] != rl78_get_reg(z->cpu, (rl78_reg)k)) match = 0;
            printf("startup compare: %s（通常 -> 初期状態を復元 -> 診断。メモリ・レジスタ・クロックも比較）\n", match ? "MATCH" : "MISMATCH 結果が食い違っています");
            printf("normal: %s PC=0x%05X insns=%llu\n", normal ? "FAIL" : "OK", plain_pc, (unsigned long long)plain_insns);
            printf("diagnostic: %s PC=0x%05X insns=%llu\n", diagnostic ? "FAIL" : "OK", rl78_get_reg(z->cpu, RL78_REG_PC), (unsigned long long)z->tot_insns);
            if (normal) printf("通常経路のエラー: %s\n", plain_err);
            if (diagnostic) printf("診断経路のエラー: %s\n", diag_err);
            trace_end(z, diagnostic);
            rl78_snapshot_restore(z->cpu, plain);
            z->tot_insns = plain_insns; z->tot_clocks = plain_clocks;
            rl78_snapshot_free(initial); rl78_snapshot_free(plain); free(plain_mem);
            rc = normal || diagnostic || !match;
            if (rc) snprintf(err, errlen, "%s%s", normal ? "[通常経路] " : diagnostic ? "[診断経路] " : "startup compare: MISMATCH ", normal ? plain_err : diagnostic ? diag_err : "起動結果のメモリ・レジスタ・カウンタが一致しません");
        } else rc = run_to(z, z->init_end, z->startup_max, what, err, errlen);
        if (rc) {
            size_t n = strlen(err);
            snprintf(err + n, errlen - n, "。sim info --abs … --trace-startup で呼び出し履歴と読み出した SFR を表示できます。sim.cfg の init_end で止める場所を変えられます");
            be_free(z);
            return NULL;
        }
    }
    z->startup_insns = z->tot_insns;
    z->startup_clocks = z->tot_clocks;
    if (!stub_at(z, z->init_end) && z->init_end != z->sentinel) rl78_remove_breakpoint(z->cpu, z->init_end);
    /* SP は 16 ビット（F0000H〜FFFFFH の下位）。呼び出しはスタートアップが main を呼んだときの SP から積む */
    z->call_sp = 0xF0000u | (rl78_get_reg(z->cpu, RL78_REG_SP) & 0xFFFEu);
    if ((s = sim_cfg_get(&z->cfg, "call_sp"))) {
        /* SP は 16 ビットで偶数。F0000H〜FFFFFH の 20 ビットでも、下位 16 ビットだけでも書ける。それ以外を切り詰めない */
        uint32_t v;
        if (parse_addr(s, &v) || (v > 0xFFFFu && v < 0xF0000u) || (v & 1u)) {
            snprintf(err, errlen, "sim.cfg: call_sp = %s を読めません（偶数で 0x0000〜0xFFFF か 0xF0000〜0xFFFFE）", s);
            be_free(z);
            return NULL;
        }
        z->call_sp = 0xF0000u | (v & 0xFFFEu);
    }
    if (z->call_sp < z->ram_lo + 64u || z->call_sp > 0xFFEE0u) {
        rl78_warn(&z->w, "初期設定終了時の SP（0x%05X）が RAM の外なので、呼び出しには 0x%05X を使います", z->call_sp,
                  z->have_stack ? (z->stack_hi & 0xFFFFEu) : 0xFFE20u);
        z->call_sp = z->have_stack ? (z->stack_hi & 0xFFFFEu) : 0xFFE20u;
    }
    z->snap = rl78_snapshot_create(z->cpu);
    if (!z->snap) { snprintf(err, errlen, "メモリが足りません"); be_free(z); return NULL; }

    for (i = 0; i < z->cfg.n; i++) {
        int k, known = 0;
        if (z->cfg.e[i].used) continue;
        for (k = 0; KNOWN_KEYS[k]; k++) if (!strcmp(KNOWN_KEYS[k], z->cfg.e[i].key)) known = 1;
        if (!known) rl78_warn(&z->w, "%s:%d: 知らない設定 '%s'", z->cfg.path ? z->cfg.path : "sim.cfg", z->cfg.e[i].line, z->cfg.e[i].key);
    }

    if ((s = sim_cfg_get(&z->cfg, "cpu_hz"))) {
        /* 32MHz を 32 にしたり、1e400 を inf にしたりしない */
        if (sim_parse_double(s, &hz) || !(hz > 0)) {
            snprintf(err, errlen, "sim.cfg: cpu_hz = %s を読めません（正の数。例: cpu_hz = 32000000）", s);
            be_free(z);
            return NULL;
        }
    }

    if (z->xl_mode != RL78_XL_OFF) {
        rl78_xl_opts xo;
        uint64_t jobs = 0;
        char *xcc = NULL, *xdir = NULL;
        memset(&xo, 0, sizeof xo);
        if ((s = sim_cfg_get(&z->cfg, "xlate_jobs")) && (parse_u64(s, &jobs) || jobs < 1 || jobs > 64)) {
            snprintf(err, errlen, "sim.cfg: xlate_jobs = %s を読めません（1〜64）", s);
            be_free(z);
            return NULL;
        }
        xo.mode = z->xl_mode;
        xo.quiet = z->xl_quiet;
        xo.rom_size = z->cc.rom_size;
        xo.exe_dir = o->exe_dir;
        xo.rt_dir = getenv("SIM_XLATE_RT");
        /* パスは設定ファイルのフォルダから見る。区切りのない xlate_cc（clang だけ）は PATH から探す */
        if ((s = sim_cfg_get(&z->cfg, "xlate_cc"))) xcc = (strchr(s, '/') || strchr(s, '\\')) ? sim_cfg_path(&z->cfg, s) : sim_xstrdup(s);
        if ((s = sim_cfg_get(&z->cfg, "xlate_dir"))) xdir = sim_cfg_path(&z->cfg, s);
        xo.cc = xcc;
        xo.dir = xdir;
        xo.abs_path = z->abs_path;
        xo.core_desc = z->core_desc;
        xo.jobs = (int)jobs;
        z->xl = rl78_xl_open(z->cpu, &xo);
        free(xcc);
        free(xdir);
        if (z->xl_mode == RL78_XL_VERIFY) {
            z->vsnap = rl78_snapshot_create(z->cpu);
            z->vmem = malloc(0x100000);
            z->vmem2 = malloc(0x100000);
            if (!z->vsnap || !z->vmem || !z->vmem2) { snprintf(err, errlen, "メモリが足りません"); be_free(z); return NULL; }
        }
        if (!z->xl_quiet) {
            if (rl78_xl_why_off(z->xl)[0])
                fprintf(stdout, "実行方式: 変換（exec = %s）は使えません: %s。解釈実行で動かします\n",
                        z->xl_mode == RL78_XL_VERIFY ? "verify" : "xlate", rl78_xl_why_off(z->xl));
            else if (rl78_xl_loaded(z->xl))
                fprintf(stdout, "実行方式: %s（変換済みの関数 %u 個を使います）\n", z->xl_mode == RL78_XL_VERIFY ? "照合" : "変換", (unsigned)rl78_xl_known(z->xl));
            else
                fprintf(stdout, "実行方式: %s（変換結果がまだないので、今回は解釈実行で動かし、終わってから変換します）\n",
                        z->xl_mode == RL78_XL_VERIFY ? "照合" : "変換");
        }
    }

    build_source_trace(z);

    b = sim_xcalloc(1, sizeof *b);
    b->csv_init = z->csv_init;
    b->name = "rl78";
    b->ptr_size = 2;
    b->big_endian = 0;
    s = sim_cfg_get(&z->cfg, "func");
    b->default_func = s;
    b->var_count = b_var_count;
    b->var_at = b_var_at;
    b->func_count = b_func_count;
    b->func_at = b_func_at;
    b->read = b_read;
    b->write = b_write;
    b->call = b_call;
    b->alloc = b_alloc;
    b->reset = b_reset;
    b->set_csv_stubs = b_set_csv_stubs;
    b->src_file_count = b_src_file_count;
    b->src_file_at = b_src_file_at;
    b->trace_configure = b_trace_configure;
    b->trace_begin_cycle = b_trace_begin_cycle;
    b->trace_read_hits = b_trace_read_hits;
    b->trace_read_events = b_trace_read_events;
    b->trace_clear = b_trace_clear;
    b->bp_set = b_bp_set;
    b->bp_remove = b_bp_remove;
    b->bp_list = b_bp_list;
    b->dbg_set_pause_cb = b_dbg_set_pause_cb;
    b->dbg_request_pause = b_dbg_request_pause;
    b->write_watch_add = b_write_watch_add;
    b->write_watch_remove = b_write_watch_remove;
    b->write_watch_read = b_write_watch_read;
    b->write_watch_detail = b_write_watch_detail;
    b->write_watch_clear = b_write_watch_clear;
    b->read_locals = b_read_locals;
    b->lookup_var = NULL;
    b->close = b_close;
    b->ptr_to_addr = b_ptr_to_addr;
    b->exec_stats = b_exec_stats;
    b->print_info = b_print_info;
    if (z->xl) b->xlate_all = b_xlate_all;
    b->cpu_hz = hz;
    b->impl = z;
    if (z->w.n && !z->w.verbose) fprintf(stderr, "sim: 読み込みの警告が %d 件あります（--verbose で表示）\n", z->w.n);
    return b;
}
