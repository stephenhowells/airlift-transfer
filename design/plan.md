# Airlift plan

Airlift is Paper's sibling: the same Qt 6 / QML / C++17 stack, the same theme, type and controls, and the same habits in code. This plan covers the architecture every phase builds on, the threading and transfer rules that must hold from the start, the risks, and where it departs from the brief. It was written after reading Paper in full and after an independent review of the transfer engine and threading model (summarised in sections 2 to 4, with its sources at the end).

## 1. Layout

```
src/            C++ core (static library airlift_core) and QML, compiled into the app and the tests
  main.cpp      the app: engine, context properties, OMARCHY_LOOK_* screenshots, second-launch hand-off
  theme.*       from Paper: Omarchy palette, light/dark, rounding, text size, contrast helpers
  translator.*  from Paper: Omarchy language, JSON catalogs in src/i18n
  fserror.h     the one error type
  fileentry.*   one listed item, its sort key, and the names-made-visible display rule
  filesystem.h  the FileSystem interface, Capabilities, CancelToken, ListSink
  localfilesystem.*   the local disk
  connection.*  a worker thread that owns one FileSystem; requests carry ids and cancel tokens
  filelistmodel.*     the rows of one pane: sorted, filtered, diffed in the background
  pane.*        one file pane's state: location, history, listing, selection
  backend.*     the app's state and actions, exposed to QML as `backend`
  singleinstance.*    one process; a second launch hands its arguments over
  *.qml         the window and its controls (shared controls copied from Paper)
tests/          Qt Test: airlift_tests.cpp, in-process fakes, the real Main.qml offscreen
bin/            build, test, update, look
share/          icon and .desktop file
design/         brief.md (source of truth), plan.md, screenshots/
```

## 2. Threading rules

These hold in every phase. Each one guards a failure that is hard to see in testing and easy to ship.

1. **One thread per session.** A libssh session, SFTP handle, aio request or curl easy handle is created, used and freed on its connection's thread and nowhere else. Every `FileSystem` method asserts it runs on its owner thread in debug builds.
2. **The GUI thread never waits on the disk or the network.** No `stat`, `readdir`, network I/O, hashing, SQLite, libsecret, or sorting of more than about 1,000 rows on it.
3. **Results come back as queued calls** and carry the request id they answer. The receiver drops any answer whose id is not current, so a late listing of a folder already left never shows.
4. **Cancelling is an atomic token, never a signal.** A busy worker is not running its event loop, so a queued "cancel" would arrive after the work. Loops check the token between directory chunks, aio waits and curl progress callbacks.
5. **Hard abort.** When a blocking libssh or curl call ignores its token for 2 s, the owner shuts down the session's socket from outside (`shutdown(fd, SHUT_RDWR)`), which touches only a kernel object, and the session is freed on its own thread.
6. **Every libssh aio request is waited on**, on every exit path, before the file is closed. libssh leaks the ones that are not.
7. **SQLite lives on one journal thread** (Qt SQL connections are per thread).
8. **Shutdown suspends before it waits**: every token is set to suspend, prompts fail, workers write a last checkpoint, then threads are joined within 5 s. Never `QThread::terminate()`.
9. **Process-wide setup** (`curl_global_init`, `ssh_init`, ignoring SIGPIPE) happens in `main()` before any thread starts; every curl handle sets `CURLOPT_NOSIGNAL`.

## 3. Architecture

### File systems

`FileSystem` is a **blocking** interface that runs only on its connection's thread. Blocking keeps each protocol's code straight-line (connect, authenticate, list, read, write), which is how libssh and libcurl's easy interface want to be used, and the thread confines all of its state.

```
capabilities()
list(path, ListSink&, CancelToken)      streams entries in chunks
stat(path, CancelToken)
makeFolder(path, CancelToken)
rename(from, to, CancelToken)           never replaces an existing name
remove(paths, trash, CancelToken)
restore(trashed, original, CancelToken) local trash only (Z)
-- from phase 2 and 3:
connect(Prompter&) · setTimes · setPermissions · openRead · openWrite · serverCopy · link
```

