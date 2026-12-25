# Airlift: build brief

You are building **Airlift**, a native file-transfer app for Omarchy (Arch Linux, Hyprland, Wayland). It is inspired by Panic's Transmit: two panes, servers one keystroke away, transfers you can trust. It must support **SFTP, FTP/FTPS, Amazon S3 (and S3-compatible services) and Cloudflare R2**, plus the local disk.

It is a sibling of **Paper** (`https://github.com/stephenhowells/paper`), an app you already built for me. The bar is simple: put side by side, the two must look like the same person made them.

If this brief arrived as pasted text instead of a file, save it as `design/brief.md` before anything else. It is the source of truth for every later thread.

## 0. How to work

1. **Clone Paper and read it first**, outside this repo. Read `README.md`, `design/research.md`, `CMakeLists.txt`, `src/theme.*`, `src/main.cpp`, `src/Main.qml`, `src/SourcesPane.qml`, `src/EntriesPane.qml`, every shared control, `tests/paper_tests.cpp`, `bin/`, `packaging/` and `.github/workflows/`. Look at `docs/screenshot.png`.
2. Write `AGENTS.md`: the layout, the build and test commands, the conventions in this brief, and the pitfalls you find. Paper has none, so derive its conventions from its code.
3. Write `design/plan.md`: architecture, risks, and anything in this brief you think is wrong. Ask the oracle to review the transfer engine and the threading model before you write either.
4. Build in the phases of section 10, in order. **Finish one phase, meet its gate, commit, report, and stop.** I will start a new thread for the next one.
5. Check current documentation for libssh, libcurl, S3 and R2 before using them. Do not work from memory.
6. Where this brief is silent, do what Paper does. Where Paper is silent, choose the quieter option and note it in `design/plan.md`. Ask me only about decisions that are expensive to reverse.

Never claim something works unless you ran it. Say plainly what you could not test.

## 1. Product

**The one-line pitch:** a calm, keyboard-first file transfer app for Omarchy.

**Principles**

- **The files are the interface.** Almost no chrome, no toolbar of icons, no wizard.
- **Every action has a key**, and every action also works with the pointer.
- **Nothing is lost quietly.** A failed or partial transfer is reported, kept, and can be retried. A half-written file never replaces a good one.
- **Protocols differ, so say so.** Never pretend S3 has folders you can rename instantly, or that plain FTP is private.

**Out of scope for v1:** tabs (Hyprland tiles and groups windows already), mounting servers as disks, account sync, Google Drive/Dropbox/OneDrive, WebDAV, an integrated text editor, a terminal, a plug-in system, telemetry, and dragging *remote* files out to other apps. Do not build these or leave stubs for them.

**Originality:** take Transmit's ideas, not its assets. Do not copy Panic's icons, artwork, wording or name, and do not mention Transmit in the app itself.

## 2. Name and identity

- Visible name: **Airlift**.
- Binary, package, Wayland app id, `.desktop` file, icon and config folder: **`airlift-transfer`**. The AUR's `airlift-bin`, an Airtable uploader, already installs `/usr/bin/airlift` and provides `airlift`. Paper solved the same problem with `paper-reader`.
- Paths: `~/.config/airlift-transfer`, `~/.cache/airlift-transfer`, `~/.local/state/airlift-transfer`.
- Icon: a flat, geometric SVG in the same family as Paper's (one simple object on a solid rounded square). Draw a plane in flight, climbing to the upper right, on a system-blue square (#0A84FF, the blue that matches Paper's yellow). It must read at 16 px. Compare it beside Paper's icon at 16, 32, 64 and 128 px.
- License: MIT.

## 3. Stack

Same as Paper: **C++17, Qt 6 / QML, CMake**, a static core library shared by the app and its tests, `bin/build`, `bin/test`, `bin/update`. No Electron, no WebEngine, no Python at runtime.

| Need | Use | Why |
|---|---|---|
| SFTP | `libssh` | Async SFTP I/O, `known_hosts`, agent and `~/.ssh/config` support |
| FTP, FTPS, S3, R2 | `libcurl` | Streams both directions with progress, resume and TLS control |
| S3 signing | Our own SigV4 signer | See below |
| S3 XML | `QXmlStreamReader` | Already in Qt |
| Secrets | Secret Service through `libsecret` | Credentials never touch a file |
| Transfer journal | SQLite through Qt SQL | Survives a crash |

