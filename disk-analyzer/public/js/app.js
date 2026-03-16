// ============================================================
// Disk Analyzer — Main Application
// ============================================================

(function () {
  'use strict';

  // --- State ---
  let scanData = null;       // { tree, topFiles, extensions, totalFiles, totalFolders, totalSize }
  let expandedPaths = new Set();
  let selectedPath = null;
  let treemapRoot = null;    // current treemap root node
  let treemapRects = [];     // rendered rects for hit-testing
  let eventSource = null;
  let searchTerm = '';

  // --- DOM refs ---
  const $ = (sel) => document.querySelector(sel);
  const driveSelect = $('#driveSelect');
  const pathInput = $('#pathInput');
  const scanBtn = $('#scanBtn');
  const stopBtn = $('#stopBtn');
  const searchInput = $('#searchInput');
  const progressBar = $('#progressBar');
  const progressFill = $('#progressFill');
  const progressText = $('#progressText');
  const treeBody = $('#treeBody');
  const filesBody = $('#filesBody');
  const extBody = $('#extBody');
  const treemapCanvas = $('#treemapCanvas');
  const treemapTooltip = $('#treemapTooltip');
  const statusLeft = $('#statusLeft');
  const statusRight = $('#statusRight');
  const upperPanel = $('#upperPanel');
  const lowerPanel = $('#lowerPanel');
  const resizeHandle = $('#resizeHandle');
  const ctx = treemapCanvas.getContext('2d');

  // --- Extension colors ---
  const EXT_COLORS = {
    // Images
    '.jpg': '#66bb6a', '.jpeg': '#66bb6a', '.png': '#81c784', '.gif': '#a5d6a7',
    '.bmp': '#4caf50', '.svg': '#43a047', '.webp': '#388e3c', '.ico': '#2e7d32', '.tif': '#1b5e20', '.tiff': '#1b5e20', '.raw': '#4caf50',
    // Videos
    '.mp4': '#ab47bc', '.avi': '#9c27b0', '.mkv': '#8e24aa', '.mov': '#7b1fa2',
    '.wmv': '#6a1b9a', '.flv': '#4a148c', '.webm': '#ce93d8',
    // Audio
    '.mp3': '#ffa726', '.wav': '#ff9800', '.flac': '#fb8c00', '.aac': '#f57c00',
    '.ogg': '#ef6c00', '.wma': '#e65100', '.m4a': '#ffb74d',
    // Documents
    '.pdf': '#42a5f5', '.doc': '#2196f3', '.docx': '#1e88e5', '.xls': '#1565c0',
    '.xlsx': '#0d47a1', '.ppt': '#64b5f6', '.pptx': '#90caf9', '.txt': '#bbdefb',
    '.rtf': '#2196f3', '.csv': '#1976d2',
    // Archives
    '.zip': '#ef5350', '.rar': '#f44336', '.7z': '#e53935', '.tar': '#d32f2f',
    '.gz': '#c62828', '.bz2': '#b71c1c', '.xz': '#e57373', '.cab': '#ef9a9a',
    // Code
    '.js': '#26c6da', '.ts': '#00bcd4', '.py': '#00acc1', '.java': '#0097a7',
    '.cpp': '#00838f', '.c': '#006064', '.h': '#00838f', '.cs': '#80deea',
    '.html': '#4dd0e1', '.css': '#26c6da', '.json': '#00bcd4', '.xml': '#b2ebf2',
    '.php': '#80cbc4', '.rb': '#e57373', '.go': '#4db6ac', '.rs': '#ff8a65',
    '.swift': '#ffab91', '.kt': '#a5d6a7',
    // Executables & System
    '.exe': '#8d6e63', '.dll': '#795548', '.sys': '#6d4c41', '.msi': '#5d4037',
    '.bat': '#a1887f', '.cmd': '#bcaaa4', '.com': '#4e342e',
    // Disk images
    '.iso': '#78909c', '.img': '#607d8b', '.vhd': '#546e7a', '.vmdk': '#455a64',
    // Fonts
    '.ttf': '#f06292', '.otf': '#ec407a', '.woff': '#e91e63', '.woff2': '#d81b60',
    // Database
    '.db': '#ffca28', '.sqlite': '#ffc107', '.sql': '#ffb300', '.mdb': '#ffa000',
  };
  const DEFAULT_COLOR = '#607d8b';

  function getExtColor(ext) {
    return EXT_COLORS[ext] || DEFAULT_COLOR;
  }

  // --- Formatting ---
  function formatSize(bytes) {
    if (bytes === 0) return '0 B';
    const units = ['B', 'KB', 'MB', 'GB', 'TB', 'PB'];
    const i = Math.floor(Math.log(bytes) / Math.log(1024));
    const val = bytes / Math.pow(1024, i);
    return val.toFixed(i === 0 ? 0 : val < 10 ? 2 : val < 100 ? 1 : 0) + ' ' + units[i];
  }

  function formatNumber(n) {
    return n.toLocaleString();
  }

  function formatDate(ms) {
    if (!ms) return '';
    const d = new Date(ms);
    return d.toLocaleDateString('ko-KR') + ' ' + d.toLocaleTimeString('ko-KR', { hour: '2-digit', minute: '2-digit' });
  }

  function percent(part, total) {
    if (!total) return '0.0';
    return ((part / total) * 100).toFixed(1);
  }

  // --- Init ---
  async function init() {
    await loadDrives();
    setupTabs();
    setupResize();
    setupTreemapInteraction();
    setupSearch();

    driveSelect.addEventListener('change', () => {
      pathInput.value = driveSelect.value;
    });

    scanBtn.addEventListener('click', startScan);
    stopBtn.addEventListener('click', stopScan);

    pathInput.addEventListener('keydown', (e) => {
      if (e.key === 'Enter') startScan();
    });

    window.addEventListener('resize', () => {
      resizeTreemap();
      renderTreemap();
    });
  }

  async function loadDrives() {
    try {
      const res = await fetch('/api/drives');
      const drives = await res.json();
      driveSelect.innerHTML = '<option value="">Drive...</option>';
      drives.forEach(d => {
        const opt = document.createElement('option');
        opt.value = d.path;
        opt.textContent = `${d.letter}:\\`;
        driveSelect.appendChild(opt);
      });
    } catch (e) {
      console.error('Failed to load drives:', e);
    }
  }

  // --- Scanning ---
  function startScan() {
    const scanPath = pathInput.value.trim();
    if (!scanPath) return;

    // Reset
    scanData = null;
    expandedPaths.clear();
    selectedPath = null;
    treemapRects = [];
    searchTerm = '';
    searchInput.value = '';

    treeBody.innerHTML = '<div class="empty-state">Scanning...</div>';
    filesBody.innerHTML = '<div class="empty-state">Scanning...</div>';
    extBody.innerHTML = '<div class="empty-state">Scanning...</div>';

    scanBtn.style.display = 'none';
    stopBtn.style.display = '';
    searchInput.disabled = true;
    progressBar.style.display = '';
    progressFill.style.width = '0%';
    statusLeft.textContent = 'Scanning...';
    statusRight.textContent = '';

    // Clear treemap
    ctx.clearRect(0, 0, treemapCanvas.width, treemapCanvas.height);

    eventSource = new EventSource(`/api/scan?path=${encodeURIComponent(scanPath)}`);

    eventSource.addEventListener('progress', (e) => {
      const data = JSON.parse(e.data);
      const pct = Math.min(95, (data.files / Math.max(data.files + 100, 1000)) * 100);
      progressFill.style.width = pct + '%';
      if (data.mft) {
        progressText.textContent = data.currentPath;
      } else {
        progressText.textContent =
          `Scanning... ${formatNumber(data.files)} files, ${formatNumber(data.folders)} folders (${formatSize(data.size)})`;
      }
      statusLeft.textContent = shortenPath(data.currentPath, 80);
    });

    eventSource.addEventListener('complete', (e) => {
      scanData = JSON.parse(e.data);
      onScanComplete();
    });

    eventSource.addEventListener('error', (e) => {
      let msg = 'Scan failed';
      try { msg = JSON.parse(e.data).error; } catch (_) {}
      statusLeft.textContent = 'Error: ' + msg;
      cleanupScan();
    });

    eventSource.onerror = () => {
      cleanupScan();
    };
  }

  function stopScan() {
    if (eventSource) {
      eventSource.close();
      eventSource = null;
    }
    cleanupScan();
    statusLeft.textContent = 'Scan stopped';
  }

  function cleanupScan() {
    scanBtn.style.display = '';
    stopBtn.style.display = 'none';
    progressBar.style.display = 'none';
    if (eventSource) {
      eventSource.close();
      eventSource = null;
    }
  }

  function onScanComplete() {
    cleanupScan();
    searchInput.disabled = false;

    progressFill.style.width = '100%';
    setTimeout(() => { progressBar.style.display = 'none'; }, 500);

    const method = scanData.scanMethod === 'MFT' ? `MFT (${scanData.elapsed}s)` : 'readdir';
    statusLeft.textContent =
      `Files: ${formatNumber(scanData.totalFiles)} | Folders: ${formatNumber(scanData.totalFolders)} | Total: ${formatSize(scanData.totalSize)} | Scan: ${method}`;
    statusRight.textContent = scanData.tree.p;

    // Expand root by default
    expandedPaths.add(scanData.tree.p);
    treemapRoot = scanData.tree;

    renderTreeView();
    renderFilesView();
    renderExtensionsView();
    resizeTreemap();
    renderTreemap();
  }

  // --- Tabs ---
  function setupTabs() {
    document.querySelectorAll('.tab').forEach(tab => {
      tab.addEventListener('click', () => {
        document.querySelectorAll('.tab').forEach(t => t.classList.remove('active'));
        document.querySelectorAll('.tab-content').forEach(tc => tc.classList.remove('active'));
        tab.classList.add('active');
        document.getElementById('tab-' + tab.dataset.tab).classList.add('active');
      });
    });
  }

  // --- Search ---
  function setupSearch() {
    let debounce = null;
    searchInput.addEventListener('input', () => {
      clearTimeout(debounce);
      debounce = setTimeout(() => {
        searchTerm = searchInput.value.trim().toLowerCase();
        if (scanData) {
          renderTreeView();
          renderFilesView();
        }
      }, 250);
    });
  }

  // --- Resize handle ---
  function setupResize() {
    let startY, startUpperH, startLowerH;

    resizeHandle.addEventListener('mousedown', (e) => {
      e.preventDefault();
      startY = e.clientY;
      startUpperH = upperPanel.offsetHeight;
      startLowerH = lowerPanel.offsetHeight;

      const onMove = (e) => {
        const dy = e.clientY - startY;
        const newUpperH = Math.max(100, startUpperH + dy);
        const newLowerH = Math.max(80, startLowerH - dy);
        upperPanel.style.flex = 'none';
        upperPanel.style.height = newUpperH + 'px';
        lowerPanel.style.height = newLowerH + 'px';
        resizeTreemap();
        renderTreemap();
      };

      const onUp = () => {
        document.removeEventListener('mousemove', onMove);
        document.removeEventListener('mouseup', onUp);
      };

      document.addEventListener('mousemove', onMove);
      document.addEventListener('mouseup', onUp);
    });
  }

  // ============================================================
  // TREE VIEW
  // ============================================================
  function renderTreeView() {
    if (!scanData) return;
    treeBody.innerHTML = '';
    const fragment = document.createDocumentFragment();
    renderTreeNode(scanData.tree, 0, scanData.tree.s, fragment);
    treeBody.appendChild(fragment);
  }

  function renderTreeNode(node, depth, parentSize, container) {
    if (searchTerm && !matchesSearch(node)) return;

    const row = document.createElement('div');
    row.className = 'tree-row' + (node.p === selectedPath ? ' selected' : '');
    row.dataset.path = node.p;

    const isDir = node.t === 'd';
    const isExpanded = expandedPaths.has(node.p);
    const pct = percent(node.s, parentSize);
    const barColor = isDir ? '#4fc3f7' : getExtColor(node.e);

    row.innerHTML = `
      <div class="col col-name">
        <span class="tree-indent" style="width:${depth * 18}px"></span>
        <span class="tree-toggle ${isDir ? (isExpanded ? 'expanded' : '') : 'hidden'}">&#9654;</span>
        <span class="file-icon">${isDir ? '\uD83D\uDCC1' : '\uD83D\uDCC4'}</span>
        <span class="tree-name-text" title="${escapeHtml(node.p)}">${escapeHtml(node.n)}</span>
      </div>
      <div class="col col-size">${formatSize(node.s)}</div>
      <div class="col col-percent">${pct}%</div>
      <div class="col col-bar"><div class="size-bar"><div class="size-bar-fill" style="width:${pct}%;background:${barColor}"></div></div></div>
      <div class="col col-files">${isDir ? formatNumber(node.fc) : ''}</div>
      <div class="col col-folders">${isDir ? formatNumber(node.dc) : ''}</div>
      <div class="col col-modified">${formatDate(node.m)}</div>
    `;

    // Click handler
    row.addEventListener('click', (e) => {
      // Toggle expansion
      if (isDir) {
        if (expandedPaths.has(node.p)) {
          expandedPaths.delete(node.p);
        } else {
          expandedPaths.add(node.p);
        }
      }
      // Select
      selectedPath = node.p;
      if (isDir) {
        treemapRoot = node;
        resizeTreemap();
        renderTreemap();
      }
      renderTreeView();
    });

    container.appendChild(row);

    // Render children if expanded
    if (isDir && isExpanded && node.c) {
      for (const child of node.c) {
        renderTreeNode(child, depth + 1, node.s, container);
      }
    }
  }

  function matchesSearch(node) {
    if (node.n.toLowerCase().includes(searchTerm)) return true;
    if (node.t === 'd' && node.c) {
      return node.c.some(c => matchesSearch(c));
    }
    return false;
  }

  // ============================================================
  // FILES VIEW (Top 1000)
  // ============================================================
  function renderFilesView() {
    if (!scanData) return;
    filesBody.innerHTML = '';
    const fragment = document.createDocumentFragment();

    let files = scanData.topFiles;
    if (searchTerm) {
      files = files.filter(f => f.name.toLowerCase().includes(searchTerm) || f.path.toLowerCase().includes(searchTerm));
    }

    for (const file of files.slice(0, 1000)) {
      const row = document.createElement('div');
      row.className = 'tree-row';
      const ext = file.extension || '';
      row.innerHTML = `
        <div class="col col-name">
          <span class="file-icon">\uD83D\uDCC4</span>
          <span class="tree-name-text" title="${escapeHtml(file.name)}">${escapeHtml(file.name)}</span>
        </div>
        <div class="col col-path-wide" title="${escapeHtml(file.path)}">${escapeHtml(shortenPath(file.path, 50))}</div>
        <div class="col col-size">${formatSize(file.size)}</div>
        <div class="col col-ext"><span class="ext-dot" style="background:${getExtColor(ext)}"></span>${ext || '-'}</div>
        <div class="col col-modified">${formatDate(file.modified)}</div>
      `;
      fragment.appendChild(row);
    }
    filesBody.appendChild(fragment);
  }

  // ============================================================
  // EXTENSIONS VIEW
  // ============================================================
  function renderExtensionsView() {
    if (!scanData) return;
    extBody.innerHTML = '';
    const fragment = document.createDocumentFragment();
    const totalSize = scanData.totalSize;

    for (const ext of scanData.extensions) {
      const row = document.createElement('div');
      row.className = 'tree-row';
      const pct = percent(ext.totalSize, totalSize);
      const color = getExtColor(ext.extension);
      row.innerHTML = `
        <div class="col col-ext-wide"><span class="ext-dot" style="background:${color}"></span>${escapeHtml(ext.extension)}</div>
        <div class="col col-count">${formatNumber(ext.count)}</div>
        <div class="col col-size">${formatSize(ext.totalSize)}</div>
        <div class="col col-percent">${pct}%</div>
        <div class="col col-bar"><div class="size-bar"><div class="size-bar-fill" style="width:${pct}%;background:${color}"></div></div></div>
      `;
      fragment.appendChild(row);
    }
    extBody.appendChild(fragment);
  }

  // ============================================================
  // TREEMAP (Squarified)
  // ============================================================
  function resizeTreemap() {
    const rect = lowerPanel.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    treemapCanvas.width = rect.width * dpr;
    treemapCanvas.height = rect.height * dpr;
    treemapCanvas.style.width = rect.width + 'px';
    treemapCanvas.style.height = rect.height + 'px';
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  }

  function renderTreemap() {
    const w = treemapCanvas.width / (window.devicePixelRatio || 1);
    const h = treemapCanvas.height / (window.devicePixelRatio || 1);
    ctx.clearRect(0, 0, w, h);
    treemapRects = [];

    if (!treemapRoot || !treemapRoot.c || treemapRoot.c.length === 0) return;

    const items = treemapRoot.c.filter(c => c.s > 0).map(c => ({
      node: c,
      size: c.s
    }));

    if (items.length === 0) return;

    squarify(items, { x: 0, y: 0, w, h }, treemapRoot.s);
  }

  function squarify(items, rect, totalSize) {
    if (items.length === 0 || rect.w < 1 || rect.h < 1) return;

    // Sort by size descending
    items.sort((a, b) => b.size - a.size);

    layoutStrip(items, rect, totalSize);
  }

  function layoutStrip(items, rect, totalSize) {
    if (items.length === 0 || rect.w < 1 || rect.h < 1) return;

    const totalArea = rect.w * rect.h;
    let remaining = [...items];

    while (remaining.length > 0 && rect.w >= 1 && rect.h >= 1) {
      const isWide = rect.w >= rect.h;
      const side = isWide ? rect.h : rect.w;
      let row = [];
      let rowSize = 0;
      let bestWorst = Infinity;

      for (let i = 0; i < remaining.length; i++) {
        const testRow = [...row, remaining[i]];
        const testSize = rowSize + remaining[i].size;
        const w = worstRatio(testRow, testSize, side, totalSize, totalArea);

        if (w <= bestWorst || row.length === 0) {
          row = testRow;
          rowSize = testSize;
          bestWorst = w;
        } else {
          break;
        }
      }

      remaining = remaining.slice(row.length);

      // Layout this row
      const rowFraction = rowSize / totalSize;
      const rowExtent = isWide ? rect.w * rowFraction : rect.h * rowFraction;

      let offset = 0;
      for (const item of row) {
        const itemFraction = item.size / rowSize;
        const itemExtent = (isWide ? rect.h : rect.w) * itemFraction;

        let r;
        if (isWide) {
          r = { x: rect.x, y: rect.y + offset, w: rowExtent, h: itemExtent };
        } else {
          r = { x: rect.x + offset, y: rect.y, w: itemExtent, h: rowExtent };
        }
        offset += itemExtent;

        drawTreemapRect(r, item.node);
      }

      // Update remaining rect
      if (isWide) {
        rect = { x: rect.x + rowExtent, y: rect.y, w: rect.w - rowExtent, h: rect.h };
      } else {
        rect = { x: rect.x, y: rect.y + rowExtent, w: rect.w, h: rect.h - rowExtent };
      }

      // Update totalSize for remaining
      totalSize -= rowSize;
    }
  }

  function worstRatio(row, rowSize, side, totalSize, totalArea) {
    if (row.length === 0) return Infinity;
    const rowArea = (rowSize / totalSize) * totalArea;
    const rowWidth = rowArea / side;
    let worst = 0;
    for (const item of row) {
      const itemArea = (item.size / totalSize) * totalArea;
      const itemHeight = itemArea / rowWidth;
      const ratio = Math.max(rowWidth / itemHeight, itemHeight / rowWidth);
      worst = Math.max(worst, ratio);
    }
    return worst;
  }

  function drawTreemapRect(r, node) {
    if (r.w < 1 || r.h < 1) return;

    const isDir = node.t === 'd';
    let color;
    if (isDir) {
      // Use a hash-based color for directories
      color = hashColor(node.n);
    } else {
      color = getExtColor(node.e);
    }

    // Fill
    ctx.fillStyle = color;
    ctx.fillRect(r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1);

    // Border
    ctx.strokeStyle = 'rgba(0,0,0,0.4)';
    ctx.lineWidth = 1;
    ctx.strokeRect(r.x + 0.5, r.y + 0.5, r.w - 1, r.h - 1);

    // Label if big enough
    if (r.w > 40 && r.h > 16) {
      ctx.fillStyle = 'rgba(0,0,0,0.7)';
      ctx.font = '11px "Segoe UI", sans-serif';
      const label = node.n;
      const maxW = r.w - 6;
      let text = label;
      if (ctx.measureText(text).width > maxW) {
        while (text.length > 3 && ctx.measureText(text + '...').width > maxW) {
          text = text.slice(0, -1);
        }
        text += '...';
      }
      ctx.fillText(text, r.x + 3, r.y + 12);

      if (r.h > 28) {
        ctx.fillStyle = 'rgba(0,0,0,0.5)';
        ctx.font = '10px "Segoe UI", sans-serif';
        ctx.fillText(formatSize(node.s), r.x + 3, r.y + 24);
      }
    }

    // Store for hit-testing
    treemapRects.push({ r, node });
  }

  function hashColor(str) {
    let hash = 0;
    for (let i = 0; i < str.length; i++) {
      hash = str.charCodeAt(i) + ((hash << 5) - hash);
    }
    const h = Math.abs(hash) % 360;
    return `hsl(${h}, 50%, 45%)`;
  }

  // --- Treemap interaction ---
  function setupTreemapInteraction() {
    treemapCanvas.addEventListener('mousemove', (e) => {
      const rect = treemapCanvas.getBoundingClientRect();
      const x = e.clientX - rect.left;
      const y = e.clientY - rect.top;

      const hit = treemapRects.find(tr =>
        x >= tr.r.x && x <= tr.r.x + tr.r.w &&
        y >= tr.r.y && y <= tr.r.y + tr.r.h
      );

      if (hit) {
        treemapTooltip.style.display = 'block';
        const node = hit.node;
        treemapTooltip.innerHTML = `
          <div class="tt-name">${escapeHtml(node.n)}</div>
          <div class="tt-size">${formatSize(node.s)} ${node.t === 'd' ? `(${formatNumber(node.fc)} files)` : ''}</div>
          <div class="tt-path">${escapeHtml(node.p)}</div>
        `;
        // Position tooltip
        let tx = e.clientX + 12;
        let ty = e.clientY - 10;
        if (tx + 300 > window.innerWidth) tx = e.clientX - 310;
        if (ty + 80 > window.innerHeight) ty = e.clientY - 80;
        treemapTooltip.style.left = tx + 'px';
        treemapTooltip.style.top = ty + 'px';
        treemapCanvas.style.cursor = 'pointer';
      } else {
        treemapTooltip.style.display = 'none';
        treemapCanvas.style.cursor = 'default';
      }
    });

    treemapCanvas.addEventListener('mouseleave', () => {
      treemapTooltip.style.display = 'none';
    });

    // Click to drill down into directory
    treemapCanvas.addEventListener('click', (e) => {
      const rect = treemapCanvas.getBoundingClientRect();
      const x = e.clientX - rect.left;
      const y = e.clientY - rect.top;

      const hit = treemapRects.find(tr =>
        x >= tr.r.x && x <= tr.r.x + tr.r.w &&
        y >= tr.r.y && y <= tr.r.y + tr.r.h
      );

      if (hit && hit.node.t === 'd') {
        treemapRoot = hit.node;
        renderTreemap();

        // Also expand in tree view
        expandedPaths.add(hit.node.p);
        selectedPath = hit.node.p;
        renderTreeView();

        // Scroll to item
        const el = treeBody.querySelector(`[data-path="${CSS.escape(hit.node.p)}"]`);
        if (el) el.scrollIntoView({ block: 'center' });
      }
    });

    // Right-click to go up
    treemapCanvas.addEventListener('contextmenu', (e) => {
      e.preventDefault();
      if (treemapRoot && scanData && treemapRoot.p !== scanData.tree.p) {
        // Find parent
        const parent = findParent(scanData.tree, treemapRoot.p);
        if (parent) {
          treemapRoot = parent;
          renderTreemap();
        }
      }
    });
  }

  function findParent(node, targetPath) {
    if (!node.c) return null;
    for (const child of node.c) {
      if (child.p === targetPath) return node;
      if (child.t === 'd') {
        const found = findParent(child, targetPath);
        if (found) return found;
      }
    }
    return null;
  }

  // --- Helpers ---
  function escapeHtml(str) {
    const div = document.createElement('div');
    div.textContent = str;
    return div.innerHTML;
  }

  function shortenPath(p, maxLen) {
    if (!p || p.length <= maxLen) return p;
    const parts = p.split(/[/\\]/);
    if (parts.length <= 3) return p;
    return parts[0] + '\\...\\' + parts.slice(-2).join('\\');
  }

  // --- Column sorting ---
  document.querySelectorAll('.table-header .col[data-sort]').forEach(col => {
    col.addEventListener('click', () => {
      const sortKey = col.dataset.sort;
      const parent = col.closest('.tab-content');
      const wasAsc = col.classList.contains('sorted-asc');

      // Clear all sort indicators in this table
      parent.querySelectorAll('.col').forEach(c => {
        c.classList.remove('sorted-asc', 'sorted-desc');
      });

      const direction = wasAsc ? 'desc' : 'asc';
      col.classList.add('sorted-' + direction);

      if (!scanData) return;

      const tabId = parent.id;

      if (tabId === 'tab-files') {
        sortFilesView(sortKey, direction);
      } else if (tabId === 'tab-extensions') {
        sortExtensionsView(sortKey, direction);
      }
    });
  });

  function sortFilesView(key, dir) {
    const mul = dir === 'asc' ? 1 : -1;
    scanData.topFiles.sort((a, b) => {
      switch (key) {
        case 'name': return mul * a.name.localeCompare(b.name);
        case 'path': return mul * a.path.localeCompare(b.path);
        case 'size': return mul * (a.size - b.size);
        case 'ext': return mul * (a.extension || '').localeCompare(b.extension || '');
        case 'modified': return mul * ((a.modified || 0) - (b.modified || 0));
        default: return 0;
      }
    });
    renderFilesView();
  }

  function sortExtensionsView(key, dir) {
    const mul = dir === 'asc' ? 1 : -1;
    scanData.extensions.sort((a, b) => {
      switch (key) {
        case 'ext': return mul * a.extension.localeCompare(b.extension);
        case 'count': return mul * (a.count - b.count);
        case 'size': return mul * (a.totalSize - b.totalSize);
        default: return 0;
      }
    });
    renderExtensionsView();
  }

  // --- Start ---
  init();

})();
