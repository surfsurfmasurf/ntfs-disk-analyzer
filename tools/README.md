# MFT Tools - C/Win32 API NTFS 직접 읽기

Node.js 버전(`disk-analyzer/mft-scanner.js`)과 동일한 로직을 순수 C + Windows API로 구현한 도구입니다. FFI 오버헤드 없이 NTFS MFT를 직접 읽습니다.

## 도구 목록

| 파일 | 유형 | 설명 |
|------|------|------|
| `mft_test.c` | CLI | 콘솔 기반 MFT 리더. 스캔 결과를 텍스트로 출력 |
| `mft_gui.c` | GUI | Win32 API 네이티브 GUI. TreeView + ListView + 프로그레스 바 |

## 빌드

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

## 실행 (관리자 권한 필수)

```powershell
# CLI 버전
.\mft_test.exe C                     # C 드라이브 전체
.\mft_test.exe C "temp\claude"       # 특정 경로 트리 출력

# GUI 버전
.\mft_gui.exe                        # 또는 우클릭 → 관리자 권한으로 실행
```

---

## mft_test.c — 상세 설명

### 전체 실행 흐름

```
main()
 │
 ├─ Phase 1: CreateFileW("\\.\C:")              → 볼륨 핸들
 │
 ├─ Phase 2: DeviceIoControl(VOLUME_DATA)       → MFT 위치, 레코드 크기
 │
 ├─ Phase 3: ReadFile(Record 0)                 → Data Runs (MFT 조각 지도)
 │            parse_data_runs()                    11개 조각 파악
 │
 ├─ Phase 4: for 각 조각:
 │              ReadFile(4MB) × ~420회           → 전체 MFT 벌크 읽기
 │              parse_record() × 1,683,200회     → 이름, 크기, 부모 추출
 │
 ├─ print_stats()                               → 파일/폴더 수, 최대 파일
 │
 └─ find_path() + print_children()              → 지정 경로 트리 출력
```

### Phase 1: 볼륨 열기 (`open_volume`)

```c
sprintf(path, "\\\\.\\%c:", driveLetter);   // → "\\.\C:"
g_volume = CreateFileA(path, GENERIC_READ, ...);
```

`\\.\C:`는 Windows에서 **볼륨 디바이스를 raw로 여는 경로**입니다. 파일시스템을 거치지 않고 디스크 섹터에 직접 접근합니다. **관리자 권한 필수** — 일반 유저로 열면 에러 5(ACCESS_DENIED).

### Phase 2: NTFS 볼륨 데이터 조회 (`read_volume_data`)

```c
DeviceIoControl(g_volume, FSCTL_GET_NTFS_VOLUME_DATA, ...)
```

커널에게 "이 NTFS 볼륨의 메타데이터 알려줘"라고 요청합니다. 반환 정보:

```
BytesPerCluster:    4096         ← 클러스터 1개 = 4KB
BytesPerRecord:     1024         ← MFT 레코드 1개 = 1KB
MftStartLcn:        786432       ← MFT 시작 위치 (Logical Cluster Number)
MftValidDataLength: 1,723,596,800  ← MFT 전체 크기 (~1.7GB)
```

**MFT 물리적 위치 계산**: `LCN 786432 × 4096 = 3,221,225,472 bytes (디스크 3GB 지점)`

**총 레코드 수**: `1,723,596,800 / 1024 = 1,683,200개`

### Phase 3: Record 0 읽기 + Data Runs 파싱

```c
seekPos.QuadPart = g_mftStartLcn * g_bytesPerCluster;  // 3GB 지점으로
SetFilePointerEx(g_volume, seekPos, ...);               // 디스크 헤드 이동
ReadFile(g_volume, record, 1024, ...);                  // 1024바이트 읽기
```

**MFT Record 0 = $MFT 파일 자기 자신**입니다. 이 레코드의 `$DATA` 속성에 MFT가 디스크에 어떻게 조각나 있는지(Data Runs) 지도가 인코딩되어 있습니다.

