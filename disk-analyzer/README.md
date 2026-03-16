# Disk Analyzer - NTFS MFT Direct Read

WizTree에서 영감을 받은 디스크 공간 분석기. NTFS Master File Table(MFT)을 직접 읽어 수백만 개의 파일을 수 초 만에 스캔합니다.

## 동작 원리

### MFT 스캔 (관리자 권한)

일반적인 `fs.readdir` + `fs.stat`는 파일 하나마다 시스템콜을 호출합니다. 파일이 100만 개면 시스템콜도 100만 번 — 수 분이 걸립니다.

MFT 방식은 다릅니다:

```
readdir 방식:                          MFT 방식:
  fs.readdir("C:\")       ×1           CreateFileW("\\.\C:")     ×1
  fs.lstat("file1.txt")   ×1           DeviceIoControl(VOL_DATA) ×1
  fs.lstat("file2.txt")   ×1           ReadFile(4MB chunk)       ×420
  ...                      ×1,000,000

  총: ~1,000,000 시스템콜               총: ~422 시스템콜
  소요: 수 분                           소요: ~3초
```

NTFS는 볼륨의 모든 파일 메타데이터(이름, 크기, 부모 폴더, 수정 시간)를 **MFT**라는 단일 테이블에 저장합니다. 이 테이블을 통째로 읽어서 JavaScript에서 직접 바이너리 파싱하면 시스템콜 횟수가 수백만 → 수백으로 줄어듭니다.

### 스캔 흐름 (4단계)

```
클라이언트 (브라우저)          서버 (Node.js)              Windows 커널              NTFS 디스크
───────────────────          ─────────────              ────────────              ──────────

GET /api/scan?path=C:\  ──>  1. CreateFileW("\\.\C:")  ──>  볼륨 핸들 열기
                             2. DeviceIoControl()       ──>  MFT 위치/크기 조회
                                (FSCTL_GET_NTFS_VOLUME_DATA)

SSE: "Reading MFT..."  <──  3. ReadFile(Record 0)     ──>  MFT 조각 지도 획득
                                Data Runs 파싱
                                (MFT가 디스크 어디에
                                 흩어져 있는지)

SSE: "500,000/1.6M"    <──  4. ReadFile(4MB) × 420    ──>  MFT 벌크 읽기
                                각 1024바이트 레코드 파싱     ┌──────────┐
                                - "FILE" 시그니처 확인       │MFT Record│
                                - Fixup 보정                 │1024 bytes│
                                - $FILE_NAME → 이름, 부모    │          │
                                - $DATA → 파일 크기          └──────────┘

SSE: complete           <──  트리 구성 + 통계 계산
  {tree, topFiles,           parentRef로 부모-자식 연결
   extensions, "MFT"}        요청된 경로 하위만 추출
```

### Fallback (일반 권한)

관리자 권한이 없으면 자동으로 `fs.readdir` + `fs.stat` 재귀 탐색으로 폴백합니다. 느리지만 동작합니다.

## MFT 레코드 구조

```
MFT Record (1024 bytes):
┌─────────────┬──────────────────┬──────────────────┬─────────────┬──────┐
│ Record      │ $STANDARD_INFO   │ $FILE_NAME       │ $DATA       │ 0xFF │
│ Header      │ (0x10)           │ (0x30)           │ (0x80)      │ END  │
│             │                  │                  │             │      │
│ "FILE"      │ 수정 시간        │ 파일 이름 (UTF-16)│ 파일 크기    │      │
│ flags       │                  │ 부모 MFT 레코드 # │ Data Runs   │      │
│ usedSize    │                  │ nameType(Win32/  │ (비거주 시)  │      │
│             │                  │  DOS 8.3)        │             │      │
└─────────────┴──────────────────┴──────────────────┴─────────────┴──────┘
```

### 주요 속성

| 속성 | 타입 코드 | 추출 정보 |
|------|-----------|-----------|
| `$STANDARD_INFORMATION` | `0x10` | 수정 시간 |
| `$FILE_NAME` | `0x30` | 파일 이름, 부모 폴더 번호, 이름 유형 |
| `$DATA` | `0x80` | 파일 크기 (거주: valueLength, 비거주: realSize) |

### Fixup 메커니즘

NTFS는 디스크 오류 감지를 위해 각 섹터(512바이트)의 마지막 2바이트를 시그니처로 덮어씁니다. 읽을 때 시그니처 일치 여부로 무결성을 확인한 뒤, 원래 값을 복원해야 레코드를 정상 파싱할 수 있습니다.

```
┌─── 섹터 0 (512B) ───┬─── 섹터 1 (512B) ───┐
│ ...data...  │ SIG   │ ...data...  │ SIG   │
│             │ (2B)  │             │ (2B)  │
└─────────────┴───────┴─────────────┴───────┘
        fixupArray[1]로 복원    fixupArray[2]로 복원
```

### Data Runs (MFT 조각 지도)

MFT는 1.7GB짜리 거대 파일이라 디스크에 연속 배치되지 못하고 여러 조각으로 흩어집니다. Record 0의 `$DATA` 속성에 이 조각 목록이 인코딩되어 있습니다:

```
바이너리: 31 E0 C7 00 0C 00 00 ...
          ^^
          헤더 바이트: 하위 4비트 = 길이 필드 크기
                      상위 4비트 = 오프셋 필드 크기

결과:
  Run 1: LCN    786,432  ×  51,232 clusters = 200MB (디스크 3GB 지점)
  Run 2: LCN 19,073,891  ×  51,229 clusters = 200MB (디스크 73GB 지점)
  ...11개 조각 = 총 1.7GB
```

## 기술 스택

| 구성 요소 | 기술 |
|-----------|------|
| 백엔드 | Node.js + Express |
| MFT 접근 | [Koffi](https://koffi.dev/) (FFI) → `kernel32.dll` (`CreateFileW`, `DeviceIoControl`, `ReadFile`) |
| 프론트엔드 | Vanilla HTML/CSS/JS |
| 통신 | Server-Sent Events (SSE) 실시간 스트리밍 |
| 시각화 | Canvas 기반 Treemap |

## 실행 방법

```bash
cd disk-analyzer
npm install

# 일반 사용자 (readdir 폴백)
npm start

# 관리자 권한 (MFT 직접 읽기) — 권장
# 관리자 PowerShell에서:
node server.js
```

브라우저에서 `http://localhost:3000` 접속.

## API

### `GET /api/drives`

사용 가능한 드라이브 목록 반환.

```json
[{"letter":"C","path":"C:\\"},{"letter":"D","path":"D:\\"}]
```

### `GET /api/scan?path=C:\`

SSE 스트리밍으로 스캔 진행률과 결과를 전송.

```
event: progress
data: {"files":0,"dirs":0,"currentPath":"Reading NTFS Master File Table...","mft":true}

event: progress
data: {"files":1683200,"dirs":0,"currentPath":"Reading MFT... 1,683,200 / 1,683,200 records","mft":true}

event: complete
data: {"tree":{...},"topFiles":[...],"extensions":[...],"scanMethod":"MFT","elapsed":"3.1"}
```

## 파일 구조

```
disk-analyzer/
├── server.js           Express 서버 + SSE 스캔 엔드포인트
├── mft-scanner.js      NTFS MFT 직접 읽기 (Koffi FFI → kernel32.dll)
├── package.json        의존성: express, koffi
└── public/
    ├── index.html      UI 셸 (탭 인터페이스, 이중 패널)
    ├── css/style.css   다크 테마 스타일링
    └── js/app.js       프론트엔드 로직 (트리, Treemap, 검색)
```
