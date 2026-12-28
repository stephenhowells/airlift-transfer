<p align="center">
  <img src="share/airlift-transfer.svg" width="112" height="112" alt="Airlift's icon: a cream plane climbing on a blue square">
</p>

<h1 align="center">Airlift</h1>

<p align="center">
  <strong>A calm, keyboard-first file transfer app for SFTP, FTP, S3 and R2 on Arch Linux and Wayland, tuned for Omarchy.</strong>
</p>

<p align="center">
  <a href="https://github.com/stephenhowells/airlift-transfer/releases/latest"><img src="https://img.shields.io/github/v/release/stephenhowells/airlift-transfer?style=flat-square&label=release&color=1793d1" alt="Latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-0a84ff?style=flat-square" alt="MIT license"></a>
  <img src="https://img.shields.io/badge/Qt-6-41cd52?style=flat-square" alt="Qt 6">
  <img src="https://img.shields.io/badge/Wayland-native-58e1ff?style=flat-square" alt="Native Wayland">
  <img src="https://img.shields.io/badge/Omarchy-tuned-0a84ff?style=flat-square" alt="Tuned for Omarchy">
</p>

<p align="center">
  <a href="#install">Install</a> ·
  <a href="#adding-a-server">Adding a server</a> ·
  <a href="#keyboard">Keyboard</a> ·
  <a href="#build-from-source">Build from source</a>
</p>

<img src="docs/screenshot.png" alt="Airlift sending three videos from this computer to an SFTP server, half in its dark theme and half in its light one">

<p align="center"><sub>Dark and light, cut on a slant: three videos on their way from this computer to web-01, each row filling as its bytes land.</sub></p>

Airlift is a quiet, keyboard-first file transfer app, a native Qt app for Arch Linux on Wayland. Two panes show a folder on this computer, an SFTP or FTP server, or an Amazon S3 or Cloudflare R2 bucket, and files go from one to the other. Transfers carry on after a dropped connection or a restart, and a half-written file never replaces a good one.

