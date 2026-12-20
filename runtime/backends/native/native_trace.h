/* native_trace.h - LLVM IR にソース行トレース・ブレークポイント用の呼び出しを差し込む */
#ifndef NATIVE_TRACE_H
#define NATIVE_TRACE_H

#include "sim_util.h"
#include <stdint.h>

typedef struct {
    int local_id;
    uint32_t line;
    char *file;    /* 解決可能なパス（directory + filename または filename） */
    char *func;    /* 関数名 */
} native_trace_site;

typedef struct {
    uint32_t unit_tag;
    native_trace_site *sites;
    size_t nsites, cap;
} native_trace_map;

void native_trace_map_init(native_trace_map *m, uint32_t unit_tag);
void native_trace_map_free(native_trace_map *m);

/* text は clang が出す -g 付き LLVM IR。out に計装済み IR を追記し、map に計装箇所の一覧を記録する。
 * 成功 0、失敗 -1。 */
int native_trace_instrument(const char *text, size_t len, uint32_t unit_tag,
                            sim_buf *out, native_trace_map *map);

/* サイドカー .tmap ファイルへの書き出し / 読み込み */
int native_trace_map_write(const native_trace_map *m, const char *path);
int native_trace_map_read(native_trace_map *m, const char *path);

#endif
