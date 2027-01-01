/*
 * solve67_gui.c - Win32 GUI front-end for solve67
 *
 * Build:
 *   windres solve67_gui.rc -O coff -o solve67_gui.res
 *   gcc -O3 -march=native -mwindows solve67_gui.c solve67_gui.res -o solve67_gui.exe -lgdi32 -lcomctl32
 */
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define SOLVE67_LIBRARY
#include "solve67.c"
#include <commctrl.h>
#include <stdarg.h>
#include <wchar.h>

#ifndef IDC_STATIC
#define IDC_STATIC (-1)
#endif
#ifndef IDOK
#define IDOK 1
#endif

#define IDC_EDIT_DIGITS  101
#define IDC_EDIT_TARGET  102
#define IDC_CHK_ALLOPS   103
#define IDC_CHK_GPU      104
#define IDC_CMB_GPU      105
#define IDC_BTN_CLEAR    106
#define IDC_EDIT_OUTPUT  107
#define IDC_LBL_STATUS   108
#define IDC_CHK_CONCAT   109
#define IDC_CHK_OPT      110
#define IDC_BTN_SOLVE    IDOK

#define WM_APP_DONE (WM_APP + 17)

typedef struct {
    int digits[MAXN];
    int n;
    int64_t target;
    int track;          /* require all four operators */
    int concat;         /* allow adjacent digits to form multi-digit numbers */
    int optimize;       /* minimize parentheses, then operators (GPU full scan) */
    int use_gpu;
    int gpu_device;     /* -1 = auto, else OpenCL index */
    int used_dev;       /* resolved device index for display, -1 if none */
    int gpu_attempted;
    int gpu_skipped_n;
    int ok;
    int via_gpu;
    int via_cpu_flat;
    int via_cpu_impossible;
    char expr[512];
    double tg;
    double tc;
    double total_time;
    uint32_t scanned;
} Job;

static HINSTANCE g_inst;
static HWND g_hwnd;
static HWND g_ed_digits, g_ed_target, g_chk_gpu, g_cmb_gpu, g_chk_allops, g_chk_concat, g_chk_opt;
static HWND g_btn_solve, g_btn_clear, g_ed_out, g_lbl_status;
static HFONT g_font_ui, g_font_out;
static HBRUSH g_bg_brush;
static GpuDev g_gpus[16];
static int g_ngpu = 0;
static int g_auto_gpu = -1;
static volatile LONG g_busy = 0;
static int g_close_pending = 0;
static HANDLE g_thread = NULL;

/* ------------------------------------------------------------------------- */
/* small helpers                                                              */
/* ------------------------------------------------------------------------- */
static void wapp(wchar_t *dst, size_t cap, const wchar_t *src)
{
    size_t l = wcslen(dst);
    if (l + 1 < cap) wcsncat(dst, src, cap - l - 1);
}

static void wappf(wchar_t *dst, size_t cap, const wchar_t *fmt, ...)
{
    wchar_t tmp[512];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(tmp, 512, fmt, ap);
    tmp[511] = 0;
    va_end(ap);
    wapp(dst, cap, tmp);
}

static void ascii_to_wide(const char *src, wchar_t *dst, int dstcap)
{
    int i = 0;
    if (dstcap <= 0) return;
    while (src[i] && i < dstcap - 1) { dst[i] = (wchar_t)(unsigned char)src[i]; i++; }
    dst[i] = 0;
}

static void set_status(const wchar_t *text)
{
    if (g_lbl_status) SetWindowTextW(g_lbl_status, text);
}

static void gpu_label_wide(int idx, wchar_t *out, size_t outcap)
{
    if (idx < 0 || idx >= g_ngpu) { wcsncpy(out, L"自动选择", outcap); out[outcap - 1] = 0; return; }
    wchar_t name[256];
    ascii_to_wide(g_gpus[idx].name, name, 256);
    double gb = (double)g_gpus[idx].gmem / (1024.0 * 1024.0 * 1024.0);
    swprintf(out, outcap, L"设备 %d：%ls（%llu CU，%.1f GB）",
             idx, name, (unsigned long long)g_gpus[idx].cus, gb);
    out[outcap - 1] = 0;
}

