/* native_trace.c - LLVM IR の !DILocation を使って行先頭に @__sim_trace_line を差し込む
 *
 * 1 回のパスで全メタデータ（!DIFile / !DISubprogram / !DILexicalBlock / !DILocation）を読み取り、
 * 2 回目のパスで各関数定義内の基本ブロックを走査する:
 *   - entry ブロックの先頭 alloca 群の直後に call void @__sim_trace_enter() を挿入
 *   - 各 ret 命令の直前に call void @__sim_trace_leave() を挿入
 *   - phi / alloca / llvm.dbg.* 以外の実行命令で、基本ブロック内の直前行と (file, line) が
 *     変わった箇所の直前に call void @__sim_trace_line(i32 <unit_tag>, i32 <local_id>) を挿入
 */
#define _CRT_SECURE_NO_WARNINGS
#include "native_trace.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void native_trace_map_init(native_trace_map *m, uint32_t unit_tag)
{
    memset(m, 0, sizeof *m);
    m->unit_tag = unit_tag;
}

void native_trace_map_free(native_trace_map *m)
{
    size_t i;
    if (!m) return;
    for (i = 0; i < m->nsites; i++) {
        free(m->sites[i].file);
        free(m->sites[i].func);
    }
    free(m->sites);
    memset(m, 0, sizeof *m);
}

static int map_intern(native_trace_map *m, const char *file, uint32_t line, const char *func)
{
    size_t i;
    for (i = 0; i < m->nsites; i++) {
        if (m->sites[i].line == line && !strcmp(m->sites[i].file, file) && !strcmp(m->sites[i].func, func))
            return m->sites[i].local_id;
    }
    if (m->nsites == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 64;
        m->sites = sim_xrealloc(m->sites, m->cap * sizeof *m->sites);
    }
    i = m->nsites++;
    m->sites[i].local_id = (int)i;
    m->sites[i].line = line;
    m->sites[i].file = sim_xstrdup(file);
    m->sites[i].func = sim_xstrdup(func);
    return (int)i;
}

/* ---- メタデータテーブル ---- */

typedef enum { MD_NONE = 0, MD_FILE, MD_SCOPE, MD_LOC, MD_LOCAL_VAR, MD_TYPE } md_kind;

typedef struct {
    md_kind kind;
    char *path;        /* MD_FILE: 結合済みパス / MD_LOCAL_VAR: 変数名 */
    char *func;        /* MD_SCOPE (DISubprogram): 関数名 */
    int file_md;       /* MD_SCOPE: !DIFile の番号 (-1 = なし) / MD_LOCAL_VAR: type_md */
    int parent_md;     /* MD_SCOPE / MD_LOC: scope の番号 (-1 = なし) / MD_TYPE: baseType */
    uint32_t line;     /* MD_LOC: 行番号 / MD_LOCAL_VAR: is_param / MD_TYPE: flags (bit1=signed, bit2=float) */
    uint32_t min_line; /* MD_SCOPE: 字句ブロック内の最小行番号 */
    uint32_t max_line; /* MD_SCOPE: 字句ブロック内の最大行番号 */
} md_node;

typedef struct {
    md_node *a;
    size_t cap;
} md_tab;

static void md_free(md_tab *t)
{
    size_t i;
    for (i = 0; i < t->cap; i++) {
        free(t->a[i].path);
        free(t->a[i].func);
    }
    free(t->a);
    memset(t, 0, sizeof *t);
}

static md_node *md_slot(md_tab *t, size_t id)
{
    if (id >= 2000000u) return NULL;
    if (id >= t->cap) {
        size_t ncap = t->cap ? t->cap * 2 : 256;
        while (ncap <= id) ncap *= 2;
        t->a = sim_xrealloc(t->a, ncap * sizeof *t->a);
        memset(t->a + t->cap, 0, (ncap - t->cap) * sizeof *t->a);
        t->cap = ncap;
    }
    return &t->a[id];
}

/* LLVM IR の文字列リテラル "..." をアンエスケープして取り出す */
static char *extract_quoted(const char *s, const char *end, const char *key)
{
    size_t klen = strlen(key);
    const char *p = s;
    sim_buf b;
    while (p + klen < end) {
        const char *hit = strstr(p, key);
        if (!hit || hit >= end) return NULL;
        p = hit + klen;
        if (p < end && *p == '"') {
            p++;
            sim_buf_init(&b);
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) {
                    p++;
                    if (*p == '\\' || *p == '"') { sim_buf_addc(&b, *p++); continue; }
                    if (isxdigit((unsigned char)p[0]) && p + 1 < end && isxdigit((unsigned char)p[1])) {
                        char hex[3] = { p[0], p[1], 0 };
                        sim_buf_addc(&b, (char)strtoul(hex, NULL, 16));
                        p += 2;
                        continue;
                    }
                }
                sim_buf_addc(&b, *p++);
            }
            {
                char *res = sim_xstrdup(sim_buf_cstr(&b));
                sim_buf_free(&b);
                return res;
            }
        }
    }
    return NULL;
}

