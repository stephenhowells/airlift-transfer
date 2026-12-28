# Airlift

A calm, keyboard-first file transfer app for Omarchy (Arch, Hyprland, Wayland), in C++17, Qt 6 / QML and CMake. Visible name **Airlift**; binary, package, Wayland app id, `.desktop` file, icon and config folder **`airlift-transfer`** (the AUR's `airlift-bin` owns `airlift`).

`design/brief.md` is the source of truth. `design/plan.md` holds the architecture, the threading rules, the transfer design, and every decision the brief left open. Read both before changing behaviour. Airlift is a sibling of Paper (`https://github.com/stephenhowells/paper`): where the brief is silent, do what Paper does; where Paper is silent, choose the quieter option and note it in `design/plan.md`.

## Commands

```bash
bin/build                 # configure and build into build/ (Release)
bin/test                  # build, then run the Qt tests offscreen (ctest); bin/test -V for every test function
build/airlift_tests windowFitsANarrowTile   # one test function
build/airlift_sftp_tests readsTheSshConfig  # one SFTP test, against a real sshd
build/airlift_s3_tests showsEveryKeyAsAName  # one S3 test, against tests/fakes3.py
build/airlift_ftp_tests neverSendsThePasswordWithoutTls  # one FTP test, against tests/fakeftp.py
python3 tests/fakes3.py --self-test           # the fake's own check against AWS's signature examples
python3 -I tests/fakeftp.py --self-test       # the FTP fake's own check, with Python's ftplib
bin/look                  # the phase screenshots into design/screenshots/ (see Looking)
cmake --install build --prefix ~/.local    # into the launcher, before it is packaged
cd packaging && makepkg -si                # the package, from the last commit
bin/update                                 # pull, build the package and install it
build/airlift_live_tests                   # against real servers; see the file's header for its variables
```

Debian's Qt 6.8 builds it as well as Arch's; CI and packages use Arch. To run CI's steps before pushing, run `.github/workflows/test.yml`'s steps in an `archlinux:latest` container as an ordinary user: Arch moves libssh, OpenSSL and Qt ahead of Debian, and has broken the build or the tests where Debian didn't.

## Layout

- `src/*.cpp, src/*.h` (except `main.cpp`) form the static library `airlift_core`, shared by the app and the tests; a new file there needs no CMake line.
- `src/*.qml` and the fonts are compiled in through `src/resources.qrc`; **a new QML file needs a line there**.
- `src/i18n/en.json` lists every string passed to `qsTr`/`tr`.
- `tests/airlift_tests.cpp` covers the app and the window; `tests/fakefilesystem.h` is the in-process fake file system.
- `tests/sftp_tests.cpp` covers `SftpFileSystem` against a real sshd (`tests/sshd.h`, needs `/usr/sbin/sshd`) and, for passwords and two-step codes, an in-process libssh server (`tests/fakesshserver.h`).
- Transfers: `transfer.cpp` sends one file (`runTransfer`), scans a folder (`runScan`) and owns the `TransferSlot` threads; `transferengine.cpp` is the queue the strip and panel show; `journal.cpp` keeps unfinished transfers in SQLite. Each `FileSystem` owns its safe writes through `openWrite`/`openRead` streams.
- S3 and R2: `sigv4.cpp` signs (tested on AWS's published examples), `httpclient.cpp` wraps a curl multi handle, `s3filesystem.cpp` is the file system, its streams and its key-to-name mapping. `tests/s3_tests.cpp` runs it against `tests/fakes3.py` (started by `FakeS3` in `tests/fakes3.h`), a fake S3/R2 that checks every signature itself and injects faults through `/__fake/faults`.
- FTP and FTPS: `ftplisting.cpp` reads MLSD and Unix/DOS LIST lines (tested on real vsftpd, ProFTPD and Pure-FTPd captures in `tests/listings/`, whose README has the script that made them), `ftpfilesystem.cpp` is the file system and its streams, one curl easy handle per request on one multi handle. `tests/ftp_tests.cpp` runs it against `tests/fakeftp.py` (started by `FakeFtp` in `tests/fakeftp.h`), a scripted FTP/FTPS server that logs every command with whether it arrived encrypted and misbehaves through `/__fake/faults`.
- Everyday tools: `batchrename.cpp` works out a batch rename's names and the order of its steps, `preview.cpp` reads what Space shows (and serves the picture as `image://preview/…`), `editsessions.cpp` keeps each file opened with E, downloads a large one (10 MB and up) and sends every save back through `TransferEngine::send` (unjournaled, ahead of queued copies, no batch message, not in `active`, a callback once the job leaves the list).
- Sync: `sync.cpp` walks a tree (`walkTree`), compares two (`compareTrees`) and readies the destination (`prepareDestination`: folders made, extras deleted only when both walks were whole); `syncsession.cpp` is the model `SyncDialog.qml` shows, walking each side on its pane's connection and handing the files to `TransferEngine::addCopies`. Every suite has an `aSyncTo…LeavesNothingToDo` test built on `tests/synchelpers.h` (`syncRound`).
- Release (as Paper's): `.github/workflows/test.yml` runs `bin/test` on Arch today and on the Arch Linux Archive's snapshot from the last release; `release.yml` builds, signs and publishes a tag through `packaging/release.sh`. `packaging/PKGBUILD` builds the checkout's last commit (for `bin/update`), `packaging/aur/PKGBUILD` a tagged release. `bin/signing-key` makes the release key once; keys, tags and publishing are Stephen's. `share/airlift-transfer.1` is the manual, written from the shortcut sheet.
- `tests/live_tests.cpp` (`airlift_live_tests`, not run by ctest) runs one sync, rename and download round trip against each real server named in the environment, inside an `airlift-live-…` folder it deletes afterwards.
- `tests/delay_proxy.py` adds a round trip for the throughput benchmark (`AIRLIFT_BENCH=1 AIRLIFT_BENCH_DELAY_MS=20 build/airlift_sftp_tests sendsAsFastAsOpenSsh`).

## Conventions

**Look (from Paper).**
- All type and spacing scale from `ui = Math.round(theme.textSize * 1.17)`. No fixed font sizes, and spacing in multiples of `ui` (the 10 and 14 px row insets are Paper's, kept on purpose).
- Every colour comes from `theme`. No hex values in QML. Quiet text goes through `theme.quiet(strength, surface)`, an accent used as text through `theme.legible(color, surface)`, so text keeps 4.5:1 and controls 3:1 on every theme. Pass the surface the text sits on (a selected row, the sidebar tint).
- One corner everywhere: `theme.corner`.
- A fade starts from a clear copy of the same colour (`Qt.rgba(c.r, c.g, c.b, 0)`), never `"transparent"`, which is clear black.
- Motion 70 to 180 ms, `Easing.OutCubic`.
- The accent means keyboard focus and work in progress, nothing else. Red is for errors only. Icons are `LineIcon`s in quiet colours, never coloured by file type.
- Names from a file system are shown with `textFormat: Text.PlainText` and through `displayName` (control and bidi characters made visible). Long names elide in the middle.
- Labels set `horizontalAlignment: Text.AlignLeft` so mirroring puts them right in a right-to-left language; containers opt in with `LayoutMirroring`. Popups are not Items and must opt in themselves.

**Words.** Short, plain, sentence case. Name the thing and the remedy ("You can't open Private. Check its permissions, or choose another folder."). Raw system text goes in `FsError::detail`, behind Show details. Every visible string goes through `qsTr` or `tr` and is listed in `en.json`; counted strings use `%Ln` and get `one` and `other` forms. The tests fail on any mismatch.

**Keys.** Every action has a key and works with the pointer. Single-key shortcuts check `!win.typing`, which is true while a field has the keyboard or a dialog, menu or picker is open; add any new popup to `typing` in `Main.qml`. The shortcut sheet (`HelpOverlay.qml`) lists only keys that work now.

**Code.**
- Comments say why, in plain sentences, as Paper's do. No commented-out code.
- C++ is exposed to QML as context properties (`theme`, `translator`, `backend`), with `Q_PROPERTY`s and `Q_INVOKABLE`s; models are `QAbstractListModel`s with named roles.
- Private files go through `QSaveFile` after the file is created 0600 in a 0700 folder (`writePrivate` in `backend.cpp`).
- No compiler warnings (`-Wall -Wextra`) and no QML warnings: the window tests fail on any warning the engine reports.

**Threading** (the full rules are in `design/plan.md`, section 2).
- The GUI thread never touches the disk or network for listings, file operations or anything that can block. File systems run only on their `Connection`'s worker thread.
- `FileSystem` methods are blocking and take a `CancelToken`; check it between chunks.
- Every request has an id; an answer whose id is no longer current is dropped. Every request has a cancel token; navigating away cancels it.
- Sorting and diffing a listing run on the thread pool, never on the GUI thread.

**Tests** follow Paper: Qt Test, in-process fakes, the real `Main.qml` loaded offscreen through the `Window` helper, temp directories for the theme, language, config, state and trash, and no network beyond loopback. Never touch the real home folder, trash, keyring or `~/.ssh`: tests set `XDG_DATA_HOME`, `XDG_CONFIG_HOME` and `XDG_STATE_HOME` to temp folders, and the `Window` helper gives `Backend` a temp `sshDir`, no agent, and a `MemorySecretStore`.

**Plain text.** FTP requires TLS unless the person chose None for that server, and curl must never fall back on its own (`CURLUSESSL_ALL`). `neverSendsThePasswordWithoutTls` reads the fake's log to prove no USER or PASS reached a server that refused TLS; keep it, and keep it failing when `CURLUSESSL_TRY` is put in. A name with CR, LF or NUL never reaches an FTP command (`FtpFileSystem::sendable`, and the listing parsers drop such names: `aNameThatWouldSplitACommandIsLeftOut`). A remote name that would reach outside the folder (`/`, `.`, `..`, NUL) is left out of a folder transfer, and a destination that is a link is refused (`aHostileServerCantWriteOutsideTheFolder`).

**Secrets.** Passwords, passphrases, S3 secret keys and session tokens go only to the `SecretStore` (the Secret Service, or memory when none runs). They never reach settings, `FsError` text, logs or a copied address; libssh logging stays off. A typed password reaches the keyring only after the server accepts it: the form's is held in `QueuedSecretStore::hold` until a sign-in calls `SecretStore::accepted`, and a saved one the server refuses is removed. S3 secret keys and session tokens from the form go to the keyring at once, since S3 has no prompt to fall back on. A server whose host or user changes forgets its password. `aTypedPasswordIsNeverRepeated`, `aServerPasswordGoesOnlyToTheKeyring`, `aFormPasswordIsKeptOnlyOnceTheServerTakesIt`, `aBucketIsKeptAcrossARestart` and `secretsNeverShowInErrorsOrLogs` check this. A server's own words go only into `FsError::detail`, which drops control characters and direction overrides and stops at 2,000 characters. Check current docs before relying on any S3, R2 or libcurl behaviour, never memory. Name test functions as sentences of behaviour (`aLateListingIsDropped`).

## Looking

Keep `main.cpp`'s `OMARCHY_LOOK_SCREENSHOT`, `OMARCHY_LOOK_SIZE`, `OMARCHY_LOOK_KEYS` and `OMARCHY_LOOK_DELAY_MS` support. `bin/look` starts a throwaway sshd on a loopback port for the server shots, builds a fixture home (folders with long, non-Latin and hostile names, an empty folder, an unreadable folder, two Omarchy themes, a large text size) and captures each phase's screenshots into `design/screenshots/`. The bucket shots run `tests/fakes3.py` too, the FTP shots two `tests/fakeftp.py` (one with TLS, one without), and hand the app their secrets through `OMARCHY_LOOK_SECRETS` (a JSON file of keyring accounts, read only in look mode). The transfer shots send sparse files of several gigabytes, which read at once but are written in full, so the copy is still moving when the window is saved. Open every image and criticise it against the brief's section 4 before reporting; fix alignment, truncation and contrast.

## Pitfalls

- `Theme` keeps Paper's lookups: the Omarchy theme in `~/.local/state/omarchy/current/theme/colors.toml`, the text size in `~/.config/omarchy/shell.toml`, rounding from `hyprctl`. Without Omarchy it uses its own dark palette and square corners (6 px).
- `ListView` delegates are not QObject children of the window, so `findChild` cannot see them; the tests' `item()` walks the item tree instead. Popups are found with `findChild`.
- `QKeySequence("Shift+J")` is what a `Shortcut` matches; QTest must send `Qt::Key_J` with `Qt::ShiftModifier`.
- `QFile::moveToTrash` writes to `$XDG_DATA_HOME/Trash` (or a `.Trash-<uid>` folder at the top of another mount); undoing a trash removes the `.trashinfo` file as well as moving the file back.
- `QCollator` is reentrant but not thread-safe; each worker makes its own.
- A selected row's surface is `theme.selection`, not `theme.colors.selection`: some themes (Tokyo Night) select in their accent, and `theme.selection` thins it until the text on it keeps 4.5:1. Borders and separators may use `theme.colors.selection`.
- A hidden `Field` keeps QML focus and swallows keys; give it `focus = false` when it hides. Dialogs take focus in `onAboutToShow`, not `onOpened`.
- The C locale's `QCollator` sorts capitals first; the sort in `filelistmodel.cpp` falls back to English.
- Show "This folder is empty." only once `Pane.settled` is true, or it flashes before the first chunk arrives.
- `QFile::moveToTrash` has no `QString *` overload in Qt 6; read the new path from `fileName()` after the move.
- C++17 has no defaulted `operator==`; write it out. `Q_DECLARE_TR_FUNCTIONS` leaves the members after it private.
- The strings check reads literals only: `tr(variable)` fails it, so translate where the literal is.
- Window tests must wait for a dialog's fade-out before sending the next keys, or the keys reach the closing dialog.
- A row's name is prefixed with a direction mark (U+200E, or U+200F when mirrored) so it lays out in the window's direction: without it an Arabic name in an English window shows its extension first.
- `bin/look` keeps `XDG_RUNTIME_DIR` outside the fixture home, or the home listing shows a `runtime` folder.
- With no `SSH_OPTIONS_SSH_DIR`, libssh finds `~/.ssh` through the password database, not `$HOME`. A fixture home therefore needs an explicit `sshDir`; `main.cpp` sets one when `OMARCHY_LOOK_SCREENSHOT` is set.
- libssh gives a ProxyJump host port 22 and the local user, whatever the config says; `jumpBeforeConnection` in `sftpfilesystem.cpp` applies the jump host's own `Port` and `User`. The jump runs on a detached libssh thread, so its context outlives a failed attempt on purpose.
- libssh runs `Match exec` while parsing a config, so only connecting parses it; the new-server form's host list reads `Host` and `Include` lines itself (`sshConfigHosts`).
- An sshd session is the listener's grandchild (a privileged process and its child); `Sshd::killSessions` walks `/proc` to drop a connection.
- `tests/sftp_tests.cpp` defines `WITH_SERVER` and `SSH_SUPPRESS_DEPRECATED` before including libssh, for the fake server's message API.
- A worker waiting on the `Prompter` polls its cancel token every 100 ms; a withdrawn question drops any answer that arrived, which may hold a password.
- An unprivileged sshd can't check passwords or keyboard-interactive (no PAM, no shadow), so those sign-ins are tested against `FakeSshServer`.
- libssh needs `SSH_OPTIONS_NODELAY`: without it SFTP downloads run at about a tenth of OpenSSH's speed (Nagle holding back the small read requests).
- A model role named `state` clashes with every QML Item's `state`; the transfer list calls it `phase`. Likewise never name a QML function `left`, `right` or another Item property: it shadows it, with a "Final member" warning.
- A transfer is only resumed from the journaled checkpoint (every 2 s or 64 MiB), so a test that stops one partway needs a file of more than 64 MiB, or the copy finishes before the first checkpoint. Window tests send a file of a gigabyte or more so it outlasts the key presses.
- `QCoreApplication::quit()` closes the window first, and the window asks before closing while files move; look mode exits with `exit(0)`, and `backend.quit()` runs only after `win.quitting` is set.
- Each counted English string needs its real `one` form in `en.json` ("%Ln transfer paused."); a mechanical singular gets "transfers" wrong. The window tests read the strip's text with one item to catch it.
- The kill-and-restart test runs this test binary again as a child (`AIRLIFT_SEND_UNTIL_KILLED`), so `main()` checks for it before running the tests.
- `pkill -f` matches its own shell's command line and kills it; stop a stray test by the pid from `ps -C airlift_tests`.
- libssh's channel window is a fixed 2 MiB, reopened in 1 MiB steps, so more requests in flight can't speed up one channel; `SftpReadStream` reads a large file over two channels (`sideChannel()`). Measure with `AIRLIFT_BENCH_DELAY_MS=20`: plain loopback is CPU-bound and hides window problems.
- `tests/fakes3.py`'s signature checker is written from AWS's pages, never from `sigv4.cpp`; keep it that way, or a mistake in one is mirrored in the other. A key that may not list buckets needs `"listBuckets": false` in its config. A `slow` fault's request is logged when its delay ends, so a cut-off request can show up after `reset-log`; compare the entries' `time` instead.
- curl's multi interface moves data only while it is driven (`waitAny`). `S3WriteStream` drives it on every `write` and collects finished parts without waiting in `flush`, so a checkpoint every 2 s doesn't drain the parts in flight. Its checkpoint counts full parts only: a short last part is sent again on resume.
- An S3 multipart upload gets its id when the first part goes out, so `runTransfer` reads `partial()` again at each checkpoint.
- Storage servers have no `host`; anything that filters servers (`ServerLibrary::load`) must keep them.
- `QList<QPair<…>>::append({a, b})` with two string literals is ambiguous; use `qMakePair(QByteArray(…), QByteArray(…))`. `FileEntry{…}` aggregate initialisers warn under `-Wextra`; build one with `entryOf` in `s3filesystem.cpp`.
- A secret saved by the form reaches the keyring on the secrets thread; `QueuedSecretStore` answers lookups from what is still on its way, or a connection opened at once asks again.
- A `Dialog` answered while its open transition runs stays open; `SignInDialog` closes itself in `onOpened` when no question is left.
- curl closes a connection after any QUOTE command fails, so the next request signs in again. `FtpFileSystem::quote` sends every command with curl's `*` prefix (failure allowed) and judges the replies itself; a refusal such as the MLST that finds a name free then costs nothing.
- FTP replies are matched to commands through curl's debug callback (`CURLOPT_VERBOSE` plus `CURLOPT_DEBUGFUNCTION`), which shows each command sent and each line received. The header callback can't say which command a line answers.
- Airlift uses PASV, not EPSV: when a command fails while an EPSV data connection is still opening, curl falls back to PASV after the request has ended, and the 227 is then read as the next request's reply. A server that closes its passive port on a refused command makes the same race reset the data connection's TLS handshake before the refusal is read; real vsftpd keeps the port open, and so does the fake.
- curl reports a 421 greeting (too many connections) as `CURLE_OPERATION_TIMEDOUT`; `FtpFileSystem::failure` reads the reply code first.
- A certificate is read with verification off and a pin that can't match (`NoKey`), which curl checks right after the handshake: the probe gets `CURLE_SSL_PINNEDPUBKEYNOTMATCH` with `CURLINFO_CERTINFO` filled in, and has sent nothing over TLS. With verification on, the same probe tells a trusted certificate (pin mismatch) from an untrusted one (`CURLE_PEER_FAILED_VERIFICATION`).
- An FTP upload has no acknowledgement until it ends, so `FtpWriteStream::flush` reports what the previous flush had sent (two seconds or 64 MiB earlier). Carrying on sends `REST n` (as `CURLOPT_PREQUOTE`, right before STOR) and writes from the checkpoint over what followed it; `CURLOPT_RESUME_FROM` would seek curl's own input instead.
- An upload-only FTP folder refuses listing, RNFR and DELE, so a partial could be neither renamed nor removed. `stat` learns such a folder from its SIZE fallback, and `openWrite` then writes there directly.
- `FileSystem::interrupt` may arrive while nothing runs (a cancelled request still waiting on the Prompter). `FtpFileSystem` counts interrupts and a `drive` reacts only to one that comes while it runs.
- `SignInDialog` reopens in `onClosed` when a question is waiting: FTP asks for the password milliseconds after a certificate is trusted, while the dialog is still fading out, and `open()` then doesn't take.
- A form row whose text can be long (a fingerprint, a warning) needs `Layout.preferredWidth: 1` with `fillWidth`, or its implicit width widens the whole dialog.
- `QFile::setFileTime` needs an open file; on a closed one it fails quietly.
- An S3 ETag is compared as an MD5 on every S3 service (`S3FileSystem::md5Of`), except SSE-KMS, SSE-C, multipart (`-n`) and directory-bucket objects, whose ETags aren't MD5s. A service with its own ETags (MinIO with `--no-compat`) fails downloads of files uploaded without `Content-MD5`; that is a known, accepted cost. Airlift's single PUT sends `Content-MD5` so its own uploads keep an MD5 ETag there; `tests/fakes3.py` acts like that MinIO with `"noCompat": true`. `tests/fakes3.py` seeds an SSE-KMS object with `"encryption": "aws:kms"` and flips a bit in a GET with the `corrupt` fault.
- A finished transfer leaves the list at once, so its `TransferOutcome::notes` are never shown on its row: `TransferEngine` says each distinct note once in the batch's message. A note for a finished file belongs there, not in the row's `note` role (which only scans and unfinished transfers fill).
- `bin/look` feeds the fakes' stdin from a FIFO only it holds open, so they stop when it does; a `<(sleep …)` keep-alive outlived every run and held a piped stdout open.
- `main()` and every test binary's `main()` start with `ProcessSetup` (SIGPIPE ignored, `ssh_init`, `curl_global_init`) before any thread; nothing else initialises those libraries.
- A `Connection`'s worker holds no pointer to it: results go back through a `QPointer`, the worker is deleted when its thread finishes, and `~Connection` waits at most 3 s, leaving a stuck thread to finish on its own.
- A dialog whose next question can arrive during its fade-out reopens in `onClosed` (`SignInDialog`, `ConflictDialog`); `open()` during the exit transition doesn't take.
- libcurl turns a lone CR in an ASCII (TYPE A) listing into a line break, so a CR in an FTP name splits the line before the parser sees it.
- `TransferEngine` cancels a folder's files and removes them in one pass, and finds files already queued after a restart through each scan's `foundBefore`; anything that walks every job per file makes a 50,000-file folder freeze the window (`aBigFolderIsQueuedQuickly`).
- A folder is done once every remaining file in it has failed; the failed files stay on the list by themselves.
- A cancelled transfer's partial (or S3 upload) is removed through `m_discards`, which waits for a free slot like any transfer.
- An S3 rename deletes each original with `If-Match` (or an `<ETag>` in DeleteObjects) set to the ETag copied, so one changed meanwhile stays. A service that answers 501 gets the plain DELETE.
- A file system that keeps more than one HTTP client (`S3WriteStream`'s own) registers it with the file system, so `interrupt()` reaches it.
- A journal write that fails emits `Journal::failed` once, and the window says transfers won't carry on after a restart.
- A leak check of the dropped-connection tests needs the ASan build (`/tmp/build-asan`, `ASAN_OPTIONS=detect_leaks=1`); the normal suite runs the same scenario without seeing leaks.
- `QFileSystemWatcher` keeps listing a file after a save renamed a new one over it, though its watch was on the file replaced; `EditSessions::touched` removes and adds the path every time, or the next save written in place goes unseen.
- The offscreen platform's drag is a stub: `QDrag::exec` returns at once and no drop follows. Window tests send `QDragEnterEvent`, `QDragMoveEvent` and `QDropEvent` to the window instead; a real drag to or from another app needs a compositor and isn't tested.
- The `preview` image provider is added in `main.cpp` and in the tests' `Window` (`Backend::takePreviewImages`); a new engine without it shows no pictures.
- A `QStringDecoder` decodes only when its result is converted to a `QString`; `hasError()` before that says nothing.
- A picture centred with a fractional size puts `RoundedCorners` a pixel off its edge; `PreviewDialog` sizes and places it in whole pixels.
- `Backend::Folders` has a `cache` folder (edit copies); a test that builds a `Backend` passes one in its temp folder.
- `TransferEngine::active()` leaves out paused jobs, which the journal brings back; a paused edit save isn't journaled, so the quit question also checks `backend.edits.sending`.
- A read-only SFTP folder isn't a refusal: SFTP then writes the file directly. A test that wants a refused upload makes the file read-only too.
- A pause can land between a chunk's read and its write; S3's `write` then drains the parts in flight with a stopped token, fails, and so does the last `flush`. `runTransfer` keeps the writer's `partial()` even then: an S3 upload gets its id with its first part, and a pause before the first checkpoint (64 MiB) would otherwise leave the upload on the server with nothing to carry it on or abort it (`aPauseBeforeTheFirstCheckpointKeepsTheUpload`).
- `Sshd::stop` holds the listener still (SIGSTOP) before killing its sessions, or a session forked meanwhile outlives it. A test that takes a server down stops sshd before anything reconnects: `disconnectServer` makes the pane reconnect at once.
- A window test presses a key that acts on the current row only once that row is current again (`nameAt(currentIndex())`): after a move the listing, even a cached one, arrives through the thread pool.
- A test that sets a file's time writes and flushes it first (`writeAt` in `tests/synchelpers.h`): a write still buffered when `setFileTime` runs moves the time to now.
- A new model's first row is made current with `Qt.callLater` after `modelReset`, since the list's `count` lags the reset. A real key press queues behind that call; a window test calls `QCoreApplication::processEvents()` before pressing one.
- An FTP `MDTM` and a `LIST` line can give the same file different times (a `LIST` line has no seconds). Checks just before writing compare the ETag or the exact modified time read the same way, and only `compareTrees` allows slack.
- libssh 0.12 looks for the default keys (`id_ed25519`, …) in the home folder's `.ssh` whatever `SSH_OPTIONS_SSH_DIR` says, where 0.11 looked in that folder; `SftpFileSystem` adds the folder's own keys by name. Identities are format strings, so a `%` in the path is doubled.
- OpenSSL 4 returns `const X509_NAME *` where 3 didn't; code that reads a certificate must take the const one.
- makepkg rewrites `__FILE__` to /usr/src/debug, so a `QFINDTESTDATA` path relative to the test's own file isn't found in a package build. Give it paths from the project root, such as `tests/fakes3.py`, which Qt's `QT_TESTCASE_SOURCEDIR` resolves.
- The release workflow builds the tag from its own checkout (`packaging/release.sh` points the PKGBUILD's source at a local clone), because makepkg can't sign in to clone a private repository. A tag must contain the fix it releases; moving a tag means rerunning the release.
- A menu row's `hint` is its key, shown faint at the trailing end; a row with a check (`toggle`) shows no hint. Every new menu item with a key gets one.
- `QGuiApplication` needs a display before `--help` can be read, so a check of the options outside a desktop sets `QT_QPA_PLATFORM=offscreen`.
