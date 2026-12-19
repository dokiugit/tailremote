/**
 * ws-stream.js — WebSocket/TCP fallback transport for the TailRemote viewer.
 *
 * ORIGINAL FILE — written from scratch for this design. Not copied from
 * the TailRemote repo. It is ADDITIVE: the existing WebRTC path in
 * web/app.js is untouched and stays the default; this module is only
 * used when the fallback branch (see EDITS.md) selects it.
 *
 * Purpose
 * -------
 * The viewer normally receives video over WebRTC (UDP ICE). On networks
 * with no UDP route to the tailnet (e.g. the Muse VM), WebRTC never
 * connects even though signalling over TCP works. This module provides
 * the same viewer experience over a single WebSocket carried on TCP:
 *
 *   wss://<host>:7443/api/stream
 *
 *   - binary messages  -> Annex-B H.264 frames, decoded with WebCodecs
 *                         VideoDecoder, drawn to a <canvas>.
 *   - text messages    -> JSON control messages from the host
 *                         (same vocabulary as the 'input' DataChannel).
 *   - text messages out -> the same JSON input messages the viewer
 *                         already sends (pointer / key / control),
 *                         unchanged in format.
 *
 * ASSUMED WIRE FORMAT (host side, being designed in parallel)
 * ----------------------------------------------------------
 * Endpoint: GET /api/stream, Upgrade: websocket, subprotocol: none.
 *
 * Binary frame message — 16-byte TRV1 header + Annex-B payload
 * (host DESIGN.md §3.2; all integers little-endian):
 *   bytes 0-3  magic, ASCII "TRV1"
 *   byte 4     version, 1
 *   byte 5     flags: bit 0 (0x01) = keyframe
 *   byte 6     codec: 0 = H.264, 1 = H.265/HEVC
 *   byte 7     reserved, 0
 *   bytes 8-11 timestamp, uint32 little-endian, 90 kHz RTP-style
 *              (same value the WebRTC path puts in
 *              tailrtc_video_frame_t.rtp_timestamp_90khz).
 *   bytes 12-15 payload length, uint32 little-endian, N = bytes of
 *              Annex-B data that follow. Must equal
 *              message.length - 16; if it does not, the frame is
 *              dropped and a keyframe is requested.
 *   bytes 16.. Annex-B H.264: one access unit, start-code delimited
 *              (00 00 01 or 00 00 00 01), SPS/PPS in-band on keyframes,
 *              NOT AVCC length-prefixed (is_avcc = 0 on the host).
 *
 *   Compatibility sniff: if a binary message does NOT parse as the
 *   16-byte TRV1 header (length field inconsistent) but DOES start with an
 *   Annex-B start code, it is treated as a raw Annex-B frame with
 *   timestamp = arrival time and keyframe = (contains an IDR NAL,
 *   type 5). This lets the host drop the header later without
 *   breaking the viewer, and it is logged once at warn level.
 *   A binary message that is neither is dropped and counted.
 *
 * Text message (either direction): a JSON string, exactly the format
 * already used on the DataChannel (see web/input.js):
 *   pointer: {"type":"pointer","action":"move"|"down"|"up",
 *             "x":0..1,"y":0..1,"button":0,"buttons":0,
 *             "clickCount":1,"modifiers":0,"seq":n}
 *   key:     {"type":"key","action":"down"|"up","code":"KeyV",
 *             "modifiers":0,"repeat":false}
 *   control (viewer -> host): the BARE strings 'video-ready' and
 *             'request-keyframe' — exactly as the WebRTC path sends
 *             them via sendRaw(). The host matches 'request-keyframe'
 *             by exact string (Session::handleInputMessage); a JSON
 *             object {"type":"request-keyframe"} would be ignored.
 *   control (host -> viewer): {"type":"host-update-state", ...},
 *             {"type":"cursor-shape", ...}, and any other JSON the
 *             DataChannel path already forwards to the app.
 *
 *   Mapping note: on the DataChannel these control strings are sent
 *   with sendRaw(); over the WebSocket the IDENTICAL string is sent
 *   as a text frame. No renaming, no new message type. The host WS
 *   endpoint must therefore accept the same JSON vocabulary as the
 *   DataChannel input handler — that is a requirement on the host
 *   side, stated here so the two designs stay in sync.
 *
 * Browser requirements
 * ---------------------
 * - WebCodecs VideoDecoder (Chrome/Edge 94+, Firefox 130+ with
 *   media.wmf / WebCodecs enabled, Safari 17.4+ for H.264).
 *   Feature-detect with `'VideoDecoder' in window`; if absent, the
 *   fallback cannot run and the caller must report "WebCodecs
 *   unavailable" instead of silently showing a black canvas.
 * - Secure context (wss:). The viewer is already served over https
 *   from the host, so this holds wherever the WebRTC viewer runs.
 * - A <canvas> element supplied by the caller (see EDITS.md: the
 *   <video> element is hidden and the canvas shown in WS mode).
 *
 * Risks (see also DESIGN.md)
 * --------------------------
 * - SPS/PPS handling: VideoDecoder needs codec "avc1.PPCCLL"
 *   derived from the SPS (profile/constraints/level). If the host
 *   ever sends a keyframe without in-band SPS/PPS, configure() has
 *   nothing to derive from and decode stalls until the next
 *   SPS-bearing keyframe; we request a keyframe in that case.
 * - Annex-B vs AVCC: VideoDecoder accepts Annex-B in
 *   EncodedVideoChunk ONLY if the decoder was configured for it
 *   (description omitted / Annex-B input). We deliberately do NOT
 *   pass an avcC description, and we pass the raw Annex-B bytes
 *   through. If a future host build switches to AVCC, this module
 *   must be updated to pass the avcC box as `description` and to
 *   convert start codes to length prefixes — do not mix the two.
 * - Latency / no congestion control: unlike WebRTC there is no
 *   bandwidth estimation or sender-side pacing on a plain WS. A
 *   slow consumer must drop non-keyframes (we do: see
 *   _onDecoded / queue policy) or the socket backlog grows. The
 *   host should still pace frames and honour request-keyframe.
 * - No hardware-decode guarantee: VideoDecoder may fall back to
 *   software decode; on low-power viewers this costs CPU. The
 *   WebRTC <video> path keeps hardware decode where it works.
 *
 * API
 * ---
 *   const stream = new WsStream({
 *     url,            // e.g. "wss://<your-machine>.ts.net:7443/api/stream"
 *     canvas,         // <canvas> to draw decoded frames into
 *     onControl,      // fn(msgObj) — host JSON control message
 *     onState,        // fn(state, detail) — 'connecting'|'open'|
 *                     //   'decoding'|'closed'|'error'
 *     onStats,        // optional fn(stats) — frames/decodes/drops
 *     keyframeIntervalMs, // default 2000 — re-request if no frame
 *     maxQueue,       // default 4 — max pending EncodedVideoChunks
 *   });
 *   await stream.connect();      // resolves when WS open + first
 *                                // 'video-ready' sent; rejects on
 *                                // WS error / timeout.
 *   stream.sendInput(objOrString); // JSON input message -> WS text
 *   stream.sendRaw(str);         // alias, DataChannel parity
 *   stream.requestKeyframe();
 *   stream.close();
 *
 * The object intentionally mirrors the subset of the RTCDataChannel
 * surface the viewer uses (send(string), onmessage, readyState-ish
 * via onState) so the inputSender swap in app.js is a one-line
 * change (see EDITS.md).
 */