static int extract_md_ref(const char *s, const char *end, const char *key)
{
    size_t klen = strlen(key);
    const char *p = s;
    while (p + klen < end) {
        const char *hit = strstr(p, key);
        if (!hit || hit >= end) return -1;
        p = hit + klen;
        if (p < end && *p == '!' && p + 1 < end && isdigit((unsigned char)p[1])) {
            unsigned long v = strtoul(p + 1, NULL, 10);
            return v < 2000000ul ? (int)v : -1;
        }
    }
    return -1;
}

static uint32_t extract_u32(const char *s, const char *end, const char *key)
{
    size_t klen = strlen(key);
    const char *hit = strstr(s, key);
    if (!hit || hit >= end) return 0;
    return (uint32_t)strtoul(hit + klen, NULL, 10);
}

static int is_abs_path(const char *p)
{
    if (!p || !*p) return 0;
    if (p[0] == '/' || p[0] == '\\') return 1;
    if (isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '/' || p[2] == '\\')) return 1;
    return 0;
}

static void parse_metadata(const char *text, size_t len, md_tab *t)
{
    const char *p = text, *end = text + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        if (p < le && *p == '!' && p + 1 < le && isdigit((unsigned char)p[1])) {
            char *eq_end = NULL;
            unsigned long id = strtoul(p + 1, &eq_end, 10);
            const char *q = eq_end;
            while (q < le && (*q == ' ' || *q == '\t')) q++;
            if (q < le && *q == '=') {
                char *line = sim_xstrndup(q + 1, (size_t)(le - (q + 1)));
                const char *lend = line + strlen(line);
                if (strstr(line, "!DIFile(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        char *fn = extract_quoted(line, lend, "filename: ");
                        char *dr = extract_quoted(line, lend, "directory: ");
                        nd->kind = MD_FILE;
                        free(nd->path);
                        if (fn && is_abs_path(fn)) nd->path = fn, fn = NULL;
                        else if (fn && dr && dr[0]) nd->path = sim_path_join(dr, fn);
                        else if (fn) nd->path = fn, fn = NULL;
                        else nd->path = sim_xstrdup("");
                        free(fn);
                        free(dr);
                    }
                } else if (strstr(line, "!DISubprogram(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        nd->kind = MD_SCOPE;
                        free(nd->func);
                        nd->func = extract_quoted(line, lend, "name: ");
                        nd->file_md = extract_md_ref(line, lend, "file: ");
                        nd->parent_md = extract_md_ref(line, lend, "scope: ");
                    }
                } else if (strstr(line, "!DILexicalBlock(") || strstr(line, "!DILexicalBlockFile(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        nd->kind = MD_SCOPE;
                        nd->file_md = extract_md_ref(line, lend, "file: ");
                        nd->parent_md = extract_md_ref(line, lend, "scope: ");
                    }
                } else if (strstr(line, "!DILocation(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        nd->kind = MD_LOC;
                        nd->line = extract_u32(line, lend, "line: ");
                        nd->parent_md = extract_md_ref(line, lend, "scope: ");
                        nd->file_md = -1;
                    }
                } else if (strstr(line, "!DILocalVariable(") && !strstr(line, "DIFlagArtificial")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        nd->kind = MD_LOCAL_VAR;
                        free(nd->path);
                        nd->path = extract_quoted(line, lend, "name: ");
                        nd->file_md = extract_md_ref(line, lend, "type: ");
                        nd->line = strstr(line, "arg: ") ? 1u : 0u;
                        nd->parent_md = extract_md_ref(line, lend, "scope: ");
                    }
                } else if (strstr(line, "!DIBasicType(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        uint32_t fl = 0;
                        nd->kind = MD_TYPE;
                        if (strstr(line, "DW_ATE_signed") && !strstr(line, "DW_ATE_unsigned")) fl |= 2u;
                        if (strstr(line, "DW_ATE_float")) fl |= 4u;
                        nd->line = fl;
                        nd->parent_md = -1;
                        nd->file_md = -1;
                    }
                } else if (strstr(line, "!DIDerivedType(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        nd->kind = MD_TYPE;
                        nd->line = 0;
                        nd->parent_md = strstr(line, "DW_TAG_pointer_type") ? -1 : extract_md_ref(line, lend, "baseType: ");
                        nd->file_md = -1;
                    }
                } else if (strstr(line, "!DICompositeType(")) {
                    md_node *nd = md_slot(t, (size_t)id);
                    if (nd) {
                        nd->kind = MD_TYPE;
                        if (strstr(line, "DW_TAG_enumeration_type")) {
                            nd->line = 0;
                            nd->parent_md = extract_md_ref(line, lend, "baseType: ");
                        } else {
                            /* 配列・構造体・共用体などの集約型はスカラー登録から除外するためのフラグ (8) を付与 */
                            nd->line = 8u;
                            nd->parent_md = -1;
                        }
                        nd->file_md = -1;
                    }
                }
                free(line);
            }
        }
        p = nl ? nl + 1 : end;
    }
    /* 全 MD_LOC の行番号を親チェーンの各 MD_SCOPE (字句ブロック) の [min_line, max_line] へ集計する */
    {
        size_t i;
        for (i = 0; i < t->cap; i++) {
            uint32_t ln;
            int cur, guard = 0;
            if (t->a[i].kind != MD_LOC || t->a[i].line == 0) continue;
            ln = t->a[i].line;
            cur = t->a[i].parent_md;
            while (cur >= 0 && (size_t)cur < t->cap && guard++ < 64) {
                md_node *sc = &t->a[cur];
                if (sc->kind != MD_SCOPE) break;
                if (sc->min_line == 0 || ln < sc->min_line) sc->min_line = ln;
                if (ln > sc->max_line) sc->max_line = ln;
                cur = sc->parent_md;
            }
        }
    }
}

