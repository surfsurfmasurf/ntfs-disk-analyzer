/*
 * mft_test.c - Direct NTFS MFT reader (Windows API)
 *
 * Compile:  gcc mft_test.c -o mft_test.exe
 * Run:      mft_test.exe C          (관리자 권한 필요)
 *           mft_test.exe C "temp\claude"   (특정 경로 필터링)
 *
 * 관리자 PowerShell에서 실행해야 합니다.
 */

#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#pragma pack(push, 1)

// MFT Record Header
typedef struct {
    char     signature[4];       // "FILE"
    USHORT   fixupOffset;
    USHORT   fixupCount;
    ULONGLONG logSequence;
    USHORT   sequenceNumber;
    USHORT   hardLinkCount;
    USHORT   firstAttrOffset;
    USHORT   flags;              // 0x01=in_use, 0x02=directory
    ULONG    usedSize;
    ULONG    allocatedSize;
    ULONGLONG baseRecord;
    USHORT   nextAttrId;
} MFT_RECORD_HEADER;

// Attribute Header
typedef struct {
    ULONG    type;               // 0x10, 0x30, 0x80, etc.
    ULONG    length;
    UCHAR    nonResident;
    UCHAR    nameLength;
    USHORT   nameOffset;
    USHORT   flags;
    USHORT   attrId;
    union {
        struct {  // Resident
            ULONG  valueLength;
            USHORT valueOffset;
            USHORT indexedFlag;
        } res;
        struct {  // Non-resident
            ULONGLONG startVcn;
            ULONGLONG lastVcn;
            USHORT    dataRunsOffset;
            USHORT    compressionUnit;
            ULONG     padding;
            ULONGLONG allocatedSize;
            ULONGLONG realSize;
            ULONGLONG initializedSize;
        } nonres;
    };
} ATTR_HEADER;

// $FILE_NAME attribute (0x30)
typedef struct {
    ULONGLONG parentRef;         // lower 48 bits = parent MFT record #
    ULONGLONG createTime;
    ULONGLONG modifyTime;
    ULONGLONG mftModifyTime;
    ULONGLONG readTime;
    ULONGLONG allocatedSize;
    ULONGLONG realSize;
    ULONG     flags;
    ULONG     reparseValue;
    UCHAR     nameLength;        // in chars
    UCHAR     nameType;          // 0=POSIX, 1=Win32, 2=DOS, 3=Win32+DOS
    WCHAR     name[1];           // variable length
} FILE_NAME_ATTR;

#pragma pack(pop)

// Data run entry
typedef struct {
    LONGLONG lcn;
    ULONGLONG clusterCount;
} DATA_RUN;

// File entry
typedef struct {
    ULONGLONG parentRef;
    ULONGLONG size;
    USHORT    flags;
    char      name[260];
} FILE_ENTRY;

// Globals
static HANDLE        g_volume = INVALID_HANDLE_VALUE;
static ULONG         g_bytesPerRecord = 1024;
static ULONG         g_bytesPerCluster = 4096;
static ULONGLONG     g_mftStartLcn = 0;
static ULONGLONG     g_totalRecords = 0;
static FILE_ENTRY   *g_entries = NULL;
static ULONGLONG     g_entryCount = 0;

// Data runs for MFT
static DATA_RUN      g_mftRuns[64];
static int           g_mftRunCount = 0;

// Timer
static LARGE_INTEGER g_freq, g_start;

double elapsed_ms() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - g_start.QuadPart) * 1000.0 / g_freq.QuadPart;
}

// ─── Open volume ───
int open_volume(char driveLetter) {
    char path[16];
    sprintf(path, "\\\\.\\%c:", driveLetter);

    g_volume = CreateFileA(path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, 0, NULL);

    if (g_volume == INVALID_HANDLE_VALUE) {
        printf("[ERROR] CreateFile('%s') failed: %lu\n", path, GetLastError());
        printf("        관리자 권한으로 실행하세요!\n");
        return 0;
    }
    printf("[OK] Volume %c: opened (handle=%p)\n", driveLetter, g_volume);
    return 1;
}

