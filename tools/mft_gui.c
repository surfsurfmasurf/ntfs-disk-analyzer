/*
 * mft_gui.c - Win32 GUI NTFS MFT Scanner
 *
 * Compile:  clang mft_gui.c -o mft_gui.exe -lcomctl32 -lgdi32 -lcomdlg32 -luser32 -lkernel32 -lole32
 * Run:      Right-click -> Run as administrator
 */

#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS

#include <windows.h>
#include <winioctl.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")

// ─── IDs ───
#define IDC_DRIVE_COMBO   1001
#define IDC_SCAN_BTN      1002
#define IDC_TREE          1003
#define IDC_LISTVIEW      1005
#define IDC_PATH_EDIT     1006
#define IDC_STATS_LABEL   1007
#define IDC_PROGRESS      1008

#define WM_SCAN_PROGRESS  (WM_USER + 1)
#define WM_SCAN_COMPLETE  (WM_USER + 2)
#define WM_SCAN_ERROR     (WM_USER + 3)

#define MAX_ENTRIES       4000000
#define CHUNK_SIZE        (4 * 1024 * 1024)

// ─── Colors ───
#define CLR_BG            RGB(30, 30, 30)
#define CLR_PANEL         RGB(40, 40, 40)
#define CLR_ACCENT        RGB(0, 150, 255)
#define CLR_TEXT          RGB(220, 220, 220)
#define CLR_TEXT_DIM      RGB(140, 140, 140)
#define CLR_DIR           RGB(100, 180, 255)
#define CLR_FILE          RGB(200, 200, 200)
#define CLR_SIZE          RGB(255, 180, 50)
#define CLR_BTN_BG        RGB(0, 120, 215)
#define CLR_BTN_TEXT      RGB(255, 255, 255)
#define CLR_PROGRESS_BG   RGB(60, 60, 60)
#define CLR_PROGRESS_FG   RGB(0, 150, 255)

// ─── NTFS Structures ───
#pragma pack(push, 1)
typedef struct {
    char      signature[4];
    USHORT    fixupOffset, fixupCount;
    ULONGLONG logSequence;
    USHORT    sequenceNumber, hardLinkCount, firstAttrOffset, flags;
    ULONG     usedSize, allocatedSize;
    ULONGLONG baseRecord;
    USHORT    nextAttrId;
} MFT_RECORD_HEADER;

typedef struct {
    ULONG  type, length;
    UCHAR  nonResident, nameLength;
    USHORT nameOffset, flags, attrId;
    union {
        struct { ULONG valueLength; USHORT valueOffset, indexedFlag; } res;
        struct {
            ULONGLONG startVcn, lastVcn;
            USHORT    dataRunsOffset, compressionUnit;
            ULONG     padding;
            ULONGLONG allocatedSize, realSize, initializedSize;
        } nonres;
    };
} ATTR_HEADER;

typedef struct {
    ULONGLONG parentRef, createTime, modifyTime, mftModifyTime, readTime;
    ULONGLONG allocatedSize, realSize;
    ULONG     flags, reparseValue;
    UCHAR     nameLength, nameType;
    WCHAR     name[1];
} FILE_NAME_ATTR;
#pragma pack(pop)

typedef struct { LONGLONG lcn; ULONGLONG clusterCount; } DATA_RUN;
typedef struct {
    ULONGLONG parentRef, size;
    USHORT    flags;
    WCHAR     name[260];
} FILE_ENTRY;

// ─── Scan result (forward declaration for child map) ───
typedef struct {
    FILE_ENTRY *entries;
    ULONGLONG   entryCount, activeFiles, activeDirs, totalSize, largestSize;
    double      elapsedMs;
    WCHAR       largestName[260];
} SCAN_RESULT;
static SCAN_RESULT g_result = {0};

// ─── Child index: linked list per parent ───
typedef struct CHILD_NODE {
    ULONGLONG idx;
    struct CHILD_NODE *next;
} CHILD_NODE;

typedef struct {
    CHILD_NODE **buckets;   // hash table: parentRef -> linked list
    CHILD_NODE *pool;       // pre-allocated pool
    ULONGLONG   poolUsed;
    ULONGLONG   poolCap;
    ULONGLONG   bucketCount;
} CHILD_MAP;

static CHILD_MAP g_childMap = {0};

void ChildMapFree(void) {
    if (g_childMap.buckets) { free(g_childMap.buckets); g_childMap.buckets = NULL; }
    if (g_childMap.pool) { free(g_childMap.pool); g_childMap.pool = NULL; }
    g_childMap.poolUsed = 0;
}

void ChildMapBuild(FILE_ENTRY *entries, ULONGLONG count) {
    ChildMapFree();
    // Count active entries for pool size
    ULONGLONG active = 0;
    for (ULONGLONG i = 0; i < count; i++)
        if (entries[i].name[0]) active++;

    g_childMap.bucketCount = count > 1000 ? count : 1000;
    g_childMap.buckets = (CHILD_NODE **)calloc(g_childMap.bucketCount, sizeof(CHILD_NODE *));
    g_childMap.pool = (CHILD_NODE *)malloc(active * sizeof(CHILD_NODE));
    g_childMap.poolCap = active;
    g_childMap.poolUsed = 0;

    for (ULONGLONG i = 0; i < count; i++) {
        if (entries[i].name[0] == 0) continue;
        ULONGLONG bucket = entries[i].parentRef % g_childMap.bucketCount;
        CHILD_NODE *node = &g_childMap.pool[g_childMap.poolUsed++];
        node->idx = i;
        node->next = g_childMap.buckets[bucket];
        g_childMap.buckets[bucket] = node;
    }
}