static int resolve_loc(const md_tab *t, int dbg_id, const char **file_out, uint32_t *line_out, const char **func_out)
{
    int cur, guard = 0, file_md = -1;
    const char *func = "";
    if (dbg_id < 0 || (size_t)dbg_id >= t->cap) return 0;
    if (t->a[dbg_id].kind != MD_LOC || t->a[dbg_id].line == 0) return 0;
    *line_out = t->a[dbg_id].line;
    cur = t->a[dbg_id].parent_md;
    while (cur >= 0 && (size_t)cur < t->cap && guard++ < 64) {
        const md_node *nd = &t->a[cur];
        if (nd->kind == MD_FILE) {
            if (file_md < 0) file_md = cur;
            break;
        }
        if (nd->kind == MD_SCOPE) {
            if (file_md < 0 && nd->file_md >= 0) file_md = nd->file_md;
            if (!func[0] && nd->func && nd->func[0]) func = nd->func;
            cur = nd->parent_md;
        } else {
            break;
        }
    }
    if (file_md < 0 || (size_t)file_md >= t->cap || t->a[file_md].kind != MD_FILE ||
        !t->a[file_md].path || !t->a[file_md].path[0])
        return 0;
    *file_out = t->a[file_md].path;
    *func_out = func;
    return 1;
}

static int extract_inst_dbg(const char *line, const char *end)
{
    const char *p = line;
    int last = -1;
    while (p + 6 < end) {
        const char *hit = NULL;
        size_t i;
        for (i = 0; p + i + 6 <= end; i++) {
            if (memcmp(p + i, "!dbg !", 6) == 0) { hit = p + i; break; }
        }
        if (!hit) break;
        if (hit + 6 < end && isdigit((unsigned char)hit[6])) {
            unsigned long v = strtoul(hit + 6, NULL, 10);
            if (v < 2000000ul) last = (int)v;
        }
        p = hit + 6;
    }
    return last;
}

static int starts_with_word(const char *p, const char *end, const char *w)
{
    size_t n = strlen(w);
    if ((size_t)(end - p) < n || memcmp(p, w, n) != 0) return 0;
    return (p + n == end) || p[n] == ' ' || p[n] == '\t' || p[n] == '\r';
}

/* 命令のオペコード先頭（"%x = " があればその後ろ）を返す */
static const char *opcode_pos(const char *p, const char *end)
{
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p < end && *p == '%') {
        const char *q = p;
        while (q < end && *q != ' ' && *q != '\t' && *q != '=') q++;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (q < end && *q == '=') {
            q++;
            while (q < end && (*q == ' ' || *q == '\t')) q++;
            return q;
        }
    }
    return p;
}

static int contains_sub(const char *p, const char *end, const char *sub)
{
    size_t n = strlen(sub), i;
    if ((size_t)(end - p) < n) return 0;
    for (i = 0; p + i + n <= end; i++) {
        if (memcmp(p + i, sub, n) == 0) return 1;
    }
    return 0;
}