Write the SigV4 signer yourself with `QCryptographicHash` and `QMessageAuthenticationCode`. curl's `CURLOPT_AWS_SIGV4` signs request headers only, and Airlift also needs presigned links. One signer should do both. Test it against AWS's published examples.

**Copy these from Paper and adapt them** (same owner, MIT; keep the Omacut and Omarchy credits): `Theme`, `Translator`, `PortalFilePicker`, `SwipeGesture`, `WheelClock`, `RowHighlight`, `LineIcon`, `Field`, `PrimaryButton`, `ConfirmDialog`, `NameDialog`, `PickerDialog`, `HelpOverlay`, `Toast`, `WheelScroll`, `RoundedCorners`, and the Instrument Sans files with their licence. `Theme` has Paper's settings path hard-coded, so change it. Rename anything that says Paper, Miniflux, feed or article. Leave out Literata, which is a reading face.

## 4. Design

### Inherit from Paper exactly

- `ui = round(theme.textSize * 1.17)`. All type and spacing scales from `ui`. No fixed font sizes.
- Every colour comes from `theme`. No hex values in QML. Quiet text goes through `theme.quiet(strength, surface)` and accents used as text through `theme.legible()`, so contrast holds at 4.5:1 for text and 3:1 for controls on every Omarchy theme.
- One corner everywhere: `theme.corner` (Hyprland's rounding, held between 6 and 10 px).
- Follow theme, accent, text size, language and rounding **live**. `D` switches light and dark.
- Sidebar: `ui * 16` wide, tinted 3% off the background, 10 px side margins, section labels at `ui * 0.78`, DemiBold, uppercase, 0.9 px tracking.
- Motion: 70 to 180 ms, `OutCubic`. Fade from a clear copy of the same colour, never from `"transparent"`.
- Dialogs, menus, toasts and the shortcut sheet are Paper's.
- Right-to-left layouts work, and every string goes through `qsTr`/`tr` and `src/i18n/en.json`.

### Layout

```
┌──────────────┬────────────────────────┬────────────────────────┐
│ PLACES       │ Site                   │ public_html            │
│  Home        │ ~/Code/site            │ web-01 / var / www     │
│  Downloads   │                        │                        │
│              │ ▸ assets          Today│ ▸ assets          Today│
│ SERVERS      │ ▸ src             Today│   index.html   12 KB   │
│  web-01      │   index.html   12 KB   │   robots.txt    1 KB   │
│  media (R2)  │   notes.md      3 KB   │                        │
│              │                        │                        │
│ +         ⋯  │ 4 items                │ 3 items · SFTP         │
├──────────────┴────────────────────────┴────────────────────────┤
│ hero.mp4 → web-01     62%    41 MB/s    12 s left    2 waiting │
└────────────────────────────────────────────────────────────────┘
```

- **Sidebar.** Places (local folders I pin), then servers grouped by optional folders. One quiet dot or icon state marks a connected server. `+` adds a server and `⋯` opens the menu, as in Paper.
- **Two file panes**, equal by default, with a draggable divider. Either pane can show any place or server, so server-to-server works. Each has a large folder name, a quiet clickable path below it, and a one-line footer.
- **File list.** Line icon, name, size, modified date. Folders sort first. Sizes and dates are right-aligned with tabular numerals. Row height is about `ui * 2.2`. No zebra stripes, no grid lines, no visible column headers until the pointer or keyboard needs them. Long names elide in the **middle** so the extension stays visible.
- **Transfer strip.** One line at the foot, present only while there is something to say. `P` or a click opens it upward into the full list.
- **Narrow tiles.** Hyprland will squeeze this window constantly. Drop the sidebar first, then show one file pane and follow the keyboard between them, using Paper's `panes` / `fits` / `shown` logic. It must be fully usable at 640 × 460.

### The signature moment

When a file is sent, its row appears **at once in the destination pane**, in its sorted place, at reduced strength. The row's background fills from the leading edge as bytes land. When the file is verified, the text settles to full strength and the fill fades. The file is visibly carried from one side to the other. Do this one thing beautifully and keep everything around it still. With hundreds of files, animate only the rows in view.

### Colour discipline

The accent means **keyboard focus and work in progress**, nothing else. Icons are quiet line icons, not a rainbow by file type. Red is for errors only. The pane without focus keeps its selection at reduced strength, as Paper's sidebar does.

### Words

Short, plain, sentence case for messages. Name the thing and the remedy.

- Good: "web-01 refused the key. Check the user name, or choose another key."
- Bad: "Error: Authentication failed (code -18)."

Put the raw protocol message behind **Show details**, with a way to copy it.

### Avoid

Toolbars, badges and pills, coloured file-type icons, cards inside cards, gradients, glass, shadows on panes, spinners for anything under 300 ms, modal progress dialogs, and empty states with illustrations or jokes.

## 5. Keyboard

Keep Paper's meanings where they exist. Single-key shortcuts are off while typing.

| Key | Action |
|---|---|
| `J` `K`, arrows | Move |
| `Shift+J` `Shift+K` | Extend the selection |
| `X`, `Ctrl+A` | Select or unselect one; select all |
| `L`, `Right` | Open the folder |
| `H`, `Left`, `Backspace` | Parent folder |
| `Enter` | Open the folder, or open the file in its app |
| `Tab` | Other pane |
| `T` | **Transfer the selection to the other pane** |
| `Space` | Preview |
| `E` | Edit in my editor and upload on save |
| `I` | Info: size, dates, permissions, type, headers |
| `F2` | Rename; with several selected, batch rename |
| `Shift+N` | New folder |
| `Delete` | Delete, after asking |
| `C` / `Shift+C` | Copy link / copy path |
| `S` | Sync the two folders |
| `P` | Show or hide transfers |
| `/` | Filter this folder |
| `.` | Show or hide hidden files |
| `Ctrl+L` | Type a path |
| `Ctrl+P`, or `G` `G` | Go to any place or server by typing part of its name |
| `Alt+Left` `Alt+Right` | Back and forward |
| `N` | New server |
| `R` | Reload the folder |
| `Z` | Undo the last rename or local trash, for a few seconds |
| `1` `2` `3` | One pane, two panes, two panes with the sidebar |
| `D` `O` `?` `Q` | Light/dark, menu, shortcuts, quit |

## 6. Architecture

- **`FileSystem`**: one abstract interface with implementations for local, SFTP, FTP and S3. R2 is the S3 implementation with its own preset, form and rules, not a copy of it.
- **Capabilities, not protocol checks.** Each file system reports what it can do: atomic rename, permissions, symlinks, set modified time, resume upload, server-side copy, public link, presigned link. The UI hides or explains actions from these. No `if (protocol == S3)` in QML or in the transfer engine.
- **Threading.** The GUI thread never does network or disk-heavy work. Connections live on worker threads, and **a libssh session or curl easy handle is only ever touched by one thread**. Results return as queued signals. Every request carries an id, so a late answer from a folder I already left is dropped.
- **Connections.** One for browsing and separate ones for transfers, so browsing stays quick during a large upload. The number per server is a setting (default 3 for SFTP and FTP), since servers limit them. If the server refuses more, fall back to fewer without failing.
- **Listings.** Show the last known listing at once, then refresh it in place without losing the selection or scroll position. Models must handle 50,000 entries.
- **Second launch.** One process and one window. Launching again raises it. `airlift-transfer sftp://user@host/path` opens that location. Register the `sftp`, `ftp` and `ftps` URL schemes, but do not make Airlift the default handler.
- **Errors** are one typed value (kind, plain message, raw detail, whether a retry can help), not strings.

## 7. Transfers

This is the part that has to be right.

- **Safe writes.** Download to a hidden partial file beside the destination, then rename over it. Upload over SFTP and FTP the same way where the server allows it. If it does not (upload-only folders, for instance), write directly and say so in the transfer's details.
- **Resume.** The journal keeps every unfinished transfer across a quit, crash, sleep or lost network. Resume only when the source's size and modified time are unchanged. Otherwise start over.
- **Verify.** Compare the byte count always, and a checksum where the protocol gives one. A mismatch is a failure.
- **Retry** network errors, timeouts, 429 and 5xx with exponential backoff and jitter. Do not retry a refused login, a full disk or denied permission.
- **Conflicts.** Ask once, showing both files' size and date: Replace, Skip, Keep both, Newer only, with **Apply to all**. Never overwrite silently.
- **Queue.** Pause, resume, cancel, retry, reorder. One failure does not stop the rest, and failures stay listed until dismissed.
- **Folders.** Start transferring while the scan continues, and show the total as still counting until it is known.
- **Speed.** Smooth it over a few seconds. No jumping estimates.
- **Between two servers.** Stream through this machine in bounded memory. Use a server-side copy when both ends are the same S3 account and region.
- **Quitting** with transfers running asks first, and says that they will resume next time.
- **Finished in the background:** one desktop notification for the batch, not one per file.

## 8. Protocols

### SFTP

- Authenticate through the SSH agent, a key file (with passphrase), a password, and keyboard-interactive for two-factor. Honour `~/.ssh/config`: aliases, `User`, `Port`, `IdentityFile`, `IdentityAgent`, `ProxyJump`. Test which of these libssh supports and document any it does not.
- Offer hosts from `~/.ssh/config` when adding a server.
- **Host keys.** Unknown: show the SHA-256 fingerprint and ask. **Changed, or a different key type than the one known: stop, explain, and offer no "connect anyway" button.**
- Keep several `sftp_aio` reads and writes in flight, sized from `sftp_limits()`. Handle short reads and always collect every outstanding request, since libssh leaks those never waited on.
- Preserve modified time and, optionally, permissions.

### FTP and FTPS

- Default to **explicit TLS, required**. Offer implicit TLS. Plain FTP is allowed only if I choose it, and the pane's footer then says "Not encrypted".
- Never fall back from TLS to plain text on your own.
- An untrusted certificate shows its details and asks. Accepting pins that certificate for that server.
- List with `MLSD`, and fall back to parsing Unix and Windows `LIST` output. Binary mode only. Passive by default.
- Reject any name containing CR, LF or NUL before it reaches an FTP command.

### S3

- Fields: access key, secret key, optional session token, region, optional endpoint, optional bucket, and path-style addressing (needed by many compatible servers).
- Without a bucket, list the buckets as the top level. If the key may not list buckets, ask for the bucket name in place.
- Follow a wrong-region answer to the bucket's real region and remember it.
- List with `ListObjectsV2`, delimiter `/`, `encoding-type=url`, and pagination to the end.
- **Folders are prefixes.** Hide zero-byte folder markers. Handle keys with `//`, a leading `/`, and names that exist both as an object and as a prefix.
- **Rename is copy then delete.** Run it as a transfer with progress, and delete the original only after the copy is confirmed. Before a folder rename, say how many objects it will touch.
- Use multipart above 64 MiB. Part size is the larger of 16 MiB and the size needed to stay within 10,000 parts, rounded up to a whole MiB. **Every part but the last must be the same size** (R2 requires it). Upload parts in parallel.
- Journal the upload id and finished parts so uploads resume. Abort the multipart upload on cancel, and offer to clean up abandoned ones that Airlift started.
- `CopyObject` and `CompleteMultipartUpload` can return 200 with an error in the body. Read the body before calling it done.
- An ETag is not an MD5 for multipart uploads. Do not use it as one.
- Set `Content-Type` from the file. Store the modified time as `x-amz-meta-mtime`, in the format rclone uses.

### Cloudflare R2

A first-class choice in the new-server form, not "S3 with a custom endpoint".

- Fields: account ID, access key ID, secret access key, jurisdiction (Default, EU, US, FedRAMP), optional bucket, optional public address.
- Build the endpoint: `https://<account>.r2.cloudflarestorage.com`, or `https://<account>.<eu|us|fedramp>.r2.cloudflarestorage.com`. The region is `auto`. If I paste the whole endpoint into the account field, take it apart.
- **Object-level R2 tokens cannot list buckets.** This is the usual setup, so a refused `ListBuckets` is not a failed login. Ask: "This token can't list buckets. Which bucket should Airlift open?"
- On a signature mismatch, suggest that the raw API token was pasted in place of the secret access key.
- R2 has no ACLs or object tagging. Hide them.
- R2 limits writes to the same key to one per second and answers 429. Space out repeated saves of one file.
- **Copy link** uses the public address if there is one, or a presigned link otherwise.

### Copy link everywhere

`C` copies the most useful address: a public URL if the server has a web address set, a presigned one for S3 and R2 (ask how long it lasts: 1 hour, 1 day, 7 days), or the `sftp://` address. Never put a password in a link.

## 9. Security

- Secrets go to the Secret Service only. If none is running, keep them in memory for this session and say so once. **Never write a secret to a file, log, journal, command line, crash report or error message.**
- Config folders are 0700 and files 0600, written atomically.
- Treat every remote name as hostile. When downloading, reject `..`, `/`, NUL and absolute paths, and never write through a symlink out of the chosen folder. Do not follow symlink loops.
- Show remote names as plain text (`Text.PlainText`) and make control and bidirectional override characters visible.
- Redact authorization headers, signatures, session tokens and presigned query strings from logs, and test that they are.
- Local delete goes to the trash. Remote delete is permanent, and the dialog says so with the count.

## 10. Phases

Each gate includes: `bin/test` passes, no compiler warnings, screenshots reviewed (section 11), and `AGENTS.md` updated.

**1. Shell.** The project, theme, fonts, icon, sidebar, two panes on the **local disk**, keyboard, palette, menus, shortcut sheet, narrow layouts.
*Gate:* it already feels finished as a local two-pane browser. A 50,000-file folder scrolls smoothly. Beside Paper it looks like a sibling.

**2. SFTP and servers.** The new-server form, server library, secrets, host keys, all sign-in methods, browsing, rename, delete, new folder, permissions.
*Gate:* works against a real `sshd` started by the tests, including a changed host key and a dropped connection.

**3. Transfer engine.** Everything in section 7 for local and SFTP, with the signature moment.
*Gate:* kill the process mid-transfer, start it again, and the file completes with a matching SHA-256. Cancelling leaves the old file untouched. SFTP throughput is at least 80% of OpenSSH's `sftp` on the same link, or you explain why not.

**4. S3 and R2.**
*Gate:* signer passes AWS's published examples. Multipart, resume, a bucket-scoped R2 token, odd keys and errors inside a 200 are all covered by tests.

**5. FTP and FTPS.**
*Gate:* the parser is tested on real listings from several servers. A server that refuses TLS never receives the password.

**6. Everyday tools.**
- *Edit on save* (`E`): download to a private folder, open in the desktop's editor, watch for saves including atomic replaces, upload after a short pause. If the remote file changed meanwhile, ask before overwriting.
- *Preview* (`Space`): images, text and code, using a bounded part of large files.
- *Batch rename*: find and replace, prefix, suffix, numbering, case, with a live before-and-after list and collisions blocked.
- *Drop files in* from other apps, and drag local files out.

**7. Sync** (`S`).
- Choose a direction, see **every change listed first** (new, changed, deleted), untick any of them, then start.
- Compare by size and modified time, or by checksum where available. Allow for coarse server clocks.
- Deleting extras is off by default and confirmed with a count.
- **If any part of either listing failed, delete nothing.**
- Ignore rules with sensible defaults (`.git/`, `node_modules/`, `.DS_Store`).

*Gate:* a test proves a failed or partial listing can never cause a deletion.

**8. Release.** Polish pass, README in Paper's shape, `PKGBUILD`, AUR package, signed pacman repository, and the release and test workflows, all following Paper's. Leave signing keys, tags, publishing and the website to me.

## 11. Testing and looking

- Follow Paper's approach: Qt Test, in-process fakes, the real `Main.qml` loaded offscreen, no network in `bin/test`.
- **S3 and R2:** a fake server that checks every signature independently and can inject 429, 500, slow answers, dropped connections and errors inside a 200.
- **SFTP:** a real `sshd` on a loopback port with throwaway keys and its own `known_hosts`. Never touch my `~/.ssh`.
- **FTP:** a scripted fake that speaks TLS and can misbehave.
- **Live tests**, separate and off by default, read credentials from the environment, work only under a unique test prefix, and clean up after themselves.
- Run the transfer and parser tests under AddressSanitizer and ThreadSanitizer.
- **Look at your work.** Keep Paper's `OMARCHY_LOOK_*` screenshot support in `main.cpp`. For each phase capture: 1280 × 800, a 640 × 460 tile, a wide tile, light and dark, two contrasting Omarchy themes, a large text size, long and non-Latin names, an empty folder, an error, and a transfer in progress. Open the images and criticise them against section 4 before you report. Fix alignment, truncation and contrast problems you see.

## 12. Before you call a phase finished

- Can I do all of it without the pointer?
- Is there any pixel here Paper would have left out?
- What happens if the network drops at the worst moment? Did you try it?
- Does every failure say what happened and what to do next?
- Is there a secret anywhere it should not be?

Then report: what works, what you verified and how, what you could not verify, and screenshots.

**Start now with section 0, steps 1 to 3. Then build phase 1 and stop.**
