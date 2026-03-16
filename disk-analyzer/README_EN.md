# Disk Analyzer - NTFS MFT Direct Read

A WizTree-inspired disk space analyzer that reads the NTFS Master File Table (MFT) directly, scanning millions of files in seconds.

## How It Works

### MFT Scan (Administrator Required)

Traditional `fs.readdir` + `fs.stat` makes one syscall per file. With 1 million files, that's 1 million syscalls — taking minutes.

The MFT approach is fundamentally different:

```
readdir approach:                      MFT approach:
  fs.readdir("C:\")       x1           CreateFileW("\\.\C:")     x1
  fs.lstat("file1.txt")   x1           DeviceIoControl(VOL_DATA) x1
  fs.lstat("file2.txt")   x1           ReadFile(4MB chunk)       x420
  ...                      x1,000,000

  Total: ~1,000,000 syscalls            Total: ~422 syscalls
  Time:  minutes                        Time:  ~3 seconds
```

NTFS stores all file metadata (name, size, parent directory, modification time) in a single table called the **MFT**. By reading this table in bulk and parsing the binary records directly in JavaScript, we reduce syscalls from millions to hundreds.

### Scan Flow (4 Phases)

```
Client (Browser)           Server (Node.js)            Windows Kernel            NTFS Disk
────────────────           ────────────────            ──────────────            ─────────

GET /api/scan?path=C:\ ──> 1. CreateFileW("\\.\C:")  ──> Open volume handle
                           2. DeviceIoControl()       ──> Query MFT location/size
                              (FSCTL_GET_NTFS_VOLUME_DATA)

SSE: "Reading MFT..."  <── 3. ReadFile(Record 0)     ──> Get MFT fragment map
                              Parse Data Runs
                              (where MFT fragments
                               are scattered on disk)

SSE: "500,000/1.6M"    <── 4. ReadFile(4MB) x 420    ──> Bulk read MFT
                              Parse each 1024-byte record    ┌──────────┐
                              - Verify "FILE" signature      │MFT Record│
                              - Apply fixup corrections      │1024 bytes│
                              - $FILE_NAME → name, parent    │          │
                              - $DATA → file size            └──────────┘

SSE: complete           <── Build tree + compute stats
  {tree, topFiles,          Link parent-child via parentRef
   extensions, "MFT"}       Extract subtree for requested path
```

### Fallback (No Admin)

Without administrator privileges, the scanner automatically falls back to recursive `fs.readdir` + `fs.stat`. Slower, but works without elevation.

## MFT Record Structure

```
MFT Record (1024 bytes):
┌─────────────┬──────────────────┬──────────────────┬─────────────┬──────┐
│ Record      │ $STANDARD_INFO   │ $FILE_NAME       │ $DATA       │ 0xFF │
│ Header      │ (0x10)           │ (0x30)           │ (0x80)      │ END  │
│             │                  │                  │             │      │
│ "FILE"      │ Modified time    │ Filename (UTF-16)│ File size   │      │
│ flags       │                  │ Parent MFT ref # │ Data Runs   │      │
│ usedSize    │                  │ nameType(Win32/  │ (if non-    │      │
│             │                  │  DOS 8.3)        │  resident)  │      │
└─────────────┴──────────────────┴──────────────────┴─────────────┴──────┘
```

### Key Attributes

| Attribute | Type Code | Extracted Data |
|-----------|-----------|----------------|
| `$STANDARD_INFORMATION` | `0x10` | Modification time |
| `$FILE_NAME` | `0x30` | Filename, parent directory ref, name type |
| `$DATA` | `0x80` | File size (resident: valueLength, non-resident: realSize) |

### Fixup Mechanism

NTFS overwrites the last 2 bytes of each sector (512 bytes) with a signature for error detection. When reading, we verify the signature matches, then restore the original values so the record can be parsed correctly.

```
┌─── Sector 0 (512B) ──┬─── Sector 1 (512B) ──┐
│ ...data...   │ SIG   │ ...data...   │ SIG   │
│              │ (2B)  │              │ (2B)  │
└──────────────┴───────┴──────────────┴───────┘
        Restore from            Restore from
        fixupArray[1]           fixupArray[2]
```

### Data Runs (MFT Fragment Map)

The MFT is a ~1.7GB file that can't fit in contiguous space, so it's scattered across multiple disk fragments. Record 0's `$DATA` attribute encodes this fragment list:

```
Binary: 31 E0 C7 00 0C 00 00 ...
        ^^
        Header byte: lower 4 bits = length field size
                     upper 4 bits = offset field size

Result:
  Run 1: LCN    786,432  x  51,232 clusters = 200MB (at disk offset ~3GB)
  Run 2: LCN 19,073,891  x  51,229 clusters = 200MB (at disk offset ~73GB)
  ...11 fragments = ~1.7GB total
```

## Tech Stack

| Component | Technology |
|-----------|-----------|
| Backend | Node.js + Express |
| MFT Access | [Koffi](https://koffi.dev/) (FFI) → `kernel32.dll` (`CreateFileW`, `DeviceIoControl`, `ReadFile`) |
| Frontend | Vanilla HTML/CSS/JS |
| Communication | Server-Sent Events (SSE) real-time streaming |
| Visualization | Canvas-based Treemap |

## Getting Started

```bash
cd disk-analyzer
npm install

# Regular user (readdir fallback)
npm start

# Administrator (MFT direct read) — recommended
# In admin PowerShell:
node server.js
```

Open `http://localhost:3000` in your browser.

## API

### `GET /api/drives`

Returns available drive list.

```json
[{"letter":"C","path":"C:\\"},{"letter":"D","path":"D:\\"}]
```

### `GET /api/scan?path=C:\`

Streams scan progress and results via SSE.

```
event: progress
data: {"files":0,"dirs":0,"currentPath":"Reading NTFS Master File Table...","mft":true}

event: progress
data: {"files":1683200,"dirs":0,"currentPath":"Reading MFT... 1,683,200 / 1,683,200 records","mft":true}

event: complete
data: {"tree":{...},"topFiles":[...],"extensions":[...],"scanMethod":"MFT","elapsed":"3.1"}
```

## File Structure

```
disk-analyzer/
├── server.js           Express server + SSE scan endpoint
├── mft-scanner.js      NTFS MFT direct reader (Koffi FFI → kernel32.dll)
├── package.json        Dependencies: express, koffi
└── public/
    ├── index.html      UI shell (tabbed interface, dual panes)
    ├── css/style.css   Dark theme styling
    └── js/app.js       Frontend logic (tree, treemap, search)
```