- **`ListSink`** receives entries a chunk at a time (1,000 entries or 50 ms), so a 50,000-entry folder or an S3 listing of many pages starts showing early.
- **`Capabilities`** are flags filled in after connecting (FTP `FEAT` and SFTP extensions differ per server): atomic rename, permissions, symlinks, set modified time, resume download and upload, server-side copy, public link, presigned link, trash, real folders, cheap folder rename, atomic write, plus the checksums a server can verify, its connection limit, and a minimum interval between writes to one key (R2's one per second). Explanations such as "Rename copies each object, then deletes the original" come from the file system, so QML never asks which protocol it is showing.
- **`FsError`** is one value: kind, a plain translated sentence that names the thing and the remedy, the raw detail (redacted from phase 2 on), whether retrying can help, and when to retry.
- **Implementations:** `LocalFileSystem` (phase 1), `SftpFileSystem`, `FtpFileSystem`, `S3FileSystem` with presets for AWS, R2 and generic S3-compatible services. R2 is a preset with its own form and rules, not a copy.

### Connections

- **`Connection`** (GUI thread) owns a `QThread` and a worker object on it that owns one `FileSystem`. Each request gets an id from an atomic counter and a cancel token; the work runs as a lambda on the worker, and the answer is posted back to the GUI with the id.
- **`ConnectionPool`** (phase 2) keeps one browsing connection per server and opens transfer connections lazily up to the server's limit, closing them after 60 s idle. When a server refuses another connection, the pool lowers that server's limit for the session and requeues the job instead of failing it. A server-to-server job takes both of its connections at once or neither, so two jobs never deadlock.
- **`Prompter`** (phase 2) lets a worker ask the GUI something (host key, password, two-factor code, conflict) and wait, waking if the request is cancelled. It never runs on the GUI thread.

### The window's state

- **`Pane`** holds one file pane: its location, back and forward history, the current request id and cancel token, the listing cache, the filter, and the selection.
- **`FileListModel`** is a `QAbstractListModel` over a vector of entries. Sorting uses `QCollatorSortKey`s built on the worker (natural order, case-insensitive), and sorting and diffing run on Qt's thread pool. A refresh in place becomes row removals, insertions and changes, so the view keeps its scroll position. The first load, a different folder or a large change resets the model. Selection is kept by name, never by row.
- **`Backend`** is what QML sees as `backend`: the two panes, the places, settings, undo, clipboard, opening files in their apps.

## 4. Transfer engine (phase 3)

Designed now so phase 1 does not have to be torn up.

- **`TransferEngine`** (GUI thread) owns the queue, scheduling, retry timers and each batch's conflict answer.
- **States:** Queued → Waiting for a connection → Preparing (stat both ends) → [Asking about a conflict] → Transferring → Finalizing → Verifying → Done. A retryable error goes to RetryWait and back to Queued; Paused and Cancelled from any live state; Failed stays listed until dismissed. On launch, anything that was mid-transfer comes back Queued to resume. A server that needs keyboard-interactive sign-in comes back Paused, so a two-factor prompt never appears unannounced.
- **The file system owns safe writes.** `openWrite` takes `{safe, confined folder, expected size, mtime, content type}` and returns a stream with `write`, `commit` (rename into place, complete the multipart upload, set mtime) and `abort(keep for resume)`. `commit` reports whether a partial file was used and any note such as "Written directly: the server refused the rename." The engine never asks which protocol it is writing to.
- **Partial files** are named `.<name>.<id>.airlift-part` (cut to fit 255 bytes), opened with `O_EXCL` beneath the destination folder without following symlinks, and renamed into place with `RENAME_NOREPLACE` unless the user chose Replace.
- **Resume** only when the source's size and mtime (and ETag on S3) match the journal, and always from the journaled contiguous checkpoint, never from the size of the remote partial: with several writes in flight, a crash can leave holes behind the last one that landed. Local partials are synced before each checkpoint.
- **Verification:** byte count always. Every S3 PUT and part carries its body's SHA-256 in the signed `x-amz-content-sha256`, which S3 checks. **SFTP against OpenSSH and FTP have no checksum, so they verify by byte count only**, both ways. A download from S3 is pinned to its ETag (`If-Match`), and compared with the object's MD5 where the ETag is one: AWS documents that for an object written by one PUT, POST or Copy, unencrypted or SSE-S3 (not SSE-KMS, SSE-C, multipart, or a directory bucket), R2 for any single PUT, and MinIO's source follows AWS. Airlift compares on every S3 service, when the ETag is 32 hex digits and the HEAD shows neither KMS nor SSE-C, and only for a download read from its first byte; a resumed one has no hash of what came before. A service that makes its own ETags fails good downloads: MinIO started with `--no-compat` gives an object uploaded without `Content-MD5` a random one and no header to tell. Airlift's single-request uploads send `Content-MD5`, so its own files come back checked there; files others uploaded may not. The error's details say a service may do this; the person asked to compare everywhere, knowing it. A mismatch fails the transfer and drops the partial. `Capabilities::SizeOnlyReads` and `SizeOnlyWrites` say which direction a file system can't check (SFTP and FTP both, S3 reads unless the read stream reports `checksummed()`), and `runTransfer` adds "Checked by size only, not by checksum." to the notes of a finished transfer whose reads weren't checksummed or whose destination can't check its writes. A finished transfer leaves the list at once, so the engine says each distinct note once, after the batch's message ("Sent 2 items to www. Checked by size only: …"), which is also the desktop notification. The "Written directly" notes reach people the same way.
- **Retry:** full jitter, delay random in [0, min(60 s, 1 s × 2ⁿ)], at most 6 attempts, honouring `Retry-After`; for network errors, timeouts, 429 and 5xx; never for a refused login, a full disk or quota, denied permission, a rejected name or a host key problem. A transfer is stalled after 60 s without bytes.
- **Between servers:** a bounded ring (8 × 1 MiB) between the two connection threads. Memory stays below ring size plus parts in flight times part size.
- **Progress is polled, not signalled.** Workers update atomic counters; a 100 ms timer, running only while transfers run, reads them, smooths speed over about 5 s, and sends one merged `dataChanged` to the transfer list and to any pane showing an arriving row. QML animates between readings.
- **The signature moment:** once a job's conflict is settled, every pane showing the destination folder inserts the row in its sorted place with state Arriving. Its fill follows `progress` with a short animation, its text settles to full strength when verified, and a refresh never replaces an Arriving row. Only delegates in view exist, so only rows in view animate.
- **Journal:** SQLite in WAL mode at `~/.local/state/airlift-transfer/journal.sqlite3` (0600), state changes written at once, progress checkpointed every 2 s or 64 MiB. Each local checkpoint waits for `fdatasync`; at every 8 MiB those waits held 512 MiB downloads to 63% of OpenSSH, so writeback starts early with `sync_file_range` every 8 MiB and the checkpoint waits only every 64 MiB. A crash repeats at most 64 MiB. Tables: `batch` (conflict answer, notified), `transfer` (endpoints, paths, source size, mtime and ETag, checkpoint, opaque resume state, write note, attempts, redacted error), `transfer_chunk` (multipart parts and their ETags), `abandoned_upload` (only uploads Airlift started). No secret goes in any column.

## 5. Risks

1. **High: aio requests left unwaited, or blocking calls, during cancel and shutdown.** Rules 4 to 6, and a test under ThreadSanitizer and AddressSanitizer that cancels with 32 requests in flight.
2. **High: resuming an upload over a remote partial with holes.** Resume from the journaled checkpoint only; the phase 3 gate kills the process mid-upload.
3. **High: ProxyJump host keys.** libssh runs jump hosts on its own thread and, by default, rejects any jump host not already known and signs in with keys only. Install its verify and auth callbacks so they reach the same host-key and sign-in prompts.
4. **Medium: false "host key changed".** A server that gains a new key type looks like a different key; prefer the key types already in `known_hosts` before applying the stop rule.
5. **Medium: SFTP throughput.** Servers without `limits@openssh.com` cap reads at 32 KiB. Keep 16 to 64 requests in flight, sized to bandwidth × round trip, and measure the 80% gate on loopback, with the same cipher, and with 20 ms of added latency.
   Measured in phase 3 (512 MiB on loopback, 256 MiB with 20 ms, both clients on AES-GCM, best of three, a 2-CPU orb):

   | | Upload | Download |
   |---|---|---|
   | Loopback | 83–91% (about 380 MB/s) | 72–77% (about 350 MB/s) |
   | 20 ms round trip | 105% | 114% |

   Three things mattered. libssh needs `SSH_OPTIONS_NODELAY`, or downloads run at a tenth of the speed. Airlift prefers AES-GCM, which this hardware does in AES-NI, over libssh's default ChaCha20. And libssh gives each channel a fixed 2 MiB window that it reopens only in 1 MiB steps as the reader catches up, which held a download to 55% of OpenSSH at 20 ms, however many requests were in flight. A large download therefore reads alternately over a second SFTP channel on the same connection, with one channel when the server refuses another (`MaxSessions 1`). The loopback download stays under 80%, most likely because there the limit is CPU (removing every sync, or reading 256 KiB at a time, changed nothing): OpenSSH splits crypto and file writing between its `ssh` and `sftp` processes on two cores, where libssh decrypts, and Airlift writes and syncs, on one thread. Any real network link is slower than 350 MB/s, so it is the 20 ms row that users see. `AIRLIFT_BENCH=1 [AIRLIFT_BENCH_DELAY_MS=20] build/airlift_sftp_tests sendsAsFastAsOpenSsh` measures it again.
6. **Medium: FTPS certificates.** curl documents certificate details with verification off; read them in a probe that does not sign in, and pin the accepted key. Spike early in phase 5.

   Done as planned, with one trick: each probe sets a pin no key can match. curl checks a pin right after the handshake, so the probe ends with `CURLE_SSL_PINNEDPUBKEYNOTMATCH` before it sends a command over TLS, and `CURLINFO_CERTINFO` still holds the certificate. With verification on, the same probe tells a certificate an authority vouches for (the pin fails) from one none does (verification fails). Airlift probes before asking for a password, so a password is typed only once the connection is known to be private, and a server that refuses TLS is found before anyone is asked. A trusted certificate's public key is pinned (`CURLOPT_PINNEDPUBLICKEY`, `sha256//…`, checked with verification off); the form shows the certificate's SHA-256 fingerprint and can forget it.
7. **Low: a hung network mount blocks the local browsing thread.** The pane says "Still reading…" after 2 s and the next request gets a fresh thread.
8. **Low: `Match exec` in `~/.ssh/config` runs commands when libssh parses it.** The host list for the new-server form reads `Host` lines itself; libssh parses the config only when connecting.

## 6. Where the brief is wrong or needs a decision

- **"Server-side copy when both ends are the same S3 account and region."** CopyObject works across regions; what it needs is one key that can read the source and write the destination. Try a server-side copy when the endpoint family and key match, fall back to streaming on AccessDenied or InvalidRequest, and use `UploadPartCopy` above 5 GB (S3 folder renames need it too).
- **"Default 3 connections for SFTP and FTP."** Counted as the server's total, browsing included (one browse, two transfer), since that is what servers limit. S3 and R2 default to 6, because parallel parts need them.
- **"A checksum where the protocol gives one."** True, but the app and README should say plainly that SFTP against OpenSSH and FTP verify by byte count only. The app says it in each transfer's note; the README doesn't exist yet and should say it too.
- **"Every request carries an id."** Ids only hide late answers; each request also carries a cancel token, so leaving a 50,000-entry folder actually stops listing it.
- **libssh and `~/.ssh/config`.** libssh 0.11 parses the config itself when connecting. Tested against a real sshd: `Host`, `HostName`, `Port`, `User`, `IdentityFile` and `ProxyJump`, whose jump host gets the same host-key prompt as any server. libssh gives a jump host port 22 and the local user unless told otherwise, so Airlift applies the jump host's own `Port` and `User` from the config in its callback. `IdentityAgent` and `Match` are libssh's (`Match` except `canonical` and `final`) and are not tested here. The new-server form's host list reads `Host` and `Include` lines itself, because libssh runs `Match exec` as it parses. libssh 0.11.5 ignores, among others: `CanonicalizeHostname`, `HostKeyAlias`, `CheckHostIP`, `UpdateHostKeys`, `VerifyHostKeyDNS`, `PreferredAuthentications`, `NumberOfPasswordPrompts`, `ServerAliveInterval`, `ForwardAgent` and `AddKeysToAgent`. Its full list is the `SOC_UNSUPPORTED` table in libssh's `src/config.c`.
- **libsecret, not a hand-written D-Bus client.** It handles the Secret Service's encrypted session and unlock prompts; its synchronous calls run on a secrets thread.
- **rclone's `x-amz-meta-mtime`** is decimal seconds since the epoch with nanoseconds (`%lld.%09d`). Listings do not return metadata, so listings show LastModified and Airlift reads the header only for conflicts and transfers. S3 cannot change an object's mtime without a copy, so `SetModifiedTime` is off for S3 except at upload.
- **FTP upload to a temporary name, then rename,** sends `RNFR`/`RNTO` once the upload's 226 has arrived, with full paths (curl's `NOCWD` method, so no command depends on a working folder). Many servers refuse to rename onto an existing file; then Airlift deletes and renames, and the details say the old file was gone for a moment. A folder that can't be listed but answers SIZE is upload-only: there a partial could be neither renamed nor removed, so Airlift writes the file directly and the details say why.
- **FTP checkpoints lag one behind.** FTP confirms nothing until a transfer ends, so a checkpoint records what was sent by the one before (two seconds or 64 MiB earlier). Carrying on sends `REST n` then `STOR`, which writes from the checkpoint over whatever followed it, and the byte count checks the result; a server without `REST` carries on with `APPE` only when the partial ends exactly at the checkpoint, and otherwise starts again.
- **FTP uses PASV, not EPSV, for IPv4.** curl's EPSV-then-PASV fallback can fire after a failed request has ended, and its reply is then read as the next request's. curl uses EPSV for IPv6 whatever the setting, and takes the address from the control connection rather than the 227, so servers behind NAT still work.
- **A pinned FTPS certificate that changes is refused,** as a changed SSH host key is, with no prompt to click through. Unlike `known_hosts`, the remedy is in Airlift: Forget in the server's settings, then the new certificate is shown and asked about. A certificate an authority vouches for is never pinned, so routine renewals pass.
- **Delete asks, and local delete also goes to the trash with `Z` to undo.** Asking before a recoverable action is friction; I would ask only before permanent (remote) deletes. Phase 1 follows the brief and asks; say if you want the quieter behaviour.