static void update_gpu_controls(void)
{
    int checked = (SendMessageW(g_chk_gpu, BM_GETCHECK, 0, 0) == BST_CHECKED);
    if (g_busy) {
        EnableWindow(g_chk_gpu, FALSE);
        EnableWindow(g_cmb_gpu, FALSE);
    } else {
        EnableWindow(g_chk_gpu, g_ngpu > 0);
        EnableWindow(g_cmb_gpu, g_ngpu > 0 && checked);
    }
}

static void set_busy_ui(int busy)
{
    EnableWindow(g_ed_digits, !busy);
    EnableWindow(g_ed_target, !busy);
    EnableWindow(g_chk_allops, !busy);
    EnableWindow(g_chk_concat, !busy);
    EnableWindow(g_chk_opt, !busy);
    EnableWindow(g_btn_solve, !busy);
    EnableWindow(g_btn_clear, !busy);
    update_gpu_controls();
}

/* ------------------------------------------------------------------------- */
/* GPU enumeration (only for filling the combo box)                           */
/* ------------------------------------------------------------------------- */
static void enumerate_gpus_for_ui(void)
{
    g_ngpu = 0;
    g_auto_gpu = -1;
    if (!cl_load()) return;
    g_ngpu = find_gpu_devices(g_gpus, 16);
    cl_unload();
    if (g_ngpu > 0) {
        int best = 0;
        for (int i = 1; i < g_ngpu; i++)
            if (g_gpus[i].cus > g_gpus[best].cus) best = i;
        g_auto_gpu = best;
    }
}

static void fill_gpu_combo(void)
{
    SendMessageW(g_cmb_gpu, CB_RESETCONTENT, 0, 0);
    if (g_ngpu <= 0) {
        SendMessageW(g_cmb_gpu, CB_ADDSTRING, 0, (LPARAM)L"未检测到可用 OpenCL 显卡");
        SendMessageW(g_cmb_gpu, CB_SETCURSEL, 0, 0);
        SendMessageW(g_chk_gpu, BM_SETCHECK, BST_UNCHECKED, 0);
        return;
    }
    wchar_t auto_text[256];
    wcscpy(auto_text, L"自动选择（优先独显）：");
    if (g_auto_gpu >= 0) {
        wchar_t d[256];
        gpu_label_wide(g_auto_gpu, d, 256);
        wcscat(auto_text, d);
    }
    SendMessageW(g_cmb_gpu, CB_ADDSTRING, 0, (LPARAM)auto_text);
    for (int i = 0; i < g_ngpu; i++) {
        wchar_t d[256];
        gpu_label_wide(i, d, 256);
        SendMessageW(g_cmb_gpu, CB_ADDSTRING, 0, (LPARAM)d);
    }
    SendMessageW(g_cmb_gpu, CB_SETCURSEL, 0, 0);
    SendMessageW(g_chk_gpu, BM_SETCHECK, BST_CHECKED, 0);
}