'use strict';

/* ------------------------------------------------------------------ */
/* Annex-B helpers                                                     */
/* ------------------------------------------------------------------ */

/** Find all NAL units in an Annex-B buffer. Returns [{type, offset, length}]. */
function splitNals(buf) {
  const nals = [];
  const bytes = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
  let start = -1;
  let i = 0;
  const len = bytes.length;
  // Scan for 00 00 01 (and 00 00 00 01) start codes.
  while (i < len - 2) {
    const is3 = bytes[i] === 0 && bytes[i + 1] === 0 && bytes[i + 2] === 1;
    const is4 = i < len - 3 && bytes[i] === 0 && bytes[i + 1] === 0 &&
                bytes[i + 2] === 0 && bytes[i + 3] === 1;
    if (is3 || is4) {
      const scLen = is4 ? 4 : 3;
      if (start >= 0) {
        nals.push({ type: bytes[start] & 0x1f, offset: start, length: i - start });
      }
      start = i + scLen;
      i = start;
    } else {
      i += 1;
    }
  }
  if (start >= 0 && start < len) {
    nals.push({ type: bytes[start] & 0x1f, offset: start, length: len - start });
  }
  return nals;
}

/**
 * Derive a WebCodecs codec string "avc1.PPCCLL" from an SPS NAL.
 * spsNal: Uint8Array starting at the NAL header byte (type 7).
 * Bytes 1..3 after the header are profile_idc, constraint flags,
 * level_idc — those three bytes ARE the avc1 suffix, hex uppercase.
 * Returns null if the NAL is too short or not an SPS.
 */