// Iterate children of parentIdx
typedef struct { ULONGLONG *arr; int count, cap; } CHILD_LIST;

CHILD_LIST ChildMapGet(ULONGLONG parentIdx) {
    CHILD_LIST list = {NULL, 0, 0};
    if (!g_childMap.buckets) return list;
    ULONGLONG bucket = parentIdx % g_childMap.bucketCount;
    // Count first
    int cnt = 0;
    for (CHILD_NODE *n = g_childMap.buckets[bucket]; n; n = n->next)
        if (g_result.entries[n->idx].parentRef == parentIdx) cnt++;
    if (cnt == 0) return list;
    list.arr = (ULONGLONG *)malloc(cnt * sizeof(ULONGLONG));
    list.cap = cnt;
    for (CHILD_NODE *n = g_childMap.buckets[bucket]; n; n = n->next) {
        if (g_result.entries[n->idx].parentRef == parentIdx)
            list.arr[list.count++] = n->idx;
    }
    return list;
}

// ─── Globals ───
static HWND g_hwnd, g_combo, g_scanBtn, g_tree, g_listView, g_pathEdit, g_statsLabel, g_progress;
static HFONT g_fontUI, g_fontMono, g_fontTitle, g_fontBtn;
static HBRUSH g_bgBrush, g_panelBrush, g_editBrush;
static BOOL g_scanning = FALSE;
static WCHAR g_progressText[256] = L"Ready";
static double g_progressPercent = 0;

// ─── Forward decls ───
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
DWORD WINAPI ScanThread(LPVOID);
void PopulateDrives(void);
void BuildTreeView(WCHAR *subpath);
void BuildListView(void);

// ─── Debug log ───
static FILE *g_logFile = NULL;
void dbg(const char *fmt, ...) {
    if (!g_logFile) g_logFile = fopen("mft_gui_debug.log", "w");
    if (!g_logFile) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(g_logFile, fmt, ap);
    va_end(ap);
    fprintf(g_logFile, "\n"); fflush(g_logFile);
}

// ─── Helpers ───
void FormatSize(ULONGLONG bytes, WCHAR *buf, int bufLen) {
    if (bytes >= (ULONGLONG)1073741824)
        _snwprintf(buf, bufLen, L"%.2f GB", bytes / 1073741824.0);
    else if (bytes >= 1048576)
        _snwprintf(buf, bufLen, L"%.1f MB", bytes / 1048576.0);
    else if (bytes >= 1024)
        _snwprintf(buf, bufLen, L"%.1f KB", bytes / 1024.0);
    else
        _snwprintf(buf, bufLen, L"%llu B", bytes);
}

void FormatNumber(ULONGLONG n, WCHAR *buf, int bufLen) {
    WCHAR tmp[64]; _snwprintf(tmp, 64, L"%llu", n);
    int len = (int)wcslen(tmp);
    int commas = (len - 1) / 3;
    int newLen = len + commas;
    if (newLen >= bufLen) { wcscpy(buf, tmp); return; }
    buf[newLen] = 0;
    int j = newLen - 1;
    for (int i = len - 1, c = 0; i >= 0; i--, c++) {
        if (c > 0 && c % 3 == 0) buf[j--] = L',';
        buf[j--] = tmp[i];
    }
}

// ─── MFT parsing ───
static void apply_fixups(UCHAR *record, ULONG bpr) {
    MFT_RECORD_HEADER *h = (MFT_RECORD_HEADER *)record;
    USHORT *fa = (USHORT *)(record + h->fixupOffset);
    for (int i = 1; i < h->fixupCount; i++) {
        int pos = i * 512 - 2;
        if (pos + 1 < (int)bpr) *(USHORT *)(record + pos) = fa[i];
    }
}

static void parse_record(UCHAR *record, ULONGLONG idx, FILE_ENTRY *entries, ULONGLONG max, ULONG bpr) {
    MFT_RECORD_HEADER *h = (MFT_RECORD_HEADER *)record;
    if (memcmp(h->signature, "FILE", 4) != 0 || !(h->flags & 0x01)) return;
    apply_fixups(record, bpr);

    WCHAR bestName[260] = {0};
    ULONGLONG parentRef = 0, fileSize = 0;
    int bestType = -1;

    ULONG off = h->firstAttrOffset;
    while (off + 8 <= h->usedSize) {
        ATTR_HEADER *a = (ATTR_HEADER *)(record + off);
        if (a->type == 0xFFFFFFFF || a->length == 0 || off + a->length > bpr) break;

        if (a->type == 0x30 && !a->nonResident) {
            FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)(record + off + a->res.valueOffset);
            if (fn->nameType != 2 || bestType < 0) {
                int len = fn->nameLength; if (len > 259) len = 259;
                memcpy(bestName, fn->name, len * sizeof(WCHAR));
                bestName[len] = 0;
                parentRef = fn->parentRef & 0x0000FFFFFFFFFFFF;
                bestType = fn->nameType;
            }
        } else if (a->type == 0x80 && a->nameLength == 0) {
            fileSize = a->nonResident ? a->nonres.realSize : a->res.valueLength;
        }
        off += a->length;
    }

    if (bestName[0] && idx < max) {
        entries[idx].parentRef = parentRef;
        entries[idx].size = fileSize;
        entries[idx].flags = h->flags;
        wcscpy(entries[idx].name, bestName);
    }
}

