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
  let cameraPolicyConfig = { force_cams: '', exclude_cams: '' };
  let formDirty = false;
  let logLinesCache = [];
  let activeTab = 'overview';
  let toastTimer = null;
  let cachedSynoToken = '';
  let stateAutoTimer = null;
  let stateFetching = false;
  let policySaving = false;
  let silentErrorCount = 0;
  let logAutoTimer = null;

  const AUTO_REFRESH_MS = 1000;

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
        if (activeTab === 'overview') {
          silentErrorCount = 0;
          syncStateAutoTimer();
          refreshState(false, { silent: true, poll: true });
        }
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
    if (cfg && typeof cfg.force_cams === 'string') {
      cameraPolicyConfig.force_cams = cfg.force_cams;
    }
    if (cfg && typeof cfg.exclude_cams === 'string') {
      cameraPolicyConfig.exclude_cams = cfg.exclude_cams;
    }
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

  function detSrcLabel(src, videoType) {
    const isH265 = (videoType === 6 || videoType === 8);
    if (src === 1) return '<span class="badge badge-ok">按 Surveillance Station</span>';
    if (src === 0) return '<span class="badge badge-neutral">按摄像机</span>';
    const h265Hint = isH265
      ? ' <span class="badge badge-warn" title="群晖未安装服务端 HEVC 扩展，网页隐藏了“按 Surveillance Station”，可右侧切换为“强制开启”由 RKNPU 接管">H.265</span>'
      : '';
    return `<span class="badge badge-neutral">已停用</span>${h265Hint}`;
  }

  function parseCamIdSet(csv) {
    const set = new Set();
    if (!csv) return set;
    String(csv).split(',').forEach((tok) => {
      const s = tok.trim();
      if (/^\d+$/.test(s)) set.add(parseInt(s, 10));
    });
    return set;
  }

  function resolveCamPolicy(cam) {
    const cid = Number(cam.cam_id);
    const exclRaw = (cameraPolicyConfig.exclude_cams || '').trim().toLowerCase();
    const forceRaw = (cameraPolicyConfig.force_cams || '').trim().toLowerCase();
    if (exclRaw === 'all' || exclRaw === '*' || parseCamIdSet(exclRaw).has(cid)) return 'exclude';
    if (forceRaw === 'all' || forceRaw === '*' || parseCamIdSet(forceRaw).has(cid)) return 'force';
    return cam.policy || 'auto';
  }

  async function applyCameraPolicy(camId, camName, newPolicy, selectEl) {
    const prevPolicy = selectEl.dataset.prevPolicy || 'auto';
    const forceSet = parseCamIdSet(cameraPolicyConfig.force_cams);
    const exclSet = parseCamIdSet(cameraPolicyConfig.exclude_cams);

    // If previously set to global 'all', expand only non-overridden state cleanly
    forceSet.delete(camId);
    exclSet.delete(camId);
    if (newPolicy === 'force') forceSet.add(camId);
    if (newPolicy === 'exclude') exclSet.add(camId);

    const forceCsv = Array.from(forceSet).sort((a, b) => a - b).join(',');
    const exclCsv = Array.from(exclSet).sort((a, b) => a - b).join(',');

    selectEl.disabled = true;
    policySaving = true;
    try {
      const data = await apiPost('save', {
        force_cams: forceCsv,
        exclude_cams: exclCsv,
      });
      cameraPolicyConfig.force_cams = data.config ? (data.config.force_cams || '') : forceCsv;
      cameraPolicyConfig.exclude_cams = data.config ? (data.config.exclude_cams || '') : exclCsv;
      if (currentConfig) {
        currentConfig.force_cams = cameraPolicyConfig.force_cams;
        currentConfig.exclude_cams = cameraPolicyConfig.exclude_cams;
      }
      selectEl.dataset.prevPolicy = newPolicy;
      selectEl.className = `cam-policy-select policy-${newPolicy}`;
      const modeName = newPolicy === 'force' ? '强制开启' : (newPolicy === 'exclude' ? '强制停用' : '跟随群晖');
      showToast(`已将「${camName || `Camera ${camId}`}」设为${modeName}，正在热重载…`);
      setTimeout(() => refreshState(false, { silent: true }), 1500);
    } catch (err) {
      selectEl.value = prevPolicy;
      selectEl.className = `cam-policy-select policy-${prevPolicy}`;
      showToast(`更新纳管策略失败：${err.message}`, 'error');
    } finally {
      policySaving = false;
      selectEl.disabled = false;
    }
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
    const btnToggle = $('btn-toggle-service');
    const btnRestart = $('btn-restart-service');
    $('card-pid').textContent = daemon.pid ? `PID: ${daemon.pid}` : 'PID: -';

    if (daemon.running) {
      if (btnToggle && !btnToggle.disabled) {
        btnToggle.dataset.ctl = 'stop';
        btnToggle.textContent = '停止';
        btnToggle.className = 'btn btn-sm btn-danger';
      }
      if (btnRestart) btnRestart.hidden = false;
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
      if (btnToggle && !btnToggle.disabled) {
        btnToggle.dataset.ctl = 'start';
        btnToggle.textContent = '启动';
        btnToggle.className = 'btn btn-sm btn-primary';
      }
      if (btnRestart) btnRestart.hidden = true;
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
      tbody.innerHTML = `<tr><td colspan="10" class="empty-cell">${
        daemon.running
          ? '暂未检测到运行中的摄像头（请确认 Surveillance Station 已启动并添加摄像头）'
          : '检测服务未运行，点击上方“启动”后将显示摄像头实时状态'
      }</td></tr>`;
      return;
    }

    const serviceEnabled = st.enabled !== false;
    const existingRows = Array.from(tbody.querySelectorAll('tr[data-row-cam-id]'));
    const sameOrder = existingRows.length === st.cameras.length &&
      existingRows.every((tr, idx) => Number(tr.dataset.rowCamId) === Number(st.cameras[idx].cam_id));

    if (!sameOrder) {
      tbody.innerHTML = st.cameras.map((c) => {
        const pol = resolveCamPolicy(c);
        const camName = c.name || `Camera ${c.cam_id}`;
        return `<tr data-row-cam-id="${c.cam_id}">
          <td data-col="id">${c.cam_id}</td>
          <td data-col="name"><strong>${escHtml(camName)}</strong></td>
          <td data-col="src"></td>
          <td data-col="policy"><select class="cam-policy-select policy-${pol}" data-cam-id="${c.cam_id}" data-cam-name="${escHtml(camName)}" data-prev-policy="${pol}" aria-label="${escHtml(camName)} 的 NPU 纳管策略">
            <option value="auto"${pol === 'auto' ? ' selected' : ''}>跟随群晖</option>
            <option value="force"${pol === 'force' ? ' selected' : ''}>强制开启</option>
            <option value="exclude"${pol === 'exclude' ? ' selected' : ''}>强制停用</option>
          </select></td>
          <td data-col="worker"></td>
          <td data-col="stream"></td>
          <td data-col="accel"></td>
          <td data-col="stats"></td>
          <td data-col="latency"></td>
          <td data-col="hit"></td>
        </tr>`;
      }).join('');
    }

    st.cameras.forEach((c) => {
      const tr = tbody.querySelector(`tr[data-row-cam-id="${c.cam_id}"]`);
      if (!tr) return;
      const pol = resolveCamPolicy(c);
      const shouldRun = serviceEnabled && !!c.cam_enabled && pol !== 'exclude' && (pol === 'force' || c.det_src === 1);
      let workerBadge;
      if (c.worker_running) {
        workerBadge = pol === 'force'
          ? '<span class="badge badge-ok">强制运行中</span>'
          : '<span class="badge badge-ok">运行中</span>';
      } else if (!serviceEnabled) {
        workerBadge = '<span class="badge badge-neutral">已暂停</span>';
      } else if (!c.cam_enabled) {
        workerBadge = '<span class="badge badge-neutral">设备已停用</span>';
      } else if (pol === 'exclude') {
        workerBadge = '<span class="badge badge-neutral">已排除</span>';
      } else if (shouldRun && !c.has_shm) {
        workerBadge = '<span class="badge badge-warn">等待视频流</span>';
      } else if (shouldRun && c.has_shm) {
        workerBadge = '<span class="badge badge-warn">启动中</span>';
      } else {
        workerBadge = '<span class="badge badge-neutral">未托管</span>';
      }

      const camName = c.name || `Camera ${c.cam_id}`;
      const streamText = c.worker_running && c.width && c.height
        ? `${c.width}×${c.height} ${(c.codec || '').toUpperCase()}`
        : ((c.worker_running || shouldRun) && c.has_shm ? '连接中' : '-');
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

      tr.querySelector('[data-col="name"]').innerHTML = `<strong>${escHtml(camName)}</strong>`;
      tr.querySelector('[data-col="src"]').innerHTML = detSrcLabel(c.det_src, c.video_type);
      tr.querySelector('[data-col="worker"]').innerHTML = workerBadge;
      tr.querySelector('[data-col="stream"]').textContent = streamText;
      tr.querySelector('[data-col="accel"]').innerHTML = accelBadges;
      tr.querySelector('[data-col="stats"]').innerHTML = statsText;
      tr.querySelector('[data-col="latency"]').textContent = latencyText;
      tr.querySelector('[data-col="hit"]').innerHTML = hitText;

      const sel = tr.querySelector('.cam-policy-select');
      if (sel && !policySaving && document.activeElement !== sel) {
        sel.dataset.camName = camName;
        if (sel.value !== pol) sel.value = pol;
        sel.dataset.prevPolicy = pol;
        sel.className = `cam-policy-select policy-${pol}`;
      }
    });
  }

  function updateSyncStatus(text, isError = false) {
    const el = $('sync-status');
    if (!el) return;
    el.textContent = text;
    el.classList.toggle('is-error', isError);
  }

  async function refreshState(forcePopulateForm = false, { silent = false, poll = false } = {}) {
    if (stateFetching) return;
    stateFetching = true;
    try {
      const data = await apiGet('state', poll ? '&poll=1' : '');
      silentErrorCount = 0;
      if (data.config) {
        cameraPolicyConfig.force_cams = data.config.force_cams || '';
        cameraPolicyConfig.exclude_cams = data.config.exclude_cams || '';
      }
      renderDaemon(data.daemon);
      if (forcePopulateForm || !currentConfig || !formDirty) {
        populateForm(data.config);
      }
      const nowStr = new Date().toLocaleTimeString('zh-CN', { hour12: false });
      updateSyncStatus(`实时 ${nowStr}`, false);
    } catch (err) {
      if (!silent) {
        showToast(`加载状态失败：${err.message}`, 'error');
        updateSyncStatus('同步失败 · 点此重连', true);
      } else {
        silentErrorCount++;
        updateSyncStatus('同步中断 · 点此重连', true);
        if (silentErrorCount >= 3) {
          stopStateAutoTimer();
        }
      }
    } finally {
      stateFetching = false;
    }
  }

  function stopStateAutoTimer() {
    if (stateAutoTimer) {
      clearInterval(stateAutoTimer);
      stateAutoTimer = null;
    }
  }

  function syncStateAutoTimer() {
    stopStateAutoTimer();
    stateAutoTimer = setInterval(() => {
      if (document.hidden || activeTab !== 'overview' || policySaving) return;
      refreshState(false, { silent: true, poll: true });
    }, AUTO_REFRESH_MS);
  }

  function initAutoRefresh() {
    document.addEventListener('visibilitychange', () => {
      if (!document.hidden && activeTab === 'overview') {
        silentErrorCount = 0;
        syncStateAutoTimer();
        refreshState(false, { silent: true, poll: true });
      }
    });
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
    $('sync-status').addEventListener('click', () => {
      silentErrorCount = 0;
      syncStateAutoTimer();
      refreshState(false, { silent: false, poll: false });
      if (activeTab === 'logs') refreshLogs();
    });

    $('cameras-tbody').addEventListener('change', (e) => {
      const sel = e.target.closest('.cam-policy-select');
      if (!sel) return;
      const cid = parseInt(sel.dataset.camId, 10);
      if (!Number.isFinite(cid)) return;
      applyCameraPolicy(cid, sel.dataset.camName || '', sel.value, sel);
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
        const origText = btn.textContent;
        const ctlBtns = document.querySelectorAll('[data-ctl]');
        ctlBtns.forEach((b) => { b.disabled = true; });
        btn.textContent = action === 'start' ? '启动中…' : (action === 'stop' ? '停止中…' : '重启中…');
        try {
          const data = await apiPost(action);
          showToast(data.message || `已执行 ${action}`);
          ctlBtns.forEach((b) => { b.disabled = false; });
          if (data.daemon) renderDaemon(data.daemon);
          setTimeout(() => refreshState(false, { silent: true }), 1200);
        } catch (err) {
          btn.textContent = origText;
          ctlBtns.forEach((b) => { b.disabled = false; });
          showToast(err.message, 'error');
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
  initAutoRefresh();
  bindEvents();
  refreshState(true, { silent: false, poll: false });
  syncStateAutoTimer();
})();
