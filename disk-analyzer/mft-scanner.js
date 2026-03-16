// ============================================================
// MFT Scanner — Read NTFS Master File Table directly
// Requires: Administrator privileges
// ============================================================

const koffi = require('koffi');
const path = require('path');

const kernel32 = koffi.load('kernel32.dll');

// --- Windows API Constants ---
const GENERIC_READ = 0x80000000;
const FILE_SHARE_READ = 0x00000001;
const FILE_SHARE_WRITE = 0x00000002;
const OPEN_EXISTING = 3;
const FILE_BEGIN = 0;
const FSCTL_GET_NTFS_VOLUME_DATA = 0x00090064;

// --- Windows API Functions ---
const CreateFileW = kernel32.func(
  'void* __stdcall CreateFileW(str16 path, uint32 access, uint32 share, void* sec, uint32 disp, uint32 flags, void* tmpl)'
);
const DeviceIoControl = kernel32.func(
  'bool __stdcall DeviceIoControl(void* dev, uint32 code, void* inBuf, uint32 inSize, void* outBuf, uint32 outSize, void* returned, void* overlapped)'
);
const SetFilePointerEx = kernel32.func(
  'bool __stdcall SetFilePointerEx(void* file, int64 dist, void* newPos, uint32 method)'
);
// NOTE: bytesRead declared as void* — we pass a Buffer because koffi
// doesn't write back to JS arrays for uint32* output params.
const ReadFile = kernel32.func(
  'bool __stdcall ReadFile(void* file, void* buf, uint32 toRead, void* bytesRead, void* overlapped)'
);
const CloseHandle = kernel32.func(
  'bool __stdcall CloseHandle(void* handle)'
);
const GetLastError = kernel32.func(
  'uint32 __stdcall GetLastError()'
);

class MftScanner {
  constructor(drive) {
    this.drive = drive.charAt(0).toUpperCase();
    this.hVolume = null;
    this.bytesPerSector = 512;
    this.bytesPerCluster = 4096;
    this.bytesPerRecord = 1024;
    this.mftStartLcn = 0n;
    this.mftValidDataLength = 0n;
    this.entries = new Map(); // recordIndex -> { name, parentRef, size, isDir, modified }
  }

  scan(onProgress) {
    try {
      this.openVolume();
      this.readVolumeData();
      this.readAllMftRecords(onProgress);
      return { entries: this.entries, drive: this.drive };
    } catch (err) {
      this.close();
      throw err;
    }
  }

  buildTreeForPath(targetPath) {
    try {
      const tree = this._buildTree(targetPath);
      return tree;
    } finally {
      this.close();
    }
  }

  openVolume() {
    const volumePath = `\\\\.\\${this.drive}:`;
    this.hVolume = CreateFileW(
      volumePath, GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE,
      null, OPEN_EXISTING, 0, null
    );
    // Verify handle is valid by trying to get volume data
    // If CreateFileW failed, DeviceIoControl will fail too
  }

  readVolumeData() {
    const buf = Buffer.alloc(128);
    const returnedBuf = Buffer.alloc(4);

    const ok = DeviceIoControl(
      this.hVolume, FSCTL_GET_NTFS_VOLUME_DATA,
      null, 0, buf, 96, returnedBuf, null
    );
    if (!ok) {
      const err = GetLastError();
      throw new Error(`Cannot read NTFS volume data (error ${err}). Is this NTFS? Run as Administrator.`);
    }

    this.bytesPerSector = buf.readUInt32LE(40);
    this.bytesPerCluster = buf.readUInt32LE(44);

    const recordSize = buf.readInt32LE(48);
    this.bytesPerRecord = recordSize < 0 ? (1 << (-recordSize)) : recordSize;

    this.mftValidDataLength = buf.readBigInt64LE(56);
    this.mftStartLcn = buf.readBigInt64LE(64);
  }

