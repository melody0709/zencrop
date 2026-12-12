# ZenCrop Browser Companion

The companion supplies webpage element rectangles to ZenCrop's existing desktop selection shortcut, and DOM selection text for selection translation (划词翻译). Recognized browsers never fall back to UIA/MSAA: without a working companion, select a window or drag a rectangle for screenshots, or fall back to synthetic clipboard copy for selection translation.

## Development and portable installation

1. Build ZenCrop with `cmd.exe /d /c build.bat`. Use the CMake-installed `build/run/x64-release/` directory.
2. Start ZenCrop and click **Settings > General > Register Bridge**. This registers the current runtime for Chrome and Edge without administrator rights or PowerShell. MSI installations register automatically; if both browsers already point at this runtime, the button is disabled. The displayed state describes registration, not a live extension connection. Command-line registration remains available with PowerShell 7:

   ```powershell
   pwsh -NoProfile -File build/run/x64-release/scripts/register_browser_companion.ps1 -RuntimeRoot "$PWD/build/run/x64-release"
   ```

3. Open `chrome://extensions` or `edge://extensions`, enable Developer mode and choose **Load unpacked**. Select `build/run/x64-release/extensions/browser-companion/`.
4. Allow the extension on the HTTP/HTTPS sites you want to select. The extension needs site access because a desktop global shortcut does not grant `activeTab`. It reads element geometry during screenshot selection and active DOM selection text during selection translation; it does not collect unselected text, password values, cookies or full URLs.
5. Click the extension icon once and choose **Pair with ZenCrop**, with ZenCrop running. This is the only step that starts a native messaging host, it finishes in a moment, and the host exits afterwards. Pair each browser profile once; later starts reconnect on their own.
6. Refresh tabs that were already open before installing or reloading the extension, then use the usual desktop selection shortcut. The icon shows the state: connected, pairing, waiting or needs attention.

