# Private macOS launcher bridge

Configure with `-DWITH_LAUNCHER_BRIDGE=ON` (the default) to compile the bridge
for macOS when WinPR JSON support is available. Set `-DWITH_LAUNCHER_BRIDGE=OFF`
to omit the bridge and its transport tests. It is inactive during normal CLI usage. A native launcher opts in by inheriting a
connected Unix stream socket and passing `/launcher-fd:3` and
`/launcher-session:<session-id>`. The descriptor must be at least 3; it is marked
close-on-exec after startup. Diagnostics use the existing logging channels,
never the protocol socket.

`/launcher-capabilities` is a standalone, nonconnecting query. It must be the sole
argument: combining it with a destination, credentials, transport options, config
file, or any other argument exits nonzero with no stdout. In a bridge-enabled
build it writes exactly one JSON object and a newline to stdout, then exits 0:

```json
{"schemaVersion":1,"client":"sdl3","engineVersion":"3.31.2-dev0","bridgeProtocolVersion":1,"capabilities":["auth","certificate","focus","retry","display_uuid","per_monitor_scaling","dynamic_resolution","multimon","close_confirmation","session_thumbnail","dock_accessory","primary_monitor","reverse_mouse_wheel","performance_monitoring","performance_overlay_styles","tls_keylog"]}
```

`engineVersion` is the build's actual `freerdp_get_version_string()` value. The
capability array and protocol version share their source with the live `hello`.
The query runs before context creation, configuration loading, SDL initialization,
display enumeration, windows, transport setup, or networking, so it also works
headlessly and while the Mac is locked. Builds without compiled bridge support
reject the query with exit 1, no stdout, and a diagnostic on stderr. Older binaries
may likewise reject it; their existing socket `hello` remains available to a
launcher that supports legacy discovery. The query does not alter the live
handshake format or enumerate current displays.
The tls_keylog capability is present only when the bridge is built with
OpenSSL 1.1.1 or later.

Messages are UTF-8, newline-delimited JSON with `v:1`, `type`, and `sessionId`.
Frames are limited to 1 MiB. After SDL initialization on its main thread the
client sends `hello` with engine version, capabilities, and display inventory.
The launcher responds with `start` containing `arguments` and `displaySelections`,
or `cancel` for discovery. Selected display UUIDs are mapped to current SDL IDs
by unambiguous CoreGraphics bounds matching. Missing, duplicate, or ambiguous
selections fail before connecting.

When tls_keylog is advertised, start may contain an optional tlsSecretsFile
string. It must name an existing, absolute path on a local filesystem. The
path may not traverse a symlink; the target must be a regular file owned by
the client user with owner read/write access and no group or other permissions
(typically mode 0600). The bridge validates it before starting and applies
the existing FreeRDP TLS secrets setting after ordinary command-line parsing
and before connecting. A missing field leaves normal startup unchanged. The
general arguments array still rejects TLS secrets switches. The underlying
FreeRDP callback appends secrets to this file.

The client emits `auth_request`, `certificate_request`, `state`, `retry`, and
one `ended` event. Prompts include string `requestId` values. The launcher replies
with `auth_response` or `certificate_response`, and may send `cancel` or `focus`.
Stale session/request identifiers are ignored. Credentials travel only in an
accepted `auth_response`; managed arguments reject password, certificate bypass,
console callback, and other authentication overrides. EOF and cancellation wake
all pending requests and abort the RDP session.

A client advertising `reverse_mouse_wheel` accepts the optional boolean
`start.reverseMouseWheel`. When true, it reverses both vertical and horizontal
wheel/trackpad scroll input after applying the existing local scroll-direction
preference, preserving magnitude and fractional wheel steps. The setting belongs
to this client process, survives automatic reconnect, and defaults to false when
absent. Ordinary CLI sessions keep their existing scrolling behavior.

A client advertising `close_confirmation` accepts `start.confirmSessionClose`.
When enabled, SDL window Close, fullscreen Close, and Quit queue a `close_request`
with a unique `requestId` without waiting on the SDL thread. Repeated Close events
are coalesced until a matching `close_response` with boolean `accepted` arrives.
Rejecting resumes the session; accepting intentionally cancels it. Stale responses
are ignored. Parent EOF and `cancel` always terminate without a close decision.
The default is immediate close, preserving normal CLI behavior.