/* "store [volatile] <ty> <val>, ptr <dst>[, ...]" を解析する。
 * 不透明ポインタ（clang 18）の単純な %reg / @global 先のみ対象とする。 */
static int parse_store_inst(const char *op, const char *end, uint32_t *size_out, char *dst_out, size_t dst_cap)
{
    const char *p = op, *q;
    uint32_t sz = 8;
    if (!starts_with_word(p, end, "store")) return 0;
    p += 5;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (starts_with_word(p, end, "atomic")) return 0;
    if (starts_with_word(p, end, "volatile")) {
        p += 8;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
    }
    if (starts_with_word(p, end, "i1") || starts_with_word(p, end, "i8")) sz = 1;
    else if (starts_with_word(p, end, "i16")) sz = 2;
    else if (starts_with_word(p, end, "i32") || starts_with_word(p, end, "float")) sz = 4;
    else if (starts_with_word(p, end, "i64") || starts_with_word(p, end, "double") || starts_with_word(p, end, "ptr")) sz = 8;
    else sz = 8;
    /* ", ptr " を探す */
    q = p;
    while (q + 6 <= end) {
        if (memcmp(q, ", ptr ", 6) == 0) break;
        q++;
    }
    if (q + 6 > end) return 0;
    q += 6;
    while (q < end && (*q == ' ' || *q == '\t')) q++;
    if (q >= end) return 0;
    /* %reg / @global に加え、inttoptr (...) / getelementptr (...) 等の定数式宛先（SFR 直書き）も捕捉する */
    {
        const char *ds = q;
        int paren = 0;
        size_t n;
        if (*q == '%' || *q == '@') {
            while (q < end && *q != ',' && *q != ' ' && *q != '\t' && *q != '\r' && *q != '\n') q++;
        } else if (starts_with_word(q, end, "inttoptr") || starts_with_word(q, end, "getelementptr") ||
                   starts_with_word(q, end, "bitcast") || starts_with_word(q, end, "addrspacecast")) {
            while (q < end) {
                if (*q == '(') paren++;
                else if (*q == ')') {
                    paren--;
                    if (paren <= 0) { q++; break; }
                } else if (paren == 0 && (*q == ',' || *q == '\r' || *q == '\n')) break;
                q++;
            }
            if (paren != 0) return 0;
        } else {
            return 0;
        }
        n = (size_t)(q - ds);
        if (n < 2 || n >= dst_cap) return 0;
        memcpy(dst_out, ds, n);
        dst_out[n] = 0;
    }
    *size_out = sz;
    return 1;
}

typedef struct {
    char reg[64];
    uint32_t size;
} alloca_rec;

/* %reg = alloca <scalar_type> ... を解析してレジスタ名とサイズ(1..8)を返す */
static int parse_alloca_inst(const char *p, const char *le, char *reg_out, size_t reg_cap, uint32_t *size_out)
{
    const char *q = p, *eq, *op, *ts, *te;
    size_t n;
    uint32_t sz = 0;
    while (q < le && (*q == ' ' || *q == '\t')) q++;
    if (q >= le || *q != '%') return 0;
    eq = memchr(q, '=', (size_t)(le - q));
    if (!eq) return 0;
    te = eq;
    while (te > q && (te[-1] == ' ' || te[-1] == '\t')) te--;
    n = (size_t)(te - q);
    if (n < 2 || n >= reg_cap) return 0;
    op = eq + 1;
    while (op < le && (*op == ' ' || *op == '\t')) op++;
    if (!starts_with_word(op, le, "alloca")) return 0;
    ts = op + 6;
    while (ts < le && (*ts == ' ' || *ts == '\t')) ts++;
    te = ts;
    while (te < le && *te != ',' && *te != ' ' && *te != '\t') te++;
    if (te == ts) return 0;
    /* 配列 alloca ([N x ...]) や構造体 (%struct...)、動的要素数付き VLA (alloca i32, i64 %n) は対象外、スカラーのみ */
    {
        size_t tn = (size_t)(te - ts);
        const char *rest = te;
        if (tn == 2 && !memcmp(ts, "i8", 2)) sz = 1;
        else if (tn == 3 && !memcmp(ts, "i16", 3)) sz = 2;
        else if (tn == 3 && !memcmp(ts, "i32", 3)) sz = 4;
        else if (tn == 3 && !memcmp(ts, "i64", 3)) sz = 8;
        else if (tn == 5 && !memcmp(ts, "float", 5)) sz = 4;
        else if (tn == 6 && !memcmp(ts, "double", 6)) sz = 8;
        else if (tn == 3 && !memcmp(ts, "ptr", 3)) sz = 8;
        else return 0;
        while (rest < le && (*rest == ' ' || *rest == '\t')) rest++;
        if (rest < le && *rest == ',') {
            rest++;
            while (rest < le && (*rest == ' ' || *rest == '\t')) rest++;
            if (rest < le && *rest != '!' &&
                !starts_with_word(rest, le, "align") &&
                !starts_with_word(rest, le, "addrspace")) {
                return 0;
            }
        }
    }
    memcpy(reg_out, q, n);
    reg_out[n] = 0;
    *size_out = sz;
    return 1;
}