  readAllMftRecords(onProgress) {
    // Step 1: Read MFT record 0 to get data runs (MFT location on disk)
    const mftStartByte = this.mftStartLcn * BigInt(this.bytesPerCluster);
    this.seekTo(mftStartByte);

    const record0 = Buffer.alloc(this.bytesPerRecord);
    this.readBytes(record0);
    this.applyFixup(record0, 0);

    const dataRuns = this.getMftDataRuns(record0);
    if (dataRuns.length === 0) {
      throw new Error('Cannot find MFT data runs');
    }

    // Step 2: Calculate total records
    const totalRecords = Number(this.mftValidDataLength / BigInt(this.bytesPerRecord));

    // Step 3: Read all MFT records following data runs
    let recordIndex = 0;
    const CHUNK_SIZE = 4 * 1024 * 1024; // 4MB chunks for efficient I/O

    for (const run of dataRuns) {
      const runStartByte = run.lcn * BigInt(this.bytesPerCluster);
      const runByteLength = Number(run.length) * this.bytesPerCluster;
      let offset = 0;

      while (offset < runByteLength && recordIndex < totalRecords) {
        const toRead = Math.min(CHUNK_SIZE, runByteLength - offset);
        this.seekTo(runStartByte + BigInt(offset));

        const chunk = Buffer.alloc(toRead);
        const bytesRead = this.readBytes(chunk);

        // Parse each record in this chunk
        for (let pos = 0; pos + this.bytesPerRecord <= bytesRead && recordIndex < totalRecords; pos += this.bytesPerRecord) {
          this.parseMftRecord(chunk, pos, recordIndex);
          recordIndex++;
        }

        offset += toRead;

        if (onProgress) {
          onProgress(recordIndex, totalRecords, this.entries.size);
        }
      }
    }
  }

  parseMftRecord(buf, off, idx) {
    // Verify "FILE" signature (0x46 0x49 0x4C 0x45)
    if (buf[off] !== 0x46 || buf[off + 1] !== 0x49 ||
        buf[off + 2] !== 0x4C || buf[off + 3] !== 0x45) return;

    // Apply update sequence fixups
    if (!this.applyFixup(buf, off)) return;

    // Check flags: bit 0 = in use, bit 1 = directory
    const flags = buf.readUInt16LE(off + 22);
    if (!(flags & 0x01)) return; // Not in use, skip

    // Skip extension records (base record reference != 0)
    const baseRecordRef = buf.readBigUInt64LE(off + 32) & 0xFFFFFFFFFFFFn;
    if (baseRecordRef !== 0n) return;

    const isDir = (flags & 0x02) !== 0;

    // Walk attribute list
    let attrOff = buf.readUInt16LE(off + 20);
    let fileName = null;
    let parentRef = 0n;
    let fileSize = 0;
    let modified = 0;
    let bestNameType = -1;

    while (attrOff + 8 <= this.bytesPerRecord) {
      const abs = off + attrOff;
      if (abs + 4 > buf.length) break;

      const attrType = buf.readUInt32LE(abs);
      if (attrType === 0xFFFFFFFF || attrType === 0) break; // End marker

      const attrLen = buf.readUInt32LE(abs + 4);
      if (attrLen < 16 || attrLen > this.bytesPerRecord - attrOff) break;

      const nonResident = buf[abs + 8];

      // --- $STANDARD_INFORMATION (0x10): timestamps ---
      if (attrType === 0x10 && !nonResident) {
        const valOff = buf.readUInt16LE(abs + 20);
        const valBase = abs + valOff;
        if (valBase + 16 <= buf.length) {
          modified = this.fileTimeToMs(buf.readBigInt64LE(valBase + 8));
        }
      }

      // --- $FILE_NAME (0x30): name + parent reference ---
      if (attrType === 0x30 && !nonResident) {
        const valOff = buf.readUInt16LE(abs + 20);
        const valBase = abs + valOff;

        if (valBase + 66 <= buf.length) {
          const pRef = buf.readBigUInt64LE(valBase) & 0xFFFFFFFFFFFFn; // Lower 48 bits
          const nameLen = buf[valBase + 64];
          const nameType = buf[valBase + 65];
          // nameType: 0=POSIX, 1=Win32, 2=DOS(8.3), 3=Win32+DOS

          if (valBase + 66 + nameLen * 2 <= buf.length) {
            const name = buf.toString('utf16le', valBase + 66, valBase + 66 + nameLen * 2);

            // Prefer Win32(1) or Win32+DOS(3) names over DOS(2) short names
            if (bestNameType === -1 || nameType === 1 || nameType === 3 ||
                (nameType !== 2 && bestNameType === 2)) {
              if (nameType !== 2 || bestNameType === -1) {
                fileName = name;
                parentRef = pRef;
                bestNameType = nameType;
              }
            }
          }
        }
      }

      // --- $DATA (0x80): file size (unnamed stream only) ---
      if (attrType === 0x80) {
        const attrNameLen = buf[abs + 9];
        if (attrNameLen === 0) { // Unnamed = default data stream
          if (nonResident) {
            if (abs + 56 <= buf.length) {
              fileSize = Number(buf.readBigInt64LE(abs + 48)); // Real size
            }
          } else {
            if (abs + 20 <= buf.length) {
              fileSize = buf.readUInt32LE(abs + 16); // Resident value length
            }
          }
        }
      }

      attrOff += attrLen;
    }

    if (fileName !== null) {
      this.entries.set(idx, {
        name: fileName,
        parentRef: Number(parentRef),
        size: isDir ? 0 : fileSize,
        isDir,
        modified
      });
    }
  }

