const express = require('express');
const path = require('path');
const fs = require('fs').promises;
const os = require('os');

const app = express();
app.use(express.static('public'));
app.use(express.json());

// Get available drives (Windows)
app.get('/api/drives', async (req, res) => {
  const drives = [];
  for (let i = 65; i <= 90; i++) {
    const letter = String.fromCharCode(i);
    const drivePath = `${letter}:\\`;
    try {
      await fs.access(drivePath);
      drives.push({ letter, path: drivePath });
    } catch (e) { /* drive doesn't exist */ }
  }
  res.json(drives);
});

// Scan directory via SSE
app.get('/api/scan', async (req, res) => {
  const scanPath = req.query.path;
  if (!scanPath) return res.status(400).json({ error: 'Path required' });

  res.writeHead(200, {
    'Content-Type': 'text/event-stream',
    'Cache-Control': 'no-cache',
    'Connection': 'keep-alive'
  });

  let aborted = false;
  req.on('close', () => { aborted = true; });

  // --- Try MFT scanner first (fast, requires admin) ---
  const driveLetter = scanPath.charAt(0).toUpperCase();
  const isSingleDrive = /^[A-Z]:\\/i.test(scanPath);

  if (isSingleDrive) {
    try {
      const { MftScanner } = require('./mft-scanner');
      const scanner = new MftScanner(driveLetter);

      res.write(`event: progress\ndata: ${JSON.stringify({
        files: 0, folders: 0, size: 0,
        currentPath: 'Reading NTFS Master File Table...',
        mft: true
      })}\n\n`);

      const startTime = Date.now();

      // Phase 1: Read all MFT records
      scanner.scan((current, total, found) => {
        // Progress callback (called periodically during MFT read)
        if (!aborted) {
          res.write(`event: progress\ndata: ${JSON.stringify({
            files: found, folders: 0, size: 0,
            currentPath: `Reading MFT... ${current.toLocaleString()} / ${total.toLocaleString()} records (${found.toLocaleString()} files found)`,
            mft: true
          })}\n\n`);
        }
      });

      if (aborted) { scanner.close(); res.end(); return; }

      res.write(`event: progress\ndata: ${JSON.stringify({
        files: scanner.entries.size, folders: 0, size: 0,
        currentPath: 'Building directory tree...',
        mft: true
      })}\n\n`);

      // Phase 2: Build tree for the requested path
      const tree = scanner.buildTreeForPath(scanPath);
      const elapsed = ((Date.now() - startTime) / 1000).toFixed(1);

      // Collect stats
      const allFiles = [];
      const extStats = {};
      collectFiles(tree, allFiles, extStats);
      allFiles.sort((a, b) => b.size - a.size);

      const result = {
        tree,
        topFiles: allFiles.slice(0, 1000),
        extensions: Object.values(extStats).sort((a, b) => b.totalSize - a.totalSize),
        totalFiles: tree.fc,
        totalFolders: tree.dc,
        totalSize: tree.s,
        scanMethod: 'MFT',
        elapsed
      };

      if (!aborted) {
        res.write(`event: complete\ndata: ${JSON.stringify(result)}\n\n`);
      }
      res.end();
      console.log(`MFT scan completed in ${elapsed}s — ${scanner.entries.size.toLocaleString()} entries`);
      return;
    } catch (mftErr) {
      console.log(`MFT scan failed: ${mftErr.message} — falling back to readdir`);
      if (!aborted) {
        res.write(`event: progress\ndata: ${JSON.stringify({
          files: 0, folders: 0, size: 0,
          currentPath: 'MFT unavailable, using standard scan...'
        })}\n\n`);
      }
    }
  }

  // --- Fallback: standard fs.readdir scan ---
  const counter = { files: 0, folders: 0, size: 0, currentPath: '' };

  const progressInterval = setInterval(() => {
    if (!aborted) {
      res.write(`event: progress\ndata: ${JSON.stringify({
        files: counter.files,
        folders: counter.folders,
        size: counter.size,
        currentPath: counter.currentPath
      })}\n\n`);
    }
  }, 150);

  try {
    const tree = await scanDir(scanPath, counter, () => aborted);
    clearInterval(progressInterval);

    if (!aborted) {
      const allFiles = [];
      const extStats = {};
      collectFiles(tree, allFiles, extStats);
      allFiles.sort((a, b) => b.size - a.size);

      res.write(`event: complete\ndata: ${JSON.stringify({
        tree,
        topFiles: allFiles.slice(0, 1000),
        extensions: Object.values(extStats).sort((a, b) => b.totalSize - a.totalSize),
        totalFiles: counter.files,
        totalFolders: counter.folders,
        totalSize: counter.size,
        scanMethod: 'readdir'
      })}\n\n`);
    }
    res.end();
  } catch (err) {
    clearInterval(progressInterval);
    if (!aborted) {
      res.write(`event: error\ndata: ${JSON.stringify({ error: err.message })}\n\n`);
    }
    res.end();
  }
});

async function scanDir(dirPath, counter, isAborted) {
  if (isAborted()) return null;

  const name = path.basename(dirPath) || dirPath;
  const node = {
    n: name,        // name
    p: dirPath,     // path
    s: 0,           // size
    fc: 0,          // file count
    dc: 0,          // directory count
    m: null,        // modified
    t: 'd',         // type: d=directory
    c: []           // children
  };

  try {
    const stats = await fs.lstat(dirPath);
    node.m = stats.mtimeMs;

    if (stats.isSymbolicLink() || !stats.isDirectory()) return null;

    let entries;
    try {
      entries = await fs.readdir(dirPath, { withFileTypes: true });
    } catch (e) {
      return node; // can't read, return empty folder
    }

    counter.currentPath = dirPath;

    for (const entry of entries) {
      if (isAborted()) return node;

      const fullPath = path.join(dirPath, entry.name);

      try {
        if (entry.isSymbolicLink()) continue;

        if (entry.isDirectory()) {
          counter.folders++;
          const child = await scanDir(fullPath, counter, isAborted);
          if (child) {
            node.c.push(child);
            node.s += child.s;
            node.fc += child.fc;
            node.dc += child.dc + 1;
          }
        } else if (entry.isFile()) {
          try {
            const fileStat = await fs.lstat(fullPath);
            const ext = path.extname(entry.name).toLowerCase();
            node.c.push({
              n: entry.name,
              p: fullPath,
              s: fileStat.size,
              m: fileStat.mtimeMs,
              t: 'f',
              e: ext
            });
            node.s += fileStat.size;
            node.fc++;
            counter.files++;
            counter.size += fileStat.size;
          } catch (e) { /* skip inaccessible files */ }
        }
      } catch (e) { /* skip on error */ }
    }

    // Sort children by size descending
    node.c.sort((a, b) => b.s - a.s);
  } catch (e) { /* can't stat directory */ }

  return node;
}

function collectFiles(node, allFiles, extStats) {
  if (!node) return;

  if (node.t === 'f') {
    allFiles.push({
      name: node.n,
      path: node.p,
      size: node.s,
      modified: node.m,
      extension: node.e || ''
    });

    const ext = (node.e || '(no extension)').toLowerCase();
    if (!extStats[ext]) {
      extStats[ext] = { extension: ext, count: 0, totalSize: 0 };
    }
    extStats[ext].count++;
    extStats[ext].totalSize += node.s;
  }

  if (node.c) {
    for (const child of node.c) {
      collectFiles(child, allFiles, extStats);
    }
  }
}

const PORT = process.env.PORT || 3000;
app.listen(PORT, () => {
  console.log(`Disk Analyzer running at http://localhost:${PORT}`);
});
