/* check_lmf_trace.c - LMF 行番号表の読み込みとリアルタイムトレース API の単体テスト */
#include "sim_backend.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

typedef struct {
    int count;
    uint32_t lines[16];
    char reasons[16][32];
    int actions[16];
} dbg_rec_t;

static int test_dbg_cb(void *ctx, const sim_dbg_state *st)
{
    dbg_rec_t *r = ctx;
    int idx = r->count;
    if (idx < 16) {
        r->lines[idx] = st->line;
        snprintf(r->reasons[idx], sizeof r->reasons[idx], "%s", st->reason ? st->reason : "");
    }
    r->count++;
    return idx < 16 ? r->actions[idx] : SIM_DBG_RUN;
}

typedef struct {
    sim_backend *b;
    int got_a, got_l8, got_l16, got_l32, got_r;
    uint64_t val_a, val_l8, val_l16, val_l32, val_r;
    int step_pause;
    int seen_all_set;
    int bad_after_set;
    size_t last_n;
    int stop_count;
} locals_rec_t;

static int test_locals_cb(void *ctx, const sim_dbg_state *st)
{
    locals_rec_t *lr = ctx;
    if (lr->b && lr->b->read_locals && st->func && strcmp(st->func, "f_locals") == 0) {
        sim_local_val locs[32];
        size_t n = lr->b->read_locals(lr->b, locs, 32), i;
        int cur_a = 0, cur_l8 = 0, cur_l16 = 0, cur_l32 = 0;
        uint64_t va = 0, v8 = 0, v16 = 0, v32 = 0;
        lr->stop_count++;
        lr->last_n = n;
        for (i = 0; i < n; i++) {
            if (strcmp(locs[i].name, "a") == 0) { lr->got_a = 1; lr->val_a = locs[i].raw; cur_a = 1; va = locs[i].raw; }
            else if (strcmp(locs[i].name, "l8") == 0) { lr->got_l8 = 1; lr->val_l8 = locs[i].raw; cur_l8 = 1; v8 = locs[i].raw; }
            else if (strcmp(locs[i].name, "l16") == 0) { lr->got_l16 = 1; lr->val_l16 = locs[i].raw; cur_l16 = 1; v16 = locs[i].raw; }
            else if (strcmp(locs[i].name, "l32") == 0) { lr->got_l32 = 1; lr->val_l32 = locs[i].raw; cur_l32 = 1; v32 = locs[i].raw; }
            else if (strcmp(locs[i].name, "r") == 0) { lr->got_r = 1; lr->val_r = locs[i].raw; }
        }
        if (cur_a && cur_l8 && cur_l16 && cur_l32 && va == 100 && v8 == 1 && v16 == 2 && v32 == 3) {
            lr->seen_all_set = 1;
        } else if (lr->seen_all_set && n > 0) {
            lr->bad_after_set = 1;
        }
    }
    return lr->step_pause ? SIM_DBG_PAUSE : SIM_DBG_RUN;
}