static int parse_data_runs(UCHAR *rd, int maxLen, DATA_RUN *runs, int maxRuns) {
    int off = 0, count = 0;
    LONGLONG prev = 0;
    while (off < maxLen && rd[off] != 0 && count < maxRuns) {
        UCHAR hdr = rd[off++];
        int ls = hdr & 0x0F, os = (hdr >> 4) & 0x0F;
        if (ls == 0) break;
        ULONGLONG cc = 0;
        for (int i = 0; i < ls && off < maxLen; i++) cc |= ((ULONGLONG)rd[off++]) << (i*8);
        LONGLONG lo = 0;
        for (int i = 0; i < os && off < maxLen; i++) lo |= ((LONGLONG)rd[off++]) << (i*8);
        if (os > 0 && (rd[off-1] & 0x80))
            for (int i = os; i < 8; i++) lo |= ((LONGLONG)0xFF) << (i*8);
        LONGLONG lcn = prev + lo; prev = lcn;
        runs[count].lcn = lcn; runs[count].clusterCount = cc; count++;
    }
    return count;
}

// ─── Scan Thread ───
DWORD WINAPI ScanThread(LPVOID param) {
    (void)param;
    WCHAR dp[8]; GetWindowTextW(g_combo, dp, 8);
    WCHAR driveLetter = dp[0];

    LARGE_INTEGER freq, tStart;
    QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&tStart);

    WCHAR vp[16]; _snwprintf(vp, 16, L"\\\\.\\%c:", driveLetter);
    HANDLE hV = CreateFileW(vp, GENERIC_READ, FILE_SHARE_READ|FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (hV == INVALID_HANDLE_VALUE) {
        PostMessageW(g_hwnd, WM_SCAN_ERROR, 0, (LPARAM)L"Cannot open volume. Run as Administrator!");
        return 1;
    }

    wcscpy(g_progressText, L"Reading NTFS volume data...");
    PostMessageW(g_hwnd, WM_SCAN_PROGRESS, 0, 0);

    NTFS_VOLUME_DATA_BUFFER vd; DWORD ret;
    if (!DeviceIoControl(hV, FSCTL_GET_NTFS_VOLUME_DATA, NULL, 0, &vd, sizeof(vd), &ret, NULL)) {
        CloseHandle(hV);
        PostMessageW(g_hwnd, WM_SCAN_ERROR, 0, (LPARAM)L"FSCTL_GET_NTFS_VOLUME_DATA failed");
        return 1;
    }

    ULONG bpc = vd.BytesPerCluster, bpr = vd.BytesPerFileRecordSegment;
    ULONGLONG mftLcn = vd.MftStartLcn.QuadPart;
    ULONGLONG total = vd.MftValidDataLength.QuadPart / bpr;

    _snwprintf(g_progressText, 256, L"MFT: %llu records (%.0f MB) - Reading record 0...",
        total, vd.MftValidDataLength.QuadPart / 1048576.0);
    PostMessageW(g_hwnd, WM_SCAN_PROGRESS, 0, 0);

    // Read record 0
    LARGE_INTEGER sp; sp.QuadPart = (LONGLONG)mftLcn * bpc;
    SetFilePointerEx(hV, sp, NULL, FILE_BEGIN);
    UCHAR *r0 = (UCHAR *)malloc(bpr); DWORD br;
    ReadFile(hV, r0, bpr, &br, NULL);
    if (memcmp(r0, "FILE", 4) != 0) { free(r0); CloseHandle(hV);
        PostMessageW(g_hwnd, WM_SCAN_ERROR, 0, (LPARAM)L"Invalid MFT signature"); return 1; }

    apply_fixups(r0, bpr);
    DATA_RUN runs[64]; int rc = 0;
    MFT_RECORD_HEADER *h0 = (MFT_RECORD_HEADER *)r0;
    ULONG off = h0->firstAttrOffset;
    while (off + 8 <= h0->usedSize) {
        ATTR_HEADER *a = (ATTR_HEADER *)(r0 + off);
        if (a->type == 0xFFFFFFFF || a->length == 0) break;
        if (a->type == 0x80 && a->nonResident && a->nameLength == 0) {
            rc = parse_data_runs(r0 + off + a->nonres.dataRunsOffset,
                a->length - a->nonres.dataRunsOffset, runs, 64);
            break;
        }
        off += a->length;
    }
    free(r0);
    if (rc == 0) { CloseHandle(hV);
        PostMessageW(g_hwnd, WM_SCAN_ERROR, 0, (LPARAM)L"No MFT data runs"); return 1; }

    if (total > MAX_ENTRIES) total = MAX_ENTRIES;
    if (g_result.entries) { free(g_result.entries); g_result.entries = NULL; }
    g_result.entries = (FILE_ENTRY *)calloc(total, sizeof(FILE_ENTRY));
    g_result.entryCount = total;
    if (!g_result.entries) { CloseHandle(hV);
        PostMessageW(g_hwnd, WM_SCAN_ERROR, 0, (LPARAM)L"Out of memory"); return 1; }

    dbg("Allocated %llu entries, reading MFT...", total);

    // Read all MFT
    UCHAR *buf = (UCHAR *)malloc(CHUNK_SIZE);
    ULONGLONG ri = 0;
    DWORD lastTick = GetTickCount();

    for (int r = 0; r < rc && ri < total; r++) {
        ULONGLONG runBytes = runs[r].clusterCount * bpc, ro = 0;
        while (ro < runBytes && ri < total) {
            sp.QuadPart = runs[r].lcn * bpc + ro;
            SetFilePointerEx(hV, sp, NULL, FILE_BEGIN);
            ULONG toRead = CHUNK_SIZE;
            if (ro + toRead > runBytes) toRead = (ULONG)(runBytes - ro);
            ULONGLONG rem = (total - ri) * bpr;
            if (toRead > rem) toRead = (ULONG)rem;

            if (!ReadFile(hV, buf, toRead, &br, NULL)) break;
            ULONG cnt = br / bpr;
            for (ULONG i = 0; i < cnt && ri < total; i++, ri++)
                parse_record(buf + i * bpr, ri, g_result.entries, total, bpr);

            ro += br;

            // Throttle UI updates to every 100ms
            DWORD now = GetTickCount();
            if (now - lastTick > 100) {
                g_progressPercent = (double)ri / total * 100.0;
                _snwprintf(g_progressText, 256, L"Reading MFT...  %llu / %llu  (%.0f%%)", ri, total, g_progressPercent);
                PostMessageW(g_hwnd, WM_SCAN_PROGRESS, (WPARAM)(int)g_progressPercent, 0);
                lastTick = now;
            }
        }
    }
    free(buf); CloseHandle(hV);

    // Build child index
    _snwprintf(g_progressText, 256, L"Building index...");
    PostMessageW(g_hwnd, WM_SCAN_PROGRESS, 85, 0);
    dbg("Building child map...");
    ChildMapBuild(g_result.entries, total);
    dbg("Child map built");

    // Stats
    g_result.activeFiles = g_result.activeDirs = g_result.totalSize = g_result.largestSize = 0;
    g_result.largestName[0] = 0;
    for (ULONGLONG i = 0; i < total; i++) {
        if (!g_result.entries[i].name[0]) continue;
        if (g_result.entries[i].flags & 0x02) { g_result.activeDirs++; }
        else {
            g_result.activeFiles++;
            g_result.totalSize += g_result.entries[i].size;
            if (g_result.entries[i].size > g_result.largestSize) {
                g_result.largestSize = g_result.entries[i].size;
                wcscpy(g_result.largestName, g_result.entries[i].name);
            }
        }
    }

    LARGE_INTEGER tEnd; QueryPerformanceCounter(&tEnd);
    g_result.elapsedMs = (double)(tEnd.QuadPart - tStart.QuadPart) * 1000.0 / freq.QuadPart;
    dbg("Scan done in %.0f ms", g_result.elapsedMs);

    PostMessageW(g_hwnd, WM_SCAN_COMPLETE, 0, 0);
    return 0;
}

