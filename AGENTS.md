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
python3 tests/fakes3.py --self-test           # the fake's own check against AWS's signature examples
bin/look                  # the phase screenshots into design/screenshots/ (see Looking)
cmake --install build --prefix ~/.local    # into the launcher, before it is packaged
```

Debian's Qt 6.8 builds it as well as Arch's; CI and packages use Arch.

## Layout

- `src/*.cpp, src/*.h` (except `main.cpp`) form the static library `airlift_core`, shared by the app and the tests; a new file there needs no CMake line.
- `src/*.qml` and the fonts are compiled in through `src/resources.qrc`; **a new QML file needs a line there**.
- `src/i18n/en.json` lists every string passed to `qsTr`/`tr`.
- `tests/airlift_tests.cpp` covers the app and the window; `tests/fakefilesystem.h` is the in-process fake file system.
- `tests/sftp_tests.cpp` covers `SftpFileSystem` against a real sshd (`tests/sshd.h`, needs `/usr/sbin/sshd`) and, for passwords and two-step codes, an in-process libssh server (`tests/fakesshserver.h`).
- Transfers: `transfer.cpp` sends one file (`runTransfer`), scans a folder (`runScan`) and owns the `TransferSlot` threads; `transferengine.cpp` is the queue the strip and panel show; `journal.cpp` keeps unfinished transfers in SQLite. Each `FileSystem` owns its safe writes through `openWrite`/`openRead` streams.
- S3 and R2: `sigv4.cpp` signs (tested on AWS's published examples), `httpclient.cpp` wraps a curl multi handle, `s3filesystem.cpp` is the file system, its streams and its key-to-name mapping. `tests/s3_tests.cpp` runs it against `tests/fakes3.py` (started by `FakeS3` in `tests/fakes3.h`), a fake S3/R2 that checks every signature itself and injects faults through `/__fake/faults`.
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

**Secrets.** Passwords, passphrases, S3 secret keys and session tokens go only to the `SecretStore` (the Secret Service, or memory when none runs), and only after the server accepts them. They never reach settings, `FsError` text, logs or a copied address; libssh logging stays off. `aTypedPasswordIsNeverRepeated`, `aServerPasswordGoesOnlyToTheKeyring`, `aBucketIsKeptAcrossARestart` and `secretsNeverShowInErrorsOrLogs` check this. Check current docs before relying on any S3, R2 or libcurl behaviour, never memory. Name test functions as sentences of behaviour (`aLateListingIsDropped`).

## Looking

Keep `main.cpp`'s `OMARCHY_LOOK_SCREENSHOT`, `OMARCHY_LOOK_SIZE`, `OMARCHY_LOOK_KEYS` and `OMARCHY_LOOK_DELAY_MS` support. `bin/look` starts a throwaway sshd on a loopback port for the server shots, builds a fixture home (folders with long, non-Latin and hostile names, an empty folder, an unreadable folder, two Omarchy themes, a large text size) and captures each phase's screenshots into `design/screenshots/`. The bucket shots run `tests/fakes3.py` too, and hand the app their secrets through `OMARCHY_LOOK_SECRETS` (a JSON file of keyring accounts, read only in look mode). The transfer shots send sparse files of several gigabytes, which read at once but are written in full, so the copy is still moving when the window is saved. Open every image and criticise it against the brief's section 4 before reporting; fix alignment, truncation and contrast.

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