A client advertising `session_thumbnail` accepts `start.thumbnailsEnabled` and
`thumbnail_request` with a string `requestId`. While enabled and connected,
completed GDI BGRA frames are downsampled to an owned snapshot at most once per
second. PNG encoding and protocol delivery run on a separate worker. A correlated
`thumbnail` event contains `pngBase64`, `width`, and `height`; the image preserves
aspect ratio, is at most 320×200, and is limited to 262144 PNG bytes and 350000
base64 characters. Requests are limited to one every two seconds and one pending
request is retained. A `thumbnail_request` with `thumbnailsEnabled:false` and no
request ID disables capture, clears cached pixels and pending/queued images, and
invalidates an encoding in progress. Cancel/EOF also clear capture state. Images
remain in process memory, are never logged or saved, and do not use screen capture
or require screen recording permission.

Protocol reading and writing run on worker threads. Focus and display APIs run
on the SDL main thread. Authentication/certificate waits run on the RDP worker.
Terminal events are produced after the completed session thread is joined;
ordinary `PostDisconnect` callbacks during automatic reconnect are not terminal.
The existing renderer, input handling, and reconnect overlay remain in use.

Configure with `-DWITH_LAUNCHER_BRIDGE=ON -DSDL_LAUNCHER_TEST=ON`, build
`sdl3-freerdp` and `TestSDLLauncherTransport`, and run
`ctest --test-dir <build>/client/SDL/SDL3 -R 'TestSDLLauncher'` for the actual-binary
capability query and socketpair regressions covering prompts, fragmented/oversized frames, stale commands,
cancellation, EOF, versions, terminal distinctions, correlated Close decisions,
bounded thumbnail PNGs, disabled capture, and worker teardown under backpressure.
The query test requires Python 3 and checks exact JSON, poisoned SDL drivers,
blocking configuration, and rejection of combined arguments before network access.
It also runs with `-DWITH_LAUNCHER_BRIDGE=OFF` to verify clean query rejection.
The tests do not open a remote connection or use real credentials.

Also build `TestSDLMonitorDetection`, `TestSDLInputInitialization`, and
`TestSDLShutdown`, then run `ctest --test-dir <build>/client/SDL/SDL3 -R
'TestSDL(MonitorDetection|InputInitialization|Shutdown)' --output-on-failure`.
These dummy-driver regressions cover repeated detection, queued events for
removed displays, event-queue preservation during display probing, removal of
windows already migrated by macOS, fallback to a remaining display, and a
shutdown request surviving the abort-event reset performed by reconnect.
Physical external-display disconnection was also verified with a live
multimonitor session on macOS 26.7 on 2026-09-28.

## Window size memory

The optional `window_geometry` capability accepts `start.rememberWindowSize: true`
and an optional `windowSize` object containing integer `width` and `height` values
from 64 through 16384. These are logical local window content dimensions, not
remote desktop pixels. Missing opt-in preserves older launcher/CLI behavior;
malformed sizes or sizes without opt-in reject the start command.

Single-display windows restore this size within the current usable display,
including room for borders, without changing configured remote resolution.
Fullscreen starts retain the size for returning to a normal window. Connected
normal windows report changed dimensions as `window_geometry` events with a
`windowSize` object. Fullscreen, minimized, maximized and multi-monitor windows
are excluded. The latest update is coalesced in one pending slot and delivered
before a terminal event. Automatic reconnect retains the last normal size.
With opt-in, later pixel-density events preserve logical window dimensions;
dynamic resolution continues through the existing display-control path.
Opted-in single-display sessions remain locally resizable even without a
negotiated dynamic-resolution channel; this does not enable remote resizing.

`TestSDLWindowGeometry` covers restoration, resizing, fullscreen transitions,
maximize/minimize exclusion and display fitting without an RDP server. Native
runs also report logical versus backing-pixel dimensions. Transport tests cover
validation and compatibility with older launchers.

## Fullscreen state and the connection bar

