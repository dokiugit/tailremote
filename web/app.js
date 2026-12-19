import { setViewerOffer, supportsEfficientHEVC } from './codec.js';
import { api } from './api.js';
import { onLanguageChange, setHostLanguage, t } from './i18n.js';
import { createZoom, createDesktopView } from './zoom.js';
import { inputSender, installInput } from './input.js';
import { installTransfer } from './transfer.js';
import { installMobileUI } from './mobile-ui.js';
import { formatNetworkPath, installPanels } from './panels.js';

const $ = (id) => document.getElementById(id);
startViewer();

function startViewer() {
  document.body.classList.add('view-mode');
  $('viewer').hidden = false;
  const video = $('screen');
  const wsCanvas = $('wsCanvas');
  // WebSocket/TCP fallback transport: selected by ?transport=ws (or the
  // window.__tailremoteForceWs test override). WebRTC stays the default.
  const useWsTransport = () =>
    new URLSearchParams(location.search).get('transport') === 'ws' ||
    window.__tailremoteForceWs === true;
  function showWsCanvas() {
    video.style.display = 'none';
    wsCanvas.style.display = 'block';
  }
  function hideWsCanvas() {
    wsCanvas.style.display = 'none';
    video.style.display = '';
  }
  const touchViewer =
    matchMedia('(pointer: coarse)').matches ||
    (navigator.maxTouchPoints > 0 && matchMedia('(max-width: 1024px)').matches && !matchMedia('(pointer: fine)').matches);
  const phoneViewer = touchViewer && Math.min(screen.width, screen.height) < 600;
  document.body.classList.toggle('touch-mode', touchViewer);
  const stage = $('stage');
  const toolbar = $('toolbar');
  const panel = $('panel');
  let host,
    display,
    prefs,
    current,
    input,
    hideTimer,
    hudTimer,
    connectOverlayTimer,
    slowConnectTimer,
    slowConnectPoll,
    viewerHz = 60,
    version = 0;
  let hostUpdating = false;
  let updatePollTimer;
  let updatePollGeneration = 0;
  let autoReconnectTimer = null;
  let disconnectTimer = null;
  let autoReconnectAttempts = 0;
  let pendingReconnect = false;
  let suppressAutoReconnect = false;
  const AUTO_RECONNECT_DELAYS = [250, 500, 1000, 2000, 3500, 5000];
  let completedUpdateVersion = sessionStorage.getItem('tailremote-updated-version');
  sessionStorage.removeItem('tailremote-updated-version');

  function clearAutoReconnect(resetAttempts = false) {
    clearTimeout(autoReconnectTimer);
    autoReconnectTimer = null;
    clearTimeout(disconnectTimer);
    disconnectTimer = null;
    pendingReconnect = false;
    if (resetAttempts) autoReconnectAttempts = 0;
  }

  function scheduleAutoReconnect(fallbackMessage) {
    if (hostUpdating || suppressAutoReconnect || !display) return false;
    clearTimeout(autoReconnectTimer);
    autoReconnectTimer = null;
    clearTimeout(disconnectTimer);
    disconnectTimer = null;
    if (document.visibilityState !== 'visible') {
      pendingReconnect = true;
      return true;
    }
    if (autoReconnectAttempts >= AUTO_RECONNECT_DELAYS.length) {
      clearAutoReconnect(true);
      showConnection(fallbackMessage || t('conn.lost'), true);
      return false;
    }
    const delay = AUTO_RECONNECT_DELAYS[autoReconnectAttempts++];
    showConnection(host?.name ? t('conn.connectingTo', { name: host.name }) : t('conn.connecting'), false);
    autoReconnectTimer = setTimeout(() => {
      autoReconnectTimer = null;
      if (!hostUpdating && !suppressAutoReconnect && display) connect();
    }, delay);
    return true;
  }

  function receiveHostUpdate(update) {
    panels.refreshUpdate(update);
    if (hostUpdating && ['error', 'available', 'idle'].includes(update?.state)) {
      hostUpdating = false;
      ++updatePollGeneration;
      clearTimeout(updatePollTimer);
      sessionStorage.removeItem('tailremote-updated-version');
      completedUpdateVersion = null;
      if (current?.pc?.connectionState === 'connected' || current?.ws?.ready) {
        $('connection').hidden = true;
        $('connectionSub').hidden = true;
        current.armFirstFrameWatchdog?.();
      }
      else showConnection(update.error || t('update.failed'), true);
      if (update.state === 'error') transfer.showToast(update.error || t('update.failed'), 5000);
      return;
    }
    if (update?.state !== 'installing' || hostUpdating) return;
    panels.closePanel();
    sessionStorage.setItem('tailremote-updated-version', update.available || '');
    showConnection(t('update.reconnectingTitle', { version: update.available || '' }));
    hostUpdating = true;
    $('connectionSub').textContent = t('update.reconnectingSub');
    $('connectionSub').hidden = false;
    const expectedVersion = update.available;
    const pollGeneration = ++updatePollGeneration;
    const deadline = Date.now() + 45000;
    const poll = async () => {
      if (!hostUpdating || pollGeneration !== updatePollGeneration) return;
      const remaining = deadline - Date.now();
      if (remaining <= 0) {
        hostUpdating = false;
        showConnection(t('conn.lost'), true);
        return;
      }
      try {
        const response = await fetch('/api/status', { cache: 'no-store', signal: AbortSignal.timeout(Math.min(remaining, 2000)) });
        if (!hostUpdating || pollGeneration !== updatePollGeneration) return;
        if (response.ok) {
          const status = await response.json();
          if (!hostUpdating || pollGeneration !== updatePollGeneration) return;
          if (expectedVersion && status.update?.current === expectedVersion) {
            location.reload();
            return;
          }
          receiveHostUpdate(status.update);
        }
      } catch {}
      if (hostUpdating && pollGeneration === updatePollGeneration) {
        updatePollTimer = setTimeout(poll, Math.min(350, Math.max(0, deadline - Date.now())));
      }
    };
    updatePollTimer = setTimeout(poll, 400);
  }

  let selectionGeneration = 0;
  const beginSelection = () => ++selectionGeneration;
  const isSelectionCurrent = (generation) => generation === selectionGeneration;
  function measureViewerHz() {
    return new Promise((resolve) => {
      let done = false;
      const finish = (hz) => {
        if (done) return;
        done = true;
        resolve(hz);
      };
      const fallback = setTimeout(() => finish(60), 400);
      const deltas = [];
      let last = 0;
      const step = (now) => {
        if (done) return;
        if (last) deltas.push(now - last);
        last = now;
        if (deltas.length < 14) {
          requestAnimationFrame(step);
          return;
        }
        clearTimeout(fallback);
        deltas.sort((a, b) => a - b);
        const median = deltas[Math.floor(deltas.length / 2)];
        const hz = median > 0 ? 1000 / median : 60;
        finish(hz >= 110 ? 120 : hz >= 82 ? 90 : 60);
      };
      requestAnimationFrame(step);
    });
  }
  const viewerHzReady = measureViewerHz().then((hz) => {
    viewerHz = hz;
    return hz;
  });
  function availableFps() {
    const rawHost = Number(display?.refreshRate) || 60;
    const hostHz = rawHost >= 110 ? 120 : rawHost >= 82 ? 90 : 60;
    const cap = Math.min(hostHz, viewerHz);
    return [30, 60, 90, 120].filter((f) => f <= cap);
  }
  const defaults = {
    codec: 'auto',
    fps: 60,
    maxBitrate: 'auto',
    audio: true,
    touch: 'trackpad',
    view: 'fit',
    hud: false,
  };
  const prefKey = () => 'tailremote.display.' + display.id;

  async function load() {
    const generation = beginSelection();
    stopSession();
    display = null;
    suppressAutoReconnect = true;
    try {
      const status = await api('/api/status');
      if (!isSelectionCurrent(generation)) return;
      host = status;
      if (completedUpdateVersion && status.update?.current !== completedUpdateVersion) {
        completedUpdateVersion = null;
      }
      receiveHostUpdate(host.update);
      if (hostUpdating) return;
      if (host.language) setHostLanguage(host.language);
      if (host.sameDevice) {
        showConnection(t('conn.sameDevice'), true);
        $('reconnect').hidden = true;
        return;
      }
      const routeID =
        location.pathname.split('/')[1] === 'display'
          ? decodeURIComponent(location.pathname.split('/')[2] || '')
          : null;
      const id = routeID ?? localStorage.getItem('tailremote.lastDisplay');
      let next = host.displays.find((d) => d.id === id);
      if (routeID && !next) throw new Error(t('conn.displayGone'));
      next ??= host.displays.find((d) => d.primary) || host.displays[0];
      if (!host.screenRecording && host.platform !== 'windows')
        throw new Error(t('conn.needScreenPerm'));
      if (!next) {
        showConnection(t('conn.noDisplay'), true);
        $('addVirtualButton').hidden = host.virtualDisplays === false;
        return;
      }
      await selectDisplay(next, false, generation);
    } catch (error) {
      if (!isSelectionCurrent(generation)) return;
      if (error.language) setHostLanguage(error.language);
      if (error.status === 401 || error.authRequired) {
        showAuth();
        return;
      }
      showConnection(error.message, true);
    }
  }

  function save() {
    localStorage.setItem(prefKey(), JSON.stringify(prefs));
  }
  const setLabel = (id, text) => {
    const el = $(id);
    const label = el.querySelector('.btnLabel');
    if (label) label.textContent = text;
    else el.textContent = text;
  };
  async function selectDisplay(next, push, generation = beginSelection(), matchViewer = true) {
    if (!isSelectionCurrent(generation)) return;
    await viewerHzReady;
    if (!isSelectionCurrent(generation)) return;
    if (next.isVirtual && matchViewer && !phoneViewer) {
      const isWin = host.platform === 'windows';
      const dpr = Math.max(1, window.devicePixelRatio || 1);
      const targetW = isWin ? Math.round(screen.width * dpr) : screen.width;
      const targetH = isWin ? Math.round(screen.height * dpr) : screen.height;
      const curW = isWin ? (next.pixelWidth || next.width) : next.width;
      const curH = isWin ? (next.pixelHeight || next.height) : next.height;
      const wantHiDPI = !isWin && dpr >= 1.5;
      const curHiDPI = !isWin && (next.pixelWidth || next.width) > next.width;
      if (curW !== targetW || curH !== targetH || curHiDPI !== wantHiDPI) {
        try {
          next = await api('/api/displays/' + encodeURIComponent(next.id) + '/mode', 'POST', isWin
            ? { width: targetW, height: targetH, hiDPI: false }
            : { width: targetW, height: targetH, hiDPI: wantHiDPI });
        } catch {
          // Keep current virtual mode if the host cannot apply this geometry.
        }
      }
    }
    if (!isSelectionCurrent(generation)) return;
    const prevSession = current;
    const prevCodec = prefs?.codec;
    display = next;
    const saved = JSON.parse(localStorage.getItem(prefKey()) || '{}');
    prefs = Object.fromEntries(Object.entries(defaults).map(([key, value]) => [key, saved[key] ?? value]));
    const tiers = availableFps();
    if (!tiers.includes(prefs.fps)) prefs.fps = tiers[tiers.length - 1];
    if (!['auto', '20', '6', '1'].includes(String(prefs.maxBitrate))) prefs.maxBitrate = 'auto';
    const hostCodecs = Array.isArray(host.codecs) ? host.codecs : [];
    if (prefs.codec !== 'auto' && !hostCodecs.includes(prefs.codec)) prefs.codec = 'auto';
    localStorage.setItem('tailremote.lastDisplay', display.id);
    const path = '/display/' + encodeURIComponent(display.id);
    if (push) history.pushState(null, '', path);
    else if (location.pathname !== path) history.replaceState(null, '', path);
    document.title =
      host.displays.length > 1
        ? host.name + ' · ' + display.name + ' · TailRemote'
        : host.name + ' · TailRemote';
    if (!touchViewer) zoom.setViewMode(prefs.view);
    setLabel('displayButton', display.name);
    $('displayButton').title = t('toolbar.displayTitle');
    refreshBadges();
    refreshTouchMode();
    refreshSound();
    refreshHud();
    if (
      prevSession?.id &&
      current === prevSession &&
      prevSession.pc?.connectionState === 'connected' &&
      !hostUpdating &&
      prevCodec === prefs.codec &&
      !(prefs.audio && !prevSession.audio)
    ) {
      try {
        while (prevSession.switching) {
          await prevSession.switching;
          if (!isSelectionCurrent(generation) || current !== prevSession) return;
        }
        const bitrate = prefs.maxBitrate === 'auto' ? null : Number(prefs.maxBitrate);
        const switchReq = api('/api/sessions/' + encodeURIComponent(prevSession.id) + '/display', 'POST', {
          displayId: display.id,
          fps: prefs.fps,
          maxBitrateMbps: bitrate,
          updateBitrate: true,
          showCursor: touchViewer && prefs.touch === 'touch',
        });
        prevSession.switching = switchReq.catch(() => {});
        try {
          await switchReq;
        } finally {
          if (prevSession.switching) prevSession.switching = null;
        }
        if (!isSelectionCurrent(generation) || current !== prevSession) return;
        tabChannel?.postMessage({ type: 'claim', tabId, displayId: display.id });
        prevSession.applyAudio?.();
        prevSession.sendRaw?.('request-keyframe');
        return;
      } catch {
        if (!isSelectionCurrent(generation)) return;
      }
    }
    stopSession();
    await connect();
  }

  let hudPrev = null;
  function setRevealNetState(state) {
    const bar = $('revealBar');
    if (!bar) return;
    if (!state || state === 'ok') delete bar.dataset.net;
    else bar.dataset.net = state;
  }
  let hudPath = '';
  let hudPathSession = null;
  let hudPathFetchedAt = 0;
  function setRevealRelayState(path) {
    const bar = $('revealBar');
    if (!bar) return;
    const isRelay = typeof path === 'string' && path.startsWith('relay:');
    if (isRelay) {
      bar.dataset.relay = 'true';
      bar.title = t('toolbar.showControls') + ' (' + formatNetworkPath(path) + ')';
    } else {
      delete bar.dataset.relay;
      bar.title = t('toolbar.showControls');
    }
  }
  function refreshHud() {
    clearInterval(hudTimer);
    hudPrev = null;
    const hud = $('statsHud');
    const showHud = Boolean(prefs?.hud);
    hud.hidden = !showHud;
    if (showHud) {
      $('statsHudText').textContent = t('hud.connecting');
      $('statsHudDot').className = 'hudDot';
    }
    const sampleHud = async () => {
      if (document.visibilityState !== 'visible') return;
      const session = current;
      if (!session) {
        setRevealNetState('ok');
        setRevealRelayState('');
        hudPath = '';
        hudPathSession = null;
        return;
      }
      if (session.pc && (session.pc.connectionState === 'disconnected' || session.pc.connectionState === 'failed')) {
        setRevealNetState('err');
        return;
      }
      if (session.id) {
        const nowMs = Date.now();
        if (hudPathSession !== session || nowMs - hudPathFetchedAt >= 5000) {
          hudPathSession = session;
          hudPathFetchedAt = nowMs;
          api('/api/sessions/' + encodeURIComponent(session.id) + '/stats')
            .then((rec) => {
              if (current !== session) return;
              hudPath = rec.networkPath || '';
              setRevealRelayState(hudPath);
            })
            .catch(() => {});
        }
      }
      try {
        const report = await session.pc.getStats();
        if (session !== current) return;
        let videoIn, codec, pair;
        for (const s of report.values()) {
          if (s.type === 'inbound-rtp' && s.kind === 'video') videoIn = s;
          if (s.type === 'candidate-pair' && s.nominated && s.state === 'succeeded') pair = s;
        }
        if (videoIn?.codecId) codec = report.get(videoIn.codecId);
        if (!videoIn) return;
        const now = videoIn.timestamp;
        const bytes = videoIn.bytesReceived ?? 0;
        const recv = videoIn.packetsReceived ?? 0;
        const lost = videoIn.packetsLost ?? 0;
        let mbps = null, lossPct = 0;
        if (hudPrev && hudPrev.session === session && now > hudPrev.now) {
          const dt = (now - hudPrev.now) / 1000;
          mbps = ((bytes - hudPrev.bytes) * 8) / (dt * 1e6);
          const dRecv = Math.max(0, recv - hudPrev.recv);
          const dLost = Math.max(0, lost - hudPrev.lost);
          lossPct = dRecv + dLost > 0 ? (dLost * 100) / (dRecv + dLost) : 0;
        }
        hudPrev = { session, now, bytes, recv, lost };
        const fps = Number.isFinite(videoIn.framesPerSecond) ? Math.round(videoIn.framesPerSecond) : null;
        const rtt = Number.isFinite(pair?.currentRoundTripTime) ? Math.round(pair.currentRoundTripTime * 1000) : null;
        const barState =
          (rtt !== null && rtt >= 260) || lossPct >= 4
            ? 'err'
            : (rtt !== null && rtt >= 120) || lossPct >= 1
              ? 'warn'
              : 'ok';
        setRevealNetState(barState);
        if (!prefs?.hud) return;
        const relayLabel = hudPath.startsWith('relay:') ? formatNetworkPath(hudPath) : null;
        const parts = [
          codec?.mimeType ? codec.mimeType.split('/')[1]?.toUpperCase() : null,
          fps !== null ? fps + ' fps' : null,
          rtt !== null ? rtt + ' ms' : null,
          relayLabel,
          mbps !== null ? mbps.toFixed(1) + ' Mbps' : null,
          lossPct >= 0.1 ? t('hud.loss', { pct: lossPct.toFixed(1) }) : t('hud.loss', { pct: '0' }),
        ].filter(Boolean);
        $('statsHudText').textContent = parts.join(' · ') || t('hud.waiting');
        const state =
          (rtt !== null && rtt >= 100) || lossPct >= 3
            ? 'err'
            : (rtt !== null && rtt >= 40) || lossPct >= 1
              ? 'warn'
              : 'ok';
        $('statsHudDot').className = 'hudDot ' + state;
      } catch {
        // Ignore transient stats errors while reconnecting.
      }
    };
    if (document.visibilityState !== 'visible') return;
    sampleHud();
    hudTimer = setInterval(sampleHud, 1000);
  }

  function refreshBadges() {
    if (!display || !prefs) return;
    const mismatch = !phoneViewer && (display.width !== screen.width || display.height !== screen.height);
    $('displayMismatchDot').hidden = !mismatch;
    const capLabel = prefs.maxBitrate === 'auto' ? '' : prefs.maxBitrate + 'M · ';
    setLabel('qualityButton', capLabel + prefs.fps + ' fps');
    $('qualityButton').title = t('toolbar.streamTitle');
  }

  function showConnection(title, failed = false) {
    if (hostUpdating) return;
    $('connectionSub').hidden = true;
    clearTimeout(connectOverlayTimer);
    $('connection').hidden = false;
    $('connection').classList.toggle('failed', failed);
    $('connectionTitle').textContent = title;
    $('authForm').hidden = true;
    $('authError').hidden = true;
    $('switchDirection').hidden = true;
    $('keepDirection').hidden = true;
    $('addVirtualButton').hidden = true;
    $('fallbackH264Button').hidden = true;
    $('reconnect').hidden = !failed;
    if (failed) clearSlowConnect();
    reveal();
  }

  function clearSlowConnect() {
    clearTimeout(slowConnectTimer);
    clearInterval(slowConnectPoll);
    slowConnectTimer = null;
    slowConnectPoll = null;
    $('fallbackH264Button').hidden = true;
  }

  function startSlowConnectDiag(session) {
    clearSlowConnect();
    const updateDiag = async () => {
      if (hostUpdating || current !== session || $('connection').hidden || $('connection').classList.contains('failed')) {
        clearSlowConnect();
        return;
      }
      const ice = session.pc.iceConnectionState || 'new';
      let pkts = 0;
      let decoded = 0;
      try {
        const report = await session.pc.getStats();
        for (const s of report.values()) {
          if (s.type === 'inbound-rtp' && s.kind === 'video') {
            pkts = s.packetsReceived || 0;
            decoded = s.framesDecoded || 0;
            break;
          }
        }
      } catch {}
      if (hostUpdating || current !== session || $('connection').hidden || $('connection').classList.contains('failed')) return;
      const sub = $('connectionSub');
      if (ice !== 'connected' && ice !== 'completed') {
        sub.textContent = t('conn.diagIce', { state: ice });
      } else if (pkts === 0) {
        sub.textContent = t('conn.diagNoVideo');
      } else {
        sub.textContent = t('conn.diagDecode', { pkts, decoded });
      }
      sub.hidden = false;
      const hostCodecs = Array.isArray(host?.codecs) ? host.codecs : [];
      const canH264 = hostCodecs.length === 0 || hostCodecs.includes('H264');
      $('fallbackH264Button').hidden = !(canH264 && (prefs.codec !== 'H264' || String(prefs.maxBitrate) !== '1'));
    };
    slowConnectTimer = setTimeout(() => {
      slowConnectTimer = null;
      updateDiag();
      slowConnectPoll = setInterval(updateDiag, 1000);
    }, 4000);
  }

  function showAuth(message = '') {
    showConnection(t('conn.authPrompt'), true);
    $('reconnect').hidden = true;
    $('authForm').hidden = false;
    $('authError').textContent = message;
    $('authError').hidden = !message;
    $('authSubmit').disabled = false;
    setTimeout(() => $('authToken').focus(), 0);
  }

  $('authForm').onsubmit = async (event) => {
    event.preventDefault();
    const token = $('authToken').value.trim();
    if (!token) return;
    $('authSubmit').disabled = true;
    $('authError').hidden = true;
    try {
      await api('/api/auth', 'POST', { token });
      $('authToken').value = '';
      showConnection(t('conn.connecting'));
      await load();
    } catch (error) {
      if (error.language) setHostLanguage(error.language);
      showAuth(error.message || t('conn.badToken'));
    }
  };

  const touchCursor = $('touchCursor');
  const TOUCH_CURSORS = {
    default: {
      cx: 3.8, cy: 2.3,
      svg: '<path d="M4 2.5L4 19.2L8.4 14.9L11.6 21.4L14.2 20.1L11 13.7L17.2 13.7Z" fill="#111114" stroke="#ffffff" stroke-width="1.65" stroke-linejoin="round"/>',
    },
    pointer: {
      cx: 9.2, cy: 2.2,
      svg: '<path d="M8.2 11.2V3.3a1.45 1.45 0 0 1 2.9 0v5.1h.6a1.35 1.35 0 0 1 2.4.7h.5a1.35 1.35 0 0 1 2.3.8h.3a1.35 1.35 0 0 1 2.3 1v3.7c0 3.7-2.4 6.2-5.9 6.2H11c-2.1 0-3.7-1-4.8-2.9l-2.3-3.8a1.45 1.45 0 0 1 2.4-1.6l1.9 2.2Z" fill="#ffffff" stroke="#111114" stroke-width="1.2" stroke-linejoin="round"/><path d="M11.3 9.2v2.9M14.1 9.8v2.5M16.9 10.6v2" fill="none" stroke="#111114" stroke-width="0.95" stroke-linecap="round"/>',
    },
    text: {
      cx: 12, cy: 12,
      svg: '<path d="M9 4h6M9 20h6M12 4v16" fill="none" stroke="#ffffff" stroke-width="3.4" stroke-linecap="round"/><path d="M9 4h6M9 20h6M12 4v16" fill="none" stroke="#111114" stroke-width="1.6" stroke-linecap="round"/>',
    },
    grab: {
      cx: 12, cy: 11,
      svg: '<path d="M7.8 11.8V6.1a1.35 1.35 0 0 1 2.7 0v3.7h.3V4.9a1.35 1.35 0 0 1 2.7 0v4.9h.3V5.8a1.35 1.35 0 0 1 2.7 0v4.4h.3V7.6a1.3 1.3 0 0 1 2.6 0v6.6c0 3.5-2.3 6-5.8 6h-2.4c-2.1 0-3.7-1-4.8-2.8l-1.9-3.1a1.4 1.4 0 0 1 2.3-1.6l1 1.3Z" fill="#ffffff" stroke="#111114" stroke-width="1.15" stroke-linejoin="round"/><path d="M10.6 9.8v2.4M13.6 9.8v2.4M16.6 10.2v2.2" fill="none" stroke="#111114" stroke-width="0.9" stroke-linecap="round"/>',
    },
    grabbing: {
      cx: 12, cy: 12,
      svg: '<path d="M7.5 11.4V9.3a1.35 1.35 0 0 1 2.7 0v-.5a1.35 1.35 0 0 1 2.7 0v.2a1.35 1.35 0 0 1 2.7 0v.6a1.3 1.3 0 0 1 2.6 0v4.8c0 3.2-2.2 5.4-5.5 5.4h-2.4c-2.1 0-3.6-1-4.6-2.7l-1.3-2.3a1.35 1.35 0 0 1 2.3-1.4l.8 1Z" fill="#ffffff" stroke="#111114" stroke-width="1.15" stroke-linejoin="round"/><path d="M10.3 9.8v2.2M13 9.8v2.2M15.7 10.2v2" fill="none" stroke="#111114" stroke-width="0.9" stroke-linecap="round"/>',
    },
    'ew-resize': {
      cx: 12, cy: 12,
      svg: '<path d="M3 12l4-3.5V11h10V8.5L21 12l-4 3.5V13H7v2.5Z" fill="#111114" stroke="#ffffff" stroke-width="1.4" stroke-linejoin="round"/>',
    },
    'ns-resize': {
      cx: 12, cy: 12,
      svg: '<path d="M12 3l3.5 4H13v10h2.5L12 21l-3.5-4H11V7H8.5Z" fill="#111114" stroke="#ffffff" stroke-width="1.4" stroke-linejoin="round"/>',
    },
    'nwse-resize': {
      cx: 12, cy: 12,
      svg: '<g transform="rotate(45 12 12)"><path d="M3 12l4-3.5V11h10V8.5L21 12l-4 3.5V13H7v2.5Z" fill="#111114" stroke="#ffffff" stroke-width="1.4" stroke-linejoin="round"/></g>',
    },
    'nesw-resize': {
      cx: 12, cy: 12,
      svg: '<g transform="rotate(-45 12 12)"><path d="M3 12l4-3.5V11h10V8.5L21 12l-4 3.5V13H7v2.5Z" fill="#111114" stroke="#ffffff" stroke-width="1.4" stroke-linejoin="round"/></g>',
    },
    move: {
      cx: 12, cy: 12,
      svg: '<path d="M12 2.5l3 3.2h-2v4.3h4.3V8l3.2 3-3.2 3v-2H13v4.3h2L12 21.5l-3-3.2h2V14H6.7v2L3.5 13l3.2-3v2H11V5.7H9Z" fill="#111114" stroke="#ffffff" stroke-width="1.25" stroke-linejoin="round"/>',
    },
    crosshair: {
      cx: 12, cy: 12,
      svg: '<path d="M12 4v16M4 12h16" stroke="#ffffff" stroke-width="3.2" stroke-linecap="round"/><path d="M12 4v16M4 12h16" stroke="#111114" stroke-width="1.5" stroke-linecap="round"/>',
    },
    'not-allowed': {
      cx: 12, cy: 12,
      svg: '<circle cx="12" cy="12" r="7.5" fill="rgba(17,17,20,0.85)" stroke="#ffffff" stroke-width="1.7"/><path d="M7.2 7.2l9.6 9.6" stroke="#f87171" stroke-width="2" stroke-linecap="round"/>',
    },
  };
  let activeTouchCursorShape = 'default';
  function setTouchCursorShape(shape) {
    if (!touchCursor) return;
    const key = TOUCH_CURSORS[shape] ? shape : 'default';
    if (key === activeTouchCursorShape) return;
    activeTouchCursorShape = key;
    const spec = TOUCH_CURSORS[key];
    const svg = touchCursor.querySelector('svg');
    if (!svg) return;
    touchCursor.style.setProperty('--cx', spec.cx + 'px');
    touchCursor.style.setProperty('--cy', spec.cy + 'px');
    svg.innerHTML = spec.svg;
  }

  function resetRemoteCursor() {
    stage.classList.remove('cursor-embedded');
    stage.style.cursor = '';
    setTouchCursorShape('default');
  }

  let startupRecoveryAttempts = 0;

  function clearFirstFrameWatchdog(session, resetAttempts = false) {
    if (session?.firstFrameTimer) {
      clearTimeout(session.firstFrameTimer);
      session.firstFrameTimer = null;
    }
    if (resetAttempts) startupRecoveryAttempts = 0;
  }

  function stopSession() {
    clearSlowConnect();
    clearAutoReconnect(true);
    clearFirstFrameWatchdog(current, true);
    ++version;
    clearTimeout(connectOverlayTimer);
    retire(current);
    current = null;
    resetRemoteCursor();
    video.srcObject = null;
    $('sound').disabled = true;
  }

  function retire(session, pageExit = false) {
    if (!session) return;
    clearFirstFrameWatchdog(session, false);
    if (session === current) input.releaseAll({ cancelPaste: true });
    if (session.pc) session.pc.close();
    if (session.ws) {
      session.ws.close();
      hideWsCanvas();
    }
    if (session.id) {
      const path = '/api/sessions/' + encodeURIComponent(session.id);
      fetch(path, { method: 'DELETE', keepalive: pageExit }).catch(() => {});
    }
  }

  // The host took the session over from another desktop (reverse control).
  // Works for both transports: a WebRTC session has `pc`, a WebSocket
  // session has `ws`.
  function directionSwitched(session) {
    if (current !== session) return;
    suppressAutoReconnect = true;
    clearAutoReconnect(true);
    clearFirstFrameWatchdog(session, true);
    ++version;
    current = null;
    input.releaseAll({ cancelPaste: true });
    if (session.pc) session.pc.close();
    if (session.ws) session.ws.close();
    video.srcObject = null;
    hideWsCanvas();
    resetRemoteCursor();
    showConnection(t('conn.directionSwitched'), true);
  }

  // Shared control-message handler for the DataChannel (WebRTC) and the
  // WebSocket (fallback). `data` is a string from the DataChannel, or an
  // already-parsed object / bare string from the WebSocket transport
  // (WsStream parses JSON text frames and forwards non-JSON text verbatim).
  async function handleControlMessage(data, session, selection) {
    if (session !== current) return;
    if (typeof data === 'string' && data.startsWith('{')) {
      try {
        data = JSON.parse(data);
      } catch {
        return; // Ignore malformed control payload.
      }
    }
    if (data && typeof data === 'object') {
      const msg = data;
      try {
        if (msg?.type === 'stream-info' && current === session) {
          // WebSocket-only: the host's first text frame. Carries the
          // sessionID (needed for DELETE / stats) and the negotiated codec.
          session.id = msg.sessionID || session.id;
          return;
        }
        if (msg?.type === 'input-owner') {
          // Top-right label: who holds the cross-session input lock.
          const label = $('inputOwnerLabel');
          clearTimeout(label._expireTimer);
          if (msg.bot > 0) {
            label.textContent = 'Bot ' + msg.bot + ' typing';
            label.classList.add('typing');
            label._expireTimer = setTimeout(() => {
              label.textContent = 'No bot typing';
              label.classList.remove('typing');
            }, msg.idleMs || 15000);
          } else {
            label.textContent = 'No bot typing';
            label.classList.remove('typing');
          }
          return;
        }
        if (msg?.type === 'host-update-state' && current === session) {
          receiveHostUpdate(msg.update);
          return;
        }
        if (msg?.type === 'direction-switched') {
          directionSwitched(session);
          return;
        }
        if (msg?.type === 'host-language' && typeof msg.language === 'string') {
          setHostLanguage(msg.language);
          return;
        }
        if (msg?.type === 'cursor-embedded' && current === session) {
          stage.classList.toggle('cursor-embedded', !!msg.embedded);
          return;
        }
        if (msg?.type === 'cursor-shape' && current === session && typeof msg.cursor === 'string') {
          const allowed = new Set([
            'default', 'text', 'pointer', 'ew-resize', 'ns-resize', 'nwse-resize',
            'nesw-resize', 'move', 'wait', 'progress', 'crosshair', 'not-allowed', 'grab', 'grabbing'
          ]);
          const nextCursor = allowed.has(msg.cursor) ? msg.cursor : 'default';
          stage.style.cursor = allowed.has(msg.cursor) ? msg.cursor : '';
          setTouchCursorShape(nextCursor);
          return;
        }
        await transfer.handleRemoteMessage(msg);
      } catch {
        // Ignore malformed control payload.
      }
      return;
    }
    if (data === 'display-configuration-changed' && current === session && isSelectionCurrent(selection)) {
      try {
        const status = await api('/api/status');
        if (current !== session || !isSelectionCurrent(selection)) return;
        const next = status.displays.find(d => d.id === display.id);
        if (next) await selectDisplay(next, false, beginSelection(), false);
        else {
          stopSession();
          display = null;
          suppressAutoReconnect = true;
          showConnection(t('conn.displayGone'), true);
        }
      } catch (err) { if (current === session && isSelectionCurrent(selection)) showConnection(err.message,true); }
      return;
    }
    if (data === 'direction-switched') directionSwitched(session);
  }

  const tabId = Math.random().toString(36).slice(2);
  const tabChannel = typeof BroadcastChannel === 'function' ? new BroadcastChannel('tailremote.sessions') : null;
  if (tabChannel) {
    tabChannel.onmessage = ({ data }) => {
      if (!data || data.type !== 'claim' || data.tabId === tabId) return;
      if (!display || data.displayId !== display.id || !current) return;
      suppressAutoReconnect = true;
      clearAutoReconnect(true);
      ++version;
      retire(current);
      current = null;
      resetRemoteCursor();
      video.srcObject = null;
      $('sound').disabled = true;
      showConnection(t('conn.activeOtherTab'), true);
    };
  }

  async function connect(switchDirection = false) {
    suppressAutoReconnect = false;
    clearAutoReconnect(false);
    const generation = ++version;
    const hadPicture = Boolean(video.srcObject && video.videoWidth > 0 && $('connection').hidden);
    clearTimeout(connectOverlayTimer);
    retire(current);
    current = null;
    resetRemoteCursor();
    if (!hadPicture) video.srcObject = null;
    $('sound').disabled = true;
    tabChannel?.postMessage({ type: 'claim', tabId, displayId: display.id });
    if (hadPicture) {
      connectOverlayTimer = setTimeout(() => {
        if (generation === version) showConnection(t('conn.connectingTo', { name: host.name }));
      }, 1500);
    } else if (completedUpdateVersion) {
      showConnection(t('update.reconnectingTitle', { version: completedUpdateVersion }));
      $('connectionSub').textContent = t('update.reconnectingSub');
      $('connectionSub').hidden = false;
    } else {
      showConnection(t('conn.connectingTo', { name: host.name }));
    }
    try {
      // WebSocket/TCP fallback transport (?transport=ws). The analogue of
      // the WebRTC branch below: one WebSocket carries TRV1 video frames
      // (decoded with WebCodecs to the canvas) and the same JSON
      // input/control messages the DataChannel carries. Audio is not
      // available over this transport (v1). The shared catch below
      // handles connect failures (including the WS error UI).
      if (useWsTransport()) {
        await connectViaWebSocket(generation);
        return;
      }
      if (!window.RTCPeerConnection) throw new Error(t('conn.noWebRTC'));
      const pc = new RTCPeerConnection({ iceServers: [] });
      const channel = pc.createDataChannel('input');
      const mouseChannel = pc.createDataChannel('mouse', { ordered: false, maxRetransmits: 0 });
      const session = {
        pc,
        sendInput: inputSender(channel, mouseChannel),
        sendRaw: (text) => {
          if (channel.readyState === 'open') channel.send(text);
        },
        audio: prefs.audio,
        id: null,
      };
      current = session;
      startSlowConnectDiag(session);
      const selection = selectionGeneration;
      channel.onmessage = ({ data }) => handleControlMessage(data, session, selection);
      const stream = new MediaStream();
      let firstFrameReady = false;
      const isStreamReady = () => video.srcObject === stream && video.videoWidth > 0 && video.readyState >= 2;
      const markFirstFrameReady = () => {
        if (firstFrameReady) return;
        firstFrameReady = true;
        clearFirstFrameWatchdog(session, true);
        const acknowledge = () => session.sendRaw('video-ready');
        if (channel.readyState === 'open') acknowledge();
        else channel.addEventListener('open', acknowledge, { once: true });
      };
      session.onFirstFrame = () => {
        if (video.srcObject === stream && video.videoWidth > 0) markFirstFrameReady();
      };
      const scheduleFirstFrameWatchdog = () => {
        if (firstFrameReady || session.firstFrameTimer || current !== session ||
            document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
        session.firstFrameTimer = setTimeout(async () => {
          session.firstFrameTimer = null;
          if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
          if (isStreamReady()) {
            markFirstFrameReady();
            ensureVideoPlaying();
            return;
          }
          const decoded = await readDecodedFrames(pc);
          if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
          if (decoded === null || decoded === 0) session.sendRaw('request-keyframe');
          ensureVideoPlaying();
          const retryWaitMs = 2500 + startupRecoveryAttempts * 2000;
          session.firstFrameTimer = setTimeout(async () => {
            session.firstFrameTimer = null;
            if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
            if (isStreamReady()) {
              markFirstFrameReady();
              ensureVideoPlaying();
              return;
            }
            const after = await readDecodedFrames(pc);
            if (current !== session || firstFrameReady || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
            if (after === null || after === 0 || !isStreamReady()) {
              if (startupRecoveryAttempts < 2) {
                startupRecoveryAttempts++;
                clearAutoReconnect(false);
                connect();
              } else {
                stopSession();
                showConnection(t('conn.lost'), true);
              }
            } else {
              ensureVideoPlaying();
            }
          }, retryWaitMs);
        }, 1500);
      };
      session.armFirstFrameWatchdog = scheduleFirstFrameWatchdog;
      video.onloadeddata = () => {
        if (current !== session || video.srcObject !== stream || !video.videoWidth) return;
        clearTimeout(connectOverlayTimer);
        video.onloadeddata = null;
        markFirstFrameReady();
      };
      let autoplayBlocked = false;
      const ensureVideoPlaying = () => {
        if (current !== session || video.srcObject !== stream) return;
        video.muted = !prefs.audio;
        video.play().catch(() => {
          if (current === session && !video.muted) {
            autoplayBlocked = true;
            video.muted = true;
            refreshSound();
            video.play().catch(() => {});
          }
        });
      };
      session.applyAudio = () => {
        autoplayBlocked = false;
        ensureVideoPlaying();
        refreshSound();
      };
      session.tryAutoUnmute = () => {
        if (!autoplayBlocked || current !== session || !prefs?.audio || !video.muted || !video.srcObject) return;
        autoplayBlocked = false;
        video.muted = false;
        refreshSound();
        video.play().catch(() => {
          if (current === session) {
            autoplayBlocked = true;
            video.muted = true;
            refreshSound();
          }
        });
      };
      pc.ontrack = ({ track }) => {
        if (current !== session) return;
        stream.addTrack(track);
        if (track.kind === 'video') {
          video.srcObject = stream;
          ensureVideoPlaying();
          track.onunmute = () => {
            if (current === session && video.paused) ensureVideoPlaying();
          };
        }
      };
      pc.onconnectionstatechange = () => {
        if (current !== session) return;
        if (pc.connectionState === 'connected') {
          clearAutoReconnect(true);
          if (!video.srcObject && stream.getVideoTracks().length > 0) video.srcObject = stream;
          ensureVideoPlaying();
          scheduleFirstFrameWatchdog();
          scheduleHide();
        } else if (pc.connectionState === 'disconnected') {
          if (hostUpdating) return;
          clearTimeout(disconnectTimer);
          disconnectTimer = setTimeout(() => {
            if (hostUpdating || current !== session || pc.connectionState !== 'disconnected') return;
            scheduleAutoReconnect(t('conn.lost'));
          }, 1500);
        } else if (pc.connectionState === 'failed') {
          if (hostUpdating) return;
          if (!scheduleAutoReconnect(t('conn.lost'))) {
            video.pause();
            video.srcObject = null;
            showConnection(t('conn.lost'), true);
          }
        }
      };
      const transceiver = pc.addTransceiver('video', { direction: 'recvonly' });
      const localCodecs = RTCRtpReceiver.getCapabilities?.('video')?.codecs || [];
      const streamGeometry = {
        pixelWidth: Math.max(2, Math.floor(Math.round(display.pixelWidth) / 2) * 2),
        pixelHeight: Math.max(2, Math.floor(Math.round(display.pixelHeight) / 2) * 2),
      };
      const autoHEVC = prefs.codec === 'auto' &&
        await supportsEfficientHEVC(host.codecs, localCodecs, streamGeometry, prefs.fps);
      const preferred = codecName(prefs.codec === 'auto' ? (autoHEVC ? 'H265' : 'H264') : prefs.codec);
      if (localCodecs.length && transceiver.setCodecPreferences) {
        const priority = (c) => {
          const name = codecName(c.mimeType);
          if (name !== preferred) return autoHEVC && name === 'H264' ? 2 : 3;
          // VideoToolbox's low-latency H.264 path sends regular High in mode 1.
          const fmtp = c.sdpFmtpLine || '';
          return preferred === 'H264' && fmtp.includes('profile-level-id=6400') &&
            fmtp.includes('packetization-mode=1') ? 0 : 1;
        };
        transceiver.setCodecPreferences([...localCodecs].sort((a, b) => priority(a) - priority(b)));
      }
      if (prefs.audio) pc.addTransceiver('audio', { direction: 'recvonly' });
      await setViewerOffer(pc, streamGeometry, prefs.fps, prefs.codec);
      // The browser connects to the private UDP candidate in the host answer.
      if (generation !== version) return;
      const request = {
        sdp: pc.localDescription.sdp,
        displayID: display.id,
        fps: prefs.fps,
        audio: prefs.audio,
        showCursor: false,
      };
      if (prefs.maxBitrate !== 'auto') request.maxBitrateMbps = Number(prefs.maxBitrate);
      if (prefs.codec !== 'auto') request.codec = prefs.codec;
      if (autoHEVC) request.preferredCodec = 'H265';
      if (switchDirection) request.switchDirection = true;
      const answer = await api('/api/offer', 'POST', request);
      session.id = answer.sessionID;
      if (generation !== version) {
        retire(session);
        return;
      }
      await pc.setRemoteDescription({ type: 'answer', sdp: answer.sdp });
      if (generation !== version) return;
      $('sound').disabled = false;
      ensureVideoPlaying();
    } catch (error) {
      if (generation !== version) return;
      retire(current);
      current = null;
      resetRemoteCursor();
      if (error.language) setHostLanguage(error.language);
      if (error.status === 401 || error.authRequired) {
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        showAuth();
      } else if (error.code === 'reverse-control') {
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        showConnection(t('conn.reverseControl', { name: host.name }), true);
        $('reconnect').hidden = $('addVirtualButton').hidden = true;
        $('switchDirection').hidden = $('keepDirection').hidden = false;
      } else if (error.status && error.status >= 400 && error.status < 500) {
        suppressAutoReconnect = true;
        clearAutoReconnect(true);
        showConnection(error.message, true);
      } else if (!scheduleAutoReconnect(error.message)) {
        showConnection(error.message, true);
      }
    }
  }

  // WebSocket/TCP fallback transport (GET /api/stream). The analogue of
  // the WebRTC branch in connect(): creates a WsStream, decodes TRV1
  // frames with WebCodecs to the canvas, and routes the same JSON
  // input/control messages the DataChannel carries over the socket.
  // Audio is not available over this transport (v1), so the sound
  // button stays disabled. The viewer is H.264-only (ws-stream.js
  // drops H.265 frames), so the codec is forced to H264 here even if
  // the user preference says otherwise.
  async function connectViaWebSocket(generation) {
    const params = new URLSearchParams();
    params.set('displayID', display.id);
    params.set('fps', String(prefs.fps));
    if (prefs.maxBitrate !== 'auto') params.set('maxBitrate', String(Number(prefs.maxBitrate) * 1000000));
    params.set('codec', 'H264');
    const proto = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const url = proto + '//' + location.host + '/api/stream?' + params.toString();
    if (typeof window.WsStream !== 'function') {
      throw new Error('WebSocket fallback (ws-stream.js) did not load');
    }
    const selection = selectionGeneration;
    const session = {
      ws: null,
      sendInput: null,
      sendRaw: (text) => { if (session.ws) session.ws.sendRaw(text); },
      audio: false,
      id: null,
      firstFrameTimer: null,
      armFirstFrameWatchdog: null,
    };
    // Swap the presentation element before connecting, so a failed
    // connect never leaves a half-visible video element behind.
    showWsCanvas();
    let firstFrameReady = false;
    const markFirstFrameReady = () => {
      if (firstFrameReady) return;
      firstFrameReady = true;
      clearFirstFrameWatchdog(session, true);
      clearAutoReconnect(true);
      if (completedUpdateVersion !== null) {
        transfer.showToast(t('update.completedToast', { version: completedUpdateVersion }), 5000);
        completedUpdateVersion = null;
      }
      clearTimeout(connectOverlayTimer);
      clearSlowConnect();
      $('connection').hidden = true;
      refreshSound();
      if (!panel.open) stage.focus({ preventScroll: true });
      if (!hasPlayedFirstFrame) {
        hasPlayedFirstFrame = true;
        initialHideUntil = performance.now() + 2800;
        reveal(2800);
      } else {
        scheduleHide();
      }
    };
    session.onFirstFrame = markFirstFrameReady;
    const stream = new window.WsStream({
      url,
      canvas: wsCanvas,
      onControl: (msg) => handleControlMessage(msg, session, selection),
      onState: (state, detail) => {
        if (current !== session) return;
        if (state === 'decoding') {
          markFirstFrameReady();
          return;
        }
        // Only reconnect if we were actually streaming (a frame arrived).
        // An initial-connect failure is handled by the catch in connect()
        // and must not double-schedule a reconnect from here.
        if ((state === 'closed' || state === 'error') && firstFrameReady) {
          if (!suppressAutoReconnect && display) scheduleAutoReconnect(t('conn.lost'));
        }
      },
    });
    session.ws = stream;
    // Input transport: adapt the WsStream to the shape inputSender
    // expects (readyState / bufferedAmount / send, plus the
    // bufferedAmountLowThreshold / onbufferedamountlow properties it
    // assigns). There is a single WebSocket, so both logical channels
    // ('input' ordered and 'mouse' unordered) map onto it; pointer
    // moves carry absolute coordinates and are idempotent, so sharing
    // the ordered stream is correct.
    const makeChannel = () => {
      const ch = {
        get readyState() { return stream.ready ? 'open' : 'connecting'; },
        get bufferedAmount() { return stream.ws ? stream.ws.bufferedAmount : 0; },
        send: (s) => stream.sendRaw(s),
      };
      return ch;
    };
    session.sendInput = inputSender(makeChannel(), makeChannel());
    current = session;
    try {
      await stream.connect(10000);
    } catch (err) {
      // Restore the <video> element so a retry / mode switch is clean.
      hideWsCanvas();
      throw err;
    }
    if (generation !== version) {
      // A newer connect() superseded us while we were connecting.
      retire(session);
      return;
    }
    // The host sends stream-info (with sessionID) as its first text
    // frame; handleControlMessage stores it on the session. The
    // WsStream sends 'video-ready' on open and requests keyframes on
    // stalls itself. No audio over this transport: the sound button
    // stays disabled (connect() leaves it disabled here).
  }

  function codecName(name) {
    return String(name)
      .replace(/^video\//i, '')
      .replaceAll('.', '')
      .toUpperCase();
  }
  function refreshSound() {
    const active = prefs.audio && !video.muted;
    setLabel('sound', t('toolbar.sound'));
    $('sound').setAttribute('aria-pressed', String(active));
    $('sound').title = active ? t('toolbar.mute') : t('toolbar.unmute');
  }
  const unlockAutoplayAudio = () => current?.tryAutoUnmute?.();
  stage.addEventListener('pointerdown', unlockAutoplayAudio, { capture: true, passive: true });
  window.addEventListener('keydown', unlockAutoplayAudio, { capture: true, passive: true });

  $('sound').onclick = async () => {
    const session = current;
    if (!prefs || !session?.id || !session?.pc) return; // audio is WebRTC-only; WS mode has no audio
    const enable = !(prefs.audio && !video.muted);
    prefs.audio = enable;
    save();
    video.muted = !enable;
    refreshSound();
    if (!enable) return;
    const sound = $('sound');
    sound.title = t('toolbar.sound');
    const playing = video.play().then(() => null, (error) => error);
    try {
      if (!session.audio) {
        sound.disabled = true;
        session.pc.addTransceiver('audio', { direction: 'recvonly' });
        await session.pc.setLocalDescription(await session.pc.createOffer());
        const answer = await api('/api/sessions/' + encodeURIComponent(session.id) + '/audio', 'POST', {
          sdp: session.pc.localDescription.sdp,
        });
        if (current !== session) return;
        await session.pc.setRemoteDescription({ type: 'answer', sdp: answer.sdp });
        session.audio = true;
      }
      const playbackError = await playing;
      if (playbackError) throw playbackError;
    } catch (error) {
      if (current !== session) return;
      video.muted = true;
      prefs.audio = false;
      save();
      refreshSound();
      sound.title = error.message;
    } finally {
      if (current === session) sound.disabled = false;
    }
  };
  video.onplaying = () => {
    if (hostUpdating) return;
    current?.onFirstFrame?.();
    clearAutoReconnect(true);
    if (completedUpdateVersion !== null) {
      transfer.showToast(t('update.completedToast', { version: completedUpdateVersion }), 5000);
      completedUpdateVersion = null;
    }
    clearTimeout(connectOverlayTimer);
    clearSlowConnect();
    $('connection').hidden = true;
    refreshSound();
    if (!panel.open) stage.focus({ preventScroll: true });
    if (!hasPlayedFirstFrame) {
      hasPlayedFirstFrame = true;
      initialHideUntil = performance.now() + 2800;
      reveal(2800);
    } else {
      scheduleHide();
    }
  };
  // In Chrome --app= standalone windows, there is no browser chrome to hide; OS-native
  // window fullscreen (macOS green button / Ctrl+Cmd+F, Windows F11) avoids double-fullscreen
  // conflicts and passes Escape straight through to the remote host.
  const isStandaloneWindow = () =>
    window.matchMedia('(display-mode: standalone), (display-mode: minimal-ui), (display-mode: window-controls-overlay)').matches;
  const isOsFullscreen = () =>
    !document.fullscreenElement &&
    (window.matchMedia('(display-mode: fullscreen)').matches ||
      (window.innerWidth >= screen.width - 2 && window.innerHeight >= screen.availHeight - 2));
  const syncFullscreenButton = () => {
    const active = Boolean(document.fullscreenElement);
    const hideFull = !document.fullscreenEnabled || isStandaloneWindow() || (!active && isOsFullscreen());
    setLabel('full', active ? t('toolbar.exitFullscreen') : t('toolbar.fullscreen'));
    $('full').dataset.fullscreen = String(active);
    $('full').hidden = hideFull;
    const prev = $('full').previousElementSibling;
    if (prev?.classList.contains('divider')) prev.hidden = hideFull;
  };
  document.addEventListener('fullscreenchange', () => {
    const active = Boolean(document.fullscreenElement);
    syncFullscreenButton();
    if (active) navigator.keyboard?.lock?.(['Escape']).catch(() => {});
    else navigator.keyboard?.unlock?.();
  });
  window.addEventListener('resize', syncFullscreenButton);
  syncFullscreenButton();
  $('full').onclick = async () => {
    if (document.fullscreenElement) await document.exitFullscreen();
    else if (!isStandaloneWindow() && !isOsFullscreen()) await $('viewer').requestFullscreen();
    stage.focus({ preventScroll: true });
  };
  let hasPlayedFirstFrame = false;
  let initialHideUntil = 0;
  let toolbarPinned = localStorage.getItem('tailremote.pinBar') === '1';
  function refreshPin() {
    const btn = $('pinBarButton');
    btn.setAttribute('aria-pressed', String(toolbarPinned));
    btn.title = toolbarPinned ? t('toolbar.unpinTitle') : t('toolbar.pinTitle');
    if (toolbarPinned) {
      clearTimeout(hideTimer);
      toolbar.classList.remove('collapsed');
      $('revealBar').classList.remove('visible');
    } else {
      scheduleHide();
    }
  }
  $('pinBarButton').onclick = () => {
    toolbarPinned = !toolbarPinned;
    localStorage.setItem('tailremote.pinBar', toolbarPinned ? '1' : '0');
    refreshPin();
  };
  function reveal(delay = 2400) {
    toolbar.classList.remove('collapsed');
    $('revealBar').classList.remove('visible');
    scheduleHide(delay);
  }
  function scheduleHide(delay = 2400) {
    clearTimeout(hideTimer);
    if (!hasPlayedFirstFrame || toolbarPinned || panel.open || !$('connection').hidden) return;
    const baseMs = typeof delay === 'number' ? delay : 2400;
    const waitMs = Math.max(baseMs, initialHideUntil - performance.now());
    hideTimer = setTimeout(() => {
      if (toolbarPinned || toolbar.matches(':focus-within') || panel.open) return;
      toolbar.classList.add('collapsed');
      $('revealBar').classList.add('visible');
    }, waitMs);
  }
  refreshPin();
  $('revealBar').onclick = () => reveal();
  $('switchDirection').onclick = () => connect(true);
  $('keepDirection').onclick = () => showConnection(t('conn.kept'), true);
  $('reconnect').onclick = load;
  $('fallbackH264Button').onclick = () => {
    if (hostUpdating || !display || !prefs) return;
    startupRecoveryAttempts = 0;
    prefs.codec = 'H264';
    prefs.maxBitrate = '1';
    localStorage.setItem(prefKey(), JSON.stringify(prefs));
    refreshBadges();
    connect();
  };
  $('addVirtualButton').onclick = async () => {
    const button = $('addVirtualButton');
    button.disabled = true;
    const generation = beginSelection();
    try {
      const created = await api('/api/displays', 'POST', {
        width: screen.width,
        height: screen.height,
        hiDPI: window.devicePixelRatio >= 1.5,
      });
      await selectDisplay(created, true, generation);
    } catch (error) {
      if (!isSelectionCurrent(generation)) return;
      showConnection(error.message, true);
      button.hidden = false;
    } finally {
      button.disabled = false;
    }
  };
  toolbar.onpointerenter = () => clearTimeout(hideTimer);
  toolbar.onpointerleave = () => scheduleHide();
  stage.addEventListener('pointermove', (e) => {
    if (e.pointerType === 'mouse' && e.clientY < 22) reveal();
  });
  const zoom = touchViewer ? createZoom(stage, video) : createDesktopView(stage, video, $('desktopExtent'), () => (
    display && display.width > 0 ? display.pixelWidth / display.width : devicePixelRatio
  ));
  const transfer = installTransfer({
    stage,
    getCurrent: () => current,
    getHostName: () => host?.name || 'host',
  });
  input = installInput({
    zoom,
    touchViewer,
    stage,
    touchCursor: $('touchCursor'),
    softKeyboard: $('softKeyboard'),
    mode: () => prefs?.touch || 'trackpad',
    send: (data) => current?.sendInput(data) ?? false,
    onBeforePaste: transfer.syncClipboardBeforePaste,
  });
  const panels = installPanels({
    panel,
    toolbar,
    stage,
    zoom,
    touchViewer,
    phoneViewer,
    input,
    getHost: () => host,
    setHost: (next) => { host = next; },
    getDisplay: () => display,
    setDisplay: (next) => { display = next; },
    getPrefs: () => prefs,
    getCurrent: () => current,
    save,
    availableFps,
    codecName,
    selectDisplay,
    beginSelection,
    getSelectionGeneration: () => selectionGeneration,
    isSelectionCurrent,
    connect,
    load,
    refreshBadges,
    refreshHud,
    scheduleHide,
    clearHideTimer: () => clearTimeout(hideTimer),
    onHostUpdate: receiveHostUpdate,
    showToast: (msg, ms) => transfer.showToast(msg, ms),
  });
  const { refreshTouchMode } = installMobileUI({
    touchViewer,
    input,
    getHost: () => host,
    getPrefs: () => prefs,
    save,
    closePanel: panels.closePanel,
  });
  window.addEventListener('popstate', load);
  window.addEventListener('pagehide', () => {
    beginSelection();
    ++version;
    retire(current, true);
    current = null;
    resetRemoteCursor();
  });
  window.addEventListener('pageshow', (event) => {
    if (event.persisted) load();
  });
  let foregroundWatchdog = null;
  const readDecodedFrames = async (pc) => {
    try {
      const stats = await pc.getStats();
      for (const report of stats.values()) {
        if (report.type === 'inbound-rtp' && report.kind === 'video') {
          return Number(report.framesDecoded || 0);
        }
      }
    } catch {}
    return null;
  };
  const recoverConnection = (event) => {
    if (document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect || !display) return;
    const state = current?.pc?.connectionState;
    if (pendingReconnect || !current || state === 'disconnected' || state === 'failed' || state === 'closed') {
      clearAutoReconnect(true);
      connect();
      return;
    }
    if (state === 'connected') {
      current.armFirstFrameWatchdog?.();
    }
    if (state === 'connected' && video.srcObject) {
      const session = current;
      const playVideo = () => {
        if (current !== session) return;
        video.play().catch(() => {
          if (current === session && !video.muted) {
            video.muted = true;
            refreshSound();
            video.play().catch(() => {});
          }
        });
      };
      if (event?.type === 'visibilitychange') {
        session.sendRaw('request-keyframe');
        if (touchViewer) {
          const activeStream = video.srcObject;
          video.srcObject = null;
          requestAnimationFrame(() => {
            if (current !== session || document.visibilityState !== 'visible') return;
            if (!video.srcObject) video.srcObject = activeStream;
            playVideo();
          });
        } else if (video.paused) {
          playVideo();
        }
        clearTimeout(foregroundWatchdog);
        readDecodedFrames(session.pc).then((before) => {
          if (before === null || current !== session) return;
          foregroundWatchdog = setTimeout(async () => {
            if (current !== session || document.visibilityState !== 'visible' || hostUpdating || suppressAutoReconnect) return;
            const after = await readDecodedFrames(session.pc);
            if (current !== session || document.visibilityState !== 'visible') return;
            if (after !== null && after <= before) {
              clearAutoReconnect(true);
              connect();
            }
          }, 1200);
        });
      } else if (video.paused) {
        playVideo();
      }
    }
  };
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState !== 'visible') {
      clearInterval(hudTimer);
      hudTimer = null;
      return;
    }
    if (prefs) refreshHud();
  });
  document.addEventListener('visibilitychange', recoverConnection);
  window.addEventListener('online', recoverConnection);
  onLanguageChange(() => {
    if (display) {
      setLabel('displayButton', display.name);
      $('displayButton').title = t('toolbar.displayTitle');
    }
    refreshBadges();
    if (prefs) refreshSound();
    refreshPin();
    const activeFS = Boolean(document.fullscreenElement);
    setLabel('full', activeFS ? t('toolbar.exitFullscreen') : t('toolbar.fullscreen'));
    if (panel.open) panels.closePanel();
  });
  load();
}