static const char *split_ir_arg(const char *p, const char *end, const char **arg_s, const char **arg_e);

/* call void @llvm.dbg.declare(metadata ptr %x, metadata !ID, ...) または #dbg_declare(ptr %x, !ID, ...) */
static int parse_dbg_declare(const char *p, const char *le, char *reg_out, size_t reg_cap, int *md_id_out)
{
    const char *hit = strstr(p, "dbg.declare(");
    const char *a1s, *a1e, *a2s, *a2e, *q;
    size_t n;
    if (!hit || hit >= le) hit = strstr(p, "#dbg_declare(");
    if (!hit || hit >= le) return 0;
    hit = memchr(hit, '(', (size_t)(le - hit));
    if (!hit) return 0;
    q = split_ir_arg(hit + 1, le, &a1s, &a1e);
    split_ir_arg(q, le, &a2s, &a2e);
    /* 第 1 引数から %reg を取り出す */
    q = memchr(a1s, '%', (size_t)(a1e - a1s));
    if (!q) return 0;
    {
        const char *re = q + 1;
        while (re < a1e && *re != ' ' && *re != '\t' && *re != ',' && *re != ')') re++;
        n = (size_t)(re - q);
        if (n < 2 || n >= reg_cap) return 0;
        memcpy(reg_out, q, n);
        reg_out[n] = 0;
    }
    /* 第 2 引数から !ID を取り出す */
    q = memchr(a2s, '!', (size_t)(a2e - a2s));
    if (!q || q + 1 >= a2e || !isdigit((unsigned char)q[1])) return 0;
    *md_id_out = (int)strtoul(q + 1, NULL, 10);
    return 1;
}

static uint32_t resolve_type_flags(const md_tab *t, int type_md)
{
    int cur = type_md, guard = 0;
    while (cur >= 0 && (size_t)cur < t->cap && guard++ < 16) {
        const md_node *nd = &t->a[cur];
        if (nd->kind != MD_TYPE) break;
        if (nd->line) return nd->line;
        cur = nd->parent_md;
    }
    return 0;
}

/* カンマで区切られた引数 1 つを括弧ネストを考慮して切り出す */
static const char *split_ir_arg(const char *p, const char *end, const char **arg_s, const char **arg_e)
{
    int depth = 0;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    *arg_s = p;
    while (p < end) {
        if (*p == '(' || *p == '[' || *p == '{') depth++;
        else if (*p == ')' || *p == ']' || *p == '}') {
            if (depth == 0) break;
            depth--;
        } else if (*p == ',' && depth == 0) break;
        p++;
    }
    *arg_e = p;
    while (*arg_e > *arg_s && ((*arg_e)[-1] == ' ' || (*arg_e)[-1] == '\t')) (*arg_e)--;
    return (p < end && *p == ',') ? p + 1 : p;
}