function codecStringFromSps(spsNal) {
  if (!spsNal || spsNal.length < 4 || (spsNal[0] & 0x1f) !== 7) return null;
  const hex = (b) => b.toString(16).padStart(2, '0').toUpperCase();
  return `avc1.${hex(spsNal[1])}${hex(spsNal[2])}${hex(spsNal[3])}`;
}

/* ------------------------------------------------------------------ */
/* Frame header (see wire-format note at the top of this file)         */
/* ------------------------------------------------------------------ */

const HEADER_LEN = 16;
const FLAG_KEYFRAME = 0x01;
const CODEC_H264 = 0;
const CODEC_H265 = 1;
// TRV1 magic, bytes 0-3.
const TRV1_MAGIC = [0x54, 0x52, 0x56, 0x31]; // "TRV1"

/**
 * Parse one binary WS message (16-byte TRV1 header, host DESIGN.md §3.2).
 * Returns { keyframe, codec, timestampUs, timestampMs, payload, raw }
 * or null if the message is unusable.
 * `raw` is true when the header sniff failed and the whole message
 * was treated as a bare Annex-B frame (see compatibility sniff).
 * timestampUs is the 90 kHz RTP timestamp converted to microseconds
 * for EncodedVideoChunk (ts * 1e6 / 90000).
 */
function parseFrameMessage(data) {
  const bytes = data instanceof Uint8Array ? data : new Uint8Array(data);
  if (bytes.length === 0) return null;

  // Compatibility sniff first: bare Annex-B (starts with a start code).
  const startsAnnexB =
    (bytes.length >= 3 && bytes[0] === 0 && bytes[1] === 0 && bytes[2] === 1) ||
    (bytes.length >= 4 && bytes[0] === 0 && bytes[1] === 0 &&
     bytes[2] === 0 && bytes[3] === 1);
  if (startsAnnexB) {
    const nals = splitNals(bytes);
    const keyframe = nals.some((n) => n.type === 5);
    return { keyframe, codec: CODEC_H264, timestampUs: Math.round(performance.now() * 1000),
             timestampMs: performance.now(), payload: bytes, raw: true };
  }

  if (bytes.length < HEADER_LEN) return null;
  // Magic + version must match; anything else is a corrupt / foreign frame.
  if (bytes[0] !== TRV1_MAGIC[0] || bytes[1] !== TRV1_MAGIC[1] ||
      bytes[2] !== TRV1_MAGIC[2] || bytes[3] !== TRV1_MAGIC[3]) return null;
  if (bytes[4] !== 1) return null; // version
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const flags = bytes[5];
  const codec = bytes[6];
  const timestamp90k = view.getUint32(8, true);
  const payloadLen = view.getUint32(12, true);
  // Length must be exact; anything else is a corrupt / foreign frame.
  if (payloadLen !== bytes.length - HEADER_LEN) return null;
  const payload = bytes.subarray(HEADER_LEN);
  const keyframe = (flags & FLAG_KEYFRAME) !== 0;
  return { keyframe, codec, timestampUs: Math.round(timestamp90k * 100 / 9),
           timestampMs: timestamp90k / 90, payload, raw: false };
}

/* ------------------------------------------------------------------ */
/* WsStream                                                            */
/* ------------------------------------------------------------------ */

