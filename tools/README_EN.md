# MFT Tools - C/Win32 API NTFS Direct Read

Pure C + Windows API implementation of the same MFT logic as the Node.js version (`disk-analyzer/mft-scanner.js`). No FFI overhead — direct NTFS MFT reading.

## Tools

| File | Type | Description |
|------|------|-------------|
| `mft_test.c` | CLI | Console-based MFT reader. Outputs scan results as text |
| `mft_gui.c` | GUI | Win32 API native GUI with TreeView + ListView + progress bar |

## Build

```powershell
cd tools

# clang (Anaconda/LLVM)
clang mft_test.c -o mft_test.exe -D_CRT_SECURE_NO_WARNINGS
clang mft_gui.c -o mft_gui.exe -lcomctl32 -lgdi32 -lcomdlg32 -luser32 -lkernel32 -lole32 -D_CRT_SECURE_NO_WARNINGS -O2

# gcc (MinGW)
gcc mft_test.c -o mft_test.exe
gcc mft_gui.c -o mft_gui.exe -lcomctl32 -lgdi32 -lcomdlg32

# MSVC
cl mft_test.c
cl mft_gui.c /link comctl32.lib gdi32.lib comdlg32.lib user32.lib
```

## Run (Administrator Required)

```powershell
# CLI version
.\mft_test.exe C                     # Full C: drive
.\mft_test.exe C "temp\claude"       # Specific path tree output

# GUI version
.\mft_gui.exe                        # Or right-click → Run as administrator
```

---

## mft_test.c — Detailed Walkthrough

### Execution Flow

```
main()
 │
 ├─ Phase 1: CreateFileW("\\.\C:")              → Volume handle
 │
 ├─ Phase 2: DeviceIoControl(VOLUME_DATA)       → MFT location, record size
 │
 ├─ Phase 3: ReadFile(Record 0)                 → Data Runs (MFT fragment map)
 │            parse_data_runs()                    Discover 11 fragments
 │
 ├─ Phase 4: for each fragment:
 │              ReadFile(4MB) x ~420             → Bulk read entire MFT
 │              parse_record() x 1,683,200       → Extract name, size, parent
 │
 ├─ print_stats()                               → File/dir count, largest file
 │
 └─ find_path() + print_children()              → Print tree for given path
```

### Phase 1: Open Volume (`open_volume`)

```c
sprintf(path, "\\\\.\\%c:", driveLetter);   // → "\\.\C:"
g_volume = CreateFileA(path, GENERIC_READ, ...);
```

`\\.\C:` is the Windows path to **open a volume device in raw mode**. This bypasses the filesystem and gives direct access to disk sectors. **Administrator privileges required** — regular users get error 5 (ACCESS_DENIED).

### Phase 2: NTFS Volume Data (`read_volume_data`)

```c
DeviceIoControl(g_volume, FSCTL_GET_NTFS_VOLUME_DATA, ...)
```

Asks the kernel for NTFS volume metadata:

```
BytesPerCluster:    4096         ← 1 cluster = 4KB
BytesPerRecord:     1024         ← 1 MFT record = 1KB
MftStartLcn:        786432       ← MFT start position (Logical Cluster Number)
MftValidDataLength: 1,723,596,800  ← Total MFT size (~1.7GB)
```

**Physical MFT location**: `LCN 786432 × 4096 = 3,221,225,472 bytes (at ~3GB from disk start)`

**Total records**: `1,723,596,800 / 1024 = 1,683,200`

### Phase 3: Read Record 0 + Parse Data Runs

```c
seekPos.QuadPart = g_mftStartLcn * g_bytesPerCluster;  // Seek to 3GB mark
SetFilePointerEx(g_volume, seekPos, ...);               // Move disk head
ReadFile(g_volume, record, 1024, ...);                  // Read 1024 bytes
```

**MFT Record 0 = the $MFT file itself**. Its `$DATA` attribute contains the Data Runs — a map of where MFT fragments are scattered on disk.