// ─── Get NTFS volume data ───
int read_volume_data() {
    NTFS_VOLUME_DATA_BUFFER volData;
    DWORD returned;

    if (!DeviceIoControl(g_volume,
            FSCTL_GET_NTFS_VOLUME_DATA,
            NULL, 0,
            &volData, sizeof(volData),
            &returned, NULL)) {
        printf("[ERROR] FSCTL_GET_NTFS_VOLUME_DATA failed: %lu\n", GetLastError());
        return 0;
    }

    g_bytesPerCluster = volData.BytesPerCluster;
    g_bytesPerRecord  = volData.BytesPerFileRecordSegment;
    g_mftStartLcn     = volData.MftStartLcn.QuadPart;
    g_totalRecords    = volData.MftValidDataLength.QuadPart / g_bytesPerRecord;

    printf("\n=== NTFS Volume Data ===\n");
    printf("  Bytes/Sector:       %lu\n", volData.BytesPerSector);
    printf("  Bytes/Cluster:      %lu\n", g_bytesPerCluster);
    printf("  Bytes/MFT Record:   %lu\n", g_bytesPerRecord);
    printf("  MFT Start LCN:      %llu\n", g_mftStartLcn);
    printf("  MFT Valid Data:     %llu bytes (%.1f MB)\n",
        volData.MftValidDataLength.QuadPart,
        volData.MftValidDataLength.QuadPart / 1048576.0);
    printf("  Total MFT Records:  %llu\n", g_totalRecords);
    printf("  Total Clusters:     %llu\n", volData.TotalClusters.QuadPart);
    printf("  Volume Size:        %.1f GB\n",
        (double)volData.TotalClusters.QuadPart * g_bytesPerCluster / (1024.0*1024*1024));
    printf("========================\n\n");

    return 1;
}

// ─── Parse data runs from MFT Record 0 ───
int parse_data_runs(UCHAR *runData, int maxLen) {
    int offset = 0;
    LONGLONG prevLcn = 0;
    g_mftRunCount = 0;

    while (offset < maxLen && runData[offset] != 0 && g_mftRunCount < 64) {
        UCHAR header = runData[offset++];
        int lenSize = header & 0x0F;
        int offSize = (header >> 4) & 0x0F;

        if (lenSize == 0) break;

        // Read cluster count
        ULONGLONG clusterCount = 0;
        for (int i = 0; i < lenSize && offset < maxLen; i++)
            clusterCount |= ((ULONGLONG)runData[offset++]) << (i * 8);

        // Read LCN offset (signed)
        LONGLONG lcnOffset = 0;
        for (int i = 0; i < offSize && offset < maxLen; i++)
            lcnOffset |= ((LONGLONG)runData[offset++]) << (i * 8);

        // Sign extend
        if (offSize > 0 && (runData[offset - 1] & 0x80))
            for (int i = offSize; i < 8; i++)
                lcnOffset |= ((LONGLONG)0xFF) << (i * 8);

        LONGLONG lcn = prevLcn + lcnOffset;
        prevLcn = lcn;

        g_mftRuns[g_mftRunCount].lcn = lcn;
        g_mftRuns[g_mftRunCount].clusterCount = clusterCount;
        g_mftRunCount++;

        printf("  Run %2d: LCN %12lld, %8llu clusters (%6.1f MB)\n",
            g_mftRunCount, lcn, clusterCount,
            (double)clusterCount * g_bytesPerCluster / 1048576.0);
    }

    printf("  Total MFT runs: %d\n\n", g_mftRunCount);
    return g_mftRunCount > 0;
}

// ─── Apply fixups ───
void apply_fixups(UCHAR *record) {
    MFT_RECORD_HEADER *hdr = (MFT_RECORD_HEADER *)record;
    USHORT *fixupArray = (USHORT *)(record + hdr->fixupOffset);
    USHORT signature = fixupArray[0];

    for (int i = 1; i < hdr->fixupCount; i++) {
        int pos = i * 512 - 2;
        if (pos + 1 < (int)g_bytesPerRecord) {
            *(USHORT *)(record + pos) = fixupArray[i];
        }
    }
}