/* call void @llvm.memcpy.* / @llvm.memmove.* / @llvm.memset.* から dst と len を抽出 */
static int parse_mem_intrinsic(const char *op, const char *le,
                               char *dst_out, size_t dst_cap,
                               char *len_out, size_t len_cap,
                               int *len_is_i64)
{
    const char *p = op, *paren, *a1s, *a1e, *a2s, *a2e, *a3s, *a3e, *q;
    size_t n;
    if (!contains_sub(op, le, "@llvm.memcpy.") &&
        !contains_sub(op, le, "@llvm.memmove.") &&
        !contains_sub(op, le, "@llvm.memset.")) return 0;
    while (p < le && *p != '@') p++;
    if (p >= le) return 0;
    paren = p;
    while (paren < le && *paren != '(') paren++;
    if (paren >= le) return 0;
    p = split_ir_arg(paren + 1, le, &a1s, &a1e);
    p = split_ir_arg(p, le, &a2s, &a2e);
    (void)a2s; (void)a2e;
    p = split_ir_arg(p, le, &a3s, &a3e);
    if (a1e - a1s < 4 || memcmp(a1s, "ptr", 3) != 0) return 0;
    q = a1e;
    {
        int depth = 0;
        while (q > a1s) {
            char c = q[-1];
            if (c == ')' || c == ']' || c == '}') depth++;
            else if (c == '(' || c == '[' || c == '{') depth--;
            else if ((c == ' ' || c == '\t') && depth == 0) break;
            q--;
        }
        if (q > a1s && *q == '(') {
            const char *k = q;
            while (k > a1s && (k[-1] == ' ' || k[-1] == '\t')) k--;
            while (k > a1s && k[-1] != ' ' && k[-1] != '\t') k--;
            q = k;
        }
    }
    n = (size_t)(a1e - q);
    if (!n || n >= dst_cap) return 0;
    memcpy(dst_out, q, n);
    dst_out[n] = 0;
    *len_is_i64 = 0;
    if (a3e - a3s > 4 && memcmp(a3s, "i64 ", 4) == 0) { *len_is_i64 = 1; q = a3s + 4; }
    else if (a3e - a3s > 4 && memcmp(a3s, "i32 ", 4) == 0) { q = a3s + 4; }
    else return 0;
    while (q < a3e && (*q == ' ' || *q == '\t')) q++;
    while (q < a3e && *q != '%' && !(*q >= '0' && *q <= '9') && *q != '-') {
        while (q < a3e && *q != ' ' && *q != '\t') q++;
        while (q < a3e && (*q == ' ' || *q == '\t')) q++;
    }
    n = (size_t)(a3e - q);
    if (!n || n >= len_cap) return 0;
    memcpy(len_out, q, n);
    len_out[n] = 0;
    return 1;
}

