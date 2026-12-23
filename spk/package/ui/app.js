(() => {
  'use strict';

  const API_URL = 'api.cgi';
  const COMMON_CLASSES = [
    { id: 'person', label: '人 (person)' },
    { id: 'car', label: '小汽车 (car)' },
    { id: 'motorcycle', label: '摩托车 (motorcycle)' },
    { id: 'bicycle', label: '自行车 (bicycle)' },
    { id: 'bus', label: '公交车 (bus)' },
    { id: 'truck', label: '卡车 (truck)' },
    { id: 'cat', label: '猫 (cat)' },
    { id: 'dog', label: '狗 (dog)' },
    { id: 'bird', label: '鸟 (bird)' },
    { id: 'backpack', label: '背包 (backpack)' },
  ];

  const PRESETS = new Set([
    'person,bicycle,car,motorcycle,bus,truck,cat,dog',
    'person',
    'person,bicycle,car,motorcycle,bus,truck',
    'all',
  ]);

  let currentConfig = null;
  let formDirty = false;
  let logLinesCache = [];
  let activeTab = 'overview';
  let toastTimer = null;
  let cachedSynoToken = '';
  let logAutoTimer = null;

  const $ = (id) => document.getElementById(id);

  function showToast(msg, type = 'ok') {
    const el = $('toast');
    el.textContent = msg;
    el.className = `toast toast-${type}`;
    el.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { el.hidden = true; }, 3500);
  }

  function readParentSynoToken() {
    try {
      if (window.parent && window.parent.SYNO && window.parent.SYNO.SDS &&
          window.parent.SYNO.SDS.Session && window.parent.SYNO.SDS.Session.SynoToken) {
        return window.parent.SYNO.SDS.Session.SynoToken;
      }
    } catch { /* cross-origin fallback */ }
    try {
      if (window.top && window.top.SYNO && window.top.SYNO.SDS &&
          window.top.SYNO.SDS.Session && window.top.SYNO.SDS.Session.SynoToken) {
        return window.top.SYNO.SDS.Session.SynoToken;
      }
    } catch { /* cross-origin fallback */ }
    return '';
  }

  async function getSynoToken(forceRefresh = false) {
    if (!forceRefresh) {
      const parentTok = readParentSynoToken();
      if (parentTok) {
        cachedSynoToken = parentTok;
        return cachedSynoToken;
      }
      if (cachedSynoToken) return cachedSynoToken;
    }
    try {
      const res = await fetch('/webman/login.cgi', {
        credentials: 'same-origin',
        cache: 'no-store',
      });
      const text = await res.text();
      const data = JSON.parse(text);
      if (data && data.SynoToken) {
        cachedSynoToken = data.SynoToken;
        return cachedSynoToken;
      }
    } catch { /* ignore */ }
    return cachedSynoToken;
  }

  async function apiRequest(method, action, { params = '', body = null, retried = false } = {}) {
    const token = await getSynoToken(retried);
    const headers = {};
    let tokQuery = '';
    if (token) {
      headers['X-SYNO-TOKEN'] = token;
      tokQuery = `&SynoToken=${encodeURIComponent(token)}`;
    }
    if (body !== null) headers['Content-Type'] = 'application/json';

    const url = `${API_URL}?action=${encodeURIComponent(action)}${params}${tokQuery}`;
    const res = await fetch(url, {
      method,
      credentials: 'same-origin',
      cache: 'no-store',
      headers,
      body: body !== null ? JSON.stringify(body) : undefined,
    });

    const contentType = (res.headers.get('content-type') || '').toLowerCase();
    const rawText = await res.text();
    let data = null;
    if (contentType.includes('application/json') || rawText.trim().startsWith('{')) {
      try {
        data = JSON.parse(rawText);
      } catch {
        data = null;
      }
    }

    if (!data) {
      if ((res.status === 403 || res.status === 401) && !retried) {
        return apiRequest(method, action, { params, body, retried: true });
      }
      if (res.status === 404) {
        throw new Error('套件未运行或入口已卸载，请在套件中心启动「RK NPU 监控检测」');
      }
      if (res.status === 403 || res.status === 401) {
        throw new Error('DSM 登录会话或 CSRF 令牌已失效，请刷新 DSM 页面后重试');
      }
      throw new Error(`接口返回异常 (HTTP ${res.status})，套件可能未在运行`);
    }

    if (!res.ok || !data.ok) {
      throw new Error(data.error || `HTTP ${res.status}`);
    }
    return data;
  }

  function apiGet(action, params = '') {
    return apiRequest('GET', action, { params });
  }

  function apiPost(action, body = {}) {
    return apiRequest('POST', action, { body });
  }

  function initTabs() {
    const tabs = document.querySelectorAll('[role="tab"]');
    tabs.forEach((tab) => {
      tab.addEventListener('click', () => {
        tabs.forEach((t) => {
          const isTarget = t === tab;
          t.classList.toggle('active', isTarget);
          t.setAttribute('aria-selected', String(isTarget));
          const panel = $(t.getAttribute('aria-controls'));
          if (panel) panel.hidden = !isTarget;
        });
        activeTab = tab.id.replace('tab-', '');
        if (activeTab === 'logs') refreshLogs();
      });
    });
  }

  function initClassCheckboxes() {
    const box = $('class-checkboxes');
    box.innerHTML = '';
    COMMON_CLASSES.forEach((cls) => {
      const label = document.createElement('label');
      label.className = 'class-opt';
      const cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.value = cls.id;
      cb.addEventListener('change', () => {
        syncTextFromCheckboxes();
        formDirty = true;
      });
      label.appendChild(cb);
      label.appendChild(document.createTextNode(cls.label));
      box.appendChild(label);
    });
  }

  function syncCheckboxesFromText(spec) {
    const raw = (spec || '').trim().toLowerCase();
    const isAll = raw === 'all';
    const set = new Set(raw.split(',').map((s) => s.trim()).filter(Boolean));
    document.querySelectorAll('#class-checkboxes input[type="checkbox"]').forEach((cb) => {
      cb.checked = isAll || set.has(cb.value);
    });
    const presetSel = $('cfg-classes-preset');
    presetSel.value = PRESETS.has(raw) ? raw : 'custom';
  }

  function syncTextFromCheckboxes() {
    const checked = [];
    document.querySelectorAll('#class-checkboxes input[type="checkbox"]:checked').forEach((cb) => {
      checked.push(cb.value);
    });
    const val = checked.length ? checked.join(',') : 'person';
    $('cfg-classes').value = val;
    $('cfg-classes-preset').value = PRESETS.has(val) ? val : 'custom';
  }

  function updateOverrideStates() {
    const nativeOn = $('cfg-native').checked;
    $('cfg-conf').disabled = nativeOn && !$('cfg-conf-explicit').checked;
    $('cfg-ratio').disabled = nativeOn && !$('cfg-ratio-explicit').checked;
  }

  function populateForm(cfg) {
    currentConfig = cfg;
    $('cfg-enabled').checked = !!cfg.enabled;
    $('cfg-detector').value = cfg.detector || 'auto';
    $('cfg-classes').value = cfg.classes || '';
    syncCheckboxesFromText(cfg.classes);
    $('cfg-rga').checked = !!cfg.rga;
    $('cfg-prefilter').checked = !!cfg.prefilter;
    $('cfg-diff-interval').value = cfg.diff_interval_ms;
    $('cfg-npu-interval').value = cfg.npu_interval_ms;
    $('cfg-threshold').value = cfg.threshold;
    $('cfg-native').checked = !!cfg.use_native_cfg;
    $('cfg-conf-explicit').checked = !!cfg.conf_explicit;
    $('cfg-conf').value = Number(cfg.conf_threshold).toFixed(2);
    $('cfg-ratio-explicit').checked = !!cfg.ratio_explicit;
    $('cfg-ratio').value = cfg.ratio_permille;
    $('cfg-nms').value = Number(cfg.nms_threshold).toFixed(2);
    $('cfg-event-sec').value = cfg.event_seconds;
    $('cfg-cooldown').value = cfg.cooldown;
    $('cfg-write-lag').value = cfg.write_lag;
    $('cfg-reclog-only').checked = !!cfg.reclog_only;
    $('cfg-verbose').checked = !!cfg.verbose;
    updateOverrideStates();
    formDirty = false;
  }

  function collectForm() {
    return {
      enabled: $('cfg-enabled').checked,
      detector: $('cfg-detector').value,
      classes: $('cfg-classes').value.trim(),
      rga: $('cfg-rga').checked,
      prefilter: $('cfg-prefilter').checked,
      diff_interval_ms: parseInt($('cfg-diff-interval').value, 10),
      npu_interval_ms: parseInt($('cfg-npu-interval').value, 10),
      threshold: parseInt($('cfg-threshold').value, 10),
      use_native_cfg: $('cfg-native').checked,
      conf_explicit: $('cfg-conf-explicit').checked,
      conf_threshold: parseFloat($('cfg-conf').value),
      ratio_explicit: $('cfg-ratio-explicit').checked,
      ratio_permille: parseInt($('cfg-ratio').value, 10),
      nms_threshold: parseFloat($('cfg-nms').value),
      event_seconds: parseInt($('cfg-event-sec').value, 10),
      cooldown: parseInt($('cfg-cooldown').value, 10),
      write_lag: parseInt($('cfg-write-lag').value, 10),
      reclog_only: $('cfg-reclog-only').checked,
      verbose: $('cfg-verbose').checked,
    };
  }

  function fmtTime(ts) {
    if (!ts) return '-';
    const d = new Date(ts * 1000);
    return d.toLocaleTimeString('zh-CN', { hour12: false });
  }

  function fmtDuration(startedAt) {
    if (!startedAt) return '';
    const sec = Math.max(0, Math.floor(Date.now() / 1000) - startedAt);
    const d = Math.floor(sec / 86400);
    const h = Math.floor((sec % 86400) / 3600);
    const m = Math.floor((sec % 3600) / 60);
    if (d > 0) return `已连续运行 ${d} 天 ${h} 小时`;
    if (h > 0) return `已连续运行 ${h} 小时 ${m} 分钟`;
    return `已连续运行 ${m} 分钟 ${sec % 60} 秒`;
  }

  function detSrcLabel(src) {
    if (src === 1) return '<span class="badge badge-ok">按 Surveillance Station</span>';
    if (src === 0) return '<span class="badge badge-neutral">按摄像机</span>';
    return '<span class="badge badge-neutral">已停用</span>';
  }

  function escHtml(s) {
    return String(s || '')
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;');
  }

  function renderDaemon(daemon) {
    const st = daemon.status;
    const sys = daemon.system || {};

    // Auth banner
    const banner = $('auth-banner');
    banner.hidden = !!daemon.authorized;
    if (daemon.setup_cmd) $('setup-cmd').textContent = daemon.setup_cmd;

    // Status pill & Engine card
    const pill = $('service-pill');
    const mState = $('metric-state');
    const mUptime = $('metric-uptime');
    $('card-pid').textContent = daemon.pid ? `PID: ${daemon.pid}` : 'PID: -';

    if (daemon.running) {
      if (st && st.enabled === false) {
        pill.className = 'status-pill status-paused';
        pill.textContent = '已暂停检测';
        mState.textContent = '已暂停';
        mUptime.textContent = '总开关已关闭（待机 0% 负载）';
      } else {
        pill.className = 'status-pill status-running';
        pill.textContent = '运行中';
        mState.textContent = '运行中';
        mUptime.textContent = st ? fmtDuration(st.started_at) : (daemon.legacy_mode ? '检测到旧版进程运行中' : '运行正常');
      }
      if (st && st.version) $('version-badge').textContent = `v${st.version}`;
    } else {
      pill.className = 'status-pill status-stopped';
      pill.textContent = daemon.authorized ? '已停止' : '待授权';
      mState.textContent = daemon.authorized ? '已停止' : '等待初始化';
      mUptime.textContent = daemon.authorized ? '点击下方“启动”开始检测' : '请先执行上方一次性权限初始化命令';
    }

    // Hardware chips
    const chips = [
      `<span class="badge ${sys.mpp_dev ? 'badge-ok' : 'badge-err'}">MPP ${sys.mpp_dev ? 'OK' : '缺失'}</span>`,
      `<span class="badge ${sys.rga_dev ? 'badge-ok' : 'badge-warn'}">RGA2 ${sys.rga_dev ? 'OK' : '未启用'}</span>`,
      `<span class="badge ${sys.dma32_heap ? 'badge-ok' : 'badge-warn'}">DMA32 ${sys.dma32_heap ? 'OK' : '回退'}</span>`,
    ];
    $('hw-chips').innerHTML = chips.join('');
    if (st) {
      $('metric-mode').textContent = `后端：${st.detector} · 帧差 ${st.diff_interval_ms}ms · NPU ${st.npu_interval_ms}ms`;
    } else {
      $('metric-mode').textContent = '检测模式：等待引擎汇报';
    }

    // NPU / VDEC / Temp
    $('metric-npu').textContent = sys.npu_freq_mhz != null
      ? `${sys.npu_freq_mhz} / ${sys.npu_max_mhz || 900} MHz`
      : 'NPU 未检测到';
    $('metric-vdec').textContent = sys.vdec_freq_mhz != null
      ? `VDEC 硬解频率：${sys.vdec_freq_mhz} MHz`
      : 'VDEC 频率未知';
    const tempEl = $('metric-temp');
    if (sys.soc_temp_c != null) {
      tempEl.textContent = `${sys.soc_temp_c.toFixed(1)} °C`;
      tempEl.className = `badge ${sys.soc_temp_c >= 75 ? 'badge-err' : (sys.soc_temp_c >= 60 ? 'badge-warn' : 'badge-ok')}`;
    }

    // Workers & memory
    const activeWorkers = st ? st.active_workers : 0;
    const totalCams = st && st.cameras ? st.cameras.length : 0;
    $('metric-workers').textContent = `${activeWorkers} / ${totalCams} 路托管中`;
    $('metric-mem').textContent = sys.mem_avail_mb != null
      ? `可用 ${sys.mem_avail_mb} MiB / 总计 ${sys.mem_total_mb} MiB`
      : '内存信息未知';

    // Cameras table
    const tbody = $('cameras-tbody');
    if (!st || !st.cameras || st.cameras.length === 0) {
      tbody.innerHTML = `<tr><td colspan="9" class="empty-cell">${
        daemon.running
          ? '暂未检测到运行中的摄像头（请确认 Surveillance Station 已启动并添加摄像头）'
          : '检测服务未运行，点击上方“启动”后将显示摄像头实时状态'
      }</td></tr>`;
      return;
    }

    tbody.innerHTML = st.cameras.map((c) => {
      const workerBadge = c.worker_running
        ? '<span class="badge badge-ok">运行中</span>'
        : (c.det_src === 1 && !c.has_shm
          ? '<span class="badge badge-warn">等待视频流</span>'
          : '<span class="badge badge-neutral">未托管</span>');
      const streamText = c.width && c.height
        ? `${c.width}×${c.height} ${(c.codec || '').toUpperCase()}`
        : (c.has_shm ? '连接中' : '-');
      const accelBadges = c.worker_running
        ? `<span class="badge ${c.rga_active ? 'badge-ok' : 'badge-neutral'}">${c.rga_active ? 'RGA2' : 'CPU'}</span>${
            c.zero_copy ? ' <span class="badge badge-ok">ZC</span>' : ''
          }`
        : '-';
      const statsText = c.worker_running
        ? `${c.decoded_frames} / ${c.npu_inferences} / <strong>${c.hits}</strong>`
        : '-';
      const latencyText = c.npu_inferences > 0
        ? `${c.last_pre_ms.toFixed(1)} + ${c.last_infer_ms.toFixed(1)} ms`
        : '-';
      const hitText = c.last_hit_desc
        ? `${escHtml(c.last_hit_desc)} <span class="muted">(${fmtTime(c.last_hit_time)})</span>`
        : '-';

      return `<tr>
        <td>${c.cam_id}</td>
        <td><strong>${escHtml(c.name || `Camera ${c.cam_id}`)}</strong></td>
        <td>${detSrcLabel(c.det_src)}</td>
        <td>${workerBadge}</td>
        <td>${escHtml(streamText)}</td>
        <td>${accelBadges}</td>
        <td>${statsText}</td>
        <td>${latencyText}</td>
        <td>${hitText}</td>
      </tr>`;
    }).join('');
  }

  async function refreshState(forcePopulateForm = false) {
    try {
      const data = await apiGet('state');
      renderDaemon(data.daemon);
      if (forcePopulateForm || !currentConfig || !formDirty) {
        populateForm(data.config);
      }
    } catch (err) {
      showToast(`加载状态失败：${err.message}`, 'error');
    }
  }

  function renderLogLines() {
    const filter = $('log-filter').value.trim().toLowerCase();
    const lines = filter
      ? logLinesCache.filter((l) => l.toLowerCase().includes(filter))
      : logLinesCache;
    const pre = $('log-output');
    const atBottom = pre.scrollHeight - pre.scrollTop - pre.clientHeight < 40;
    pre.textContent = lines.length ? lines.join('\n') : '（暂无匹配日志）';
    if (atBottom) pre.scrollTop = pre.scrollHeight;
  }

  async function refreshLogs() {
    try {
      const n = $('log-lines').value;
      const data = await apiGet('logs', `&lines=${encodeURIComponent(n)}`);
      logLinesCache = data.lines || [];
      renderLogLines();
    } catch (err) {
      $('log-output').textContent = `加载日志失败：${err.message}`;
      if ($('log-auto').checked) {
        $('log-auto').checked = false;
        syncLogAutoTimer();
      }
    }
  }

  function syncLogAutoTimer() {
    if (logAutoTimer) {
      clearInterval(logAutoTimer);
      logAutoTimer = null;
    }
    if ($('log-auto').checked) {
      logAutoTimer = setInterval(() => {
        if (!document.hidden && activeTab === 'logs') refreshLogs();
      }, 5000);
    }
  }

  function bindEvents() {
    $('btn-refresh').addEventListener('click', () => {
      refreshState(false);
      if (activeTab === 'logs') refreshLogs();
    });

    $('btn-copy-cmd').addEventListener('click', async () => {
      const text = $('setup-cmd').textContent;
      try {
        await navigator.clipboard.writeText(text);
        showToast('初始化命令已复制');
      } catch {
        const range = document.createRange();
        range.selectNodeContents($('setup-cmd'));
        const sel = window.getSelection();
        sel.removeAllRanges();
        sel.addRange(range);
        document.execCommand('copy');
        showToast('初始化命令已复制');
      }
    });

    document.querySelectorAll('[data-ctl]').forEach((btn) => {
      btn.addEventListener('click', async () => {
        const action = btn.dataset.ctl;
        btn.disabled = true;
        try {
          const data = await apiPost(action);
          showToast(data.message || `已执行 ${action}`);
          if (data.daemon) renderDaemon(data.daemon);
          setTimeout(() => refreshState(false), 1200);
        } catch (err) {
          showToast(err.message, 'error');
        } finally {
          btn.disabled = false;
        }
      });
    });

    const form = $('settings-form');
    form.addEventListener('input', () => { formDirty = true; });
    form.addEventListener('change', () => {
      formDirty = true;
      updateOverrideStates();
    });

    $('cfg-classes-preset').addEventListener('change', (e) => {
      if (e.target.value !== 'custom') {
        $('cfg-classes').value = e.target.value;
        syncCheckboxesFromText(e.target.value);
      }
    });

    $('cfg-classes').addEventListener('input', (e) => {
      syncCheckboxesFromText(e.target.value);
    });

    form.addEventListener('submit', async (e) => {
      e.preventDefault();
      const saveBtn = $('btn-save');
      saveBtn.disabled = true;
      try {
        const data = await apiPost('save', collectForm());
        populateForm(data.config);
        showToast(data.message || '配置已保存并热生效');
        setTimeout(() => refreshState(false), 1200);
      } catch (err) {
        showToast(`保存失败：${err.message}`, 'error');
      } finally {
        saveBtn.disabled = false;
      }
    });

    $('btn-reset').addEventListener('click', async () => {
      if (!window.confirm('确定要恢复所有检测参数为出厂默认值吗？')) return;
      try {
        const data = await apiPost('reset');
        populateForm(data.config);
        showToast(data.message || '已恢复默认参数');
        setTimeout(() => refreshState(false), 1200);
      } catch (err) {
        showToast(`重置失败：${err.message}`, 'error');
      }
    });

    $('log-filter').addEventListener('input', renderLogLines);
    $('log-lines').addEventListener('change', refreshLogs);
    $('log-auto').addEventListener('change', syncLogAutoTimer);
    $('btn-log-refresh').addEventListener('click', refreshLogs);
  }

  initTabs();
  initClassCheckboxes();
  bindEvents();
  refreshState(true);
})();