Native window fullscreen events are the source of truth
(`sdl_fullscreen_state.hpp`). The session toggle (Right Shift+Return by default,
or the connection bar's restore button) and the initial connection only record a
request; each window becomes fullscreen or windowed when SDL reports that it
entered or left, whatever caused it: FreeRDP's toggle, the macOS green button,
the Window menu or the system.

- The connection bar belongs to the window of the session's primary display:
  the first selected display, otherwise the system's primary display. It moves
  only when that window closes. It then goes to the remaining windows' primary
  display, chosen by the same rule, and follows that window's state. A window
  for a display that joins the session in the same topology change never takes
  the bar from a window that stayed.
- The bar is shown when its window enters fullscreen and hidden when it leaves.
  Its pin state is never changed by fullscreen transitions. Leaving with the
  shortcut and re-entering with the green button therefore restores a pinned
  bar; an unpinned bar appears and hides on pointer movement as before.
  Multi-monitor sessions still allow hovering to reveal an unpinned bar while
  windowed.
- Other windows entering or leaving fullscreen never affect the bar. A session
  is reported fullscreen only when every window is.
- The toggle always acts on the whole session. Its direction comes from the
  window where it was used: from a fullscreen window every window leaves, from a
  windowed window every window enters. A mixed session is therefore made
  consistent in the direction the user expects. A second toggle before the
  first transition finishes reverses it; a request with no answering event
  stops deciding the direction after five seconds.
- A refused transition is logged with SDL's error and the window keeps its
  actual state; a transition that does not settle within SDL's timeout is
  logged and decided by the later event.

Under the launcher, fullscreen Spaces hide the macOS Dock and menu bar
(`SDL_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY=0`) regardless of how fullscreen
was entered. With SDL's default `auto`, only programmatic fullscreen hides them,
so re-entering with the green button revealed the Dock and title bar. Without
the launcher the client keeps `1` (both reachable). An environment variable
setting still wins.

`TestSDLFullscreenState` covers pinned and unpinned bars, session toggle and
native controls, mixed fullscreen and windowed monitors, toggles in flight,
failed transitions and bar ownership without a display. `TestSDLNativeFullscreen`
repeats the shortcut-leave and native-reenter sequence with SDL windows: with the
dummy driver by default, and with native macOS Spaces when given any argument
(the mixed-monitor part then needs a second display). It calls
`SDL_SetWindowFullscreen` outside the engine; it does not click the green button.

## Performance overlay styles

The optional `performance_overlay_styles` capability extends monitoring controls
with `performanceOverlayStyle: "panel" | "quake"`. Missing means Panel; malformed
values are rejected. Collection/visibility/generation still use the existing
`performance_control` fields. Switching only style retains metric baselines and
cached readings, and applies to all session displays without reconnecting.
Quake renders smaller outlined white text with a transparent background. Both
styles retain local first-line/header dragging and Details/Hide actions; their
repaints are not counted as newly displayed remote frames. Overlay style is
in-memory session state controlled by Sheltie; older launchers keep Panel.

`TestSDLPerformance --overlay-fixtures <existing-directory>` writes deterministic
software-rendered Panel/Quake BMP fixtures for review. The normal regression
covers transparency, glyph outlining, local actions, capture during style changes,
position retention, density changes and clamping. `--benchmark` reports Off, Panel
and Quake modes using the existing render workload.

## Monitor reconnection and rescaling

Dynamic multimonitor sessions retain the launcher's requested display UUIDs,
primary ordering and per-display scale factors in memory. A display topology,
mode or density change schedules a refresh after 500 ms of quiet, with bounded
one-second settling retries. The current display inventory replaces startup
geometry; saved UUIDs are resolved to the new SDL IDs before applying overrides.
Only selected available displays participate. If none are present, use the
remaining primary display temporarily and remove that fallback when a selected
display returns.

SDL display/window work and Display Control layout sends run on the SDL main
thread, woken by a coalesced resize request rather than a timer-thread probe.
Reconnection forces a layout update even if the final layout equals the previous
one; settling retries otherwise suppress duplicate layouts. Usable-bounds/work-area
notifications refresh display information but send a layout only when its effective
geometry or scaling changed. They preserve forced updates already requested by
reconnection or display-channel activation. Channel availability and dynamic-resolution
settings still gate remote layout updates. Temporary probe/send failures retry
without deliberately terminating the RDP connection.

`TestSDLMonitorDetection` covers stable UUID mapping across changed display IDs,
scale preservation, ambiguity and fallback selection. `TestSDLFullscreenResize`
checks deferred refresh, fresh dimensions, saved DPI, layout deduplication, forced
same-layout rescaling, usable-bounds deduplication and mixed reconnect/work-area
bursts, and main-thread sends. Physical dock/cable unplug and replug still requires
verification on a real multimonitor Windows session.

## Manual screen refresh

`screen_refresh` supports version-1 `refresh_screen` with a matching session ID.
An absent `refreshMode` retains the original server redraw. The additive
`screen_refresh_modes` capability supports `local`, `textures`, `server`,
`updates`, and `combined`. Unknown types/values fail protocol validation. Each
mode is coalesced independently and cleared during disconnect/reconnect.

The SDL top bar normally shows a single refresh icon that runs combined recovery
(E). The five-button A–E hover panel is opt-in through the `/sdl-refresh-menu`
command-line option (`+sdl-refresh-menu` also enables it, `-sdl-refresh-menu`
keeps it off). Without the option the panel stays off; hovering leaves the icon
usable and does not capture input in the hidden panel area. The option applies
to every connection bar the client creates. There is no environment variable:
launchers pass it as an ordinary client argument, for example from Sheltie's
per-connection Advanced arguments.

With the panel enabled, E is initially selected and clicking the icon repeats
the last method chosen in that connection bar. Dismissing the panel retains the
choice in memory; it is not saved for a new connection bar. Launcher commands
without `refreshMode` continue to request server redraw independently of this
UI choice. Its hover geometry, input ownership, dismissal, and individual
method contracts are documented in the launcher's screen refresh specification. Only
SDL-thread code recreates local textures. Server controls use current inclusive
composed-desktop bounds on the connection thread. Output restart is serialized
with ordinary window suppression, always attempts resume, and retries a failed
resume without repeating pause. Three failed retries cause normal transport
recovery; no indefinitely paused connected session is left behind. Intentionally
suppressed output stays suppressed. Combined redraw waits for successful resume.

Requests and stage results log the mode without frame content or credentials.
No decoder reset, codec change, remote input, or normal-session reconnect is
performed by these methods. Packet success is not proof of visual recovery.

## Clipboard files

Everything in this section, except how remote files of other sessions are treated,
applies only when the launcher sets `start.clipboardTransfers`. One correction applies in any
case: a local file name with a percent sign is decoded once, not twice. Without the option, and without a launcher, the client neither
advertises `CB_CAN_LOCK_CLIPDATA` nor defers file offers: it reads the descriptors
synchronously and puts every file offer on the pasteboard.

The macOS SDL client requests remote file descriptors without waiting on the
SDL event thread. Only after the channel response arrives does it publish
native file URLs. Windows refuses the request while another program has its
clipboard open, so a refused one is repeated up to four times within four seconds,
unless the remote clipboard changes. A failed descriptor response is not retried
through the URI-list aliases. Clipboard format-data replies are untagged: a superseded
request keeps the wire slot until its reply is drained, and new offers never
reuse its data. A descriptor request without any reply is given up after 120 seconds
together with its offer. A reply that has not arrived 30 seconds after its request was given
up no longer holds the slot, so a peer that never replies cannot disable the clipboard for the
rest of the session. A reply that is later still can be taken for that of a newer request: the
protocol gives no way to tell. The window never waits on a descriptor request.

Finder reads pasteboard files synchronously: a paste blocks the session window
until every byte has arrived.

A Finder paste also locks the remote clipboard data when both sides support it;
Windows refuses file reads without the lock once locking is negotiated. Mac
files pasted in Windows stay readable after a later Mac copy for as long as
Windows holds its lock on them.

The client lists files copied on the Mac itself, once, with
`cliprdr_file_context_list_local_files`. The descriptors for the server, the later reads and
the progress reports all come from that list, so an index always means the same file. Without
the option, WinPR and the client each read the folders, as in other FreeRDP clients. Symbolic
links inside a copied folder are skipped, and their number is logged at INFO: they may lead
out of the folder or back into it. So are pipes, devices, and the file in which macOS keeps a
custom folder icon. A link that was copied itself stands for its target.

Listing opens each file, which refuses files without read permission. Up to 5,000 files of a list
stay open, so the server gets what was listed also when an app replaces a file by saving it, or
when it is deleted. Each is closed once the server has read it to its end, when the server unlocks
the list, or two minutes after the last read. A file beyond that limit, or one that is only in
iCloud, is opened again for each read. That fails when it is no longer the same file, and does not
follow a link that took the place of a folder around it. A file changed in place is read as it is
then: never beyond the size in the list, and the read fails when it became shorter.

While the server still reads files of a list, another request for the same copy gets the same
list, also when the folder changed meanwhile, and a request for other files under the same
lock is refused. The server counts as reading until it has read every file to its end, or for
two minutes after its last read, because it does not announce the end of a paste.

### Receiving files through the launcher

A client advertising `clipboard_transfer_v1` accepts the optional boolean
`start.clipboardTransfers`. When true, only offers of at most 256 entries and
16 MiB whose file sizes are all known go to the pasteboard, and only when no two entries have
the same path apart from upper and lower case and the way accents are encoded, because Finder would get one file for both.
Other offers are announced to the launcher instead, which can receive them into a folder.

Each remote clipboard change produces a `clipboard_files` event. A file offer
carries a positive `clipboardOffer` identifier, `clipboardItems` (top-level
items, including folders the server only names in the path of a file), `fileCount` (regular files), `totalBytes` when every size is known, and
`clipboardInFinder`, which tells whether Finder paste can also read it. When the
remote clipboard no longer holds files, `clipboardOffer` is 0 and the other
fields are absent. File names are never part of this event.

The launcher sends `clipboard_receive` with a string `requestId` of at most 128
characters, the `clipboardOffer` it saw, and `clipboardDestination`, an absolute
directory path without symbolic links. One receive runs at a time. Progress
arrives as `clipboard_transfer` events with the same `requestId` and a
`clipboardTransfer` object:

| Field | Meaning |
| --- | --- |
| `sequence` | Increases with every event of the request |
| `phase` | `preparing`, `copying`, then one of `finished`, `cancelled`, `failed` |
| `completedBytes` | Bytes written so far |
| `totalBytes`, `fileCount` | Known after preparing; stable afterwards |
| `fileIndex`, `fileName` | Current regular file (1-based) and its base name |
| `failure` | With `failed` only: `sourceChanged`, `disconnected`, `unavailable`, `destination`, `timedOut` or `busy` |

Progress is sent at most four times per second, and whenever a new file starts.
A launcher that reads slowly gets only the newest progress of each transfer. The
terminal event is always sent, also when other events had to be dropped. A request that cannot start gets a single
`failed` event: `sourceChanged` for an outdated offer, `busy` while another
receive runs, and `unavailable` otherwise. `clipboard_cancel` with the same `requestId` stops the receive;
malformed clipboard commands are ignored and never end the session.

A worker thread owned by the clipboard channel copies a snapshot of the offer's
file list. The client then advertises `CB_CAN_LOCK_CLIPDATA`, and when the
server supports it too, the worker locks the remote clipboard data, so a later
Windows copy does not interrupt the receive. A refused read is retried three
times, half a second apart, because Windows can refuse the first reads under a
new lock right after a cancelled receive. Without a lock, any read after the remote
clipboard changed fails the receive with `sourceChanged`, also when the server
answered it. The same applies with a lock when the change arrives within two seconds
of locking and before the first file data, because the lock may then cover the new
files. Each
file range waits up to 120 seconds, which leaves time for an online-only file to
download on the server. The worker never follows symbolic links or overwrites:
names that already exist get a suffix as in Windows (`Report (2).pdf`), but never the name
of another copied file in the same folder.
Each file is written under a hidden temporary name and renamed into place
without replacement once complete, with its remote modification time.
Cancellation, failure or disconnect removes the incomplete file and keeps the
files already completed. Channel teardown, including automatic reconnect, ends
the receive as `disconnected` and joins the worker before the channel context is
released.

The client log (`com.freerdp.client.sdl.cliprdr`) records a failed receive at WARN with
its `failure`, the step that failed, the system error for a local step, the file's
index and the bytes copied. Finished and cancelled receives, and refusals that are part
of normal use (`busy`, `sourceChanged`), are logged at INFO; each refused read at DEBUG.
These lines never contain file names or paths.

### Progress of local files pasted on the server

With `start.clipboardTransfers`, the client also reports when the server reads files
that were copied on the Mac. `clipboard_upload` events carry a `requestId` made up by
the client, one per paste, and a `clipboardTransfer` object with the same fields as
above. `phase` is `copying`, then `finished` or `cancelled`; `totalBytes`, `fileCount`
and `fileIndex` count the files that are not empty.

The server only asks for file ranges, so the client infers the rest. A paste starts
with the first read at the start of a file and is finished once every file was read to
its end. It is cancelled when the server unlocks the files earlier, or reads a file
from its start again, which begins a new paste. Windows usually keeps the files locked
until the next copy, even after a cancelled paste, so a launcher should also treat a
paste without events for several seconds as ended, and as running again when another
event arrives. Within a paste Windows leaves well under a second between two reads.

Files that cannot be pasted are not offered to the server, and one `clipboard_upload` event
with the phase `failed` gives the reason in `failure`: `tooManyFiles` for more than 50,000
files and folders, `tooSlow` when listing them took longer than 5 seconds, `invalidName` for a
name Windows does not allow, which includes a space at the end of a folder name, `pathTooLong` for a path of 260 characters or more, counted from
the copied item, and `unreadable` for a file or folder the client cannot read. With the last
three, `fileName` holds its name without its folder.
The server asks for the list several times. The client refuses without listing the files
again until something is copied on the Mac.

Pastes that take less than a second are not reported. After that, events are sent at
most four times per second, and the last one always.

`clipboard_cancel` with the `requestId` of a paste ends it: a `cancelled` event follows at
once, and the client fails every further read of that paste, also of files that were not
started. RDP has no message to cancel a paste, so the server reports a copy error to its
user. Reading a file again from its start begins a new paste, which is allowed.

### Holding an offer

A client advertising `clipboard_hold_v1` lets a launcher that opted in with
`start.clipboardTransfers` keep one offer readable and fetch its files one by one,
for example to serve them to macOS applications.

`clipboard_hold` carries a string `requestId` of at most 128 characters, which names
the hold, and the `clipboardOffer` to keep. The client locks the remote clipboard data
when the server supports it, so the files stay readable after a later Windows copy.
It answers with one or more `clipboard_listing` events with the same `requestId`:

| Field | Meaning |
| --- | --- |
| `clipboardEntryCount` | Entries of the whole listing |
| `clipboardEntryOffset` | Index of the first entry in this event |
| `clipboardEntries` | At most 256 objects with `path` ('/' separated and relative), `directory`, and `size` and `modified` (Unix seconds) when known |
| `clipboardFailure` | Instead of the other fields: `sourceChanged` for an outdated offer, `busy` for a hold that exists or more than 8 holds, `unavailable` otherwise, including offers of more than 4096 entries |

A listing, its failure and `clipboard_files` events are delivered also when a launcher that reads
slowly has many other events waiting. Only the newest `clipboard_files` event is then kept.

`clipboard_receive` with `clipboardHold` and `clipboardEntry`, the index of a regular
file in the listing, instead of `clipboardOffer` receives that one file under its base
name into `clipboardDestination`. Progress, cancellation, failures and the limit of one
receive at a time are the same as for a whole offer. A malformed hold is refused and
never receives the whole offer.

With `clipboardSelection`, an array of 1 to 4096 listing indexes, in place of
`clipboardEntry`, it receives those entries as a whole offer would: in the order of the
listing, with their folders, and with progress over the selected files only. Selecting a
folder does not select what is inside it. One unknown index refuses the request with
`unavailable`, and so does `clipboardSelection` or `clipboardEntry` without
`clipboardHold`.

`clipboard_release` with the hold's `requestId` ends it. A receive that is running
finishes first. Holds do not survive a disconnect or an automatic reconnect: a later
receive then fails with `sourceChanged`.

A launcher that puts remote files on the macOS pasteboard adds the pasteboard type
`app.sheltie.remote-files` with the `requestId` of the hold as its data. The session that
holds the files does not announce such a pasteboard to its server, which would replace the
clipboard they come from. Every other session announces an empty clipboard instead, so its
server stops offering what the Mac had before, and a server's own empty clipboard does not
replace the files. While the type is present, no session reads the pasteboard for its
server, because that would download the files. These rules apply with and without
`start.clipboardTransfers`.

`TestSDLClipTransfer` covers name validation, the Finder size limit, collisions,
nested folders, cancellation, failures and destination checks with a simulated
server. `TestClientClipboardFiles` covers the list of local files, its limits and
what happens when files change after it was made, and `TestSDLFileOffer` covers reply limits and uncertain locks.
`TestSDLLauncherTransport` covers the opt-in, malformed commands and the
event formats.