  // --- Apply Update Sequence Array fixups ---
  applyFixup(buf, off) {
    const fixupOff = buf.readUInt16LE(off + 4);
    const fixupCount = buf.readUInt16LE(off + 6);
    if (fixupCount <= 1) return true;

    const seqNum = buf.readUInt16LE(off + fixupOff);

    for (let i = 1; i < fixupCount; i++) {
      const sectorEnd = off + (i * this.bytesPerSector) - 2;
      const fixupValOff = off + fixupOff + (i * 2);

      if (sectorEnd + 2 > buf.length || fixupValOff + 2 > buf.length) break;
      if (buf.readUInt16LE(sectorEnd) !== seqNum) return false; // Corrupt

      buf.writeUInt16LE(buf.readUInt16LE(fixupValOff), sectorEnd);
    }
    return true;
  }

  // --- Extract data runs from MFT record 0's $DATA attribute ---
  getMftDataRuns(record) {
    let attrOff = record.readUInt16LE(20);

    while (attrOff + 8 <= this.bytesPerRecord) {
      const attrType = record.readUInt32LE(attrOff);
      if (attrType === 0xFFFFFFFF) break;

      const attrLen = record.readUInt32LE(attrOff + 4);
      if (attrLen === 0 || attrLen > this.bytesPerRecord) break;

      // $DATA attribute, non-resident
      if (attrType === 0x80 && record[attrOff + 8]) {
        const runOffset = record.readUInt16LE(attrOff + 32);
        return this.parseDataRuns(record, attrOff + runOffset);
      }

      attrOff += attrLen;
    }
    return [];
  }

  // --- Parse NTFS data run encoding ---
  parseDataRuns(buf, off) {
    const runs = [];
    let currentLcn = 0n;

    while (off < buf.length) {
      const header = buf[off];
      if (header === 0) break;

      const lengthSize = header & 0x0F;
      const offsetSize = (header >> 4) & 0x0F;
      off++;

      // Run length (unsigned)
      let length = 0n;
      for (let i = 0; i < lengthSize && off + i < buf.length; i++) {
        length |= BigInt(buf[off + i]) << (BigInt(i) * 8n);
      }
      off += lengthSize;

      // LCN offset (signed, relative to previous)
      let lcnOffset = 0n;
      for (let i = 0; i < offsetSize && off + i < buf.length; i++) {
        lcnOffset |= BigInt(buf[off + i]) << (BigInt(i) * 8n);
      }
      // Sign-extend
      if (offsetSize > 0 && off + offsetSize - 1 < buf.length && (buf[off + offsetSize - 1] & 0x80)) {
        for (let i = offsetSize; i < 8; i++) {
          lcnOffset |= 0xFFn << (BigInt(i) * 8n);
        }
      }
      off += offsetSize;

      if (offsetSize === 0) continue; // Sparse run

      currentLcn += lcnOffset;
      runs.push({ lcn: currentLcn, length });
    }

    return runs;
  }

