/*
 * sim_native_rt.c - PC 用 DLL の方式（exec = native）で、製品のソースと一緒に DLL に入れる部品
 *
 * DLL は C ライブラリなしで作る（LLVM の配布物の clang と lld-link だけで作れるように）。コンパイラは
 * 構造体の代入や配列の初期化を memcpy / memset の呼び出しにすることがあるので、ここで用意する。
 * このファイルには sim_native_pre.h を差し込まない（int は本当の int）。
 */
typedef unsigned long long sim_size;

/* 浮動小数を使うオブジェクトが参照する印（MSVC の決まり） */
int _fltused = 0;

/* 変数書き換え元の逆引き用（監視が 0 個の間は __sim_ww_active == 0 で即座に戻る） */
volatile int __sim_ww_active = 0;
void (*__sim_host_write_pre)(const void *dst, unsigned int size, unsigned int unit_tag, int local_id) = 0;
void (*__sim_host_write_post)(const void *dst, unsigned int size, unsigned int unit_tag, int local_id) = 0;

void __sim_trace_store_pre(const void *dst, unsigned int size, unsigned int unit_tag, int local_id)
{
    if (__sim_ww_active && __sim_host_write_pre)
        __sim_host_write_pre(dst, size, unit_tag, local_id);
}

void __sim_trace_store_post(const void *dst, unsigned int size, unsigned int unit_tag, int local_id)
{
    if (__sim_ww_active && __sim_host_write_post)
        __sim_host_write_post(dst, size, unit_tag, local_id);
}

void *memcpy(void *dst, const void *src, sim_size n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    sim_size k = n;
    if (__sim_ww_active && __sim_host_write_pre) __sim_host_write_pre(dst, (unsigned int)n, 0, -1);
    while (k--) *d++ = *s++;
    if (__sim_ww_active && __sim_host_write_post) __sim_host_write_post(dst, (unsigned int)n, 0, -1);
    return dst;
}

void *memmove(void *dst, const void *src, sim_size n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    sim_size k = n;
    if (__sim_ww_active && __sim_host_write_pre) __sim_host_write_pre(dst, (unsigned int)n, 0, -1);
    if (d < s) {
        while (k--) *d++ = *s++;
    } else {
        d += k;
        s += k;
        while (k--) *--d = *--s;
    }
    if (__sim_ww_active && __sim_host_write_post) __sim_host_write_post(dst, (unsigned int)n, 0, -1);
    return dst;
}

void *memset(void *dst, int c, sim_size n)
{
    unsigned char *d = dst;
    sim_size k = n;
    if (__sim_ww_active && __sim_host_write_pre) __sim_host_write_pre(dst, (unsigned int)n, 0, -1);
    while (k--) *d++ = (unsigned char)c;
    if (__sim_ww_active && __sim_host_write_post) __sim_host_write_post(dst, (unsigned int)n, 0, -1);
    return dst;
}

int memcmp(const void *a, const void *b, sim_size n)
{
    const unsigned char *x = a, *y = b;
    for (; n; n--, x++, y++)
        if (*x != *y) return *x < *y ? -1 : 1;
    return 0;
}

/* 整数からポインタへの変換で、値が実行時に決まるもの（native_near.c が呼び出しを差し込む）。
 * 1〜0xFFFF は RL78 の near の番地なので 0xF0000 を補う。0（NULL）と 0x10000 以上はそのまま */
unsigned long long __sim_near(unsigned long long v)
{
    return (v - 1ULL < 0xFFFFULL) ? v + 0xF0000ULL : v;
}

/* マイコンの番地の範囲をクリアする（製品のアセンブラの「RAM の範囲をクリアする」関数の代わりから呼ぶ）。
 * 中身は sim.exe の側にある。sim は DLL を読み込んだあと、__sim_host_clear に自分の関数の番地を入れる
 * （空のままなら何もしない）。sim.exe の側は native_layout のロードモジュールで番地と変数を対応づけ、
 * 範囲にある C の変数と、0xF0000〜0xFFFFF の確保したメモリを 0 にする。
 * 1〜0xFFFF は near の番地として 0xF0000 を補う（native_near = off で 16 ビットの番地が届いたときのため） */
void (*__sim_host_clear)(unsigned long long first, unsigned long long end, int inclusive) = 0;

static unsigned long long sim_near_addr(unsigned long long v)
{
    return (v - 1ULL < 0xFFFFULL) ? v + 0xF0000ULL : v;
}

/* [first, end) をクリアする（end は含まない） */
void sim_native_clear_range(unsigned long long first, unsigned long long end)
{
    if (__sim_host_clear) __sim_host_clear(sim_near_addr(first), sim_near_addr(end), 0);
}

/* [first, last] をクリアする（last の番地の 1 バイトまで） */
void sim_native_clear_range_incl(unsigned long long first, unsigned long long last)
{
    if (__sim_host_clear) __sim_host_clear(sim_near_addr(first), sim_near_addr(last), 1);
}

/* リアルタイムソースコードトレース・行ブレークポイント（native_trace.c が呼び出しを差し込む）。
 * __sim_trace_active が 0 の間は 1 回のロードと分岐だけで即座に戻る。 */
volatile int __sim_trace_active = 0;
void (*__sim_host_trace_line)(unsigned int unit_tag, int local_id, int depth) = 0;
void (*__sim_host_enter)(int depth) = 0;
void (*__sim_host_leave)(int depth) = 0;
void (*__sim_host_local)(const void *addr, unsigned int size, unsigned int flags, const char *name,
                         unsigned int min_line, unsigned int max_line, int depth) = 0;
static int __sim_trace_depth = 0;

void __sim_trace_enter(void)
{
    __sim_trace_depth++;
    if ((__sim_ww_active || __sim_trace_active) && __sim_host_enter) __sim_host_enter(__sim_trace_depth);
}

void __sim_trace_leave(void)
{
    if ((__sim_ww_active || __sim_trace_active) && __sim_host_leave) __sim_host_leave(__sim_trace_depth);
    if (__sim_trace_depth > 0) __sim_trace_depth--;
}

void __sim_trace_local(const void *addr, unsigned int size, unsigned int flags, const char *name,
                       unsigned int min_line, unsigned int max_line)
{
    if (__sim_trace_active && __sim_host_local)
        __sim_host_local(addr, size, flags, name, min_line, max_line, __sim_trace_depth);
}

void __sim_trace_line(unsigned int unit_tag, int local_id)
{
    if (__sim_trace_active && __sim_host_trace_line)
        __sim_host_trace_line(unit_tag, local_id, __sim_trace_depth);
}