It runs on any Arch desktop, and is tuned for [Omarchy](https://omarchy.org): there it follows the theme, accent, language and text size as they change, and takes Hyprland's corner rounding. Elsewhere it uses its own light and dark palettes, in English. It shares its look and its keys with [Paper](https://github.com/stephenhowells/paper).

## Highlights

<table>
  <tr>
    <td width="50%" valign="top"><strong>The files are the interface.</strong><br>Two panes, a sidebar of places and servers, and almost nothing else. A file on its way appears in its folder at once and fills as its bytes land.</td>
    <td width="50%" valign="top"><strong>Every action has a key.</strong><br><code>J</code> and <code>K</code> to move, <code>Tab</code> for the other pane, <code>T</code> to send, <code>?</code> for the rest. Every menu shows its keys, and everything works with the pointer too.</td>
  </tr>
  <tr>
    <td valign="top"><strong>Nothing is lost quietly.</strong><br>Files are written beside their destination and renamed into place only once every byte is there and checked. A dropped connection, a pause or a restart carries on from the last checkpoint.</td>
    <td valign="top"><strong>Four protocols, honestly.</strong><br>SFTP with your SSH keys, agent and config; FTP with TLS required unless you choose otherwise; S3 and S3-compatible services; and R2 as a first-class choice. Each says what it can't do.</td>
  </tr>
  <tr>
    <td valign="top"><strong>Sync without surprises.</strong><br><code>S</code> lists every change before anything moves, and nothing is deleted unless you ask, confirm the count, and both folders were listed in full.</td>
    <td valign="top"><strong>Edit on the server.</strong><br><code>E</code> opens a server's file in your editor and sends each save back, asking first if someone changed it meanwhile. <code>Space</code> previews pictures and text.</td>
  </tr>
</table>

## Install

Airlift runs on Arch, or anything built on it.

<!-- Fill in the fingerprint from bin/signing-key's output before the first release. -->

**From Airlift's pacman repository** (recommended). Add it once, and `pacman -Syu` keeps Airlift up to date with the rest of your system. Every package and the repository itself are signed with Airlift's release key, whose fingerprint is `FINGERPRINT`.

```bash
curl -sL https://github.com/stephenhowells/airlift-transfer/releases/download/repo/airlift-transfer.asc | sudo pacman-key --add -
sudo pacman-key --lsign-key FINGERPRINT
printf '\n[airlift-transfer]\nServer = https://github.com/stephenhowells/airlift-transfer/releases/download/repo\n' | sudo tee -a /etc/pacman.conf
sudo pacman -Syu airlift-transfer
```

**From a release.** Each [release](https://github.com/stephenhowells/airlift-transfer/releases/latest) has the same signed package, to install by itself. pacman wants a trusted signature for a package given by URL, so without the key above, download it first:

```bash
curl -LO https://github.com/stephenhowells/airlift-transfer/releases/download/v0.1.0/airlift-transfer-0.1.0-1-x86_64.pkg.tar.zst
sudo pacman -U ./airlift-transfer-0.1.0-1-x86_64.pkg.tar.zst
```

**From source.** This builds the same package from the tagged code, runs the tests, and installs it:

```bash
git clone https://github.com/stephenhowells/airlift-transfer
cd airlift-transfer/packaging/aur && makepkg -si
```

**From the AUR, eventually.** Airlift's AUR package (`airlift-transfer`) is ready in `packaging/aur`, and goes up once it can; then `yay -S airlift-transfer` (or Omarchy's **Install → AUR**) installs it too.

Passwords and keys go to your desktop's keyring (GNOME Keyring, KeePassXC or another Secret Service). Without one running, Airlift keeps them for the session only and says so once.

## Adding a server

Press `N`, or the **+** at the foot of the sidebar, and choose what kind. Airlift checks the server before saving it, and saved servers sit in the sidebar, in folders if you give them one.

- **SFTP** reads `~/.ssh/config` as `ssh` does, so a host you already use is suggested as you type, with its user, port, key and jump host. It signs in with your agent and keys first, then a key file you choose, a password, or a two-step code. A new server shows its host key's fingerprint before anything is sent; a changed one stops with no way past but fixing `known_hosts`.
- **FTP and FTPS** require TLS (explicit, or implicit on port 990) unless you choose None, which the form, the password prompt and the pane's footer all call out. A certificate no authority signed shows its fingerprint once, and is pinned when you trust it.
- **S3** takes an access key, secret key and region, and an endpoint and path-style addressing for compatible services such as MinIO. Without a bucket it lists them all; a key that may not list them asks which to open.
- **Cloudflare R2** takes the account ID (or the whole endpoint, which it takes apart), the access key ID and secret access key, and the jurisdiction. Bucket-scoped tokens, the usual kind, ask which bucket to open. A public address makes `C` copy public links instead of presigned ones.

`sftp://`, `ftp://` and `ftps://` links open in Airlift too, which the launcher offers but never makes the default. `airlift-transfer <place>` opens a folder or address from the command line, and `man airlift-transfer` has the rest.

## Keyboard

Every action has a key. Single-key shortcuts are off while a text field has the keyboard, so typing a name never triggers one.

| Key | Action |
|---|---|
| `J` / `K` | Move down or up |
| `Shift+J` / `Shift+K` | Extend the selection |
| `X` | Select or unselect one |
| `Ctrl+A` | Select all, or none |
| `L` / `H` | Open the folder, or go to its parent |
| `Enter` | Open the folder, or the file in its app |
| `Tab` | The other pane |
| `Alt+Left` / `Alt+Right` | Back and forward |
| `G` then `G`, or `Ctrl+P` | Go to a place, server or recent folder |
| `Ctrl+L` | Type a path |
| `/` | Filter this folder |
| `.` | Show or hide hidden files |
| `T` | Send the selection to the other pane |
| `S` | Sync with the other pane; `S` again swaps the direction |
| `P` | Transfers: `Space` pauses, `X` cancels, `R` retries |
| `Space` | Preview a picture or text; `J` and `K` move on |
| `E` | Edit a server's file, sending each save back |
| `I` | Info, then `P` for permissions |
| `F2` | Rename; with several selected, rename them all |
| `N` | New server |
| `Shift+N` | New folder |
| `Delete` | Move to the trash, or delete on a server, after asking |
| `Z` | Undo a rename or a move to the trash |
| `C` | Copy the link: public, presigned, `sftp://` or `file://` |
| `Shift+C` | Copy the path |
| `R` | Reload the folder |
| `Esc` | Clear the selection, then the filter |
| `1` `2` `3` | One pane, two, or two with the sidebar |
| `D` | Switch between light and dark |
| `O` | Menu |
| `?` | Show or hide the shortcuts |
| `Q` | Quit |

A right click on a row offers what its keys do, and the menu key or `Shift+F10` opens the same menu for the selected row.

## How it behaves

- **Transfers** queue in the strip at the foot of the window, which names the file moving or counts several, with their progress and time left. `P` opens the list. Up to four run at once on this computer, and each server has its own limit (three by default, browsing included). A failure says what happened and what to do, and stays on the list until you retry or dismiss it.
- **A file is safe until it has all arrived.** It is written as a hidden `.<name>.<id>.airlift-part` beside its destination and renamed into place once complete, so a good file is never replaced by part of a new one. A server that refuses the rename gets the file written directly, and Airlift says so.
- **Transfers carry on.** Unfinished ones are kept in `~/.local/state/airlift-transfer/journal.sqlite3` and resume from their last checkpoint after a dropped connection, a pause, or quitting, as long as the source hasn't changed. A large S3 upload keeps its finished parts.
- **Files are checked.** Every size is compared at the end. S3 checks each part's SHA-256 on upload, and a download is compared with the object's MD5 where its ETag is one. SFTP and FTP have no checksum, so those files are checked by size only, and the batch's message says so.
- **Conflicts ask once per batch**: replace, skip, or keep both under a numbered name, with "do the same for the rest".
- **Sync** (`S`) compares by size and modified time, allowing for coarse server clocks, or by checksum where both sides know one. A file newer at the destination is listed but not ticked. Deleting what is only at the destination is off by default, asks with the count, uses the trash where there is one, and is never offered when any folder on either side couldn't be listed. `.git/`, `node_modules/` and `.DS_Store` are left alone unless you change the rules.
- **Edit on save** (`E`) keeps the copy in `~/.cache/airlift-transfer/edit/` and opens it with Omarchy's editor, or the app for its type. Each save goes back a second after the last write, through the transfer list, so browsing that server isn't held up.
- **Batch rename** (`F2` with several selected) finds and replaces, changes case, adds a prefix, suffix or number, and shows every name before and after; a clash blocks it and says why. `Z` undoes the whole batch.
- **Buckets are buckets.** S3 has no real folders, so a folder rename copies everything in it and says how many objects first, and the original goes only after each copy is confirmed.
- **Names are shown as they are.** A server's names are plain text, never markup, and control and direction characters are made visible (`invoice‹U+202E›fdp.exe`). A name that would reach outside the folder is left out of a download.
- **Secrets stay secret.** They go to the keyring only after the server accepts them, and never into the config file, a log, an error or a copied address.
- **Drag and drop**: files dropped from other apps are copied into the folder shown, and local files drag out to other apps.

## Build from source

Airlift needs CMake, a C++17 compiler, Qt 6's base, declarative, SVG and Wayland modules, and libssh 0.11 or later, libsecret, SQLite, libcurl and OpenSSL.

```bash
bin/build                                 # into build/
bin/test                                  # builds, then runs the tests offscreen
cmake --install build --prefix ~/.local   # puts Airlift in the app launcher
```

The command, package and Wayland app id are `airlift-transfer`, because the AUR's `airlift-bin` already owns the name `airlift`.

To install it as a package instead, so pacman can update and remove it:

```bash
cd packaging && makepkg -si
```

To keep a checkout's package current, `bin/update` pulls the latest code, then builds and installs the package. It also moves aside a copy installed by hand into `~/.local`.

The package is built from the last commit, so commit before building. It runs the tests, and its version is the one in `CMakeLists.txt`, plus the commit count and hash unless the commit is tagged `v<version>`. The finished `airlift-transfer-*.pkg.tar.zst` installs on any Arch machine with `sudo pacman -U <file or URL>`.

`bin/test` needs no network: it runs a real `sshd` on a loopback port, a fake S3 that checks every signature itself, and a scripted FTP and FTPS server, all on this machine. To check Airlift against real servers, `build/airlift_live_tests` reads `AIRLIFT_LIVE_SFTP`, `AIRLIFT_LIVE_FTP`, `AIRLIFT_LIVE_S3_*` and `AIRLIFT_LIVE_R2_*` (the file's header lists them), works only inside a new `airlift-live-…` folder, and deletes it afterwards.

## Releasing

`packaging/aur` holds the AUR package, which builds a tagged release from GitHub. For a release: set the version in `CMakeLists.txt` and `pkgver` in `packaging/aur/PKGBUILD`, run `makepkg --printsrcinfo > .SRCINFO` there, then tag the commit `v<version>` and push the tag. Pushing the tag starts the release workflow, which builds and tests the package, signs it, attaches it to the tag's release, and replaces the pacman repository on the `repo` release. It signs with the `PACMAN_SIGNING_KEY` secret, which `bin/signing-key` makes once. Once Airlift is on the AUR, push the PKGBUILD and `.SRCINFO` there too.

## Translations

Every visible string goes through `qsTr`/`tr` and is listed in `src/i18n/en.json`. Airlift ships in English so far. To add a language, copy `en.json` to `src/i18n/<code>.json` with an Omarchy language code, translate the values, and add the file to `src/resources.qrc`. The tests check that every catalog matches `en.json`, placeholders and plural forms included.

## License

MIT. See [LICENSE](LICENSE). The file picker comes from [Omacut](https://github.com/omacom/omacut), and the theme and translator from the Omarchy app templates.

Airlift is set in [Instrument Sans](https://github.com/Instrument/instrument-sans), compiled into the app under the SIL Open Font License; see [src/fonts](src/fonts).