#### Data Runs 인코딩

```
바이너리:  31 E0 C7 00 0C 00 00
           ^^
           헤더 바이트
```

```c
UCHAR header = runData[offset++];        // 0x31
int lenSize = header & 0x0F;             // 1 → 클러스터 수 필드가 1바이트
int offSize = (header >> 4) & 0x0F;      // 3 → LCN 오프셋 필드가 3바이트
```

- 하위 4비트 = 클러스터 수 필드 길이
- 상위 4비트 = LCN 오프셋 필드 길이 (부호 있음, 이전 LCN 기준 상대값)

```c
LONGLONG lcn = prevLcn + lcnOffset;  // 절대 LCN = 이전 + 상대
```

결과 예시:
```
Run  1: LCN    786,432  ×  51,232 clusters (200MB)
Run  2: LCN 19,073,891  ×  51,229 clusters (200MB)
...총 11개 조각 = ~1.7GB
```

### Phase 4: 전체 MFT 읽기 + 레코드 파싱

```c
for (각 data run) {                                    // 11개 조각
    while (run 안에서 읽을 게 남음) {
        SetFilePointerEx(run.lcn × 4096 + offset);    // 디스크 위치로 이동
        ReadFile(buffer, 4MB);                         // 4MB 벌크 읽기

        for (4MB 안의 각 1024바이트 레코드) {           // ~4096개/청크
            parse_record(buffer + i*1024, recordIndex);
        }
    }
}
```

#### `parse_record` — 단일 레코드 파싱

```
MFT Record 1024 bytes:
┌─────────┬───────────┬───────────┬──────────┬─────────┬──────┐
│ Record  │$STD_INFO  │$FILE_NAME │  $DATA   │$FILE_NAME│ 0xFF│
│ Header  │ (0x10)    │ (0x30)    │ (0x80)   │ (0x30)  │ END │
└─────────┴───────────┴───────────┴──────────┴─────────┴──────┘
```

1. **시그니처 확인**: `"FILE"` 아니면 스킵
2. **사용 중인지 확인**: `flags & 0x01` 아니면 스킵 (삭제된 파일)
3. **Fixup 보정**: 각 섹터 경계의 마지막 2바이트를 원래 값으로 복원
4. **속성 순회**:
   - `0x30` ($FILE_NAME) → 파일 이름(UTF-16), 부모 폴더 MFT 번호
   - `0x80` ($DATA) → 파일 크기

```c
// $FILE_NAME에서 추출
parentRef = fn->parentRef & 0x0000FFFFFFFFFFFF;  // 하위 48비트만 (상위 16비트는 시퀀스 번호)
WideCharToMultiByte(fn->name → bestName);        // UTF-16 → UTF-8

// DOS 8.3 이름(type 2)보다 Win32 이름(type 1,3) 우선
if (fn->nameType != 2 || bestNameType < 0) { ... }
```

#### Fixup 보정

```c
void apply_fixups(UCHAR *record) {
    USHORT *fixupArray = (USHORT *)(record + hdr->fixupOffset);
    for (i = 1; i < hdr->fixupCount; i++) {
        int pos = i * 512 - 2;              // 각 섹터의 마지막 2바이트
        *(USHORT *)(record + pos) = fixupArray[i];  // 원래 값 복원
    }
}
```

NTFS는 디스크 오류 감지를 위해 각 512바이트 섹터의 마지막 2바이트를 시그니처로 덮어씁니다. 읽을 때 시그니처가 일치하면 정상, 아니면 손상. 이후 원래 값을 복원해야 레코드를 정상 파싱할 수 있습니다.

### 경로 탐색 (`find_path`)

```c
ULONGLONG current = 5;  // NTFS 루트 디렉터리 = 항상 MFT Record #5

// "temp\claude" → strtok → ["temp", "claude"]
// "temp" 찾기: parentRef == 5 이고 이름이 "temp"인 레코드
// "claude" 찾기: parentRef == temp의 인덱스이고 이름이 "claude"인 레코드
```