Chrome/Edge 140 or newer is required: `storage.local.setAccessLevel` can restrict pairing credentials to trusted extension contexts from that version. WebSocket traffic also keeps the service worker alive. Older browsers refuse to install the extension. See the [Chromium implementation](https://chromium.googlesource.com/chromium/src/+/140.0.7339.80/extensions/browser/api/storage/storage_api.cc).

To revoke access, use **Settings > General > Unpair all**. That rotates the stored credentials, closes every direct connection, and leaves the bridge registration itself untouched; each profile then has to pair again.

The stable unpacked extension ID is `halonieocgkgbdogndcipmlpklljmoja`. Its generated public key is included in the manifest; no private signing key is stored in this repository. Store IDs are separate identities and must be registered explicitly before store publication. No store release has been performed.

The settings button and registration script own only the two Chrome/Edge native-host default values under HKCU. They share the previous-state record under LocalAppData/ZenCrop (or an explicit `ZENCROP_DATA_DIR`), refuse unknown registrations, and preserve unrelated values. After moving a portable directory, click **Register Bridge** again, then reload the extension or click its icon to reconnect. To remove either a settings or command-line registration:

```powershell
pwsh -NoProfile -File build/run/x64-release/scripts/register_browser_companion.ps1 -Action Unregister
```

This does not create `portable.flag`. MSI packages install the same assets and own exact HKLM native-host registration components. The native manifest uses `../ZenCrop.exe`, so nondefault installation roots and spaces work without an installation custom action. Development HKCU registrations take precedence over MSI HKLM registrations; unregister the development bridge before relying on an MSI installation.

The settings query follows browser lookup order: HKCU before HKLM, 32-bit before 64-bit views; Edge also checks Chromium and Chrome fallback keys. An earlier stale or empty value blocks later registrations and is reported as a missing manifest.

## Scope and behavior

- First targets: Windows Chrome and Edge. Other browser names recognized by ZenCrop receive window/manual selection until a compatible companion is verified. Electron/WebView applications are not classified by their Chromium engine alone.
- HTTP/HTTPS buttons, inputs, paragraphs and other DOM elements are supported. Open shadow roots and authorized same/cross-origin iframe chains are traversed. Frame identity comes from extension APIs and message sender metadata. Rotated/scaled 2D iframe transforms are converted to a containing screen rectangle; perspective/3D transforms safely fall back.
- On horizontal text, hover over a line to fit its visible text. Links and longer styled labels remain selectable. Use the wheel to expand to the paragraph, enclosing element or layout group. Hover over blank space to select the element directly. Buttons keep their full clickable area. Measurement is local to the hit and stops at 32 nodes, 4096 UTF-16 units or 64 text rectangles. Larger blocks and vertical writing keep element selection.
- The screenshot path sends rectangles only. It measures text with temporary ranges without changing the page selection. It clips at ordinary scrollports and groups visible children of a nearby flex or grid container. Geometry changes are checked together on the next animation frame or before another hit, with a timer fallback for occluded pages.
- Browser chrome, internal pages and extension stores fall back to window/manual selection. Unpermitted or unsupported nested frames retain their selectable containing iframe box. Canvas/WebGL/PDF internal objects are not exposed; their containing DOM box may be selected.
- Connections/profile windows must match the browser process and window geometry. Equal window bounds use the foreground HWND captured before the overlay and the companion's last focused window; the resulting session binding is retained. Unresolved matches are rejected, and titles are not used as identity. Coordinates use the current monitor's work-area origin and scale. Render-widget HWNDs are validated against page viewport dimensions; equal-size ambiguous viewports temporarily fall back without ending the document session.
- Frozen screenshot selection discards results after navigation, scroll, resize, hit replacement/occlusion or candidate geometry change. DOM mutation callbacks recheck the active hit, candidate rectangles and iframe transform; dynamic widgets elsewhere do not end selection while those remain unchanged. This verifies selection geometry, not visual content: animations, font changes and content updates in unchanged boxes are not proven identical to the frozen screenshot. Live selection may query fresh geometry after invalidation.
- Hovering browser chrome or a point without a selectable DOM candidate temporarily selects the window. It keeps the captured document session, so returning to webpage content can select small elements again without leaving the browser.
- Wheel up walks toward larger containing ancestors; wheel down returns along the cursor's hit path. Equal rectangles are removed. Candidate depth is capped at 64. A wheel-selected region stays locked while the pointer remains inside it. A whole-page selection releases when the pointer hits a different leaf, allowing precise selection without leaving the browser.
- In-place replacement requires companion 2.2.0 or later. Reload the unpacked extension and refresh existing tabs after upgrading. For editable selections, the desktop can request a document-local identifier for the focused editor, boundary nodes and offsets. The desktop compares it with the original selection before writing to the clipboard and again before pasting. Older companions can still translate selections.
- Selection translation (`selection_text_v1`): When translating selected text in a browser window, the companion reads the active DOM selection or `<input>`/`<textarea>` selection directly, bypassing Windows UI Automation (preventing Chromium AX tree activation and Speedometer performance degradation). Password fields are protected (`secure_field`). Selections exceeding length limits are rejected before IPC transmission. If the companion is not installed or the page is restricted (`chrome://`), ZenCrop falls back to synthetic clipboard copy rather than UIA.

## Lifecycle and trust boundary

The daily path is a direct WebSocket connection: the extension connects to `ws://127.0.0.1:19227/zencrop/browser/v2`, and ZenCrop keeps no resident native messaging host. Each connected profile costs the desktop one event-driven I/O thread. This still costs memory; no zero-overhead or fixed-savings claim is made. A 20-second heartbeat keeps both the connection and the service worker alive; it is the disclosed idle cost of this transport. Pages have no observers, DOM scans, polling or animation loops while idle. Active observers are removed on end, disconnect or invalidation. A 30-second page lease is renewed every 10 seconds only during selection; losing the end message has this cleanup backstop.

Pairing is the only native messaging use: one explicit, bounded, one-shot bootstrap per browser profile, and the host process exits immediately afterwards. Credentials are issued once, stored by the desktop with DPAPI under an owner-only ACL in a file named after a hash of this installation path, and never travel over the direct connection. The desktop sends a challenge first, the extension proves it holds the profile secret, and only then does the extension answer with its own proof; the secret is never transmitted and a mismatch closes the connection without disclosing any window. Revocation rotates the credentials and invalidates connections that authenticated before it, including handshakes still in flight.

Both directions speak length-prefixed UTF-8 JSON on the legacy path and text frames on the direct path, at most 64 KiB and nesting depth 32, with a closed field set and duplicate keys rejected on the control plane. Only `hello`, `begin`, `inspect`, `navigate`, `end`, `result`, `unavailable`, `invalidated`, `read_selection`, `selection_result` and `cancel_selection` are accepted as v1 messages; the v2 control plane carries only pairing and heartbeat messages. There is no script/file/text command. The desktop binds loopback only, takes the port exclusively, validates the handshake field by field including an exact extension origin, and resolves the peer from the kernel TCP table up to a Chromium root process of the same user and session. This is not complete authentication against malicious software running as the same Windows user: such software can also speak to the pairing bootstrap.

The legacy native messaging path and its 1.x protocol remain in place, so an older extension keeps working and the direct connection can be rolled back by reloading the previous extension. Desktop queries have a 100 ms budget and do not block the UI. Ending a session invalidates it locally before sending end. Hover requests are coalesced; wheel steps are ordered. The UI checks the session and document again before applying a browser result.

## Validation status

Implementation, automated tests, browser development checks and release acceptance are distinct. See the implementation report in `doc/browser-companion-validation.md` for the measured environments, results and outstanding physical hardware/performance cases. Build success does not sign off mixed-DPI screens, browser performance recovery, the process-count and memory comparison, or Edge. Store publication and the formal isolated-VM MSI upgrade matrix remain separate release work.

Official protocol references: [Chrome Native Messaging](https://developer.chrome.com/docs/extensions/develop/concepts/native-messaging), [Edge Native Messaging](https://learn.microsoft.com/en-us/microsoft-edge/extensions/developer-guide/native-messaging), [RFC 6455](https://www.rfc-editor.org/rfc/rfc6455), [Service worker lifetime](https://developer.chrome.com/docs/extensions/develop/concepts/service-workers/lifecycle), [activeTab](https://developer.chrome.com/docs/extensions/develop/concepts/activeTab). The companion code and public fixture are authored in this repository and use the repository license; no third-party icons/fonts/code are added.