int native_trace_instrument(const char *text, size_t len, uint32_t unit_tag,
                            sim_buf *out, native_trace_map *map)
{
    md_tab md;
    const char *p = text, *end = text + len;
    int in_func = 0, in_entry = 0, entered = 0;
    int last_lid = -1;
    int any_inserted = 0;
    unsigned int mlen_seq = 0, lv_seq = 0;
    alloca_rec allocas[128];
    int nallocas = 0;
    sim_buf lv_globals;
    sim_buf_init(&lv_globals);

    memset(&md, 0, sizeof md);
    parse_metadata(text, len, &md);

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        const char *ltrim = p;
        while (ltrim < le && (*ltrim == ' ' || *ltrim == '\t')) ltrim++;

        if (!in_func) {
            if (starts_with_word(p, le, "define") && contains_sub(p, le, "{")) {
                in_func = 1;
                in_entry = 1;
                entered = 0;
                last_lid = -1;
                nallocas = 0;
            }
            sim_buf_add(out, p, (size_t)(le - p));
            if (nl) sim_buf_addc(out, '\n');
            p = nl ? nl + 1 : end;
            continue;
        }

        /* 関数終端 */
        if (p < le && *p == '}') {
            in_func = 0;
            in_entry = 0;
            sim_buf_add(out, p, (size_t)(le - p));
            if (nl) sim_buf_addc(out, '\n');
            p = nl ? nl + 1 : end;
            continue;
        }

        /* 基本ブロックのラベル行（行頭が空白でなく、コメントでもない） */
        if (p < le && *p != ' ' && *p != '\t' && *p != ';' && *p != '\r') {
            in_entry = 0;
            last_lid = -1;
            sim_buf_add(out, p, (size_t)(le - p));
            if (nl) sim_buf_addc(out, '\n');
            p = nl ? nl + 1 : end;
            continue;
        }

        /* 空行・コメント行 */
        if (ltrim == le || *ltrim == ';' || *ltrim == '\r') {
            sim_buf_add(out, p, (size_t)(le - p));
            if (nl) sim_buf_addc(out, '\n');
            p = nl ? nl + 1 : end;
            continue;
        }

        {
            const char *op = opcode_pos(p, le);
            int is_phi = starts_with_word(op, le, "phi") ||
                         starts_with_word(op, le, "landingpad") ||
                         starts_with_word(op, le, "catchpad") ||
                         starts_with_word(op, le, "cleanuppad");
            int is_alloca = starts_with_word(op, le, "alloca");
            int is_ret = starts_with_word(op, le, "ret");
            int is_dbg_intrin = contains_sub(op, le, "@llvm.dbg.") || contains_sub(op, le, "@llvm.lifetime.") ||
                                ((size_t)(le - ltrim) >= 5 && memcmp(ltrim, "#dbg_", 5) == 0);
            int cur_lid = last_lid;
            uint32_t st_sz = 0;
            char st_dst[256], m_len[128], m_len32[128];
            int is_store = 0, is_memintrin = 0, m_is64 = 0;
            char lv_reg[64];
            int lv_md = -1;
            int has_lv_decl = 0;

            if (is_alloca && nallocas < 128) {
                char ar[64];
                uint32_t asz = 0;
                if (parse_alloca_inst(p, le, ar, sizeof ar, &asz)) {
                    snprintf(allocas[nallocas].reg, sizeof allocas[nallocas].reg, "%s", ar);
                    allocas[nallocas].size = asz;
                    nallocas++;
                }
            }
            if (is_dbg_intrin && parse_dbg_declare(p, le, lv_reg, sizeof lv_reg, &lv_md)) {
                has_lv_decl = 1;
            }

            /* entry ブロック先頭の alloca 群が終わった直後に enter を差し込む */
            if (!entered && !is_phi && !(in_entry && is_alloca)) {
                sim_buf_adds(out, "  call void @__sim_trace_enter()\n");
                entered = 1;
                any_inserted = 1;
            }

            /* 実行命令の行先頭に trace_line を差し込む */
            if (!is_phi && !(in_entry && is_alloca) && !is_dbg_intrin) {
                int dbg_id = extract_inst_dbg(p, le);
                const char *fpath = NULL, *fname = NULL;
                uint32_t ln = 0;
                if (dbg_id >= 0 && resolve_loc(&md, dbg_id, &fpath, &ln, &fname)) {
                    int lid = map_intern(map, fpath, ln, fname);
                    cur_lid = lid;
                    if (lid != last_lid) {
                        sim_buf_printf(out, "  call void @__sim_trace_line(i32 %u, i32 %d)\n",
                                       (unsigned)unit_tag, lid);
                        last_lid = lid;
                        any_inserted = 1;
                    }
                }
                if (entered && parse_store_inst(op, le, &st_sz, st_dst, sizeof st_dst)) {
                    is_store = 1;
                    sim_buf_printf(out, "  call void @__sim_trace_store_pre(ptr %s, i32 %u, i32 %u, i32 %d)\n",
                                   st_dst, st_sz, (unsigned)unit_tag, cur_lid);
                    any_inserted = 1;
                } else if (entered && parse_mem_intrinsic(op, le, st_dst, sizeof st_dst, m_len, sizeof m_len, &m_is64)) {
                    is_memintrin = 1;
                    if (m_is64 && m_len[0] == '%') {
                        snprintf(m_len32, sizeof m_len32, "%%__sim_mlen.%u", ++mlen_seq);
                        sim_buf_printf(out, "  %s = trunc i64 %s to i32\n", m_len32, m_len);
                    } else {
                        snprintf(m_len32, sizeof m_len32, "%s", m_len);
                    }
                    sim_buf_printf(out, "  call void @__sim_trace_store_pre(ptr %s, i32 %s, i32 %u, i32 %d)\n",
                                   st_dst, m_len32, (unsigned)unit_tag, cur_lid);
                    any_inserted = 1;
                }
            }

            /* ret の直前に leave を差し込む */
            if (is_ret && entered) {
                sim_buf_adds(out, "  call void @__sim_trace_leave()\n");
                any_inserted = 1;
            }

            sim_buf_add(out, p, (size_t)(le - p));
            if (nl) sim_buf_addc(out, '\n');
            if (is_store) {
                sim_buf_printf(out, "  call void @__sim_trace_store_post(ptr %s, i32 %u, i32 %u, i32 %d)\n",
                               st_dst, st_sz, (unsigned)unit_tag, cur_lid);
            } else if (is_memintrin) {
                sim_buf_printf(out, "  call void @__sim_trace_store_post(ptr %s, i32 %s, i32 %u, i32 %d)\n",
                               st_dst, m_len32, (unsigned)unit_tag, cur_lid);
            }
            if (has_lv_decl && entered && lv_md >= 0 && (size_t)lv_md < md.cap &&
                md.a[lv_md].kind == MD_LOCAL_VAR && md.a[lv_md].path && md.a[lv_md].path[0]) {
                int ai;
                for (ai = 0; ai < nallocas; ai++) {
                    if (strcmp(allocas[ai].reg, lv_reg) == 0) {
                        const char *vname = md.a[lv_md].path;
                        size_t vlen = strlen(vname);
                        uint32_t tfl = resolve_type_flags(&md, md.a[lv_md].file_md);
                        uint32_t fl;
                        if (tfl & 8u) break; /* 集約型（配列・構造体・共用体）は登録対象外 */
                        fl = (md.a[lv_md].line ? 1u : 0u) | tfl;
                        uint32_t smin = 0, smax = 0;
                        int sc_id = md.a[lv_md].parent_md;
                        /* !DILexicalBlock (func == NULL) 内の変数はそのブロックの行範囲を付与する */
                        if (sc_id >= 0 && (size_t)sc_id < md.cap && md.a[sc_id].kind == MD_SCOPE &&
                            (!md.a[sc_id].func || !md.a[sc_id].func[0]) && md.a[sc_id].min_line > 0) {
                            smin = md.a[sc_id].min_line;
                            smax = md.a[sc_id].max_line;
                        }
                        unsigned int id = ++lv_seq;
                        sim_buf_printf(&lv_globals,
                                       "@.sim_lv.%u = private unnamed_addr constant [%zu x i8] c\"%s\\00\"\n",
                                       id, vlen + 1, vname);
                        sim_buf_printf(out,
                                       "  call void @__sim_trace_local(ptr %s, i32 %u, i32 %u, ptr @.sim_lv.%u, i32 %u, i32 %u)\n",
                                       lv_reg, allocas[ai].size, fl, id, smin, smax);
                        any_inserted = 1;
                        break;
                    }
                }
            }
            p = nl ? nl + 1 : end;
            continue;
        }
    }

    if (any_inserted) {
        if (lv_globals.len) {
            sim_buf_addc(out, '\n');
            sim_buf_add(out, lv_globals.p, lv_globals.len);
        }
        sim_buf_adds(out, "\ndeclare void @__sim_trace_enter()\n"
                          "declare void @__sim_trace_leave()\n"
                          "declare void @__sim_trace_line(i32, i32)\n"
                          "declare void @__sim_trace_local(ptr, i32, i32, ptr, i32, i32)\n"
                          "declare void @__sim_trace_store_pre(ptr, i32, i32, i32)\n"
                          "declare void @__sim_trace_store_post(ptr, i32, i32, i32)\n");
    }

    sim_buf_free(&lv_globals);
    md_free(&md);
    return 0;
}