- **"Rename is copy then delete. Run it as a transfer with progress."** Phase 4 does the copy then delete on the browsing connection: a folder rename first counts the objects and asks ("copies its 1,204 items to the new name, then deletes the originals"), then shows "Renaming photos…" until it is done, and the originals go only after every copy succeeded. A row in the transfer strip, with progress, needs a server-side job kind in the engine; it is left for later and noted here.
- **"Offer to clean up abandoned uploads that Airlift started."** Not built yet. Airlift aborts an upload on cancel, on a failed resume, and when a journaled upload is dropped; an upload is left behind only when its journal is lost. A bucket lifecycle rule (`AbortIncompleteMultipartUpload`) is the reliable cleanup, and a later phase can list the journal's upload ids with ListMultipartUploads.
- **Server-side copy between two S3 panes** is not wired into the engine yet: such a transfer streams through this computer. `S3FileSystem::copyObject` (with `UploadPartCopy` above 5 GiB) is ready for it.
- **Conditional copies.** S3 accepts `If-None-Match: *` on CopyObject since October 2025, so a rename never writes over an object that appeared meanwhile; a service that answers 501 to it gets the copy without it, after the name was checked.
- **An R2 server's address** is built from the account and jurisdiction. An `endpoint` kept in its settings overrides that; the form never sets it, and the tests use it to reach the fake.
- **S3 asks for a bucket the same way R2 does** when a key can't list them (only on `AccessDenied`; a bad signature, key or token says so instead), and keeps the answer as the server's bucket.