int main(int argc, char **argv)
{
    const char *lmf = argc > 1 ? argv[1] : "tests/ca78k0r_probe/DefaultBuild/ca78k0r_probe.lmf";
    sim_open_opts opts;
    char err[512];
    sim_backend *b;
    const sim_func *fn = NULL;
    size_t i, nfiles, nhits, nevs;
    sim_trace_cfg cfg;
    sim_trace_hit hits[256];
    sim_trace_event evs[256];
    uint64_t ret = 0;

    memset(&opts, 0, sizeof opts);
    opts.abs_path = lmf;
    opts.quiet_xlate = 1;
    b = sim_backend_open(&opts, err, sizeof err);
    check(b != NULL, "sim_backend_open LMF");
    if (!b) { fprintf(stderr, "open error: %s\n", err); return 1; }

    check(b->src_file_count != NULL && b->src_file_at != NULL, "src_file API present");
    check(b->trace_configure != NULL && b->trace_begin_cycle != NULL &&
          b->trace_read_hits != NULL && b->trace_read_events != NULL && b->trace_clear != NULL,
          "trace API present");

    nfiles = b->src_file_count(b);
    check(nfiles >= 1, "at least 1 source file parsed from LMF");
    if (nfiles >= 1) {
        const sim_src_file *sf = b->src_file_at(b, 0);
        check(sf != NULL && sf->name != NULL && sf->name[0] != '\0', "source file 0 has name");
    }

    for (i = 0; i < b->func_count(b); i++) {
        const sim_func *f = b->func_at(b, i);
        if (f && f->name && strcmp(f->name, "f_void") == 0) { fn = f; break; }
    }
    check(fn != NULL, "found f_void in LMF");
    if (!fn) { b->close(b); return 1; }

    /* トレース OFF のときは記録されない */
    memset(&cfg, 0, sizeof cfg);
    cfg.enabled = 0;
    check(b->trace_configure(b, &cfg) == 0, "trace_configure off");
    b->trace_begin_cycle(b, 1);
    check(b->call(b, fn, NULL, 0, &ret, err, sizeof err) == 0, "call f_void with trace off");
    check(b->trace_read_hits(b, hits, 256, 0) == 0, "no hits when trace off");
    check(b->trace_read_events(b, 0, evs, 256) == 0, "no events when trace off");

    /* トレース ON で通過行と時系列イベントが記録される */
    cfg.enabled = 1;
    cfg.func_filter = "";
    cfg.max_events = 256;
    check(b->trace_configure(b, &cfg) == 0, "trace_configure on");
    b->trace_begin_cycle(b, 2);
    check(b->call(b, fn, NULL, 0, &ret, err, sizeof err) == 0, "call f_void with trace on");
    nhits = b->trace_read_hits(b, hits, 256, 1);
    nevs = b->trace_read_events(b, 0, evs, 256);
    check(nhits >= 1, "recorded >= 1 line hit in last cycle");
    check(nevs >= 1, "recorded >= 1 trace event");
    if (nevs >= 1) {
        check(evs[0].cycle == 2, "event cycle matches trace_begin_cycle");
        check(evs[0].line > 0, "event line > 0");
        check(evs[0].func && strcmp(evs[0].func, "f_void") == 0, "event func is f_void");
    }

    /* 関数フィルタで一致しない関数はイベントに記録されない */
    b->trace_clear(b);
    check(b->trace_read_hits(b, hits, 256, 0) == 0, "hits cleared");
    check(b->trace_read_events(b, 0, evs, 256) == 0, "events cleared");
    cfg.func_filter = "no_such_function";
    check(b->trace_configure(b, &cfg) == 0, "trace_configure with non-matching filter");
    b->trace_begin_cycle(b, 3);
    check(b->call(b, fn, NULL, 0, &ret, err, sizeof err) == 0, "call f_void with non-matching filter");
    check(b->trace_read_hits(b, hits, 256, 1) >= 1, "hits still recorded regardless of log filter");
    check(b->trace_read_events(b, 0, evs, 256) == 0, "events filtered out by funcFilter");

    /* フェーズ 2: 行ブレークポイント + Step Into + Continue + Abort */
    check(b->bp_set != NULL && b->bp_remove != NULL && b->bp_list != NULL &&
          b->dbg_set_pause_cb != NULL && b->dbg_request_pause != NULL,
          "debug API present");
    if (nhits >= 1) {
        dbg_rec_t rec;
        sim_bp_loc bps[16];
        uint32_t first_line = hits[0].line;
        int first_file = hits[0].file_id;
        check(b->bp_set(b, first_file, first_line) == 0, "bp_set on executable line");
        check(b->bp_set(b, first_file, 999999) != 0, "bp_set rejects non-executable line");
        check(b->bp_list(b, bps, 16) == 1, "bp_list returns 1 breakpoint");

        memset(&rec, 0, sizeof rec);
        rec.actions[0] = SIM_DBG_STEP_INTO;
        rec.actions[1] = SIM_DBG_RUN;
        b->dbg_set_pause_cb(b, test_dbg_cb, &rec);
        cfg.enabled = 0;
        b->trace_configure(b, &cfg);
        check(b->call(b, fn, NULL, 0, &ret, err, sizeof err) == 0, "call f_void with breakpoint + step_into");
        check(rec.count >= 2, "paused at breakpoint and then stepped to next line");
        check(rec.lines[0] == first_line && strcmp(rec.reasons[0], "breakpoint") == 0, "first pause is breakpoint");
        if (rec.count >= 2) {
            check(rec.lines[1] != first_line && strcmp(rec.reasons[1], "step") == 0, "second pause is step");
        }

        /* Abort テスト */
        memset(&rec, 0, sizeof rec);
        rec.actions[0] = SIM_DBG_ABORT;
        check(b->call(b, fn, NULL, 0, &ret, err, sizeof err) != 0, "call returns error on SIM_DBG_ABORT");
        check(rec.count == 1, "aborted immediately after first pause");

        check(b->bp_remove(b, first_file, first_line) == 0, "bp_remove succeeds");
        check(b->bp_list(b, bps, 16) == 0, "bp_list empty after remove");
    }

    /* Step B: 変数書き換え元の逆引き（g_bss_uc を監視して f_void 呼び出し） */
    check(b->write_watch_add != NULL && b->write_watch_read != NULL, "write_watch API present");
    {
        const sim_var *gv = NULL;
        sim_write_event wevs[16];
        size_t nw;
        for (i = 0; i < b->var_count(b); i++) {
            const sim_var *v = b->var_at(b, i);
            if (v && v->name && strcmp(v->name, "g_bss_uc") == 0) { gv = v; break; }
        }
        check(gv != NULL, "found g_bss_uc variable");
        if (gv) {
            check(b->write_watch_add(b, "g_bss_uc", gv->addr, gv->type ? gv->type->size : 1) == 0, "write_watch_add g_bss_uc");
            b->trace_begin_cycle(b, 10);
            check(b->call(b, fn, NULL, 0, &ret, err, sizeof err) == 0, "call f_void with write watch");
            nw = b->write_watch_read(b, 0, wevs, 16);
            check(nw >= 1, "write_watch recorded >= 1 write event");
            if (nw >= 1) {
                sim_call_frame frames[32];
                sim_path_step steps[256], clines[256];
                size_t nf = 0, ns = 0, nc = 0;
                check(wevs[0].new_val == wevs[0].old_val + 1, "write_watch captured old_val -> old_val+1");
                check(wevs[0].func && strcmp(wevs[0].func, "f_void") == 0, "write_watch identified writer func f_void");
                check(wevs[0].line > 0, "write_watch resolved source line");
                check(b->write_watch_detail != NULL, "write_watch_detail API present");
                if (b->write_watch_detail) {
                    check(b->write_watch_detail(b, wevs[0].seq, frames, 32, &nf, steps, 256, &ns, clines, 256, &nc) == 0,
                          "write_watch_detail succeeded");
                    check(nf >= 1 && ns >= 1 && nc >= 1, "write_watch_detail returned frames, path steps, and cycle lines");
                }
            }
            /* main -> f_void の 2 段コールスタック + 実行パス検証 */
            {
                const sim_func *fmain = NULL;
                for (i = 0; i < b->func_count(b); i++) {
                    const sim_func *f = b->func_at(b, i);
                    if (f && f->name && strcmp(f->name, "main") == 0) { fmain = f; break; }
                }
                if (fmain) {
                    sim_call_frame frames[32];
                    sim_path_step steps[256], clines[256];
                    size_t nf = 0, ns = 0, nc = 0;
                    b->write_watch_clear(b);
                    b->trace_begin_cycle(b, 11);
                    /* main は末尾に無限ループがあるため max_insns 上限で戻るが、途中の f_void 呼び出しで記録される */
                    (void)b->call(b, fmain, NULL, 0, &ret, err, sizeof err);
                    nw = b->write_watch_read(b, 0, wevs, 16);
                    check(nw >= 1, "main -> f_void triggered write watch");
                    if (nw >= 1 && b->write_watch_detail) {
                        check(b->write_watch_detail(b, wevs[0].seq, frames, 32, &nf, steps, 256, &ns, clines, 256, &nc) == 0,
                              "write_watch_detail for main->f_void");
                        check(nf >= 2, "callstack has >= 2 frames (f_void <- main)");
                        if (nf >= 2) {
                            check(frames[0].func && strcmp(frames[0].func, "f_void") == 0, "frame[0] is f_void");
                            check(frames[1].func && strcmp(frames[1].func, "main") == 0, "frame[1] is main");
                        }
                        check(ns >= 2 && nc >= 2, "path and cycleLines record caller + callee lines");
                    }
                }
            }
            check(b->write_watch_remove(b, gv->addr, gv->type ? gv->type->size : 1) == 0, "write_watch_remove g_bss_uc");
            /* 監視解除後も履歴の var_name が安全に読めること（use-after-free 防止） */
            nw = b->write_watch_read(b, 0, wevs, 16);
            check(nw >= 1 && wevs[0].var_name && strcmp(wevs[0].var_name, "g_bss_uc") == 0,
                  "write_watch history var_name remains valid after remove");
        }
        /* ES レジスタ (0xFFFFD) 監視中も通常バス書き込みが維持されること */
        {
            uint8_t wv = 3, rv = 0;
            sim_write_event es_ev[4];
            size_t nes;
            b->write_watch_clear(b);
            check(b->write_watch_add(b, "TEST_ES", 0xFFFFDu, 1) == 0, "write_watch_add TEST_ES");
            check(b->write(b, 0xFFFFDu, &wv, 1, err, sizeof err) == 0, "write TEST_ES = 3");
            check(b->read(b, 0xFFFFDu, &rv, 1, err, sizeof err) == 0 && rv == 3, "TEST_ES updated to 3 under watch");
            nes = b->write_watch_read(b, 0, es_ev, 4);
            check(nes >= 1 && es_ev[nes - 1].new_val == 3, "TEST_ES write event recorded new_val == 3");
            check(b->write_watch_remove(b, 0xFFFFDu, 1) == 0, "write_watch_remove TEST_ES");
        }
    }

    /* 自動ローカル変数 (f_locals) のブレーク停止時読み出し検証 */
    {
        const sim_func *floc = NULL;
        for (i = 0; i < b->func_count(b); i++) {
            const sim_func *f = b->func_at(b, i);
            if (f && f->name && strcmp(f->name, "f_locals") == 0) { floc = f; break; }
        }
        check(floc != NULL && b->read_locals != NULL, "f_locals and read_locals present");
        if (floc && b->read_locals) {
            locals_rec_t lr;
            int64_t args[1] = { 100 };
            memset(&lr, 0, sizeof lr);
            lr.b = b;
            b->dbg_set_pause_cb(b, test_locals_cb, &lr);
            check(b->bp_set(b, 0, 258) == 0, "bp_set probe.c:258 (f_locals return)");
            check(b->call(b, floc, args, 1, &ret, err, sizeof err) == 0, "call f_locals(100)");
            check(ret == 106, "f_locals(100) returned 106");
            check(lr.got_a && lr.val_a == 100, "local param a == 100");
            check(lr.got_l8 && lr.val_l8 == 1, "auto local l8 == 1");
            check(lr.got_l16 && lr.val_l16 == 2, "auto local l16 == 2");
            check(lr.got_l32 && lr.val_l32 == 3, "auto local l32 == 3");
            check(lr.got_r && lr.val_r == 100, "auto local r == 100");
            b->bp_remove(b, 0, 258);
            /* 命令ごとの pause 停止でもプロローグ・エピローグ破棄後の誤読がないことを確認 */
            memset(&lr, 0, sizeof lr);
            lr.b = b;
            lr.step_pause = 1;
            b->dbg_request_pause(b);
            check(b->call(b, floc, args, 1, &ret, err, sizeof err) == 0, "call f_locals(100) with per-insn pause");
            check(ret == 106, "f_locals(100) with per-insn pause returned 106");
            check(lr.stop_count >= 5, "per-insn pause stopped multiple times in f_locals");
            check(lr.seen_all_set == 1, "per-insn pause observed valid locals (a=100,l8=1,l16=2,l32=3)");
            check(lr.bad_after_set == 0, "no bogus locals returned during epilogue after SP restore");
            check(lr.last_n == 0, "read_locals returns 0 at RET after SP restore");
            b->dbg_set_pause_cb(b, NULL, NULL);
        }
    }

    b->close(b);
    if (failures) {
        fprintf(stderr, "check_lmf_trace: %d failed\n", failures);
        return 1;
    }
    printf("check_lmf_trace: all checks passed (files=%zu, hits=%zu, events=%zu)\n", nfiles, nhits, nevs);
    return 0;
}
