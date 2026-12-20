/* check_native_trace.c - native_trace_instrument() の LLVM IR 計装と .tmap 往復テスト */
#include "native_trace.h"
#include "sim_util.h"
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

int main(int argc, char **argv)
{
    const char *in_ll = argc > 1 ? argv[1] : NULL;
    const char *out_ll = argc > 2 ? argv[2] : NULL;
    const char *out_tmap = argc > 3 ? argv[3] : NULL;
    size_t len = 0;
    char *ir;
    sim_buf out;
    native_trace_map m, m2;
    size_t i;

    if (!in_ll || !out_ll || !out_tmap) {
        fprintf(stderr, "usage: check_native_trace <in.ll> <out.ll> <out.tmap>\n");
        return 2;
    }
    ir = sim_read_file(in_ll, &len);
    check(ir != NULL && len > 0, "read input .ll");
    if (!ir) return 1;

    sim_buf_init(&out);
    native_trace_map_init(&m, 0x12345u);
    check(native_trace_instrument(ir, len, 0x12345u, &out, &m) == 0, "native_trace_instrument succeeded");
    check(m.nsites >= 3, "instrumented at least 3 source lines");
    check(strstr(sim_buf_cstr(&out), "call void @__sim_trace_enter()") != NULL, "inserted __sim_trace_enter");
    check(strstr(sim_buf_cstr(&out), "call void @__sim_trace_leave()") != NULL, "inserted __sim_trace_leave");
    check(strstr(sim_buf_cstr(&out), "call void @__sim_trace_line(i32 74565,") != NULL, "inserted __sim_trace_line with unit_tag");
    check(strstr(sim_buf_cstr(&out), "declare void @__sim_trace_line(i32, i32)") != NULL, "declared __sim_trace_line");

    check(sim_write_file(out_ll, sim_buf_cstr(&out), out.len) == 0, "write instrumented .ll");
    check(native_trace_map_write(&m, out_tmap) == 0, "write .tmap");

    memset(&m2, 0, sizeof m2);
    check(native_trace_map_read(&m2, out_tmap) == 0, "read back .tmap");
    check(m2.unit_tag == m.unit_tag && m2.nsites == m.nsites, ".tmap roundtrip matches count & unit_tag");
    for (i = 0; i < m.nsites && i < m2.nsites; i++) {
        check(m.sites[i].local_id == m2.sites[i].local_id &&
              m.sites[i].line == m2.sites[i].line &&
              strcmp(m.sites[i].func, m2.sites[i].func) == 0 &&
              strcmp(m.sites[i].file, m2.sites[i].file) == 0,
              ".tmap entry roundtrip matches");
    }

    native_trace_map_free(&m);
    native_trace_map_free(&m2);
    sim_buf_free(&out);
    free(ir);

    if (failures) {
        fprintf(stderr, "check_native_trace: %d failed\n", failures);
        return 1;
    }
    printf("check_native_trace: all checks passed\n");
    return 0;
}