class WsStream {
  constructor(opts) {
    if (!opts || !opts.url) throw new Error('WsStream: url is required');
    if (!opts.canvas) throw new Error('WsStream: canvas is required');
    this.url = opts.url;
    this.canvas = opts.canvas;
    this.ctx = opts.canvas.getContext('2d');
    this.onControl = typeof opts.onControl === 'function' ? opts.onControl : () => {};
    this.onState = typeof opts.onState === 'function' ? opts.onState : () => {};
    this.onStats = typeof opts.onStats === 'function' ? opts.onStats : null;
    this.keyframeIntervalMs = opts.keyframeIntervalMs || 2000;
    this.maxQueue = opts.maxQueue || 4;

    this.ws = null;
    this.decoder = null;
    this.configuredCodec = null;
    this.configuring = false;
    this.pendingChunks = []; // EncodedVideoChunk payloads waiting for configure()
    this.decodeQueue = 0;    // chunks handed to decoder, not yet output
    this.closed = false;
    this.firstFrameAt = 0;
    this.lastFrameAt = 0;
    this.watchdogTimer = null;
    this.stats = {
      framesReceived: 0, framesDecoded: 0, framesDropped: 0,
      keyframes: 0, parseErrors: 0, rawFallbackFrames: 0,
      decoderErrors: 0, lastTimestampMs: 0,
    };
    this._rawFallbackLogged = false;
    this._h265Logged = false;
  }

  /* -- connection --------------------------------------------------- */