// ─── Drive list ───
void PopulateDrives(void) {
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(drives & (1 << i))) continue;
        WCHAR root[4] = { (WCHAR)(L'A'+i), L':', L'\\', 0 };
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
        WCHAR label[64]={0}, fs[16]={0};
        GetVolumeInformationW(root, label, 64, NULL, NULL, NULL, fs, 16);
        WCHAR item[128];
        _snwprintf(item, 128, L"%c:  [%s%s%s]", L'A'+i, fs[0]?fs:L"?",
            label[0]?L" - ":L"", label[0]?label:L"");
        int idx = (int)SendMessageW(g_combo, CB_ADDSTRING, 0, (LPARAM)item);
        if (i == 2) SendMessageW(g_combo, CB_SETCURSEL, idx, 0);
    }
}

// ─── TreeView (fast, using child map) ───
static HTREEITEM AddTreeItem(HWND tree, HTREEITEM parent, WCHAR *text, LPARAM lp) {
    TVINSERTSTRUCTW tv = {0};
    tv.hParent = parent; tv.hInsertAfter = TVI_LAST;
    tv.item.mask = TVIF_TEXT | TVIF_PARAM;
    tv.item.pszText = text; tv.item.lParam = lp;
    return (HTREEITEM)SendMessageW(tree, TVM_INSERTITEMW, 0, (LPARAM)&tv);
}

// Compare for qsort: dirs first, then alphabetical
static int cmpChildren(const void *a, const void *b) {
    ULONGLONG ia = *(const ULONGLONG *)a, ib = *(const ULONGLONG *)b;
    BOOL da = (g_result.entries[ia].flags & 0x02) != 0;
    BOOL db = (g_result.entries[ib].flags & 0x02) != 0;
    if (da != db) return da ? -1 : 1;
    return _wcsicmp(g_result.entries[ia].name, g_result.entries[ib].name);
}

void BuildTreeNode(HWND tree, HTREEITEM hParent, ULONGLONG parentIdx, int depth, int maxDepth) {
    if (depth > maxDepth) return;

    CHILD_LIST cl = ChildMapGet(parentIdx);
    if (cl.count == 0) return;

    // Sort
    qsort(cl.arr, cl.count, sizeof(ULONGLONG), cmpChildren);

    int limit = cl.count > 500 ? 500 : cl.count;
    for (int c = 0; c < limit; c++) {
        ULONGLONG idx = cl.arr[c];
        BOOL isDir = (g_result.entries[idx].flags & 0x02) != 0;
        // Skip system metafiles
        if (parentIdx == 5 && g_result.entries[idx].name[0] == L'$') continue;

        WCHAR display[512];
        if (isDir) {
            CHILD_LIST sub = ChildMapGet(idx);
            _snwprintf(display, 512, L"[+] %s  (%d)", g_result.entries[idx].name, sub.count);
            free(sub.arr);
        } else {
            WCHAR sz[32]; FormatSize(g_result.entries[idx].size, sz, 32);
            _snwprintf(display, 512, L"    %s  [%s]", g_result.entries[idx].name, sz);
        }

        HTREEITEM hItem = AddTreeItem(tree, hParent, display, (LPARAM)idx);
        if (isDir && depth < maxDepth)
            BuildTreeNode(tree, hItem, idx, depth + 1, maxDepth);
    }

    if (cl.count > 500) {
        WCHAR more[64]; _snwprintf(more, 64, L"   ... +%d more", cl.count - 500);
        AddTreeItem(tree, hParent, more, 0);
    }
    free(cl.arr);
}

