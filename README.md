# NTFS Disk Analyzer

NTFS Master File Table(MFT)을 직접 읽어 수백만 개의 파일을 수 초 만에 스캔하는 디스크 공간 분석기.
[WizTree](https://wiztreefree.com/)에서 영감을 받아 3가지 버전으로 구현했습니다.

A disk space analyzer that reads the NTFS Master File Table (MFT) directly, scanning millions of files in seconds. Inspired by [WizTree](https://wiztreefree.com/), implemented in 3 versions.

## 3가지 구현 / Three Implementations

### 1. Web UI (Node.js + Express)

브라우저 기반 인터랙티브 UI. Treemap 시각화, 탭 인터페이스, SSE 실시간 스트리밍.

```bash
cd disk-analyzer && npm install && node server.js  # 관리자 PowerShell
# → http://localhost:3000
```

### 2. CLI (C / Win32 API)

단일 .c 파일, 의존성 없음. 콘솔에서 MFT 스캔 결과를 텍스트로 출력.

```powershell
cd tools
clang mft_test.c -o mft_test.exe
.\mft_test.exe C "Users\Documents"    # 관리자 PowerShell
```

### 3. GUI (C / Win32 API)

Win32 네이티브 GUI. TreeView + ListView + 프로그레스 바. 160KB 단일 exe.

```powershell
cd tools
clang mft_gui.c -o mft_gui.exe -lcomctl32 -lgdi32 -lcomdlg32 -luser32 -lkernel32 -lole32
.\mft_gui.exe                         # 관리자 권한으로 실행
```

## 핵심 원리 / How It Works

일반적인 파일 탐색(`readdir` + `stat`)은 파일 하나마다 시스템콜을 호출합니다. MFT 방식은 NTFS의 메타데이터 테이블을 통째로 읽어서 직접 파싱합니다:

```
readdir: 1,000,000 시스템콜 → 수 분
MFT:           422 시스템콜 → ~3초
```

```
1. CreateFileW("\\.\C:")              볼륨 디바이스를 raw로 열기
2. DeviceIoControl(VOLUME_DATA)       MFT 위치, 크기, 레코드 크기 조회
3. ReadFile(Record 0)                 MFT 조각 지도(Data Runs) 획득
4. ReadFile(4MB) × 420회              전체 MFT 벌크 읽기 + 레코드 파싱
```

자세한 설명은 각 버전의 README를 참조하세요:
- [disk-analyzer/README.md](disk-analyzer/README.md) (한글) | [README_EN.md](disk-analyzer/README_EN.md) (English)
- [tools/README.md](tools/README.md) (한글) | [tools/README_EN.md](tools/README_EN.md) (English)

## 프로젝트 구조 / Structure

```
ntfs-disk-analyzer/
├── README.md                    ← 이 파일
│
├── disk-analyzer/               ← Web UI 버전
│   ├── server.js                   Express + SSE 스캔 엔드포인트
│   ├── mft-scanner.js              Koffi FFI → kernel32.dll MFT 리더
│   ├── package.json                express, koffi
│   ├── public/
│   │   ├── index.html              탭 UI + 이중 패널
│   │   ├── css/style.css           다크 테마
│   │   └── js/app.js               트리, Treemap, 검색
│   ├── README.md                   상세 설명 (한글)
│   └── README_EN.md                상세 설명 (English)
│
└── tools/                       ← C/Win32 API 버전
    ├── mft_test.c                  CLI MFT 리더 (단일 파일, 의존성 없음)
    ├── mft_gui.c                   GUI MFT 리더 (Win32 네이티브)
    ├── README.md                   상세 설명 (한글)
    └── README_EN.md                상세 설명 (English)
```

## 요구사항 / Requirements

- **OS**: Windows 10/11 (NTFS 파일시스템)
- **권한**: 관리자 (MFT 직접 읽기). 없으면 Web UI에서 readdir 폴백 지원
- **Web UI**: Node.js 18+
- **C 버전**: clang, gcc, 또는 MSVC

## 버전별 비교 / Comparison

|  | Web UI | CLI (C) | GUI (C) |
|---|---|---|---|
| UI | 브라우저 (Treemap, 탭) | 콘솔 텍스트 | Win32 TreeView/ListView |
| 빌드 크기 | ~150MB (node_modules) | ~150KB | ~160KB |
| 의존성 | Node.js, express, koffi | 없음 | 없음 (Windows SDK) |
| 스캔 속도 | ~3초 | ~2.8초 | ~3초 |
| Fallback | readdir (비관리자) | 없음 | 없음 |
| Treemap | Canvas 시각화 | 없음 | 없음 |
| 실시간 진행 | SSE 스트리밍 | printf | 프로그레스 바 |

## License

MIT