## 7. Decisions where the brief and Paper are silent

Each is the quieter option, and cheap to change.

- **Phase 1's sidebar has no `+`.** It adds a server, and servers arrive in phase 2; the Servers section appears once there is one. Folders are pinned from the menu (`O`, Pin This Folder) or a pane's right-click menu.
- **Places start as Home and Downloads**; any place can be removed and pinned again.
- **Sorting has no key.** Name, Size and Modified, and Reverse Order, are in the menu; choosing one shows the column headings for a moment. Pointing at the space above the rows shows them too, and a click there sorts. The order is one setting for both panes.
- **Dates** follow Paper: Today, Yesterday, the weekday within a week, then the date; the exact time is in Info (`I`).
- **Sizes** are decimal (1 KB = 1,000 bytes), as GNOME Files and Transmit show them.
- **One pane below about `ui × 24 × 2` of width** (672 px at the default text size), so a 640 × 460 tile shows one comfortable pane rather than two cramped ones; `Tab` slides to the other.
- **Batch rename (`F2` with several selected)** applies its rules in one order: find and replace across the whole name (case-insensitive, so `.JPEG` can become `.jpg`), then the case, the prefix and the suffix of the name before its extension (a folder's or dotfile's name is all name), then a number after it, counted in the order the pane shows the items and padded to the widest. Every row is listed before and after as the rules are typed; a name two items would share, one already in the folder, or one no folder can hold blocks the rename and says why. Renames that swap or chain run in an order where each name is free when its turn comes, a ring freeing one name through a hidden `.<name>.<tag>.airlift-rename`, so no step ever replaces; `Z` undoes the whole batch, last step first. A bucket's folders are refused in a batch, since each is a copy of everything in it that the single rename counts and asks about first. The rows are worked out on the GUI thread: they are string edits, linear in the selection.
- **Preview (`Space`)** reads on the pane's browsing connection: a text's first 128 KB (decimal, as every size shown), cut at a line where one is near and never through a character, or a picture whole up to 40 MB, decoded no larger than 2048 px on its longer side; anything else, and a larger picture, says so without being read past its first 4 KB. A text is any `text/plain` type or UTF-8 without a NUL, so code with a type of its own shows. Text shows in the system's monospace face, without syntax colours (the quieter choice). `J` and `K` move on and show the next file.
- **Edit on save (`E`)** downloads a server's file into `~/.cache/airlift-transfer/edit/<id>/` (0700 at each level) and opens it with Omarchy's `omarchy-launch-editor`, or the app for its type where that isn't installed. Airlift watches the copy and its folder, so a save that replaces the file (vim, many GUI editors) counts too, and sends a save one second after the last write through the transfer engine (`TransferEngine::send`), on a slot with its own session, so browsing that server isn't held up. A save shows in the strip and is retried like any transfer, but leaves no batch message (Airlift says "Saved notes.md to web-01." itself) and isn't journaled: nobody would be editing the file after a restart. A save that fails for good leaves the list and is reported, and the next save tries again. Uploads of one file never overlap and start at least a second after the last ended, which keeps R2's one write a second to a key. Just before writing, on the writing session, the server's size, modified time and ETag are compared with what Airlift last read or wrote (`TransferPlan::expected`); a change, or the file gone, asks before writing over it, and saying no keeps the changes in the copy. What landed is read back on the same session and becomes what the next save expects, so a change someone makes in those few milliseconds would be taken as Airlift's own. Copies whose every save reached the server are removed at quit; one with changes the server hasn't got is kept, and quitting while a save is on its way (paused included) asks first and says where the copy is. A save identical to what was sent sends nothing; the copy is hashed on the thread pool. Opening a file reads its size on the browsing connection first. Below 10 MB (10,000,000 bytes, decimal like every size shown; `EditSessions::m_largeAt`) it downloads there, which is quickest for the config and code files most edits are. From 10 MB it goes through `TransferEngine::send` like a save, so the pane keeps browsing and the download shows in the strip, named for its server, with pause, cancel, retry and resume. A file sent on its own goes ahead of copies still queued (after others like it, never ahead of what is already moving), since someone is waiting on it; it is left out of `active`, so quitting while a large file is still coming doesn't ask: nothing is edited yet, and its folder is removed at quit or when the download is cancelled or fails. The editor opens once it lands. `E` on a file already being edited opens its copy again, even while a save of it is on its way. A local file opens in the editor as it is, and `Enter` on a server's file says to press `E`.
- **Sync (`S`)** compares the two panes' folders, from the focused pane to the other, and lists every change before anything moves: New, Changed, Delete and Can't sync, each row with a tick box. `S` (or Swap) turns the direction round without listing again. Both folders are walked to their end on their own connections, breadth-first, never following a link; links and special files are kept out of the sync, and the other side's item of the same name is never sent over or deleted for them. Two files are the same when their sizes match and their modified times are within 2 s (FAT and SMB round to 2 s), or within what the listing could tell: an FTP `LIST` line with minutes is good to 60 s, a date-only one to a day (`FileEntry::modifiedWithin`). With "Compare contents by checksum", shown only when both sides know MD5s (this computer and S3, where an ETag that is an MD5 is used as one), sizes and then checksums decide and dates don't; SFTP and FTP compare by date. A file newer where it would go is listed under Changed but unticked, so nothing older replaces it unless someone ticks it. S3 doesn't keep a file's modified time (its listing shows the upload time), so to a bucket that newer-there test is skipped and a file of the same size counts as the same. A file on one side where the other has a folder or a link can't be synced and is listed, unticked, with everything below it left alone. Deleting what is only at the destination is off by default, counts everything inside a folder in the summary and in the question that confirms it, moves to the trash where the destination has one, and is offered only when both walks listed every folder: if any folder couldn't be listed, the dialog says which and deletes nothing (`aFailedOrPartialListingNeverDeletes`). Just before deleting, each extra is looked up again and one that changed since it was listed is kept and reported. Files go through the transfer engine as one batch; a file replacing another is checked just before writing against the size and ETag, or exact modified time, the comparison saw (`TransferPlan::expected`), and asks if it changed, after a restart too. "Leave alone" takes `.gitignore`-style patterns separated by commas (a trailing `/` for folders only, a `/` elsewhere for a path from the synced folder, `*`, `?` and `[…]` within a name), starting as `.git/, node_modules/, .DS_Store`, and is kept in `config.json` as `syncIgnore`. Changing it lists again; Swap, deleting and checksums compare again from the same listings, checksums summed once.
- **Dropping files on a pane** sends each `file://` address into the folder it shows through the transfer engine: a copy, never a move, one batch per folder they came from. A drop back on the folder it came from does nothing. Local rows drag out to other apps (and to the other pane) as `file://` addresses; a server's rows don't drag out, which the brief leaves out of scope. The pane being dropped on shows a quiet outline in the accent, as it marks where the keyboard and work in progress are.
- **`C` on the local disk** copies a `file://` link; `Shift+C` the path.
- **`Ctrl+L`** takes a path, with `~` and paths relative to the folder shown; completing names with `Tab` waits for a later phase, since it needs listings off the GUI thread.
- **Recent folders** (the last 30) join the places in `Ctrl+P`, kept in `~/.local/state/airlift-transfer/state.json` with each pane's last location, so Airlift opens where you left it.
- **Hidden files** are one setting for both panes, kept between runs.
- **Names are made visible:** control characters show as their Unicode control pictures (␊) and bidirectional controls as `‹U+202E›`, everywhere a name is shown.
- **The `PortalFilePicker`** is copied in phase 2, where choosing a key file first needs it, and `RoundedCorners` in phase 6, for the picture Space shows; copying them earlier would have left them unused. The `Prompter`, the connection pool and the log redactor wait for phase 2 for the same reason.
- **English only.** Every string is in `src/i18n/en.json`; Paper's Danish and Arabic catalogs are not carried over. Right-to-left layout is tested with Arabic chosen and no catalog.
- **The `sftp` URL scheme is registered in phase 2, and `ftp` and `ftps` in phase 5,** each when Airlift can open it, through `MimeType=x-scheme-handler/…` in the `.desktop` file. Airlift never makes itself the default handler. A password in an address is ignored, and the addresses Airlift copies never hold one. `ftp://` opens with TLS required, like every FTP server Airlift adds, and `ftps://` with implicit TLS, as curl and FileZilla read it; plain FTP is only ever chosen in the form.
- **Plain FTP says so** in the pane's footer ("FTP · Not encrypted"), in the form when None is chosen, and in the password prompt. An FTPS server's footer says "FTPS", and the sidebar's detail names the protocol for every FTP server.
- **FTP with no user name signs in as anonymous** and asks for no password.
- **The transfer strip** names the file when one is moving; with several it says "3 files → Downloads" and their progress together, so the percentage and the time left describe the same thing. While a conflict waits it says "Waiting for your answer."
- **Up to four transfers at once on this computer**; a server gets its own limit (3 by default, browsing included).
- **A presigned link asks how long it lasts** (1 hour, 1 day or 7 days, the longest SigV4 allows) each time; a bucket with a public address copies that instead and doesn't ask. The toast says how long the link works.
- **The sidebar's detail for a bucket server** is its bucket and service ("media · Amazon S3", or the endpoint's host).
- **A form password is held until the server takes it**; S3 secret keys and session tokens from the form go to the keyring at once, because S3 has no prompt to fall back on if a held one were lost before the first connection.
- **"Press P" shows only while the transfer list is closed**; a batch's failure message (and its desktop notification) no longer carries it.
- **An S3 rename never deletes an original that changed after it was copied**: each delete carries the copied ETag (`If-Match`, or `<ETag>` in DeleteObjects; AWS honours both since September 2025, other services may ignore them).
- **Releases follow Paper's** step for step: a signed pacman repository on the `repo` release, each tag's package on its own release, the AUR package ready in `packaging/aur`, and CI on Arch rolling and on an archived snapshot. The package depends on `openssl` directly (FTPS certificate pins) and suggests `gnome-keyring`, since without a keyring secrets last the session only. Its checks need `openssh` and `python` for the test servers.
- **Every menu row shows its key**, faint at its trailing end, as Paper's do; a setting's row shows its check there instead. The options menu ends with Paper's colophon, "Airlift 0.1.0", small and quiet.
- **Screen readers hear rows as they look**: a file row says its name, size or "Folder", and date; a sync row is a tick box with what it would do; the path's steps are links, the column headings sort buttons, and a notice is announced as it appears.
- **`--help` and `--version`** come from `QCommandLineParser`, as Paper's do, in English like the option names; `man airlift-transfer` lists the keys and files.
- **Live tests** (`airlift_live_tests`) run only the services whose variables are set, fail when none is, and work in a new folder they delete, as Paper's do against a real Miniflux. SFTP uses the person's own `~/.ssh` and refuses an unknown host rather than asking.