### 출력 예시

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

--- Tree: C:\temp\claude (max depth 3) ---
[DIR]  danceofFire
  [DIR]  disk-analyzer
         server.js  (12.3 KB)
         mft-scanner.js  (28.1 KB)
  [DIR]  tools
         mft_test.c  (15.2 KB)
```

---

## mft_gui.c — 상세 설명

Win32 API 네이티브 GUI 버전입니다. `mft_test.c`와 동일한 MFT 파싱 로직에 GUI를 입혔습니다.

### 아키텍처

```
┌─────────────────────────────────────────────────────────┐
│  main()                                                 │
│  ├─ InitCommonControlsEx() — TreeView, ListView 등록    │
│  ├─ RegisterClassExW() — 윈도우 클래스 등록              │
│  ├─ CreateWindowExW() — 메인 윈도우 생성                 │
│  └─ GetMessageW() 루프 — 이벤트 처리                    │
│                                                         │
│  WndProc()                                              │
│  ├─ WM_CREATE → 컨트롤 생성 (콤보박스, 버튼, 트리, 리스트)│
│  ├─ WM_COMMAND → Scan 버튼 → CreateThread(ScanThread)   │
│  ├─ WM_SCAN_PROGRESS → 프로그레스 바 업데이트            │
│  ├─ WM_SCAN_COMPLETE → BuildTreeView() + BuildListView()│
│  ├─ WM_PAINT → 더블 버퍼링으로 깜박임 없는 렌더링        │
│  └─ WM_SIZE → 리사이즈 대응                              │
│                                                         │
│  ScanThread() (백그라운드)                               │
│  ├─ CreateFileW("\\.\C:") → 볼륨 열기                   │
│  ├─ DeviceIoControl() → NTFS 메타데이터                  │
│  ├─ ReadFile() × 420 → MFT 벌크 읽기                    │
│  ├─ ChildMapBuild() → 해시맵 인덱스 구축                 │
│  └─ PostMessageW(WM_SCAN_COMPLETE)                      │
└─────────────────────────────────────────────────────────┘
```

### GUI 구성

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
│  ████████████ Scan complete in 3.1s | 1.2M files     │  ← 커스텀 상태바
└──────────────────────────────────────────────────────┘
```

### 핵심 기법

#### 1. 백그라운드 스레드 스캔

```c
CreateThread(NULL, 0, ScanThread, NULL, 0, NULL);
```

MFT 읽기는 별도 스레드에서 실행 → UI 메시지 루프가 멈추지 않음.
스레드에서 UI로 진행 상황 알림:

```c
PostMessageW(g_hwnd, WM_SCAN_PROGRESS, (WPARAM)percent, 0);  // 비동기 메시지
```

#### 2. 해시맵 자식 인덱스 (`CHILD_MAP`)

트리 빌드에서 가장 큰 병목은 "이 폴더의 자식 찾기"입니다:

```
이전 (O(n²)):  노드마다 160만개 전체 스캔
이후 (O(n)):   해시맵으로 즉시 조회
```

```c
typedef struct {
    CHILD_NODE **buckets;   // parentRef를 해시키로 사용
    CHILD_NODE *pool;       // 메모리 풀 (malloc 1회)
} CHILD_MAP;

// 구축: O(n) — 스캔 직후 1회
for (i = 0; i < count; i++) {
    bucket = entries[i].parentRef % bucketCount;
    node->next = buckets[bucket];
    buckets[bucket] = node;
}

// 조회: O(자식 수) — 트리 노드마다
CHILD_LIST ChildMapGet(parentIdx) {
    bucket = parentIdx % bucketCount;
    // bucket의 링크드 리스트에서 parentRef가 일치하는 것만 수집
}
```