// ─── Parse single MFT record ───
void parse_record(UCHAR *record, ULONGLONG recordIndex) {
    MFT_RECORD_HEADER *hdr = (MFT_RECORD_HEADER *)record;

    if (memcmp(hdr->signature, "FILE", 4) != 0) return;
    if (!(hdr->flags & 0x01)) return;  // not in use

    apply_fixups(record);

    // Walk attributes
    char bestName[260] = {0};
    ULONGLONG parentRef = 0;
    ULONGLONG fileSize = 0;
    int bestNameType = -1;

    ULONG offset = hdr->firstAttrOffset;
    while (offset + sizeof(ULONG) * 2 <= hdr->usedSize) {
        ATTR_HEADER *attr = (ATTR_HEADER *)(record + offset);
        if (attr->type == 0xFFFFFFFF || attr->length == 0) break;
        if (offset + attr->length > g_bytesPerRecord) break;

        if (attr->type == 0x30 && !attr->nonResident) {
            // $FILE_NAME
            UCHAR *valPtr = record + offset + attr->res.valueOffset;
            FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)valPtr;

            // Prefer Win32 (1) or Win32+DOS (3) over DOS (2)
            if (fn->nameType != 2 || bestNameType < 0) {
                int len = fn->nameLength;
                if (len > 259) len = 259;
                WideCharToMultiByte(CP_UTF8, 0, fn->name, len, bestName, 259, NULL, NULL);
                bestName[len] = 0;
                parentRef = fn->parentRef & 0x0000FFFFFFFFFFFF;
                bestNameType = fn->nameType;
            }
        }
        else if (attr->type == 0x80 && attr->nameLength == 0) {
            // $DATA (unnamed = default stream)
            if (attr->nonResident) {
                fileSize = attr->nonres.realSize;
            } else {
                fileSize = attr->res.valueLength;
            }
        }

        offset += attr->length;
    }

    if (bestName[0] && recordIndex < g_entryCount) {
        g_entries[recordIndex].parentRef = parentRef;
        g_entries[recordIndex].size = fileSize;
        g_entries[recordIndex].flags = hdr->flags;
        strncpy(g_entries[recordIndex].name, bestName, 259);
    }
}

// ─── Read Record 0 to get data runs ───
int read_record0() {
    LARGE_INTEGER seekPos;
    seekPos.QuadPart = (LONGLONG)g_mftStartLcn * g_bytesPerCluster;

    if (!SetFilePointerEx(g_volume, seekPos, NULL, FILE_BEGIN)) {
        printf("[ERROR] SetFilePointerEx failed: %lu\n", GetLastError());
        return 0;
    }

    UCHAR *record = (UCHAR *)malloc(g_bytesPerRecord);
    DWORD bytesRead;
    if (!ReadFile(g_volume, record, g_bytesPerRecord, &bytesRead, NULL)) {
        printf("[ERROR] ReadFile record 0 failed: %lu\n", GetLastError());
        free(record);
        return 0;
    }

    printf("[OK] Record 0 ($MFT) read: signature='%.4s'\n\n", record);

    // Find $DATA attribute (0x80) and parse data runs
    apply_fixups(record);
    MFT_RECORD_HEADER *hdr = (MFT_RECORD_HEADER *)record;
    ULONG offset = hdr->firstAttrOffset;

    printf("MFT Data Runs (fragments on disk):\n");
    int found = 0;
    while (offset + 8 <= hdr->usedSize) {
        ATTR_HEADER *attr = (ATTR_HEADER *)(record + offset);
        if (attr->type == 0xFFFFFFFF || attr->length == 0) break;

        if (attr->type == 0x80 && attr->nonResident && attr->nameLength == 0) {
            UCHAR *runData = record + offset + attr->nonres.dataRunsOffset;
            int runMaxLen = attr->length - attr->nonres.dataRunsOffset;
            found = parse_data_runs(runData, runMaxLen);
            break;
        }
        offset += attr->length;
    }

    free(record);
    return found;
}