#### Data Runs Encoding

```
Binary:  31 E0 C7 00 0C 00 00
         ^^
         Header byte
```

```c
UCHAR header = runData[offset++];        // 0x31
int lenSize = header & 0x0F;             // 1 → cluster count field is 1 byte
int offSize = (header >> 4) & 0x0F;      // 3 → LCN offset field is 3 bytes
```

- Lower 4 bits = cluster count field length
- Upper 4 bits = LCN offset field length (signed, relative to previous LCN)

```c
LONGLONG lcn = prevLcn + lcnOffset;  // Absolute LCN = previous + relative
```

Example result:
```
Run  1: LCN    786,432  x  51,232 clusters (200MB)
Run  2: LCN 19,073,891  x  51,229 clusters (200MB)
...11 fragments = ~1.7GB total
```

### Phase 4: Read All MFT Records + Parse

```c
for (each data run) {                                   // 11 fragments
    while (bytes remaining in run) {
        SetFilePointerEx(run.lcn * 4096 + offset);     // Seek to disk position
        ReadFile(buffer, 4MB);                          // Bulk read 4MB

        for (each 1024-byte record in 4MB) {            // ~4096 records/chunk
            parse_record(buffer + i*1024, recordIndex);
        }
    }
}
```

#### `parse_record` — Single Record Parsing

```
MFT Record 1024 bytes:
┌─────────┬───────────┬───────────┬──────────┬─────────┬──────┐
│ Record  │$STD_INFO  │$FILE_NAME │  $DATA   │$FILE_NAME│ 0xFF│
│ Header  │ (0x10)    │ (0x30)    │ (0x80)   │ (0x30)  │ END │
└─────────┴───────────┴───────────┴──────────┴─────────┴──────┘
```

1. **Verify signature**: Skip if not `"FILE"`
2. **Check in-use flag**: Skip if `!(flags & 0x01)` (deleted file)
3. **Apply fixup corrections**: Restore original bytes at sector boundaries
4. **Walk attributes**:
   - `0x30` ($FILE_NAME) → filename (UTF-16), parent directory MFT reference
   - `0x80` ($DATA) → file size

```c
// Extract from $FILE_NAME
parentRef = fn->parentRef & 0x0000FFFFFFFFFFFF;  // Lower 48 bits only (upper 16 = sequence#)
WideCharToMultiByte(fn->name → bestName);        // UTF-16 → UTF-8

// Prefer Win32 name (type 1,3) over DOS 8.3 name (type 2)
if (fn->nameType != 2 || bestNameType < 0) { ... }
```

#### Fixup Correction

```c
void apply_fixups(UCHAR *record) {
    USHORT *fixupArray = (USHORT *)(record + hdr->fixupOffset);
    for (i = 1; i < hdr->fixupCount; i++) {
        int pos = i * 512 - 2;              // Last 2 bytes of each sector
        *(USHORT *)(record + pos) = fixupArray[i];  // Restore original value
    }
}
```

NTFS overwrites the last 2 bytes of each 512-byte sector with a signature for error detection. When reading, verify the signature matches, then restore the original values to parse the record correctly.

### Path Navigation (`find_path`)

```c
ULONGLONG current = 5;  // NTFS root directory = always MFT Record #5

// "temp\claude" → strtok → ["temp", "claude"]
// Find "temp": entry where parentRef == 5 and name == "temp"
// Find "claude": entry where parentRef == temp's index and name == "claude"
```

### Sample Output

```
=== NTFS Volume Data ===
  Bytes/Cluster:      4096
  Bytes/MFT Record:   1024
  MFT Start LCN:      786432
  Total MFT Records:  1,683,200
  Volume Size:        476.4 GB

MFT Data Runs (fragments on disk):
  Run  1: LCN       786432,    51232 clusters (200.1 MB)
  Run  2: LCN     19073891,    51229 clusters (200.1 MB)
  ...

  MFT read+parse time: 2847.3 ms (2.8 sec)

=== Volume Statistics ===
  Active files:       1,234,567
  Active directories: 189,012
  Largest file:       pagefile.sys (8.00 GB)
```