ULONGLONG FindPath(WCHAR *subpath) {
    if (!subpath || !subpath[0]) return 5;
    WCHAR copy[1024]; wcsncpy(copy, subpath, 1023); copy[1023] = 0;
    ULONGLONG cur = 5;
    WCHAR *ctx = NULL, *tok = wcstok(copy, L"\\", &ctx);
    while (tok) {
        CHILD_LIST cl = ChildMapGet(cur);
        ULONGLONG found = (ULONGLONG)-1;
        for (int i = 0; i < cl.count; i++) {
            if (_wcsicmp(g_result.entries[cl.arr[i]].name, tok) == 0) { found = cl.arr[i]; break; }
        }
        free(cl.arr);
        if (found == (ULONGLONG)-1) return 5;
        cur = found;
        tok = wcstok(NULL, L"\\", &ctx);
    }
    return cur;
}

void BuildTreeView(WCHAR *subpath) {
    SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);  // suspend drawing
    SendMessageW(g_tree, TVM_DELETEITEM, 0, (LPARAM)TVI_ROOT);
    if (!g_result.entries) { SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0); return; }

    ULONGLONG rootIdx = FindPath(subpath);
    WCHAR rootLabel[512], dp[8];
    GetWindowTextW(g_combo, dp, 8);
    if (subpath && subpath[0])
        _snwprintf(rootLabel, 512, L"[%c:\\%s]", dp[0], subpath);
    else
        _snwprintf(rootLabel, 512, L"[%c:\\]", dp[0]);

    HTREEITEM hRoot = AddTreeItem(g_tree, TVI_ROOT, rootLabel, (LPARAM)rootIdx);
    dbg("Building tree from idx %llu...", rootIdx);
    BuildTreeNode(g_tree, hRoot, rootIdx, 0, 3);
    dbg("Tree built");

    SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);
    SendMessageW(g_tree, TVM_EXPAND, TVE_EXPAND, (LPARAM)hRoot);
    InvalidateRect(g_tree, NULL, TRUE);
}

// ─── ListView (top files) ───
void BuildListView(void) {
    SendMessageW(g_listView, WM_SETREDRAW, FALSE, 0);
    SendMessageW(g_listView, LVM_DELETEALLITEMS, 0, 0);
    if (!g_result.entries) { SendMessageW(g_listView, WM_SETREDRAW, TRUE, 0); return; }

    typedef struct { ULONGLONG idx, size; } TOP;
    TOP top[30] = {0}; int tc = 0;
    for (ULONGLONG i = 0; i < g_result.entryCount; i++) {
        if (!g_result.entries[i].name[0] || (g_result.entries[i].flags & 0x02)) continue;
        ULONGLONG sz = g_result.entries[i].size;
        if (tc < 30 || sz > top[tc-1].size) {
            if (tc < 30) tc++;
            top[tc-1].idx = i; top[tc-1].size = sz;
            for (int j = tc-1; j > 0 && top[j].size > top[j-1].size; j--) {
                TOP tmp = top[j]; top[j] = top[j-1]; top[j-1] = tmp;
            }
        }
    }

    WCHAR dp[8]; GetWindowTextW(g_combo, dp, 8);
    for (int i = 0; i < tc; i++) {
        ULONGLONG idx = top[i].idx;
        // Build path
        WCHAR path[2048]; path[0] = 0;
        WCHAR parts[32][260]; int pc = 0;
        ULONGLONG cur = idx;
        while (cur != 5 && pc < 32 && g_result.entries[cur].name[0]) {
            wcscpy(parts[pc++], g_result.entries[cur].name);
            cur = g_result.entries[cur].parentRef;
        }
        _snwprintf(path, 2048, L"%c:\\", dp[0]);
        for (int p = pc-1; p >= 0; p--) { wcscat(path, parts[p]); if (p > 0) wcscat(path, L"\\"); }

        WCHAR rank[8]; _snwprintf(rank, 8, L"#%d", i+1);
        LVITEMW lvi = {0}; lvi.mask = LVIF_TEXT; lvi.iItem = i;
        lvi.pszText = rank;
        SendMessageW(g_listView, LVM_INSERTITEMW, 0, (LPARAM)&lvi);
        lvi.iSubItem = 1; lvi.pszText = g_result.entries[idx].name;
        SendMessageW(g_listView, LVM_SETITEMW, 0, (LPARAM)&lvi);
        WCHAR sz[32]; FormatSize(top[i].size, sz, 32);
        lvi.iSubItem = 2; lvi.pszText = sz;
        SendMessageW(g_listView, LVM_SETITEMW, 0, (LPARAM)&lvi);
        lvi.iSubItem = 3; lvi.pszText = path;
        SendMessageW(g_listView, LVM_SETITEMW, 0, (LPARAM)&lvi);
    }

    SendMessageW(g_listView, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_listView, NULL, TRUE);
}

// ─── Custom draw callbacks ───
static LRESULT OnTreeCustomDraw(LPNMTVCUSTOMDRAW pcd) {
    switch (pcd->nmcd.dwDrawStage) {
    case CDDS_PREPAINT: return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT: {
        pcd->clrTextBk = CLR_PANEL;
        WCHAR text[512] = {0};
        TVITEMW tvi = {0}; tvi.mask = TVIF_TEXT;
        tvi.hItem = (HTREEITEM)pcd->nmcd.dwItemSpec;
        tvi.pszText = text; tvi.cchTextMax = 512;
        SendMessageW(g_tree, TVM_GETITEMW, 0, (LPARAM)&tvi);
        pcd->clrText = (wcsstr(text, L"[+]") || wcsstr(text, L"[C") || wcsstr(text, L"[D")) ? CLR_DIR : CLR_FILE;
        return CDRF_NEWFONT;
    }}
    return CDRF_DODEFAULT;
}