// ─── Read all MFT records ───
int read_all_records() {
    g_entryCount = g_totalRecords;
    g_entries = (FILE_ENTRY *)calloc(g_entryCount, sizeof(FILE_ENTRY));
    if (!g_entries) {
        printf("[ERROR] Failed to allocate %llu entries (%.1f MB)\n",
            g_entryCount, g_entryCount * sizeof(FILE_ENTRY) / 1048576.0);
        return 0;
    }
    printf("[OK] Allocated %.1f MB for %llu entries\n",
        g_entryCount * sizeof(FILE_ENTRY) / 1048576.0, g_entryCount);

    // Read chunk size: 4MB
    ULONG chunkSize = 4 * 1024 * 1024;
    UCHAR *buffer = (UCHAR *)malloc(chunkSize);
    ULONG recordsPerChunk = chunkSize / g_bytesPerRecord;

    ULONGLONG recordIndex = 0;
    ULONGLONG totalRead = 0;
    int chunkCount = 0;

    for (int r = 0; r < g_mftRunCount && recordIndex < g_totalRecords; r++) {
        ULONGLONG runBytes = g_mftRuns[r].clusterCount * g_bytesPerCluster;
        ULONGLONG runOffset = 0;

        while (runOffset < runBytes && recordIndex < g_totalRecords) {
            LARGE_INTEGER seekPos;
            seekPos.QuadPart = g_mftRuns[r].lcn * g_bytesPerCluster + runOffset;
            SetFilePointerEx(g_volume, seekPos, NULL, FILE_BEGIN);

            ULONG toRead = chunkSize;
            if (runOffset + toRead > runBytes)
                toRead = (ULONG)(runBytes - runOffset);
            ULONGLONG remaining = (g_totalRecords - recordIndex) * g_bytesPerRecord;
            if (toRead > remaining)
                toRead = (ULONG)remaining;

            DWORD bytesRead;
            if (!ReadFile(g_volume, buffer, toRead, &bytesRead, NULL)) {
                printf("\r[WARN] ReadFile failed at run %d offset %llu: %lu\n",
                    r, runOffset, GetLastError());
                break;
            }

            ULONG recordsInChunk = bytesRead / g_bytesPerRecord;
            for (ULONG i = 0; i < recordsInChunk && recordIndex < g_totalRecords; i++) {
                parse_record(buffer + i * g_bytesPerRecord, recordIndex);
                recordIndex++;
            }

            totalRead += bytesRead;
            runOffset += bytesRead;
            chunkCount++;

            printf("\r  Reading MFT... %llu / %llu records  (%d chunks, %.1f MB)",
                recordIndex, g_totalRecords, chunkCount, totalRead / 1048576.0);
        }
    }

    printf("\n[OK] Read %llu records in %d chunks\n\n", recordIndex, chunkCount);
    free(buffer);
    return 1;
}

// ─── Build path and print tree ───
void print_children(ULONGLONG parentIdx, int depth, int maxDepth, int *fileCount, int *dirCount) {
    if (depth > maxDepth) return;

    for (ULONGLONG i = 0; i < g_entryCount; i++) {
        if (g_entries[i].name[0] == 0) continue;
        if (g_entries[i].parentRef != parentIdx) continue;

        int isDir = (g_entries[i].flags & 0x02) != 0;

        // Indent
        for (int d = 0; d < depth; d++) printf("  ");

        if (isDir) {
            printf("[DIR]  %s\n", g_entries[i].name);
            (*dirCount)++;
            if (depth < maxDepth)
                print_children(i, depth + 1, maxDepth, fileCount, dirCount);
        } else {
            if (g_entries[i].size > 1048576)
                printf("       %s  (%.1f MB)\n", g_entries[i].name, g_entries[i].size / 1048576.0);
            else if (g_entries[i].size > 1024)
                printf("       %s  (%.1f KB)\n", g_entries[i].name, g_entries[i].size / 1024.0);
            else
                printf("       %s  (%llu B)\n", g_entries[i].name, g_entries[i].size);
            (*fileCount)++;
        }
    }
}