---

## mft_gui.c — Detailed Walkthrough

Win32 API native GUI version. Same MFT parsing logic as `mft_test.c` with a graphical interface.

### Architecture

```
┌─────────────────────────────────────────────────────────┐
│  main()                                                 │
│  ├─ InitCommonControlsEx() — Register TreeView, ListView│
│  ├─ RegisterClassExW() — Register window class          │
│  ├─ CreateWindowExW() — Create main window              │
│  └─ GetMessageW() loop — Event processing               │
│                                                         │
│  WndProc()                                              │
│  ├─ WM_CREATE → Create controls (combo, button, tree,..)│
│  ├─ WM_COMMAND → Scan button → CreateThread(ScanThread) │
│  ├─ WM_SCAN_PROGRESS → Update progress bar              │
│  ├─ WM_SCAN_COMPLETE → BuildTreeView() + BuildListView()│
│  ├─ WM_PAINT → Double-buffered flicker-free rendering   │
│  └─ WM_SIZE → Responsive layout                         │
│                                                         │
│  ScanThread() (background)                              │
│  ├─ CreateFileW("\\.\C:") → Open volume                 │
│  ├─ DeviceIoControl() → NTFS metadata                   │
│  ├─ ReadFile() x 420 → Bulk read MFT                    │
│  ├─ ChildMapBuild() → Build hash map index              │
│  └─ PostMessageW(WM_SCAN_COMPLETE)                      │
└─────────────────────────────────────────────────────────┘
```

### GUI Layout

```
┌──────────────────────────────────────────────────────┐
│  NTFS MFT Scanner    Direct disk read | C/Win32 API  │
├──────────────────────────────────────────────────────┤
│  [C: [NTFS] ▼]  [Users\Documents      ]  [>> Scan]  │
│  ████████████████████████ 100%                       │  ← PROGRESS_CLASS
│  Done in 3.1s | Files: 1,234,567 | Dirs: 189,012    │
├──────────────────────────────────────────────────────┤
│  [C:\]                                    TreeView   │
│  ├── [+] Users (1,234)                               │
│  │   ├── [+] Documents (456)                         │
│  │   │   ├──     report.docx  [2.3 MB]              │
│  │   │   └──     data.xlsx    [15.1 MB]             │
│  │   └── [+] Downloads (789)                         │
│  └── [+] Windows (12,345)                            │
├──────────────────────────────────────────────────────┤
│  Top 30 Largest Files                    ListView    │
│  #  │ File              │    Size │ Path             │
│  #1 │ pagefile.sys      │ 8.00 GB│ C:\pagefile.sys  │
│  #2 │ hiberfil.sys      │ 6.40 GB│ C:\hiberfil.sys  │
├──────────────────────────────────────────────────────┤
│  ████████████ Scan complete in 3.1s | 1.2M files     │  ← Custom status bar
└──────────────────────────────────────────────────────┘
```

### Key Techniques

#### 1. Background Thread Scanning

```c
CreateThread(NULL, 0, ScanThread, NULL, 0, NULL);
```

MFT reading runs on a separate thread so the UI message loop doesn't block. Progress is communicated via asynchronous messages:

```c
PostMessageW(g_hwnd, WM_SCAN_PROGRESS, (WPARAM)percent, 0);
```

#### 2. Hash Map Child Index (`CHILD_MAP`)

The biggest bottleneck in tree building is "find children of this folder":

```
Before (O(n²)):  Linear scan of 1.6M entries per tree node
After  (O(n)):   Hash map lookup — instant
```