  // --- Build directory tree for a given path ---
  _buildTree(filterPath) {
    const rootPath = `${this.drive}:\\`;

    // Build parent -> children index
    const childMap = new Map();
    for (const [idx, entry] of this.entries) {
      if (idx === 5) continue; // Skip root itself
      if (!childMap.has(entry.parentRef)) {
        childMap.set(entry.parentRef, []);
      }
      childMap.get(entry.parentRef).push(idx);
    }

    // Navigate to target directory if path is specified
    let targetIdx = 5; // NTFS root is always record 5
    let currentPath = rootPath;

    if (filterPath) {
      const normalized = filterPath.replace(/\//g, '\\').replace(/\\$/, '');
      const rootNorm = rootPath.replace(/\\$/, '');

      if (normalized.toLowerCase() !== rootNorm.toLowerCase()) {
        const relative = normalized.slice(rootPath.length);
        const parts = relative.split('\\').filter(Boolean);

        for (const part of parts) {
          const children = childMap.get(targetIdx) || [];
          let found = false;
          for (const childIdx of children) {
            const child = this.entries.get(childIdx);
            if (child && child.isDir && child.name.toLowerCase() === part.toLowerCase()) {
              targetIdx = childIdx;
              currentPath = currentPath + (currentPath.endsWith('\\') ? '' : '\\') + child.name;
              found = true;
              break;
            }
          }
          if (!found) break;
        }
      }
    }

    const targetEntry = this.entries.get(targetIdx);
    if (!targetEntry) {
      throw new Error(`Target directory not found: ${filterPath}`);
    }

    return this.buildNode(targetIdx, targetEntry, childMap, currentPath);
  }

  buildNode(idx, entry, childMap, fullPath) {
    const node = {
      n: entry.name,
      p: fullPath,
      s: entry.isDir ? 0 : entry.size,
      fc: 0,
      dc: 0,
      m: entry.modified,
      t: entry.isDir ? 'd' : 'f',
    };

    if (!entry.isDir) {
      const dotIdx = entry.name.lastIndexOf('.');
      node.e = dotIdx > 0 ? entry.name.slice(dotIdx).toLowerCase() : '';
      return node;
    }

    node.c = [];
    const children = childMap.get(idx) || [];

    for (const childIdx of children) {
      const childEntry = this.entries.get(childIdx);
      if (!childEntry) continue;

      // Skip NTFS system files
      if (childEntry.name.startsWith('$')) continue;

      const sep = fullPath.endsWith('\\') ? '' : '\\';
      const childPath = fullPath + sep + childEntry.name;
      const childNode = this.buildNode(childIdx, childEntry, childMap, childPath);

      node.c.push(childNode);
      node.s += childNode.s;

      if (childNode.t === 'd') {
        node.dc += 1 + childNode.dc;
        node.fc += childNode.fc;
      } else {
        node.fc++;
      }
    }

    node.c.sort((a, b) => b.s - a.s);
    return node;
  }

  // --- Helpers ---
  fileTimeToMs(fileTime) {
    // FILETIME: 100ns intervals since 1601-01-01
    // JS Date: ms since 1970-01-01
    const EPOCH_DIFF = 116444736000000000n;
    if (fileTime <= EPOCH_DIFF) return 0;
    return Number((fileTime - EPOCH_DIFF) / 10000n);
  }

  seekTo(position) {
    SetFilePointerEx(this.hVolume, position, null, FILE_BEGIN);
  }

  readBytes(buf) {
    const bytesReadBuf = Buffer.alloc(4);
    ReadFile(this.hVolume, buf, buf.length, bytesReadBuf, null);
    return bytesReadBuf.readUInt32LE(0);
  }

  close() {
    if (this.hVolume) {
      CloseHandle(this.hVolume);
      this.hVolume = null;
    }
  }
}

module.exports = { MftScanner };