/* ------------------------------------------------------------------------- */
/* worker thread                                                              */
/* ------------------------------------------------------------------------- */
static DWORD WINAPI worker_proc(LPVOID param)
{
    Job *j = (Job *)param;
    Problem prob;
    memset(&prob, 0, sizeof(prob));
    prob.n = j->n;
    for (int i = 0; i < j->n; i++) prob.digits[i] = j->digits[i];
    for (int i = 0; i < j->n; i++) { prob.label[i] = (char)('0' + j->digits[i]); }
    prob.label[j->n] = 0;

    double t_all = now_sec();

    if (j->optimize) {
        double t0 = now_sec();
        if (solve_cpu_flat(&prob, j->target, j->track, j->concat,
                           j->expr, sizeof(j->expr), 0, &j->tc)) {
            j->ok = 1;
            j->via_cpu_flat = 1;
        }
        j->tc = now_sec() - t0;
    }

    int proved_impossible = 0;
    int value_state = 0;
    if (j->optimize && !j->ok && j->n >= 8) {
        double t0 = now_sec();
        value_state = value_probe(&prob, j->target, 650000);
        j->tc = now_sec() - t0;
        if (value_state == 1) {
            proved_impossible = 1;
            j->via_cpu_impossible = 1;
        }
    }

    int cpu_early = (j->optimize && (j->n <= CPU_OPT_DP_FIRST_MAXN || value_state == 2));
    if (!j->ok && !proved_impossible && cpu_early) {
        double t1 = now_sec();
        j->ok = solve_cpu(&prob, j->target, j->track, j->concat, j->optimize,
                          j->expr, sizeof(j->expr), 0, &j->tc, &(uint64_t){0});
        j->tc = now_sec() - t1;
    }

    if (!j->ok && !proved_impossible && !cpu_early && j->use_gpu && j->n <= GPU_MAXN) {
        j->gpu_attempted = 1;
        double t0 = now_sec();
        int got = solve_gpu(&prob, j->target, j->track, j->concat, j->optimize,
                            j->gpu_device, GPU_CHUNK_TARGET_ITEMS, GPU_DEFAULT_MAX, 0,
                            j->expr, sizeof(j->expr), &j->tg, &j->scanned);
        j->tg = now_sec() - t0; /* includes kernel build, unlike scan-only timer */
        if (got) { j->ok = 1; j->via_gpu = 1; }
        /* Release every OpenCL object and unload OpenCL.dll right away. */
        gpu_shutdown();
        cl_unload();
    } else if (!j->ok && !proved_impossible && !cpu_early && j->use_gpu && j->n > GPU_MAXN) {
        j->gpu_skipped_n = 1;
    }

    if (!j->ok && !proved_impossible && !cpu_early) {
        double t1 = now_sec();
        j->ok = solve_cpu(&prob, j->target, j->track, j->concat, j->optimize,
                          j->expr, sizeof(j->expr), 0, &j->tc, &(uint64_t){0});
        j->tc = now_sec() - t1;
    }
    j->total_time = now_sec() - t_all;
    if (!j->via_gpu) j->tc = j->total_time;
    PostMessageW(g_hwnd, WM_APP_DONE, 0, (LPARAM)j);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* job start / result handling                                                */
/* ------------------------------------------------------------------------- */
static void show_input_error(const wchar_t *msg, HWND focus)
{
    MessageBoxW(g_hwnd, msg, L"输入有误", MB_OK | MB_ICONWARNING);
    if (focus) SetFocus(focus);
}

static void start_job(void)
{
    if (InterlockedCompareExchange(&g_busy, 0, 0) != 0) return;

    wchar_t dbuf[128];
    GetWindowTextW(g_ed_digits, dbuf, 128);
    char ds[MAXN + 4];
    int dn = 0;
    for (const wchar_t *p = dbuf; *p; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'_' || *p == L'-' || *p == L',') continue;
        if (*p < L'0' || *p > L'9') {
            show_input_error(L"数字串只能包含数字 0–9（可以带空格）。", g_ed_digits);
            return;
        }
        if (dn >= MAXN) {
            wchar_t m[128];
            swprintf(m, 128, L"目前最多支持 %d 位数字。", MAXN);
            m[127] = 0;
            show_input_error(m, g_ed_digits);
            return;
        }
        ds[dn++] = (char)('0' + (*p - L'0'));
    }
    ds[dn] = 0;
    if (dn == 0) {
        show_input_error(L"请输入要计算的数字串，例如 3587909523。", g_ed_digits);
        return;
    }

    wchar_t tbuf[64];
    GetWindowTextW(g_ed_target, tbuf, 64);
    wchar_t *endp = NULL;
    long long tv = wcstoll(tbuf, &endp, 10);
    if (endp == tbuf) {
        show_input_error(L"请输入整数目标值，例如 67。", g_ed_target);
        return;
    }
    while (endp && *endp && iswspace(*endp)) endp++;
    if (endp && *endp) {
        show_input_error(L"目标值必须是整数。", g_ed_target);
        return;
    }
    if (tv < -1000000000LL || tv > 1000000000LL) {
        show_input_error(L"目标值请控制在 -1000000000 到 1000000000 之间。", g_ed_target);
        return;
    }

    int use_gpu = (SendMessageW(g_chk_gpu, BM_GETCHECK, 0, 0) == BST_CHECKED) && g_ngpu > 0;
    int sel = (int)SendMessageW(g_cmb_gpu, CB_GETCURSEL, 0, 0);
    int dev = -1;
    if (sel >= 1) dev = sel - 1; /* item 0 = auto */
    if (dev >= g_ngpu) dev = -1;
    int resolved = (dev >= 0) ? dev : g_auto_gpu;

    Job *job = (Job *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Job));
    if (!job) {
        MessageBoxW(g_hwnd, L"内存不足，无法开始计算。", L"错误", MB_OK | MB_ICONERROR);
        return;
    }
    job->n = dn;
    for (int i = 0; i < dn; i++) job->digits[i] = ds[i] - '0';
    job->target = (int64_t)tv;
    job->track = (SendMessageW(g_chk_allops, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    job->concat = (SendMessageW(g_chk_concat, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    job->optimize = (SendMessageW(g_chk_opt, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;
    job->use_gpu = use_gpu;
    job->gpu_device = dev;
    job->used_dev = resolved;

    InterlockedExchange(&g_busy, 1);
    set_busy_ui(1);

    SetWindowTextW(g_ed_out,
        L"正在计算，请稍候……\r\n\r\n"
        L"· 勾选“寻找符号最少的解”时，先按“切分数字 + 枚举运算符”快速搜索 0 对括号的最优解；\r\n"
        L"· 若需要括号：8 位以内用 CPU 精确 DP；9–10 位在勾选显卡时用 OpenCL 全量优化；11–12 位用 CPU 精确 DP。\r\n"
        L"· 计算结束后会自动释放显卡上下文、缓冲区、内核，并卸载 OpenCL 库。");
    if (use_gpu && dn > GPU_MAXN) {
        set_status(L"正在计算（切分枚举 / CPU 精确 DP）……");
    } else if (use_gpu) {
        wchar_t st[256];
        wcscpy(st, L"正在计算（切分枚举 / GPU 加速）……");
        set_status(st);
    } else {
        set_status(L"正在计算（切分枚举 / CPU 精确 DP）……");
    }

    g_thread = CreateThread(NULL, 0, worker_proc, job, 0, NULL);
    if (!g_thread) {
        InterlockedExchange(&g_busy, 0);
        set_busy_ui(0);
        HeapFree(GetProcessHeap(), 0, job);
        MessageBoxW(g_hwnd, L"无法创建计算线程。", L"错误", MB_OK | MB_ICONERROR);
        set_status(L"就绪");
    }
}

static void on_done(Job *j)
{
    wchar_t out[4096];
    out[0] = 0;
    wchar_t exprW[600];
    ascii_to_wide(j->expr, exprW, 600);

    if (j->ok) {
        wapp(out, 4096, L"【找到解】\r\n\r\n    ");
        wapp(out, 4096, exprW);
        wappf(out, 4096, L" = %lld\r\n\r\n", (long long)j->target);
        wapp(out, 4096, L"规则：数字顺序保持不变，每个数字各用一次");
        if (j->concat) wapp(out, 4096, L"，允许相邻数字拼接成多位数");
        if (j->track) wapp(out, 4096, L"；+ - * / 四种运算符全部出现");
        wapp(out, 4096, L"。\r\n");
        {
            int pp = 0, oc = 0;
            expr_symbol_stats(j->expr, &pp, &oc);
            wappf(out, 4096, L"符号统计：括号 %d 对（%d 个括号字符），运算符 %d 个。\r\n",
                  pp, pp * 2, oc);
            if (j->optimize) {
                if (j->via_cpu_flat)
                    wapp(out, 4096, L"优化结果：按“切分数字 + 枚举运算符”找到 0 对括号的最优解，且运算符个数最少。\r\n");
                else
                    wapp(out, 4096, L"优化结果：已穷举全部合法表达式，括号对数最少优先，其次运算符个数最少。\r\n");
            }
        }

        if (j->via_gpu) {
            wchar_t d[256];
            gpu_label_wide(j->used_dev, d, 256);
            wapp(out, 4096, L"来源：OpenCL 显卡加速（");
            wapp(out, 4096, d);
            wapp(out, 4096, L"）\r\n");
            if (j->optimize) {
                wappf(out, 4096, L"耗时：%.3f 秒（含 OpenCL 初始化与内核编译；GPU 全量扫描 %llu 个表达式）\r\n",
                      j->tg, (unsigned long long)j->scanned);
            } else {
                wappf(out, 4096, L"耗时：%.3f 秒（含 OpenCL 初始化与内核编译；GPU 扫描了 %llu 个表达式）\r\n",
                      j->tg, (unsigned long long)j->scanned);
            }
        } else if (j->via_cpu_flat) {
            wapp(out, 4096, L"来源：CPU 切分数字 + 符号枚举（快速最优路径）\r\n");
            wappf(out, 4096, L"耗时：%.3f 秒\r\n", j->tc);
        } else {
            wapp(out, 4096, L"来源：CPU 精确区间 DP");
            if (j->gpu_attempted) wapp(out, 4096, L"（GPU 未命中，已自动回退）");
            else if (j->gpu_skipped_n) wapp(out, 4096, L"（数字超过 10 位，GPU 穷举不适用）");
            else if (!j->use_gpu) wapp(out, 4096, L"（未启用显卡加速）");
            wapp(out, 4096, L"\r\n");
            wappf(out, 4096, L"耗时：%.3f 秒\r\n", j->tc);
        }
        wapp(out, 4096, L"\r\n计算已完成：GPU 上下文、显存缓冲、内核与 OpenCL 库已释放，CPU 中间表已清空。\r\n");
        set_status(L"计算完成：找到解");
    } else {
        wapp(out, 4096, L"【无解】\r\n\r\n");
        wappf(out, 4096, L"在规则下，无法用这串数字按原顺序得到目标值 %lld。\r\n\r\n", (long long)j->target);
        if (j->via_gpu) {
            /* not reached for failure, kept for completeness */
        } else if (j->via_cpu_impossible) {
            wapp(out, 4096, L"判定方式：CPU 值域 DP 已证明不存在任何合法表达式。\r\n");
            wappf(out, 4096, L"耗时：%.3f 秒\r\n", j->tc);
        } else {
            wapp(out, 4096, L"判定方式：CPU 精确区间 DP 已穷尽所有合法表达式");
            if (j->gpu_attempted) wapp(out, 4096, L"（GPU 预算内未命中后回退确认）");
            wapp(out, 4096, L"。\r\n");
            wappf(out, 4096, L"耗时：%.3f 秒\r\n", j->tc);
        }
        wapp(out, 4096, L"\r\n计算已结束：GPU 上下文、显存缓冲、内核与 OpenCL 库已释放，CPU 中间表已清空。\r\n");
        set_status(L"计算完成：无解");
    }

    SetWindowTextW(g_ed_out, out);
    CloseHandle(g_thread);
    g_thread = NULL;
    HeapFree(GetProcessHeap(), 0, j);

    InterlockedExchange(&g_busy, 0);
    set_busy_ui(0);

    if (g_close_pending) {
        DestroyWindow(g_hwnd);
    }
}

/* ------------------------------------------------------------------------- */
/* window creation                                                            */
/* ------------------------------------------------------------------------- */
static HWND make_child(const wchar_t *cls, const wchar_t *text, DWORD style,
                       DWORD exstyle, int x, int y, int w, int h,
                       HWND parent, int id, HFONT font)
{
    HWND c = CreateWindowExW(exstyle, cls, text, style | WS_CHILD | WS_VISIBLE, x, y, w, h,
                             parent, (HMENU)(intptr_t)id, g_inst, NULL);
    if (c && font) SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

static void create_controls(HWND hwnd)
{
    if (!g_bg_brush) g_bg_brush = CreateSolidBrush(RGB(246, 247, 249));

    g_font_ui = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                            L"Microsoft YaHei UI");
    g_font_out = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             L"Microsoft YaHei UI");
    if (!g_font_ui) g_font_ui = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    if (!g_font_out) g_font_out = g_font_ui;

    /* Input group */
    make_child(L"BUTTON", L"输入", BS_GROUPBOX, 0, 16, 10, 728, 164, hwnd, -1, g_font_ui);

    make_child(L"STATIC", L"数字串（按原顺序，不含分隔符）：", SS_LEFT, 0,
               30, 36, 300, 22, hwnd, -1, g_font_ui);
    g_ed_digits = make_child(L"EDIT", L"20270101",
                             WS_TABSTOP | WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                             WS_EX_CLIENTEDGE, 332, 32, 392, 28, hwnd, IDC_EDIT_DIGITS, g_font_ui);
    SendMessageW(g_ed_digits, EM_SETLIMITTEXT, 24, 0);

    make_child(L"STATIC", L"目标值：", SS_LEFT, 0,
               30, 74, 72, 22, hwnd, -1, g_font_ui);
    g_ed_target = make_child(L"EDIT", L"67",
                             WS_TABSTOP | WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_RIGHT,
                             WS_EX_CLIENTEDGE, 104, 70, 86, 28, hwnd, IDC_EDIT_TARGET, g_font_ui);
    SendMessageW(g_ed_target, EM_SETLIMITTEXT, 12, 0);

    g_chk_allops = make_child(L"BUTTON", L"要求 + - * / 四种运算符全部用上",
                              WS_TABSTOP | WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                              0, 200, 72, 238, 24, hwnd, IDC_CHK_ALLOPS, g_font_ui);
    SendMessageW(g_chk_allops, BM_SETCHECK, BST_CHECKED, 0);

    g_chk_concat = make_child(L"BUTTON", L"允许相邻数字拼接成多位数",
                              WS_TABSTOP | WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                              0, 442, 72, 278, 24, hwnd, IDC_CHK_CONCAT, g_font_ui);
    SendMessageW(g_chk_concat, BM_SETCHECK, BST_CHECKED, 0);

    g_chk_gpu = make_child(L"BUTTON", L"启用显卡加速（OpenCL）",
                           WS_TABSTOP | WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                           0, 30, 106, 220, 24, hwnd, IDC_CHK_GPU, g_font_ui);

    g_cmb_gpu = make_child(L"COMBOBOX", L"",
                           WS_TABSTOP | WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                           0, 250, 102, 474, 220, hwnd, IDC_CMB_GPU, g_font_ui);

    g_chk_opt = make_child(L"BUTTON", L"寻找符号最少的解（括号对数优先，其次运算符个数）",
                           WS_TABSTOP | WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                           0, 30, 136, 430, 24, hwnd, IDC_CHK_OPT, g_font_ui);
    SendMessageW(g_chk_opt, BM_SETCHECK, BST_CHECKED, 0);
    make_child(L"STATIC", L"关闭则找到第一个合法解就返回（更快）", SS_LEFT, 0,
               466, 138, 274, 22, hwnd, -1, g_font_ui);

    /* Buttons + status */
    g_btn_solve = make_child(L"BUTTON", L"开始计算",
                             WS_TABSTOP | WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                             0, 16, 184, 150, 38, hwnd, IDC_BTN_SOLVE, g_font_ui);
    g_btn_clear = make_child(L"BUTTON", L"清空结果",
                             WS_TABSTOP | WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                             0, 180, 184, 120, 38, hwnd, IDC_BTN_CLEAR, g_font_ui);
    g_lbl_status = make_child(L"STATIC", L"就绪", SS_LEFT | SS_CENTERIMAGE,
                              0, 320, 188, 424, 30, hwnd, IDC_LBL_STATUS, g_font_ui);

    /* Output group */
    make_child(L"BUTTON", L"计算结果", BS_GROUPBOX, 0, 16, 232, 728, 356, hwnd, -1, g_font_ui);
    g_ed_out = make_child(L"EDIT", L"",
                          WS_TABSTOP | WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE |
                          ES_READONLY | ES_AUTOVSCROLL | ES_NOHIDESEL,
                          WS_EX_CLIENTEDGE, 30, 258, 700, 316, hwnd, IDC_EDIT_OUTPUT, g_font_out);
    SendMessageW(g_ed_out, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(8, 8));

    SetWindowTextW(g_ed_out,
        L"输入数字串后点击“开始计算”。\r\n\r\n"
        L"规则：\r\n"
        L"  · 数字顺序不能改变，每个数字使用一次；可把相邻数字拼接成多位数（如 20、27、010）；\r\n"
        L"  · 可勾选“寻找符号最少的解”：先使括号对数最少，再使运算符个数最少；\r\n"
        L"  · 可插入括号和 + - * /；默认要求四种运算符全部出现；\r\n"
        L"  · 目标值默认 67。\r\n\r\n"
        L"显卡加速：\r\n"
        L"  · 默认自动选择算力最高的 OpenCL 显卡，也可在列表里指定；\r\n"
        L"  · 最少符号模式会先做“切分数字 + 枚举运算符”快速搜索，需要括号时再使用 CPU 精确 DP 或 GPU 全量优化；\r\n"
        L"  · 取消勾选即不用显卡，全部在 CPU 上完成；\r\n"
        L"  · 每次计算结束都会立即释放 OpenCL 上下文、缓冲区、内核并卸载库。");
}

static void populate_and_update(void)
{
    enumerate_gpus_for_ui();
    fill_gpu_combo();
    update_gpu_controls();
    if (g_ngpu <= 0) {
        set_status(L"未检测到可用 OpenCL 显卡，将使用 CPU 路径");
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        create_controls(hwnd);
        populate_and_update();
        return 0;

    case WM_COMMAND: {
        int id = LOWORD(wp);
        int code = HIWORD(wp);
        if (id == IDC_BTN_SOLVE && code == BN_CLICKED) {
            start_job();
            return 0;
        }
        if (id == IDC_BTN_CLEAR && code == BN_CLICKED) {
            if (InterlockedCompareExchange(&g_busy, 0, 0) == 0) {
                SetWindowTextW(g_ed_out, L"结果已清空。");
                set_status(L"就绪");
            }
            return 0;
        }
        if (id == IDC_CHK_GPU && code == BN_CLICKED) {
            update_gpu_controls();
            return 0;
        }
        if (id == IDC_CMB_GPU && code == CBN_SELCHANGE) {
            int sel = (int)SendMessageW(g_cmb_gpu, CB_GETCURSEL, 0, 0);
            wchar_t st[300] = L"已选择：";
            wchar_t d[256];
            if (sel <= 0) {
                gpu_label_wide(g_auto_gpu, d, 256);
                wcscat(st, L"自动 → ");
            } else {
                gpu_label_wide(sel - 1, d, 256);
            }
            wcscat(st, d);
            set_status(st);
            return 0;
        }
        break;
    }

    case WM_APP_DONE:
        on_done((Job *)lp);
        return 0;

    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wp;
        SetBkMode(hdc, TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }
    case WM_CTLCOLORBTN: {
        HDC hdc = (HDC)wp;
        SetBkMode(hdc, TRANSPARENT);
        return (LRESULT)g_bg_brush;
    }

    case WM_CLOSE:
        if (InterlockedCompareExchange(&g_busy, 0, 0) != 0) {
            g_close_pending = 1;
            set_status(L"正在计算，完成后将自动退出……");
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        /* Defensive cleanup in case a job somehow left OpenCL loaded. */
        gpu_shutdown();
        cl_unload();
        if (g_font_ui) DeleteObject(g_font_ui);
        if (g_font_out && g_font_out != g_font_ui) DeleteObject(g_font_out);
        if (g_bg_brush) { DeleteObject(g_bg_brush); g_bg_brush = NULL; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmd, int nCmdShow)
{
    (void)hPrev; (void)cmd;
    g_inst = hInst;
    init_with_op();          /* CPU DP needs the operator-mask lookup table */
    (void)parse_digits;      /* only used by the CLI front-end */

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    /* One background brush shared by the window class and child/static controls. */
    if (!g_bg_brush) g_bg_brush = CreateSolidBrush(RGB(246, 247, 249));

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    wc.hbrBackground = g_bg_brush;
    wc.lpszClassName = L"Solve67GuiClass";
    if (!RegisterClassExW(&wc)) return 1;

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rc = { 0, 0, 760, 602 };
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName,
                                L"67点求解器 — 有序数字 · OpenCL 显卡 / CPU 精确求解",
                                style, CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top,
                                NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);
    if (g_ed_digits) SetFocus(g_ed_digits);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return (int)msg.wParam;
}