  connect(timeoutMs = 10000) {
    if (typeof VideoDecoder === 'undefined') {
      return Promise.reject(new Error(
        'WsStream: WebCodecs VideoDecoder is not available in this browser. ' +
        'The WebSocket fallback needs Chrome/Edge 94+, Firefox 130+ or Safari 17.4+.'));
    }
    this._setState('connecting');
    return new Promise((resolve, reject) => {
      let settled = false;
      const timer = setTimeout(() => {
        if (!settled) {
          settled = true;
          this.close();
          reject(new Error('WsStream: connect timeout after ' + timeoutMs + ' ms'));
        }
      }, timeoutMs);

      let ws;
      try {
        ws = new WebSocket(this.url);
      } catch (err) {
        clearTimeout(timer);
        reject(err);
        return;
      }
      ws.binaryType = 'arraybuffer';
      this.ws = ws;

      ws.onopen = () => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        this._setState('open');
        // DataChannel parity: tell the host we are ready for video.
        // The host matches the BARE string 'video-ready' (as the
        // WebRTC path sends it); a JSON object would be ignored.
        this.sendRaw('video-ready');
        this._startWatchdog();
        resolve();
      };
      ws.onmessage = (ev) => this._onMessage(ev.data);
      ws.onerror = (ev) => {
        if (!settled) {
          settled = true;
          clearTimeout(timer);
          reject(new Error('WsStream: WebSocket error while connecting'));
        } else {
          this._setState('error', ev);
        }
      };
      ws.onclose = () => {
        this._stopWatchdog();
        if (!this.closed) this._setState('closed');
      };
    });
  }

  close() {
    this.closed = true;
    this._stopWatchdog();
    try { if (this.ws) this.ws.close(); } catch (_) { /* already closed */ }
    this.ws = null;
    if (this.decoder) {
      try { this.decoder.close(); } catch (_) { /* already closed */ }
      this.decoder = null;
    }
    this.configuredCodec = null;
    this.pendingChunks = [];
    this._setState('closed');
  }

  /* -- sending (input + control): DataChannel parity ----------------- */

  get ready() {
    return !!this.ws && this.ws.readyState === WebSocket.OPEN && !this.closed;
  }

  /** Send a JSON input/control message. Accepts an object or a string. */
  sendInput(msg) {
    const text = typeof msg === 'string' ? msg : JSON.stringify(msg);
    this.sendRaw(text);
  }

  /** Alias matching the DataChannel sendRaw() used by the WebRTC path. */
  sendRaw(text) {
    if (!this.ready) return false;
    try {
      this.ws.send(text);
      return true;
    } catch (_) {
      return false;
    }
  }

  requestKeyframe() {
    // Bare string, exactly as the WebRTC path sends it. The host
    // matches 'request-keyframe' by exact string; a JSON object
    // {"type":"request-keyframe"} would fall through to
    // Input::receive() and be ignored (no keyframe).
    this.sendRaw('request-keyframe');
  }

  /* -- receiving ------------------------------------------------------ */

  _onMessage(data) {
    if (typeof data === 'string') {
      this._onTextMessage(data);
      return;
    }
    const frame = parseFrameMessage(data);
    if (!frame) {
      this.stats.parseErrors += 1;
      return;
    }
    if (frame.raw && !this._rawFallbackLogged) {
      this._rawFallbackLogged = true;
      console.warn('WsStream: binary message had no TRV1 header; ' +
        'treating payload as raw Annex-B. Host should send the header.');
    }
    if (frame.raw) this.stats.rawFallbackFrames += 1;
    this.stats.framesReceived += 1;
    this.stats.lastTimestampMs = frame.timestampMs;
    this.lastFrameAt = performance.now();
    if (frame.keyframe) this.stats.keyframes += 1;
    this._handleFrame(frame);
  }

  _onTextMessage(text) {
    let msg;
    try {
      msg = JSON.parse(text);
    } catch (_) {
      // Non-JSON text from the host (e.g. the bare string
      // 'display-configuration-changed'): forward it verbatim so the
      // app's handler can match it, exactly as the DataChannel does.
      // Dropping it would silently break display-change handling.
      this.onControl(text);
      return;
    }
    // Same vocabulary as DataChannel control messages; the app's
    // existing handler decides what to do with each type
    // (host-update-state, cursor-shape, ...). Nothing is renamed.
    this.onControl(msg);
  }

  /* -- decode pipeline ------------------------------------------------ */

  _handleFrame(frame) {
    // This viewer decodes H.264 only (avc1). The host defaults to
    // H.264 and only sends H.265 when explicitly requested, which
    // this viewer never does — so an H.265 frame here is unexpected.
    // Drop it rather than feeding HEVC bytes to the H.264 decoder.
    if (frame.codec === CODEC_H265) {
      this.stats.framesDropped += 1;
      if (!this._h265Logged) {
        this._h265Logged = true;
        console.warn('WsStream: dropping H.265 frame (viewer is H.264-only)');
      }
      return;
    }
    const nals = splitNals(frame.payload);
    const spsNal = this._findNal(nals, frame.payload, 7);
    const isKeyframe = frame.keyframe ||
      nals.some((n) => n.type === 5);

    // (Re)configure the decoder from the SPS on every keyframe that
    // carries one, or on the first frame if we are not configured.
    // Codec changes mid-session (resolution/profile switch) are
    // handled by reconfiguring; VideoDecoder.configure() on an
    // already-configured decoder with a new codec is allowed.
    if (spsNal) {
      const codec = codecStringFromSps(spsNal);
      if (codec && codec !== this.configuredCodec) {
        this._configureDecoder(codec);
      }
    }

    if (!this.decoder || !this.configuredCodec) {
      // No SPS yet (e.g. stream started mid-GOP, or a keyframe
      // arrived without in-band SPS). Hold this one chunk at most
      // and ask for a keyframe; do not queue unboundedly.
      if (isKeyframe && this.pendingChunks.length === 0) {
        this.pendingChunks.push(frame);
      } else {
        this.stats.framesDropped += 1;
      }
      this.requestKeyframe();
      return;
    }

    // A chunk queued while waiting for configure() can now be fed.
    if (this.pendingChunks.length > 0) {
      const queued = this.pendingChunks.splice(0);
      for (const q of queued) this._decodeChunk(q);
    }
    this._decodeChunk(frame, isKeyframe);
  }

  _findNal(nals, payload, wantedType) {
    for (const n of nals) {
      if (n.type === wantedType) {
        return payload.subarray(n.offset, n.offset + n.length);
      }
    }
    return null;
  }

  _configureDecoder(codec) {
    this.configuredCodec = codec;
    this.configuring = true;
    if (this.decoder) {
      try { this.decoder.close(); } catch (_) { /* ignore */ }
    }
    const decoder = new VideoDecoder({
      output: (vf) => this._onDecoded(vf),
      error: (err) => {
        this.stats.decoderErrors += 1;
        console.error('WsStream: VideoDecoder error', err);
        // A decode error usually means a bad / stale config (e.g.
        // SPS from a previous session). Drop the config and ask
        // for a fresh keyframe; the next SPS-bearing keyframe
        // reconfigures us.
        this.configuredCodec = null;
        this.decodeQueue = 0;
        this.requestKeyframe();
        this._setState('error', err);
      },
    });
    this.decoder = decoder;
    try {
      // NOTE: no `description` (avcC box) is passed. The input is
      // Annex-B, not AVCC — passing an avcC description here while
      // feeding start-code NALs is the classic misconfiguration
      // that makes VideoDecoder reject every chunk. If the host
      // ever switches to AVCC, BOTH this config and _decodeChunk
      // must change together (see DESIGN.md).
      decoder.configure({ codec, optimizeForLatency: true });
    } catch (err) {
      this.stats.decoderErrors += 1;
      this.configuredCodec = null;
      this.decoder = null;
      console.error('WsStream: VideoDecoder.configure failed for', codec, err);
      this.requestKeyframe();
      return;
    }
    this.configuring = false;
  }

  _decodeChunk(frame, isKeyframeHint) {
    // Back-pressure: without congestion control a slow decoder lets
    // the WS backlog grow. Drop non-keyframes when the decoder is
    // already busy; never drop a keyframe (dropping it stalls the
    // stream until the next one).
    const isKeyframe = isKeyframeHint !== undefined
      ? isKeyframeHint
      : frame.keyframe;
    if (this.decodeQueue >= this.maxQueue && !isKeyframe) {
      this.stats.framesDropped += 1;
      return;
    }
    let chunk;
    try {
      chunk = new EncodedVideoChunk({
        type: isKeyframe ? 'key' : 'delta',
        // WebCodecs timestamps are microseconds; the TRV1 header
        // carries a 90 kHz timestamp, already converted in
        // parseFrameMessage (timestampUs).
        timestamp: frame.timestampUs,
        data: frame.payload,
      });
    } catch (_) {
      this.stats.framesDropped += 1;
      return;
    }
    this.decodeQueue += 1;
    try {
      this.decoder.decode(chunk);
    } catch (_) {
      this.decodeQueue = Math.max(0, this.decodeQueue - 1);
      this.stats.framesDropped += 1;
    }
  }

  _onDecoded(videoFrame) {
    this.decodeQueue = Math.max(0, this.decodeQueue - 1);
    this.stats.framesDecoded += 1;
    if (!this.firstFrameAt) {
      this.firstFrameAt = performance.now();
      this._setState('decoding');
    }
    try {
      // Resize the canvas to the frame on first frame / on change,
      // then paint. drawImage from a VideoFrame is the canvas
      // equivalent of the <video> element's presentation.
      if (this.canvas.width !== videoFrame.displayWidth ||
          this.canvas.height !== videoFrame.displayHeight) {
        this.canvas.width = videoFrame.displayWidth;
        this.canvas.height = videoFrame.displayHeight;
      }
      this.ctx.drawImage(videoFrame, 0, 0,
        videoFrame.displayWidth, videoFrame.displayHeight);
    } finally {
      videoFrame.close();
    }
    if (this.onStats) this.onStats({ ...this.stats });
  }

  /* -- watchdog: no frames => ask for a keyframe ---------------------- */

  _startWatchdog() {
    this._stopWatchdog();
    this.watchdogTimer = setInterval(() => {
      if (this.closed) return;
      const now = performance.now();
      const sinceFrame = this.lastFrameAt ? now - this.lastFrameAt : Infinity;
      const sinceStart = this.firstFrameAt ? now - this.firstFrameAt : now;
      // No frame at all yet, or stalled for a full interval:
      // ask the host for a keyframe (same message the WebRTC
      // watchdog sends). Do not reconnect here — reconnect policy
      // belongs to the caller (app.js), which owns the mode choice.
      if ((!this.firstFrameAt && sinceStart > this.keyframeIntervalMs) ||
          (this.firstFrameAt && sinceFrame > this.keyframeIntervalMs)) {
        this.requestKeyframe();
      }
    }, this.keyframeIntervalMs);
  }

  _stopWatchdog() {
    if (this.watchdogTimer) {
      clearInterval(this.watchdogTimer);
      this.watchdogTimer = null;
    }
  }

  _setState(state, detail) {
    try { this.onState(state, detail); } catch (_) { /* caller error: ignore */ }
  }
}

// Expose for the plain <script> viewer (no bundler / no modules in
// web/ today): app.js uses `window.WsStream`.
if (typeof window !== 'undefined') window.WsStream = WsStream;
if (typeof module !== 'undefined' && module.exports) module.exports = { WsStream };