## Sources checked for this plan

- libssh SFTP API, aio and limits: https://api.libssh.org/stable/group__libssh__sftp.html
- libssh and threads: https://api.libssh.org/stable/libssh_tutor_threads.html
- libssh changelog: https://gitlab.com/libssh/libssh-mirror/-/raw/master/CHANGELOG
- libcurl thread safety: https://curl.se/libcurl/c/threadsafe.html; `CURLOPT_POSTQUOTE`, `CURLOPT_XFERINFOFUNCTION`, `CURLOPT_CERTINFO` on curl.se
- libcurl FTP: `CURLOPT_USE_SSL`, `CURLOPT_PINNEDPUBLICKEY`, `CURLOPT_FTP_FILEMETHOD`, `CURLOPT_QUOTE`, `CURLOPT_PREQUOTE`, `CURLOPT_RESUME_FROM_LARGE`, `CURLOPT_FTP_USE_EPSV`, `CURLOPT_DEBUGFUNCTION`, `CURLMOPT_MAXCONNECTS` on curl.se; MLSD and MLST: RFC 3659; FTP over TLS: RFC 4217
- Real listings: vsftpd 3.0.5, ProFTPD 1.3.8c and Pure-FTPd 1.0.50 (`tests/listings/`); published ones from Apache Commons Net's parser tests, Cyberduck #13294 (FileZilla Server 1.3 MLSD) and FluentFTP #1585 (Serv-U MLSD)
- S3 conditional deletes: https://docs.aws.amazon.com/AmazonS3/latest/userguide/conditional-deletes.html
- S3 CopyObject: https://docs.aws.amazon.com/AmazonS3/latest/API/API_CopyObject.html; integrity: https://docs.aws.amazon.com/AmazonS3/latest/userguide/checking-object-integrity.html
- R2 multipart: https://developers.cloudflare.com/r2/objects/multipart-objects/; S3 compatibility: https://developers.cloudflare.com/r2/api/s3/api/
- rclone S3 metadata: https://rclone.org/s3/
- Qt threads and modules: https://doc.qt.io/qt-6/threads-modules.html