static LRESULT OnListCustomDraw(LPNMLVCUSTOMDRAW pcd) {
    switch (pcd->nmcd.dwDrawStage) {
    case CDDS_PREPAINT: return CDRF_NOTIFYITEMDRAW;
    case CDDS_ITEMPREPAINT:
        pcd->clrTextBk = (pcd->nmcd.dwItemSpec % 2) ? CLR_PANEL : RGB(45,45,50);
        pcd->clrText = CLR_TEXT;
        return CDRF_NOTIFYSUBITEMDRAW;
    case CDDS_ITEMPREPAINT | CDDS_SUBITEM:
        if (pcd->iSubItem == 0) pcd->clrText = CLR_ACCENT;
        else if (pcd->iSubItem == 2) pcd->clrText = CLR_SIZE;
        else if (pcd->iSubItem == 3) pcd->clrText = CLR_TEXT_DIM;
        return CDRF_NEWFONT;
    }
    return CDRF_DODEFAULT;
}

// ─── Custom progress bar drawing ───
void DrawProgressBar(HDC hdc, RECT *rc) {
    HBRUSH bg = CreateSolidBrush(CLR_PROGRESS_BG);
    FillRect(hdc, rc, bg); DeleteObject(bg);
    if (g_progressPercent > 0) {
        RECT f = *rc;
        f.right = f.left + (LONG)((f.right - f.left) * g_progressPercent / 100.0);
        HBRUSH fg = CreateSolidBrush(CLR_PROGRESS_FG);
        FillRect(hdc, &f, fg); DeleteObject(fg);
    }
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, CLR_TEXT);
    SelectObject(hdc, g_fontUI);
    DrawTextW(hdc, g_progressText, -1, rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

// ─── WndProc ───
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_bgBrush = CreateSolidBrush(CLR_BG);
        g_panelBrush = CreateSolidBrush(CLR_PANEL);
        g_editBrush = CreateSolidBrush(RGB(50,50,55));

        g_fontUI = CreateFontW(-14,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        g_fontMono = CreateFontW(-13,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Consolas");
        g_fontTitle = CreateFontW(-18,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");
        g_fontBtn = CreateFontW(-14,0,0,0,FW_SEMIBOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Segoe UI");

        // Drive combo
        g_combo = CreateWindowExW(0, L"COMBOBOX", NULL,
            WS_CHILD|WS_VISIBLE|CBS_DROPDOWNLIST, 15, 50, 200, 300, hwnd, (HMENU)IDC_DRIVE_COMBO, NULL, NULL);
        SendMessageW(g_combo, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        // Path edit
        g_pathEdit = CreateWindowExW(0, L"EDIT", L"",
            WS_CHILD|WS_VISIBLE|WS_BORDER|ES_AUTOHSCROLL, 220, 50, 300, 26, hwnd, (HMENU)IDC_PATH_EDIT, NULL, NULL);
        SendMessageW(g_pathEdit, WM_SETFONT, (WPARAM)g_fontUI, TRUE);
        SendMessageW(g_pathEdit, EM_SETCUEBANNER, TRUE, (LPARAM)L"Subpath filter (e.g. Users\\Documents)");

        // Scan button
        g_scanBtn = CreateWindowExW(0, L"BUTTON", L">> Scan MFT",
            WS_CHILD|WS_VISIBLE|BS_OWNERDRAW, 530, 48, 130, 30, hwnd, (HMENU)IDC_SCAN_BTN, NULL, NULL);

        // Stats label
        g_statsLabel = CreateWindowExW(0, L"STATIC", L"Select a drive and click Scan",
            WS_CHILD|WS_VISIBLE|SS_LEFT, 15, 88, 650, 20, hwnd, (HMENU)IDC_STATS_LABEL, NULL, NULL);
        SendMessageW(g_statsLabel, WM_SETFONT, (WPARAM)g_fontUI, TRUE);

        // Progress bar (native)
        g_progress = CreateWindowExW(0, PROGRESS_CLASSW, NULL,
            WS_CHILD|WS_VISIBLE|PBS_SMOOTH, 15, 108, 650, 8, hwnd, (HMENU)IDC_PROGRESS, NULL, NULL);
        SendMessageW(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
        SendMessageW(g_progress, PBM_SETPOS, 0, 0);
        // Dark theme colors
        SendMessageW(g_progress, PBM_SETBARCOLOR, 0, (LPARAM)CLR_ACCENT);
        SendMessageW(g_progress, PBM_SETBKCOLOR, 0, (LPARAM)CLR_PROGRESS_BG);

        // TreeView
        g_tree = CreateWindowExW(0, WC_TREEVIEWW, NULL,
            WS_CHILD|WS_VISIBLE|WS_BORDER|TVS_HASLINES|TVS_HASBUTTONS|TVS_LINESATROOT,
            15, 122, 650, 280, hwnd, (HMENU)IDC_TREE, NULL, NULL);
        SendMessageW(g_tree, WM_SETFONT, (WPARAM)g_fontMono, TRUE);
        TreeView_SetBkColor(g_tree, CLR_PANEL);
        TreeView_SetTextColor(g_tree, CLR_TEXT);

        // ListView
        g_listView = CreateWindowExW(0, WC_LISTVIEWW, NULL,
            WS_CHILD|WS_VISIBLE|WS_BORDER|LVS_REPORT|LVS_SINGLESEL,
            15, 420, 650, 230, hwnd, (HMENU)IDC_LISTVIEW, NULL, NULL);
        SendMessageW(g_listView, WM_SETFONT, (WPARAM)g_fontMono, TRUE);
        ListView_SetBkColor(g_listView, CLR_PANEL);
        ListView_SetTextBkColor(g_listView, CLR_PANEL);
        ListView_SetTextColor(g_listView, CLR_TEXT);
        SendMessageW(g_listView, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT|LVS_EX_DOUBLEBUFFER);

        LVCOLUMNW lvc = {0}; lvc.mask = LVCF_TEXT|LVCF_WIDTH|LVCF_FMT;
        lvc.fmt = LVCFMT_LEFT;
        lvc.pszText = L"#"; lvc.cx = 40;
        SendMessageW(g_listView, LVM_INSERTCOLUMNW, 0, (LPARAM)&lvc);
        lvc.pszText = L"File"; lvc.cx = 200;
        SendMessageW(g_listView, LVM_INSERTCOLUMNW, 1, (LPARAM)&lvc);
        lvc.pszText = L"Size"; lvc.cx = 90; lvc.fmt = LVCFMT_RIGHT;
        SendMessageW(g_listView, LVM_INSERTCOLUMNW, 2, (LPARAM)&lvc);
        lvc.pszText = L"Path"; lvc.cx = 310; lvc.fmt = LVCFMT_LEFT;
        SendMessageW(g_listView, LVM_INSERTCOLUMNW, 3, (LPARAM)&lvc);

        PopulateDrives();
        return 0;
    }

    case WM_SIZE: {
        int w = LOWORD(lParam), h = HIWORD(lParam), m = 15;
        int treeH = (h - 230) / 2;
        int listH = (h - 230) / 2;

        MoveWindow(g_combo, m, 50, 200, 300, TRUE);
        MoveWindow(g_pathEdit, 220, 50, w - 400, 26, TRUE);
        MoveWindow(g_scanBtn, w - 165, 48, 150, 30, TRUE);
        MoveWindow(g_statsLabel, m, 88, w - 2*m, 16, TRUE);
        MoveWindow(g_progress, m, 106, w - 2*m, 8, TRUE);
        MoveWindow(g_tree, m, 120, w - 2*m, treeH, TRUE);
        MoveWindow(g_listView, m, 140 + treeH, w - 2*m, listH, TRUE);

        LONG lvW = w - 2*m - 30;
        ListView_SetColumnWidth(g_listView, 0, 40);
        ListView_SetColumnWidth(g_listView, 1, (int)(lvW * 0.28));
        ListView_SetColumnWidth(g_listView, 2, (int)(lvW * 0.13));
        ListView_SetColumnWidth(g_listView, 3, (int)(lvW * 0.55));

        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdcR = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        int w = rc.right, h = rc.bottom;

        HDC hdc = CreateCompatibleDC(hdcR);
        HBITMAP hbm = CreateCompatibleBitmap(hdcR, w, h);
        HBITMAP hbmOld = (HBITMAP)SelectObject(hdc, hbm);

        FillRect(hdc, &rc, g_bgBrush);

        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, CLR_ACCENT);
        SelectObject(hdc, g_fontTitle);
        RECT tR = {15, 12, rc.right-15, 42};
        DrawTextW(hdc, L"NTFS MFT Scanner", -1, &tR, DT_LEFT|DT_VCENTER|DT_SINGLELINE);

        SetTextColor(hdc, CLR_TEXT_DIM);
        SelectObject(hdc, g_fontUI);
        RECT sR = {200, 12, rc.right-15, 42};
        DrawTextW(hdc, L"Direct disk read  |  C/Win32 API", -1, &sR, DT_LEFT|DT_VCENTER|DT_SINGLELINE);

        // "Top Files" label
        RECT lvR; GetWindowRect(g_listView, &lvR);
        MapWindowPoints(NULL, hwnd, (LPPOINT)&lvR, 2);
        RECT lblR = {15, lvR.top - 18, 300, lvR.top};
        SetTextColor(hdc, CLR_TEXT_DIM);
        DrawTextW(hdc, L"Top 30 Largest Files", -1, &lblR, DT_LEFT|DT_BOTTOM|DT_SINGLELINE);

        // Bottom status bar
        RECT progR = {0, rc.bottom - 26, rc.right, rc.bottom};
        DrawProgressBar(hdc, &progR);

        BitBlt(hdcR, 0, 0, w, h, hdc, 0, 0, SRCCOPY);
        SelectObject(hdc, hbmOld);
        DeleteObject(hbm); DeleteDC(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC h = (HDC)wParam;
        SetBkMode(h, TRANSPARENT);
        SetTextColor(h, CLR_TEXT_DIM);
        return (LRESULT)g_bgBrush;
    }
    case WM_CTLCOLOREDIT: {
        HDC h = (HDC)wParam;
        SetBkColor(h, RGB(50,50,55));
        SetTextColor(h, CLR_TEXT);
        return (LRESULT)g_editBrush;
    }

    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT dis = (LPDRAWITEMSTRUCT)lParam;
        if (dis->CtlID == IDC_SCAN_BTN) {
            HBRUSH br = CreateSolidBrush((dis->itemState & ODS_SELECTED) ? RGB(0,90,180) : CLR_BTN_BG);
            HPEN pen = CreatePen(PS_SOLID, 1, CLR_BTN_BG);
            SelectObject(dis->hDC, br); SelectObject(dis->hDC, pen);
            RoundRect(dis->hDC, dis->rcItem.left, dis->rcItem.top, dis->rcItem.right, dis->rcItem.bottom, 6, 6);
            DeleteObject(br); DeleteObject(pen);
            SetBkMode(dis->hDC, TRANSPARENT);
            SetTextColor(dis->hDC, CLR_BTN_TEXT);
            SelectObject(dis->hDC, g_fontBtn);
            WCHAR txt[64]; GetWindowTextW(dis->hwndItem, txt, 64);
            DrawTextW(dis->hDC, txt, -1, &dis->rcItem, DT_CENTER|DT_VCENTER|DT_SINGLELINE);
            return TRUE;
        }
        break;
    }

    case WM_NOTIFY: {
        LPNMHDR nm = (LPNMHDR)lParam;
        if (nm->hwndFrom == g_tree && nm->code == NM_CUSTOMDRAW)
            return OnTreeCustomDraw((LPNMTVCUSTOMDRAW)lParam);
        if (nm->hwndFrom == g_listView && nm->code == NM_CUSTOMDRAW)
            return OnListCustomDraw((LPNMLVCUSTOMDRAW)lParam);
        break;
    }

    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_SCAN_BTN && !g_scanning) {
            g_scanning = TRUE;
            SetWindowTextW(g_scanBtn, L"Scanning...");
            EnableWindow(g_scanBtn, FALSE);
            g_progressPercent = 0;
            SendMessageW(g_progress, PBM_SETPOS, 0, 0);
            SendMessageW(g_tree, TVM_DELETEITEM, 0, (LPARAM)TVI_ROOT);
            SendMessageW(g_listView, LVM_DELETEALLITEMS, 0, 0);
            SetWindowTextW(g_statsLabel, L"Starting scan...");
            CreateThread(NULL, 0, ScanThread, NULL, 0, NULL);
        }
        return 0;

    case WM_SCAN_PROGRESS:
        SendMessageW(g_progress, PBM_SETPOS, (WPARAM)wParam, 0);
        SetWindowTextW(g_statsLabel, g_progressText);
        return 0;

    case WM_SCAN_COMPLETE: {
        g_scanning = FALSE;
        SetWindowTextW(g_scanBtn, L">> Scan MFT");
        EnableWindow(g_scanBtn, TRUE);
        g_progressPercent = 100;
        SendMessageW(g_progress, PBM_SETPOS, 100, 0);

        WCHAR stats[512], fS[32], dS[32], sS[32], lS[32];
        FormatNumber(g_result.activeFiles, fS, 32);
        FormatNumber(g_result.activeDirs, dS, 32);
        FormatSize(g_result.totalSize, sS, 32);
        FormatSize(g_result.largestSize, lS, 32);
        _snwprintf(stats, 512, L"Done in %.1fs  |  Files: %s  |  Dirs: %s  |  Total: %s  |  Largest: %s (%s)",
            g_result.elapsedMs / 1000.0, fS, dS, sS, g_result.largestName, lS);
        SetWindowTextW(g_statsLabel, stats);

        _snwprintf(g_progressText, 256, L"Scan complete in %.1fs  |  %s files  |  %s  |  MFT Direct Read",
            g_result.elapsedMs / 1000.0, fS, sS);

        WCHAR sub[1024] = {0};
        GetWindowTextW(g_pathEdit, sub, 1024);
        BuildTreeView(sub);
        BuildListView();

        // Repaint bottom bar
        RECT rc; GetClientRect(hwnd, &rc);
        RECT progR = {0, rc.bottom - 26, rc.right, rc.bottom};
        InvalidateRect(hwnd, &progR, FALSE);
        return 0;
    }

    case WM_SCAN_ERROR: {
        g_scanning = FALSE;
        SetWindowTextW(g_scanBtn, L">> Scan MFT");
        EnableWindow(g_scanBtn, TRUE);
        SendMessageW(g_progress, PBM_SETPOS, 0, 0);
        SetWindowTextW(g_statsLabel, (WCHAR *)lParam);
        MessageBoxW(hwnd, (WCHAR *)lParam, L"Scan Error", MB_ICONERROR);
        return 0;
    }

    case WM_ERASEBKGND: return 1;

    case WM_DESTROY:
        if (g_result.entries) free(g_result.entries);
        ChildMapFree();
        DeleteObject(g_fontUI); DeleteObject(g_fontMono);
        DeleteObject(g_fontTitle); DeleteObject(g_fontBtn);
        DeleteObject(g_bgBrush); DeleteObject(g_panelBrush); DeleteObject(g_editBrush);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ─── Entry point ───
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    HINSTANCE hInst = GetModuleHandleW(NULL);
    dbg("Starting MFT GUI...");

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_TREEVIEW_CLASSES|ICC_LISTVIEW_CLASSES|ICC_BAR_CLASSES|ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);
    dbg("Controls initialized");

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = L"MftGuiClass";
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassExW(&wc);

    int sW = GetSystemMetrics(SM_CXSCREEN), sH = GetSystemMetrics(SM_CYSCREEN);
    g_hwnd = CreateWindowExW(0, L"MftGuiClass", L"MFT Scanner - NTFS Direct Read",
        WS_OVERLAPPEDWINDOW, (sW-720)/2, (sH-780)/2, 720, 780, NULL, NULL, hInst, NULL);

    if (!g_hwnd) { dbg("CreateWindow failed: %lu", GetLastError()); return 1; }
    dbg("Window created");

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