// Find MFT index by path
ULONGLONG find_path(const char *path) {
    if (!path || !path[0]) return 5;  // root

    char pathCopy[1024];
    strncpy(pathCopy, path, 1023);
    pathCopy[1023] = 0;

    // Replace backslashes
    for (char *p = pathCopy; *p; p++)
        if (*p == '/') *p = '\\';

    ULONGLONG current = 5;  // NTFS root is always record #5
    char *token = strtok(pathCopy, "\\");

    while (token) {
        ULONGLONG found = (ULONGLONG)-1;
        for (ULONGLONG i = 0; i < g_entryCount; i++) {
            if (g_entries[i].parentRef == current &&
                g_entries[i].name[0] &&
                _stricmp(g_entries[i].name, token) == 0) {
                found = i;
                break;
            }
        }
        if (found == (ULONGLONG)-1) {
            printf("[ERROR] Path component '%s' not found under record %llu\n", token, current);
            return (ULONGLONG)-1;
        }
        current = found;
        token = strtok(NULL, "\\");
    }
    return current;
}

// ─── Stats ───
void print_stats() {
    ULONGLONG inUseFiles = 0, inUseDirs = 0, totalSize = 0;
    ULONGLONG largestSize = 0;
    char largestName[260] = {0};

    for (ULONGLONG i = 0; i < g_entryCount; i++) {
        if (g_entries[i].name[0] == 0) continue;
        if (g_entries[i].flags & 0x02) {
            inUseDirs++;
        } else {
            inUseFiles++;
            totalSize += g_entries[i].size;
            if (g_entries[i].size > largestSize) {
                largestSize = g_entries[i].size;
                strncpy(largestName, g_entries[i].name, 259);
            }
        }
    }

    printf("=== Volume Statistics ===\n");
    printf("  Active files:       %llu\n", inUseFiles);
    printf("  Active directories: %llu\n", inUseDirs);
    printf("  Total file size:    %.2f GB\n", totalSize / (1024.0*1024*1024));
    printf("  Largest file:       %s (%.2f GB)\n", largestName, largestSize / (1024.0*1024*1024));
    printf("=========================\n\n");
}

// ─── Main ───
int main(int argc, char *argv[]) {
    if (argc < 2) {
        printf("Usage: mft_test.exe <drive_letter> [subpath]\n");
        printf("  Example: mft_test.exe C\n");
        printf("  Example: mft_test.exe C \"temp\\claude\"\n");
        printf("\n  Requires administrator privileges!\n");
        return 1;
    }

    char driveLetter = argv[1][0];
    const char *subpath = (argc > 2) ? argv[2] : NULL;

    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_start);

    printf("=== MFT Direct Reader Test ===\n");
    printf("Drive: %c:\\\n", driveLetter);
    if (subpath) printf("Path:  %c:\\%s\n", driveLetter, subpath);
    printf("==============================\n\n");

    // Phase 1: Open volume
    printf("--- Phase 1: Open Volume ---\n");
    if (!open_volume(driveLetter)) return 1;
    printf("  [%.0f ms]\n\n", elapsed_ms());

    // Phase 2: Read volume data
    printf("--- Phase 2: NTFS Volume Data ---\n");
    if (!read_volume_data()) { CloseHandle(g_volume); return 1; }
    printf("  [%.0f ms]\n\n", elapsed_ms());

    // Phase 3: Read Record 0 → data runs
    printf("--- Phase 3: Read MFT Record 0 ---\n");
    if (!read_record0()) { CloseHandle(g_volume); return 1; }
    printf("  [%.0f ms]\n\n", elapsed_ms());

    // Phase 4: Read all MFT records
    printf("--- Phase 4: Read & Parse All MFT Records ---\n");
    double t1 = elapsed_ms();
    if (!read_all_records()) { CloseHandle(g_volume); return 1; }
    double t2 = elapsed_ms();
    printf("  MFT read+parse time: %.1f ms (%.1f sec)\n\n", t2 - t1, (t2 - t1) / 1000);

    CloseHandle(g_volume);

    // Stats
    print_stats();

    // Tree for subpath
    if (subpath) {
        printf("--- Tree: %c:\\%s (max depth 3) ---\n", driveLetter, subpath);
        ULONGLONG pathIdx = find_path(subpath);
        if (pathIdx != (ULONGLONG)-1) {
            int fc = 0, dc = 0;
            print_children(pathIdx, 0, 3, &fc, &dc);
            printf("\n  %d files, %d directories\n", fc, dc);
        }
    }

    printf("\n=== Total time: %.1f ms (%.2f sec) ===\n", elapsed_ms(), elapsed_ms() / 1000);

    free(g_entries);
    return 0;
}