```c
typedef struct {
    CHILD_NODE **buckets;   // Hash key = parentRef
    CHILD_NODE *pool;       // Memory pool (single malloc)
} CHILD_MAP;

// Build: O(n) — once after scan
for (i = 0; i < count; i++) {
    bucket = entries[i].parentRef % bucketCount;
    node->next = buckets[bucket];
    buckets[bucket] = node;
}

// Lookup: O(children count) — per tree node
CHILD_LIST ChildMapGet(parentIdx);
```

#### 3. Double-Buffered Rendering

```c
case WM_PAINT: {
    HDC hdcReal = BeginPaint(hwnd, &ps);
    HDC hdc = CreateCompatibleDC(hdcReal);           // Offscreen DC
    HBITMAP hbm = CreateCompatibleBitmap(hdcReal, w, h);
    SelectObject(hdc, hbm);

    FillRect(hdc, &rc, g_bgBrush);                  // Draw to offscreen
    DrawTextW(hdc, L"NTFS MFT Scanner", ...);
    DrawProgressBar(hdc, &progRc);

    BitBlt(hdcReal, 0, 0, w, h, hdc, 0, 0, SRCCOPY); // Single blit to screen
    DeleteObject(hbm); DeleteDC(hdc);
}
```

#### 4. Batch TreeView/ListView Updates

```c
SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);  // Suspend rendering
// ... add hundreds of items ...
SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);   // Resume → single render
```

#### 5. 100ms Progress Throttling

```c
DWORD now = GetTickCount();
if (now - lastTick > 100) {  // Update UI at most every 100ms
    PostMessageW(g_hwnd, WM_SCAN_PROGRESS, percent, 0);
    lastTick = now;
}
```

---

## Node.js vs C Comparison

| | Node.js (`mft-scanner.js`) | C (`mft_test.c`) |
|---|---|---|
| Windows API calls | Koffi FFI → kernel32.dll | Direct calls |
| Memory management | V8 GC + Buffer | malloc/free |
| Strings | JavaScript String (UTF-16) | WCHAR / UTF-8 conversion |
| Binary parsing | `Buffer.readUInt32LE()` etc. | Struct casting + pointers |
| UI | Web browser (HTML/CSS/JS) | Win32 API (TreeView, ListView) |
| Dependencies | express, koffi, node_modules | None (Windows SDK only) |
| Build size | ~150MB (node_modules) | ~160KB (single exe) |
| Scan speed | ~3s | ~2.8s (no FFI overhead) |

## Struct Layout Reference

### MFT_RECORD_HEADER

```
Offset  Size  Field
0x00    4     signature ("FILE")
0x04    2     fixupOffset
0x06    2     fixupCount
0x08    8     logSequence
0x10    2     sequenceNumber
0x12    2     hardLinkCount
0x14    2     firstAttrOffset ← First attribute starts here
0x16    2     flags (0x01=in_use, 0x02=directory)
0x18    4     usedSize
0x1C    4     allocatedSize
0x20    8     baseRecord
0x28    2     nextAttrId
```

### ATTR_HEADER (Resident)

```
Offset  Size  Field
0x00    4     type (0x10, 0x30, 0x80, 0xFFFFFFFF=end)
0x04    4     length
0x08    1     nonResident (0=resident, 1=non-resident)
0x09    1     nameLength
0x0A    2     nameOffset
0x0C    2     flags
0x0E    2     attrId
0x10    4     valueLength    ← Data size (resident)
0x14    2     valueOffset    ← Data start (resident)
```

### FILE_NAME_ATTR

```
Offset  Size  Field
0x00    8     parentRef (lower 48 bits = parent MFT #)
0x08    8     createTime
0x10    8     modifyTime
...
0x40    8     realSize
0x48    4     flags
0x4C    4     reparseValue
0x50    1     nameLength (character count)
0x51    1     nameType (0=POSIX, 1=Win32, 2=DOS, 3=Win32+DOS)
0x52    var   name (UTF-16LE)
```