#### 3. 더블 버퍼링 렌더링

```c
case WM_PAINT: {
    HDC hdcReal = BeginPaint(hwnd, &ps);
    HDC hdc = CreateCompatibleDC(hdcReal);           // 오프스크린 DC
    HBITMAP hbm = CreateCompatibleBitmap(hdcReal, w, h);
    SelectObject(hdc, hbm);

    FillRect(hdc, &rc, g_bgBrush);                  // 오프스크린에 그리기
    DrawTextW(hdc, L"NTFS MFT Scanner", ...);
    DrawProgressBar(hdc, &progRc);

    BitBlt(hdcReal, 0, 0, w, h, hdc, 0, 0, SRCCOPY); // 한번에 화면에 복사
    DeleteObject(hbm); DeleteDC(hdc);
}
```

#### 4. TreeView/ListView 일괄 갱신

```c
SendMessageW(g_tree, WM_SETREDRAW, FALSE, 0);  // 렌더링 중단
// ... 수백 개 항목 추가 ...
SendMessageW(g_tree, WM_SETREDRAW, TRUE, 0);   // 렌더링 재개 → 한번에 그리기
```

#### 5. 프로그레스 바 100ms 스로틀링

```c
DWORD now = GetTickCount();
if (now - lastTick > 100) {  // 100ms마다만 UI 업데이트
    PostMessageW(g_hwnd, WM_SCAN_PROGRESS, percent, 0);
    lastTick = now;
}
```

---

## Node.js vs C 비교

| | Node.js (`mft-scanner.js`) | C (`mft_test.c`) |
|---|---|---|
| Windows API 호출 | Koffi FFI → kernel32.dll | 직접 호출 |
| 메모리 관리 | V8 GC + Buffer | malloc/free |
| 문자열 | JavaScript String (UTF-16) | WCHAR / UTF-8 변환 |
| 바이너리 파싱 | `Buffer.readUInt32LE()` 등 | 구조체 캐스팅 + 포인터 |
| UI | 웹 브라우저 (HTML/CSS/JS) | Win32 API (TreeView, ListView) |
| 의존성 | express, koffi, node_modules | 없음 (Windows SDK만) |
| 빌드 크기 | ~150MB (node_modules) | ~160KB (단일 exe) |
| 스캔 속도 | ~3초 | ~2.8초 (FFI 오버헤드 없음) |

## 구조체 레이아웃 참고

### MFT_RECORD_HEADER

```
오프셋  크기  필드
0x00    4     signature ("FILE")
0x04    2     fixupOffset
0x06    2     fixupCount
0x08    8     logSequence
0x10    2     sequenceNumber
0x12    2     hardLinkCount
0x14    2     firstAttrOffset ← 첫 번째 속성 시작점
0x16    2     flags (0x01=사용중, 0x02=디렉터리)
0x18    4     usedSize
0x1C    4     allocatedSize
0x20    8     baseRecord
0x28    2     nextAttrId
```

### ATTR_HEADER (Resident)

```
오프셋  크기  필드
0x00    4     type (0x10, 0x30, 0x80, 0xFFFFFFFF=끝)
0x04    4     length
0x08    1     nonResident (0=거주, 1=비거주)
0x09    1     nameLength
0x0A    2     nameOffset
0x0C    2     flags
0x0E    2     attrId
0x10    4     valueLength    ← 거주 시 데이터 크기
0x14    2     valueOffset    ← 거주 시 데이터 시작점
```

### FILE_NAME_ATTR

```
오프셋  크기  필드
0x00    8     parentRef (하위 48비트 = 부모 MFT #)
0x08    8     createTime
0x10    8     modifyTime
...
0x40    8     realSize
0x48    4     flags
0x4C    4     reparseValue
0x50    1     nameLength (글자 수)
0x51    1     nameType (0=POSIX, 1=Win32, 2=DOS, 3=Win32+DOS)
0x52    var   name (UTF-16LE)
```
