# Fork notes

This repository is a fork of [LewisOrton/tailremote](https://github.com/LewisOrton/tailremote)
by Lewis Orton — all credit for TailRemote itself goes to the original project.
Please star/support the upstream project (see the Support link in README.md).

TailRemote is licensed under the GNU Affero General Public License v3.0
(AGPL-3.0); see [LICENSE](LICENSE). This fork keeps the same license and the
upstream history/attribution intact.

## What this fork changes

Local modifications made while running TailRemote on a Windows Server host
accessed over Tailscale, mainly around reaching a non-console (RDP) session:

- WebSocket stream path (`windows/host/WsStream.*`, `web/ws-stream.js`) as an
  alternative frame/control transport alongside WebRTC.
- WGC tray bridge fixes (`windows/host/WgcTrayBridge.cpp`,
  `windows/host/WgcTrayBridge_mta_fix.cpp`) for capturing the active desktop
  session.
- Input/session/desktop adjustments (`windows/host/Input.cpp`,
  `Session.cpp`, `Desktop.cpp`, `RtcMedia.cpp`, `HostRoutes.cpp`,
  `HttpServer.cpp`) and viewer tweaks (`web/app.js`, `web/index.html`,
  `web/style.css`).
- Cross-session input lock (`windows/host/Input.cpp`): many viewers may
  watch, but only one session drives the desktop at a time. The first
  session to send a claiming input (key down, text, pointer down, wheel)
  owns input until it disconnects or idles 15 s; other sessions' input is
  dropped meanwhile. Passive input (moves, key/button up) never claims
  ownership. Viewers show a top-right label with the current driver
  ("Bot 1 typing", "Bot 2 typing", or "No bot typing"); bot numbers are
  assigned in connect order and broadcast by the host as
  `{"type":"input-owner",...}` control messages.
- A GitHub Actions workflow to build the Windows host with the WebSocket
  stream enabled (kept locally for now; not yet pushed to this fork).

These changes are offered back upstream if useful; until then they live here
so the exact build we run is reproducible from source, as AGPL-3.0 intends.