int native_trace_map_write(const native_trace_map *m, const char *path)
{
    sim_buf b;
    size_t i;
    int rc;
    sim_buf_init(&b);
    sim_buf_printf(&b, "%u %zu\n", (unsigned)m->unit_tag, m->nsites);
    for (i = 0; i < m->nsites; i++) {
        sim_buf_printf(&b, "%d\t%u\t%s\t%s\n", m->sites[i].local_id, m->sites[i].line,
                       m->sites[i].func ? m->sites[i].func : "",
                       m->sites[i].file ? m->sites[i].file : "");
    }
    rc = sim_write_file(path, sim_buf_cstr(&b), b.len);
    sim_buf_free(&b);
    return rc;
}

int native_trace_map_read(native_trace_map *m, const char *path)
{
    size_t len = 0;
    char *text = sim_read_file(path, &len);
    const char *p, *end;
    unsigned tag = 0;
    size_t count = 0;
    if (!text) return -1;
    p = text;
    end = text + len;
    if (sscanf(p, "%u %zu", &tag, &count) != 2) { free(text); return -1; }
    native_trace_map_init(m, (uint32_t)tag);
    {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        p = nl ? nl + 1 : end;
    }
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        const char *t1, *t2, *t3;
        if (le > p && le[-1] == '\r') le--;
        t1 = memchr(p, '\t', (size_t)(le - p));
        t2 = t1 ? memchr(t1 + 1, '\t', (size_t)(le - (t1 + 1))) : NULL;
        t3 = t2 ? memchr(t2 + 1, '\t', (size_t)(le - (t2 + 1))) : NULL;
        if (t1 && t2 && t3) {
            int lid = (int)strtol(p, NULL, 10);
            uint32_t ln = (uint32_t)strtoul(t1 + 1, NULL, 10);
            char *fn = sim_xstrndup(t2 + 1, (size_t)(t3 - (t2 + 1)));
            char *fl = sim_xstrndup(t3 + 1, (size_t)(le - (t3 + 1)));
            if (m->nsites == m->cap) {
                m->cap = m->cap ? m->cap * 2 : 64;
                m->sites = sim_xrealloc(m->sites, m->cap * sizeof *m->sites);
            }
            m->sites[m->nsites].local_id = lid;
            m->sites[m->nsites].line = ln;
            m->sites[m->nsites].func = fn;
            m->sites[m->nsites].file = fl;
            m->nsites++;
        }
        p = nl ? nl + 1 : end;
    }
    free(text);
    return 0;
}
