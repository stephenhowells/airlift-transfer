#!/usr/bin/env python3
"""A scripted fake FTP / FTPS server for Airlift's tests.

It speaks explicit TLS (AUTH TLS), implicit TLS or no TLS at all, lists folders
the way MLSD servers, vsftpd or IIS do, and misbehaves on request. Every
command is logged with whether the control connection was encrypted when it
arrived, so a test can prove that a password never crossed in the clear.

    python3 -I tests/fakeftp.py CONFIG.json   # prints {"ftp": PORT, "control": PORT}, serves until stdin closes
    python3 -I tests/fakeftp.py --self-test   # checks itself with ftplib

The configuration is described on FakeFtp; the control API (HTTP, no auth)
lives under /__fake/ on the control port, see ControlHandler.
"""

import fcntl
import ftplib
import io
import json
import os
import posixpath
import re
import shutil
import socket
import ssl
import stat
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import urllib.request
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ACTIONS = {"reply", "drop", "drop-data", "slow", "short-store"}
TRANSFERS = {"RETR", "STOR", "APPE", "LIST", "NLST", "MLSD"}
FEATURES = ("MFMT", "SIZE", "MDTM", "REST", "UTF8", "EPSV")
# Commands that exist only while their feature is on; off, they are unknown.
FEATURE_OF = {"MFMT": "MFMT", "SIZE": "SIZE", "MDTM": "MDTM", "REST": "REST", "EPSV": "EPSV"}
BEFORE_LOGIN = {"USER", "PASS", "AUTH", "PBSZ", "PROT", "FEAT", "SYST", "OPTS", "NOOP", "QUIT"}
MLST_FACTS = "type*;size*;modify*;perm*;unix.mode*;"
MONTHS = "Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec".split()
SIX_MONTHS = 182 * 24 * 3600
MAX_LINE = 8192


class FtpError(Exception):
    """A reply that ends a command: raised anywhere, sent by Session.handle."""

    def __init__(self, code, text):
        super().__init__(f"{code} {text}")
        self.code, self.text = code, text


def resolve(cwd, arg):
    """The absolute, normalised virtual path for arg seen from cwd, or None
    when '..' would climb above the root. Written by hand because
    posixpath.normpath keeps a leading '//' and clamps '/..' to '/'."""
    parts = [] if arg.startswith("/") else [p for p in cwd.split("/") if p]
    for p in arg.split("/"):
        if p == "..":
            if not parts:
                return None
            parts.pop()
        elif p not in ("", "."):
            parts.append(p)
    return "/" + "/".join(parts)


def strip_options(arg):
    # Clients send ls options such as 'LIST -la /path'; servers ignore them.
    words = arg.split(" ")
    while words and words[0].startswith("-"):
        words.pop(0)
    return " ".join(words)


def stamp(t):
    return time.strftime("%Y%m%d%H%M%S", time.gmtime(t))


def parse_stamp(value):
    whole, _, fraction = value.partition(".")
    t = datetime.strptime(whole, "%Y%m%d%H%M%S").replace(tzinfo=timezone.utc).timestamp()
    return t + (float("0." + fraction) if fraction else 0)


def unix_line(name, local, st, now):
    """One vsftpd 'ls -l' line, in UTC as vsftpd's default."""
    tm = time.gmtime(st.st_mtime)
    if st.st_mtime > now or now - st.st_mtime > SIX_MONTHS:
        when = f"{MONTHS[tm.tm_mon - 1]} {tm.tm_mday:2d}  {tm.tm_year}"
    else:
        when = f"{MONTHS[tm.tm_mon - 1]} {tm.tm_mday:2d} {tm.tm_hour:02d}:{tm.tm_min:02d}"
    line = f"{stat.filemode(st.st_mode)} {st.st_nlink:4d} ftp      ftp      {st.st_size:8d} {when} {name}"
    if stat.S_ISLNK(st.st_mode):
        line += " -> " + os.readlink(local)
    return line


def windows_line(name, st):
    """One IIS 'DOS style' line: two-digit year, 12-hour clock."""
    tm = time.gmtime(st.st_mtime)
    hour = tm.tm_hour % 12 or 12
    when = (f"{tm.tm_mon:02d}-{tm.tm_mday:02d}-{tm.tm_year % 100:02d}  "
            f"{hour:02d}:{tm.tm_min:02d}{'PM' if tm.tm_hour >= 12 else 'AM'}")
    middle = "       <DIR>          " if stat.S_ISDIR(st.st_mode) else f"{st.st_size:>21} "
    return when + middle + name


def mlsx_facts(st, local, kind=None):
    is_dir = stat.S_ISDIR(st.st_mode)
    if kind is None:
        kind = ("OS.unix=slink:" + os.readlink(local) if stat.S_ISLNK(st.st_mode)
                else "dir" if is_dir else "file")
    facts = [f"type={kind}"] + ([] if is_dir else [f"size={st.st_size}"])
    facts += [f"modify={stamp(st.st_mtime)}", "perm=" + ("flcdmpe" if is_dir else "adfrw"),
              f"unix.mode={st.st_mode & 0o7777:04o}"]
    return ";".join(facts) + ";"


def finish_data(conn):
    """Ends a data connection cleanly: TLS close_notify, then FIN, then a short
    wait for the client to close, since closing with its bytes unread would
    send a reset that can cost it data it has not read yet."""
    try:
        if isinstance(conn, ssl.SSLSocket):
            conn.setblocking(False)
            try:
                conn.unwrap()  # sends close_notify; non-blocking, so it does not wait for the reply
            except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
                pass
        conn.settimeout(2)
        conn.shutdown(socket.SHUT_WR)
        # The plain socket's recv, past the TLS layer: only the EOF matters.
        while socket.socket.recv(conn, 65536):
            pass
    except OSError:
        pass
    finally:
        conn.close()


def abort_data(conn):
    """Resets a data connection without a TLS close_notify, as a crashing server
    would. A reset discards bytes still queued, so first let the ones already
    sent leave (briefly), and the client really receives them."""
    deadline = time.time() + 2
    try:
        while (fcntl.ioctl(conn.fileno(), termios.TIOCOUTQ, b"\0\0\0\0") != b"\0\0\0\0"
               and time.time() < deadline):
            time.sleep(0.01)
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    except OSError:
        pass
    conn.close()


def tls_context(cert, key, tickets=True):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(cert, key)
    if not tickets:
        # A client that only writes (STOR) never reads TLS 1.3 tickets, and
        # closing with them unread resets the connection under our reads.
        ctx.num_tickets = 0
    return ctx


class FakeFtp:
    """Configuration (JSON), every key but root optional:

    root            folder served as "/"; paths never leave it, even through symlinks
    home            login folder, default "/"
    users           [{"user", "password"}]
    cert, key       PEM files, needed unless tls is "none"
    tls             "explicit" (AUTH TLS, default), "implicit", or "none"
    requireTls      explicit only: USER and PASS before AUTH get 530 (default false)
    listing         "mlsd" (default), "unix" (no MLSD/MLST) or "windows" (IIS LIST)
    features        {"MFMT"|"SIZE"|"MDTM"|"REST"|"UTF8"|"EPSV": false} turns one off
    maxConnections  control connections beyond this get 421 and are closed
    renameOverwrite RNTO onto an existing file succeeds (default true)
    uploadOnly      folders where STOR works but listing, RETR, RNFR and DELE get 550
    restStor        REST before STOR resumes the upload (default true), or STOR gets 550
    """

    def __init__(self, cfg):
        self.root = os.path.realpath(cfg["root"])
        if not os.path.isdir(self.root):
            raise ValueError(f"root {cfg['root']} is not a folder")
        self.home = resolve("/", cfg.get("home") or "/")
        self.users = {u["user"]: u["password"] for u in cfg.get("users", [])}
        self.tls = cfg.get("tls", "explicit")
        self.listing = cfg.get("listing", "mlsd")
        if self.tls not in ("explicit", "implicit", "none") or self.listing not in ("mlsd", "unix", "windows"):
            raise ValueError("tls must be explicit, implicit or none; listing mlsd, unix or windows")
        self.require_tls = bool(cfg.get("requireTls", False))
        features = cfg.get("features") or {}
        self.features = {name: bool(features.get(name, True)) for name in FEATURES}
        self.max_connections = cfg.get("maxConnections")
        self.rename_overwrite = bool(cfg.get("renameOverwrite", True))
        self.upload_only = [resolve("/", p) for p in cfg.get("uploadOnly") or []]
        self.rest_stor = bool(cfg.get("restStor", True))
        # {folder: [name, ...]}: names a hostile server adds to a folder's
        # MLSD listing, such as "../../x", as files of five bytes.
        self.extra_names = {resolve("/", k): v for k, v in (cfg.get("extraNames") or {}).items()}
        # The same, as links (whose kind the client looks up with CWD).
        self.extra_links = {resolve("/", k): v for k, v in (cfg.get("extraLinks") or {}).items()}
        self.ctx = self.data_ctx = None
        if self.tls != "none":
            self.ctx = tls_context(cfg["cert"], cfg["key"])
            self.data_ctx = tls_context(cfg["cert"], cfg["key"], tickets=False)
        self.log, self.faults = [], []
        self.next_conn = self.open = self.max_seen = 0
        self.lock = threading.Lock()

    def inside(self, real):
        return real == self.root or real.startswith(self.root + os.sep)

    def drop_box(self, vpath):
        return any(vpath == p or vpath.startswith(p.rstrip("/") + "/") for p in self.upload_only)

    def record(self, entry):
        with self.lock:
            self.log.append(entry)

    def take_fault(self, cmd, texts):
        with self.lock:
            for f in self.faults:
                if f["cmd"] not in ("*", cmd) or (f["path"] is not None and not any(f["path"] in t for t in texts)):
                    continue
                if f["seen"] < f["after"]:
                    f["seen"] += 1
                    continue
                if f["times"] < 0 or f["fired"] < f["times"]:
                    f["fired"] += 1
                    return f
        return None

    def start(self):
        """Listens on two loopback ports and serves both from daemon threads."""
        self.listener = socket.create_server(("127.0.0.1", 0), backlog=128)
        http = ControlServer(("127.0.0.1", 0), ControlHandler)
        http.fake = self
        threading.Thread(target=self.accept_loop, daemon=True).start()
        threading.Thread(target=http.serve_forever, daemon=True).start()
        return self.listener.getsockname()[1], http.server_address[1]

    def accept_loop(self):
        while True:
            try:
                sock, _ = self.listener.accept()
            except OSError:
                time.sleep(0.05)
                continue
            threading.Thread(target=Session(self, sock).run, daemon=True).start()


class Session:
    """One control connection, served on its own thread."""

    def __init__(self, fake, sock):
        self.fake, self.sock = fake, sock
        self.tls = False
        self.buf = b""
        self.user, self.logged_in, self.cwd = None, False, "/"
        self.pbsz = self.prot_p = False
        self.pasv = None      # the listening socket from the last PASV/EPSV
        self.rest = 0
        self.rnfr = None
        self.code = None      # the last reply code sent, for the log
        self.fault = None

    def run(self):
        fake = self.fake
        with fake.lock:
            fake.next_conn += 1
            self.conn = fake.next_conn
            refused = fake.max_connections is not None and fake.open >= fake.max_connections
            if not refused:
                fake.open += 1
                fake.max_seen = max(fake.max_seen, fake.open)
            fake.log.append({"conn": self.conn, "event": "refused" if refused else "connect", "time": time.time()})
        try:
            if fake.tls == "implicit":
                self.start_tls()
            if refused:
                return self.reply(421, "Too many connections.")
            self.reply(220, "Airlift fake FTP ready.")
            while True:
                line = self.readline()
                if line is None or not self.handle(line):
                    break
        except OSError:
            pass  # the client went away, or TLS failed: the session is over either way
        finally:
            self.close_pasv()
            try:
                self.sock.close()
            except OSError:
                pass
            if not refused:
                with fake.lock:
                    fake.open -= 1
                    fake.log.append({"conn": self.conn, "event": "close", "time": time.time()})

    def start_tls(self):
        self.sock.settimeout(30)
        self.sock = self.fake.ctx.wrap_socket(self.sock, server_side=True)
        self.sock.settimeout(None)
        self.tls = True

    def readline(self):
        while b"\n" not in self.buf:
            if len(self.buf) > MAX_LINE:
                self.reply(500, "Line too long.")
                return None
            data = self.sock.recv(65536)
            if not data:
                return None
            self.buf += data
        line, _, self.buf = self.buf.partition(b"\n")
        if line.endswith(b"\r"):
            line = line[:-1]
        # surrogateescape keeps names that are not UTF-8 byte for byte.
        return line.decode("utf-8", "surrogateescape")

    def send(self, text):
        self.sock.sendall(text.encode("utf-8", "surrogateescape"))

    def reply(self, code, text):
        self.code = code
        self.send(f"{code} {text}\r\n")

    def multiline(self, code, first, body, last):
        self.code = code
        self.send(f"{code}-{first}\r\n" + "".join(f" {line}\r\n" for line in body) + f"{code} {last}\r\n")

    def handle(self, line):
        """Logs and runs one command; False ends the session."""
        verb, _, arg = line.partition(" ")
        verb = verb.upper()
        entry = {"conn": self.conn, "cmd": verb, "arg": "***" if verb == "PASS" else arg,
                 "tls": self.tls, "reply": None, "time": time.time()}
        self.fake.record(entry)
        self.code = None
        if verb not in ("RNFR", "RNTO"):
            self.rnfr = None  # RNTO must follow RNFR directly
        try:
            return self.dispatch(verb, arg)
        except FtpError as e:
            self.reply(e.code, e.text)
            return e.code != 421  # 421 means the server is closing the connection
        finally:
            with self.fake.lock:
                entry["reply"] = self.code

    def dispatch(self, verb, arg):
        fake = self.fake
        try:
            if "\0" in arg:
                raise FtpError(501, "Invalid character in argument.")
            vpath = resolve(self.cwd, arg) or ""
            self.fault = fault = fake.take_fault(verb, [arg, vpath])
            if fault:
                time.sleep(fault["delay"])
                action = fault["action"]
                if action == "drop" or (action == "drop-data" and verb not in TRANSFERS):
                    try:
                        self.sock.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                    return False
                if action == "reply":
                    raise FtpError(fault["code"] or 550, fault["text"] or "Requested action not taken.")
            if (verb in FEATURE_OF and not fake.features[FEATURE_OF[verb]]) or \
                    (verb in ("MLSD", "MLST") and fake.listing != "mlsd"):
                raise FtpError(500, "Unknown command.")
            handler = getattr(self, "cmd_" + verb, None) if verb.isalpha() else None
            if handler is None:
                raise FtpError(500, "Unknown command.")
            if not self.logged_in and verb not in BEFORE_LOGIN:
                raise FtpError(530, "Please login with USER and PASS.")
            return handler(arg) is not False
        finally:
            if verb in TRANSFERS:
                # REST lasts until a transfer command. A passive port serves
                # one (open_data takes it); one refused leaves it open until
                # the next PASV, as vsftpd does. Closing it would reset a
                # data connection the client may still be setting up (its
                # TLS handshake), before it reads the refusal.
                self.rest = 0

    # --- Paths ---

    def path(self, arg, follow=True):
        """(virtual path, local path) for arg. The folder holding it, and with
        follow the path itself, must resolve inside the root after symlinks."""
        vpath = resolve(self.cwd, arg)
        if vpath is None:
            raise FtpError(550, "Permission denied.")
        root = self.fake.root
        local = root if vpath == "/" else os.path.join(root, *vpath[1:].split("/"))
        for p in [os.path.dirname(local) if vpath != "/" else local] + ([local] if follow else []):
            if not self.fake.inside(os.path.realpath(p)):
                raise FtpError(550, "Permission denied.")
        return vpath, local

    def readable(self, arg, follow=True):
        vpath, local = self.path(arg, follow)
        if self.fake.drop_box(vpath):
            raise FtpError(550, "Permission denied.")
        return vpath, local

    # --- Data connections ---

    def listen(self):
        self.close_pasv()
        self.pasv = socket.create_server(("127.0.0.1", 0), backlog=1)
        return self.pasv.getsockname()[1]

    def close_pasv(self):
        if self.pasv is not None:
            self.pasv.close()
            self.pasv = None

    def open_data(self, preliminary):
        """Sends 150, then accepts the one connection the last PASV/EPSV offered."""
        listener, self.pasv = self.pasv, None
        if listener is None:
            raise FtpError(425, "Use PASV or EPSV first.")
        try:
            self.reply(150, preliminary)
            listener.settimeout(10)
            try:
                conn, _ = listener.accept()
            except OSError:
                raise FtpError(425, "Failed to establish connection.")
        finally:
            listener.close()
        conn.settimeout(30)
        if self.prot_p:
            try:
                conn = self.fake.data_ctx.wrap_socket(conn, server_side=True)
            except OSError:
                conn.close()
                raise FtpError(522, "TLS negotiation failed on the data connection.")
        return conn

    def transfer(self, preliminary, work):
        """Runs work(conn, limit) on a data connection; limit is the byte count
        a drop-data fault allows, after which the connection is reset."""
        fault = self.fault if self.fault and self.fault["action"] == "drop-data" else None
        conn = self.open_data(preliminary)
        try:
            work(conn, fault["bytes"] if fault else None)
        except OSError:
            abort_data(conn)
            raise FtpError(426, "Connection closed; transfer aborted.")
        if fault:
            abort_data(conn)
            raise FtpError(fault["code"] or 426, fault["text"] or "Connection closed; transfer aborted.")
        finish_data(conn)
        self.reply(226, "Transfer complete.")

    def send_lines(self, lines):
        data = "".join(line + "\r\n" for line in lines).encode("utf-8", "surrogateescape")
        self.transfer("Here comes the directory listing.",
                      lambda conn, limit: conn.sendall(data if limit is None else data[:limit]))

    # --- Login and TLS ---

    def needs_tls(self):
        return self.fake.tls == "explicit" and self.fake.require_tls and not self.tls

    def cmd_USER(self, arg):
        if self.needs_tls():
            raise FtpError(530, "Please login with TLS.")
        self.user, self.logged_in = arg, False
        self.reply(331, "Please specify the password.")

    def cmd_PASS(self, arg):
        if self.needs_tls():
            raise FtpError(530, "Please login with TLS.")
        if self.user is None:
            raise FtpError(503, "Login with USER first.")
        user, self.user = self.user, None
        if user not in self.fake.users or self.fake.users[user] != arg:
            raise FtpError(530, "Login incorrect.")
        self.logged_in, self.cwd = True, self.fake.home
        self.reply(230, "Login successful.")

    def cmd_AUTH(self, arg):
        if self.fake.tls == "none":
            raise FtpError(502, "Command not implemented.")
        if arg.upper() not in ("TLS", "SSL"):
            raise FtpError(504, "Unknown AUTH type.")
        if self.tls:
            raise FtpError(503, "Already using TLS.")
        self.reply(234, "Proceed with negotiation.")
        # Anything pipelined behind AUTH came in the clear: never act on it.
        self.buf = b""
        self.start_tls()
        # RFC 4217: AUTH resets the session's login and protection state.
        self.user, self.logged_in, self.pbsz, self.prot_p = None, False, False, False

    def cmd_PBSZ(self, arg):
        if self.fake.tls == "none":
            raise FtpError(502, "Command not implemented.")
        if not self.tls:
            raise FtpError(503, "PBSZ needs a secure control connection.")
        self.pbsz = True
        self.reply(200, "PBSZ=0")

    def cmd_PROT(self, arg):
        if self.fake.tls == "none":
            raise FtpError(502, "Command not implemented.")
        if not self.tls or not self.pbsz:
            raise FtpError(503, "PROT needs AUTH and PBSZ first.")
        level = arg.upper()
        if level in ("C", "P"):
            self.prot_p = level == "P"
            return self.reply(200, "PROT now " + ("Private." if self.prot_p else "Clear."))
        if level in ("S", "E"):
            raise FtpError(536, "PROT level not supported.")
        raise FtpError(504, "Unrecognised PROT type.")

    # --- Session ---

    def cmd_FEAT(self, arg):
        fake, on = self.fake, self.fake.features
        lines = (["AUTH TLS"] if fake.tls == "explicit" else []) + (["PBSZ", "PROT"] if fake.tls != "none" else [])
        lines += ["EPSV"] * on["EPSV"] + ["MDTM"] * on["MDTM"] + ["MFMT"] * on["MFMT"]
        lines += ["MLST " + MLST_FACTS] * (fake.listing == "mlsd")
        lines += ["REST STREAM"] * on["REST"] + ["SIZE"] * on["SIZE"] + ["TVFS"] + ["UTF8"] * on["UTF8"]
        self.multiline(211, "Features:", lines, "End")

    def cmd_OPTS(self, arg):
        if arg.upper() in ("UTF8 ON", "UTF8") and self.fake.features["UTF8"]:
            return self.reply(200, "Always in UTF8 mode.")
        raise FtpError(501, "Option not understood.")

    def cmd_SYST(self, arg):
        self.reply(215, "Windows_NT" if self.fake.listing == "windows" else "UNIX Type: L8")

    def cmd_NOOP(self, arg):
        self.reply(200, "NOOP ok.")

    def cmd_ABOR(self, arg):
        # Commands run one at a time, so a transfer has always ended by now.
        self.reply(225, "No transfer to abort.")

    def cmd_QUIT(self, arg):
        self.reply(221, "Goodbye.")
        return False

    def cmd_TYPE(self, arg):
        kind = arg.upper().split()
        if kind in (["A"], ["A", "N"]):
            return self.reply(200, "Switching to ASCII mode.")
        if kind in (["I"], ["L", "8"]):
            return self.reply(200, "Switching to Binary mode.")
        raise FtpError(504, "Unrecognised TYPE command.")

    def cmd_MODE(self, arg):
        if arg.upper() != "S":
            raise FtpError(504, "Bad MODE command.")
        self.reply(200, "Mode set to S.")

    def cmd_STRU(self, arg):
        if arg.upper() != "F":
            raise FtpError(504, "Bad STRU command.")
        self.reply(200, "Structure set to F.")

    def cmd_PASV(self, arg):
        port = self.listen()
        self.reply(227, f"Entering Passive Mode (127,0,0,1,{port >> 8},{port & 255}).")

    def cmd_EPSV(self, arg):
        if arg.upper() == "ALL":
            return self.reply(200, "EPSV ALL ok.")
        if arg not in ("", "1"):
            raise FtpError(522, "Network protocol not supported, use (1)")
        self.reply(229, f"Entering Extended Passive Mode (|||{self.listen()}|)")

    def cmd_PORT(self, arg):
        raise FtpError(502, "Active mode is not supported; use PASV or EPSV.")

    cmd_EPRT = cmd_PORT

    # --- Folders ---

    def cmd_PWD(self, arg):
        self.reply(257, '"%s" is the current directory' % self.cwd.replace('"', '""'))

    cmd_XPWD = cmd_PWD

    def cmd_CWD(self, arg):
        vpath, local = self.path(arg)
        if not os.path.isdir(local):
            raise FtpError(550, "Failed to change directory.")
        self.cwd = vpath
        self.reply(250, "Directory successfully changed.")

    def cmd_CDUP(self, arg):
        self.cwd = posixpath.dirname(self.cwd)  # the root's parent is the root, as in a chroot
        self.reply(250, "Directory successfully changed.")

    def cmd_MKD(self, arg):
        vpath, local = self.path(arg)
        try:
            os.mkdir(local)
        except OSError:
            raise FtpError(550, "Create directory operation failed.")
        self.reply(257, '"%s" created' % vpath.replace('"', '""'))

    def cmd_RMD(self, arg):
        vpath, local = self.path(arg, follow=False)
        try:
            if vpath == "/" or os.path.islink(local):
                raise OSError
            os.rmdir(local)
        except OSError:
            raise FtpError(550, "Remove directory operation failed.")
        self.reply(250, "Remove directory operation successful.")

    def listing(self, arg):
        """(is a folder, [(name, local path, lstat)]) for a listing; a file lists itself."""
        vpath, local = self.readable(arg)
        try:
            st = os.stat(local)
        except OSError:
            raise FtpError(550, "No such file or directory.")
        if not stat.S_ISDIR(st.st_mode):
            return False, [(arg or posixpath.basename(vpath), local, os.lstat(local))]
        rows = []
        for name in sorted(os.listdir(local)):
            try:
                rows.append((name, os.path.join(local, name), os.lstat(os.path.join(local, name))))
            except OSError:
                pass
        return True, rows

    def cmd_LIST(self, arg):
        _, rows = self.listing(strip_options(arg))
        if self.fake.listing != "windows":
            now = time.time()
            return self.send_lines([unix_line(n, local, st, now) for n, local, st in rows])
        lines = []
        for name, local, st in rows:
            if stat.S_ISLNK(st.st_mode):
                # IIS shows what a link points at; skip links that leave the root or dangle.
                try:
                    if not self.fake.inside(os.path.realpath(local)):
                        continue
                    st = os.stat(local)
                except OSError:
                    continue
            lines.append(windows_line(name, st))
        self.send_lines(lines)

    def cmd_NLST(self, arg):
        _, rows = self.listing(strip_options(arg))
        self.send_lines([name for name, _, _ in rows])

    def cmd_MLSD(self, arg):
        vpath, local = self.readable(arg)
        if not os.path.isdir(local):
            raise FtpError(501, "Not a directory.")
        _, rows = self.listing(arg)
        parent = local if vpath == "/" else os.path.dirname(local)
        lines = [mlsx_facts(os.stat(local), local, "cdir") + " .",
                 mlsx_facts(os.stat(parent), parent, "pdir") + " .."]
        extra = ["type=file;size=5;modify=20260101000000;perm=adfrw; " + name
                 for name in self.fake.extra_names.get(vpath, [])]
        extra += ["type=OS.unix=slink;modify=20260101000000; " + name
                  for name in self.fake.extra_links.get(vpath, [])]
        self.send_lines(lines + [mlsx_facts(st, path) + " " + name for name, path, st in rows] + extra)

    def cmd_MLST(self, arg):
        vpath, local = self.readable(arg)
        try:
            st = os.lstat(local)
        except OSError:
            raise FtpError(550, "No such file or directory.")
        self.multiline(250, "Listing " + vpath, [mlsx_facts(st, local) + " " + vpath], "End")

    # --- Files ---

    def regular_file(self, arg):
        vpath, local = self.path(arg)
        if not os.path.isfile(local):
            raise FtpError(550, "Could not get file information.")
        return vpath, local

    def cmd_SIZE(self, arg):
        _, local = self.regular_file(arg)
        self.reply(213, str(os.path.getsize(local)))

    def cmd_MDTM(self, arg):
        _, local = self.regular_file(arg)
        self.reply(213, stamp(os.path.getmtime(local)))

    def cmd_MFMT(self, arg):
        value, _, target = arg.partition(" ")
        try:
            t = parse_stamp(value)
        except ValueError:
            raise FtpError(501, "Bad time value.")
        vpath, local = self.path(target)
        try:
            os.utime(local, (os.stat(local).st_atime, t))
        except OSError:
            raise FtpError(550, "Could not set the modification time.")
        self.reply(213, f"Modify={value}; {vpath}")

    def cmd_SITE(self, arg):
        words = arg.split(" ", 2)
        if words[0].upper() != "CHMOD" or len(words) != 3:
            raise FtpError(500, "Unknown SITE command.")
        try:
            mode = int(words[1], 8)
            if not 0 <= mode <= 0o7777:
                raise ValueError
        except ValueError:
            raise FtpError(501, "Bad SITE CHMOD mode.")
        _, local = self.path(words[2])
        try:
            os.chmod(local, mode)
        except OSError:
            raise FtpError(550, "SITE CHMOD command failed.")
        self.reply(200, "SITE CHMOD command ok.")

    def cmd_REST(self, arg):
        if not arg.isdigit():
            raise FtpError(501, "Bad REST value.")
        self.rest = int(arg)
        self.reply(350, f"Restart position accepted ({self.rest}).")

    def cmd_RETR(self, arg):
        offset = self.rest
        vpath, local = self.readable(arg)
        try:
            if not os.path.isfile(local):
                raise OSError
            f = open(local, "rb")
        except OSError:
            raise FtpError(550, "Failed to open file.")
        with f:
            size = os.fstat(f.fileno()).st_size
            if offset > size:
                raise FtpError(554, "Invalid REST offset.")
            f.seek(offset)

            def work(conn, limit):
                left = limit
                while left is None or left > 0:
                    chunk = f.read(65536 if left is None else min(65536, left))
                    if not chunk:
                        break
                    conn.sendall(chunk)
                    left = None if left is None else left - len(chunk)

            # The byte count in the 150 is how many clients (curl) know a read was short.
            self.transfer(f"Opening BINARY mode data connection for {posixpath.basename(vpath)} "
                          f"({size - offset} bytes).", work)

    def cmd_STOR(self, arg):
        self.store(arg, append=False)

    def cmd_APPE(self, arg):
        self.store(arg, append=True)

    def store(self, arg, append):
        offset = 0 if append else self.rest
        vpath, local = self.path(arg)
        if vpath == "/" or os.path.isdir(local) or not os.path.isdir(os.path.dirname(local)):
            raise FtpError(553, "Could not create file.")
        if offset:
            if not self.fake.rest_stor:
                raise FtpError(550, "Resuming uploads is not allowed.")
            if offset > (os.path.getsize(local) if os.path.isfile(local) else 0):
                raise FtpError(554, "Invalid REST offset.")
        try:
            # A resumed upload overwrites from the offset and keeps what follows.
            f = open(local, "ab" if append else "r+b" if offset else "wb")
        except OSError:
            raise FtpError(553, "Could not create file.")
        # A faulty disk or server: keeps only the first bytes, yet says 226.
        keep = self.fault["bytes"] if self.fault and self.fault["action"] == "short-store" else None
        with f:
            f.seek(offset)

            def work(conn, limit):
                got = 0
                try:
                    while limit is None or got < limit:
                        chunk = conn.recv(65536 if limit is None else min(65536, limit - got))
                        if not chunk:
                            break
                        f.write(chunk if keep is None else chunk[:max(0, keep - got)])
                        got += len(chunk)
                finally:
                    f.flush()  # before the 226 or 426, so a test reading the file sees it all

            self.transfer("Ok to send data.", work)

    def cmd_DELE(self, arg):
        _, local = self.readable(arg, follow=False)
        try:
            if os.path.isdir(local) and not os.path.islink(local):
                raise OSError
            os.remove(local)
        except OSError:
            raise FtpError(550, "Delete operation failed.")
        self.reply(250, "Delete operation successful.")

    def cmd_RNFR(self, arg):
        _, local = self.readable(arg, follow=False)
        if not os.path.lexists(local):
            raise FtpError(550, "RNFR command failed.")
        self.rnfr = local
        self.reply(350, "Ready for RNTO.")

    def cmd_RNTO(self, arg):
        source, self.rnfr = self.rnfr, None
        if source is None:
            raise FtpError(503, "RNFR required first.")
        _, local = self.path(arg, follow=False)
        if os.path.lexists(local) and not self.fake.rename_overwrite:
            raise FtpError(550, "Rename failed: the target exists.")
        try:
            os.replace(source, local)
        except OSError:
            raise FtpError(550, "Rename failed.")
        self.reply(250, "Rename successful.")


# --- Control API -----------------------------------------------------------

class ControlHandler(BaseHTTPRequestHandler):
    """GET log, POST reset-log, POST faults (one or a list, appended), GET state."""
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_GET(self):
        self.control()

    do_POST = do_GET

    def json_reply(self, status, value):
        body = json.dumps(value).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def control(self):
        fake, method = self.server.fake, self.command
        name = self.path.partition("?")[0]
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        try:
            data = json.loads(body) if body else None
            if method == "GET" and name == "/__fake/log":
                with fake.lock:
                    return self.json_reply(200, [dict(e) for e in fake.log])
            if method == "POST" and name == "/__fake/reset-log":
                with fake.lock:
                    fake.log.clear()
                return self.json_reply(200, {})
            if method == "GET" and name == "/__fake/state":
                with fake.lock:
                    return self.json_reply(200, {"connections": fake.open, "maxSeen": fake.max_seen})
            if method == "POST" and name == "/__fake/faults":
                added = []
                for f in data if isinstance(data, list) else [data]:
                    fault = {"cmd": (f.get("cmd") or "*").upper(), "path": f.get("path"),
                             "after": int(f.get("after", 0)), "times": int(f.get("times", 1)),
                             "action": f.get("action", "reply"),
                             "code": int(f["code"]) if f.get("code") is not None else None,
                             "text": f.get("text"), "bytes": int(f.get("bytes", 0)),
                             "delay": float(f.get("delay", 0)), "seen": 0, "fired": 0}
                    if fault["action"] not in ACTIONS:
                        raise ValueError(f"unknown action in {f}")
                    added.append(fault)
                with fake.lock:
                    fake.faults.extend(added)
                return self.json_reply(200, {"queued": len(added)})
        except (KeyError, ValueError, TypeError, AttributeError) as e:
            return self.json_reply(400, {"error": f"{type(e).__name__}: {e}"})
        self.json_reply(404, {"error": f"no control endpoint {method} {name}"})


class ControlServer(ThreadingHTTPServer):
    def handle_error(self, request, client_address):
        if not isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
            super().handle_error(request, client_address)


def watch_stdin():
    # The parent test holds our stdin; EOF means it finished or died.
    try:
        while os.read(0, 65536):
            pass
    except OSError:
        pass
    os._exit(0)


# --- Self-test with Python's ftplib -------------------------------------------

class ImplicitFTP_TLS(ftplib.FTP_TLS):
    """ftplib has no implicit FTPS: wrap the socket before the greeting."""

    def connect(self, host, port, timeout=10):
        self.host, self.port, self.timeout = host, port, timeout
        self.sock = self.context.wrap_socket(socket.create_connection((host, port), timeout),
                                             server_hostname=host)
        self.af = self.sock.family
        self.file = self.sock.makefile("r", encoding=self.encoding)
        self.welcome = self.getresp()
        return self.welcome


def self_test():
    tmp = tempfile.mkdtemp(prefix="fakeftp-")
    cert, key = os.path.join(tmp, "cert.pem"), os.path.join(tmp, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                    "-nodes", "-keyout", key, "-out", cert, "-days", "2", "-subj", "/CN=127.0.0.1",
                    "-addext", "subjectAltName=IP:127.0.0.1"], check=True, capture_output=True)
    root, outside = os.path.join(tmp, "root"), os.path.join(tmp, "outside")
    for d in ("home/ana", "public", "releases/2026-12-24", "incoming", "outside"):
        os.makedirs(os.path.join(root, d) if d != "outside" else outside, exist_ok=True)
    with open(os.path.join(outside, "secret.txt"), "w") as f:
        f.write("secret")
    old = os.path.join(root, "old.html")
    with open(old, "wb") as f:
        f.write(b"x" * 18342)
    os.chmod(old, 0o644)
    old_t = datetime(2025, 12, 24, 12, 0, tzinfo=timezone.utc).timestamp()
    os.utime(old, (old_t, old_t))
    os.symlink("releases/2026-12-24", os.path.join(root, "current"))
    recent = int(time.time()) - 86400
    os.utime(os.path.join(root, "current"), (recent, recent), follow_symlinks=False)
    os.symlink(outside, os.path.join(root, "escape"))
    home = os.path.join(root, "home/ana")

    def serve(**over):
        cfg = {"root": root, "home": "/home/ana", "users": [{"user": "ana", "password": "s3cret"}],
               "cert": cert, "key": key}
        cfg.update(over)
        fake = FakeFtp(cfg)
        return fake.start()

    def api(port, method, name, value=None):
        req = urllib.request.Request(f"http://127.0.0.1:{port}/__fake/{name}", method=method,
                                     data=None if value is None else json.dumps(value).encode())
        with urllib.request.urlopen(req, timeout=5) as r:
            return json.loads(r.read())

    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname, ctx.verify_mode = False, ssl.CERT_NONE

    def client(port, kind=ftplib.FTP_TLS, login=True):
        c = kind(context=ctx, timeout=10) if kind is not ftplib.FTP else ftplib.FTP(timeout=10)
        c.connect("127.0.0.1", port)
        if login:
            c.login("ana", "s3cret")
            if kind is not ftplib.FTP:
                c.prot_p()
        return c

    def retr(c, cmd, rest=None):
        out = io.BytesIO()
        c.retrbinary(cmd, out.write, rest=rest)
        return out.getvalue()

    def lines(c, cmd):
        out = []
        c.retrlines(cmd, out.append)
        return out

    def refused(code, fn):
        try:
            fn()
        except (ftplib.error_perm, ftplib.error_temp) as e:
            assert str(e).startswith(str(code)), f"expected {code}, got {e}"
            return
        raise AssertionError(f"expected {code}, but it succeeded")

    def disk(name):
        with open(os.path.join(home, name), "rb") as f:
            return f.read()

    failures = []

    def check(name, fn):
        try:
            fn()
            print(f"ok    {name}")
        except Exception as e:
            failures.append(name)
            print(f"FAIL  {name}: {type(e).__name__}: {e}")

    ftp, control = serve()
    blob = os.urandom(300_000)

    def explicit_login():
        api(control, "POST", "reset-log")
        c = client(ftp)
        assert c.pwd() == "/home/ana"
        c.quit()
        log = [e for e in api(control, "GET", "log") if "cmd" in e]
        got = [(e["cmd"], e["arg"], e["tls"], e["reply"]) for e in log]
        assert got[:5] == [("AUTH", "TLS", False, 234), ("USER", "ana", True, 331), ("PASS", "***", True, 230),
                           ("PBSZ", "0", True, 200), ("PROT", "P", True, 200)], got

    def mlsd():
        c = client(ftp)
        facts = dict(c.mlsd("/"))
        assert facts["old.html"]["type"] == "file" and facts["old.html"]["size"] == "18342", facts
        assert facts["old.html"]["modify"] == "20251224120000" and facts["old.html"]["unix.mode"] == "0644"
        assert facts["public"]["type"] == "dir" and facts["."]["type"] == "cdir"
        assert facts["current"]["type"] == "OS.unix=slink:releases/2026-12-24", facts["current"]
        reply = c.sendcmd("MLST /old.html")
        assert reply.splitlines()[1].startswith(" type=file;size=18342;modify=20251224120000;"), reply
        assert reply.splitlines()[1].endswith(" /old.html") and reply.endswith("250 End"), reply
        c.quit()

    def unix_listing(port):
        c = client(port)
        out = lines(c, "LIST -la /")
        c.quit()
        tm = time.gmtime(recent)
        when = f"{time.strftime('%b', tm)} {tm.tm_mday:2d} {tm.tm_hour:02d}:{tm.tm_min:02d}"
        assert "-rw-r--r--    1 ftp      ftp         18342 Dec 24  2025 old.html" in out, out
        assert f"lrwxrwxrwx    1 ftp      ftp            19 {when} current -> releases/2026-12-24" in out, out
        assert any(re.fullmatch(r"drwxr-xr-x +\d+ ftp      ftp +\d+ \w{3} [ \d]\d \d\d:\d\d public", s) for s in out), out

    def unix_style():
        port = serve(listing="unix")[0]
        unix_listing(port)
        c = client(port)
        refused(500, lambda: c.sendcmd("MLSD"))
        assert "MLST" not in c.sendcmd("FEAT")
        c.quit()

    def windows_style():
        c = client(serve(listing="windows")[0])
        assert c.sendcmd("SYST") == "215 Windows_NT"
        out = lines(c, "LIST /")
        assert "12-24-25  12:00PM                18342 old.html" in out, out
        assert any(re.fullmatch(r"\d\d-\d\d-\d\d  \d\d:\d\d[AP]M       <DIR>          public", s) for s in out), out
        assert any(s.endswith("<DIR>          current") for s in out), out
        refused(500, lambda: c.sendcmd("MLSD"))
        c.quit()

    def stor_retr_rest():
        c = client(ftp)
        c.storbinary("STOR blob.bin", io.BytesIO(blob))
        assert disk("blob.bin") == blob and retr(c, "RETR blob.bin") == blob
        assert retr(c, "RETR blob.bin", rest=1000) == blob[1000:]
        c.storbinary("APPE blob.bin", io.BytesIO(b"tail"))
        assert disk("blob.bin") == blob + b"tail"
        c.storbinary("STOR r.txt", io.BytesIO(b"aaaaaaaaaa"))
        c.storbinary("STOR r.txt", io.BytesIO(b"XYZ"), rest=4)
        assert disk("r.txt") == b"aaaaXYZaaa", disk("r.txt")
        c.storbinary("STOR name with spaces ü.txt", io.BytesIO(b"hi"))
        assert disk("name with spaces ü.txt") == b"hi"
        c.quit()

    def rename(overwrite):
        def run():
            c = client(serve(renameOverwrite=overwrite)[0])
            c.storbinary("STOR a.txt", io.BytesIO(b"A"))
            c.storbinary("STOR b.txt", io.BytesIO(b"B"))
            if overwrite:
                c.rename("a.txt", "b.txt")
                assert disk("b.txt") == b"A" and not os.path.exists(os.path.join(home, "a.txt"))
            else:
                refused(550, lambda: c.rename("a.txt", "b.txt"))
                assert disk("a.txt") == b"A" and disk("b.txt") == b"B"
                c.delete("a.txt")
            refused(503, lambda: c.sendcmd("RNTO c.txt"))
            c.quit()
        return run

    def folders_and_files():
        c = client(ftp)
        assert c.mkd("new dir") == "/home/ana/new dir" and os.path.isdir(os.path.join(home, "new dir"))
        c.storbinary("STOR new dir/f", io.BytesIO(b"f"))
        refused(550, lambda: c.rmd("new dir"))
        refused(550, lambda: c.delete("new dir"))
        c.delete("new dir/f")
        c.rmd("new dir")
        assert not os.path.exists(os.path.join(home, "new dir"))
        c.cwd("/")
        assert c.size("old.html") == 18342 and c.sendcmd("MDTM old.html") == "213 20251224120000"
        c.cwd("/home/ana")
        assert c.sendcmd("MFMT 20200102030405 blob.bin") == "213 Modify=20200102030405; /home/ana/blob.bin"
        assert os.path.getmtime(os.path.join(home, "blob.bin")) == datetime(2020, 1, 2, 3, 4, 5, tzinfo=timezone.utc).timestamp()
        c.sendcmd("SITE CHMOD 600 blob.bin")
        assert stat.S_IMODE(os.stat(os.path.join(home, "blob.bin")).st_mode) == 0o600
        refused(501, lambda: c.sendcmd("SIZE a\0b"))
        refused(502, lambda: c.sendcmd("PORT 127,0,0,1,4,1"))
        refused(500, lambda: c.sendcmd("XYZZY"))
        c.sendcmd("CDUP")
        assert c.pwd() == "/home"
        refused(550, lambda: c.cwd("../.."))
        refused(550, lambda: c.size("/escape/secret.txt"))
        refused(550, lambda: retr(c, "RETR /escape/secret.txt"))
        c.quit()

    def implicit():
        port, ctl = serve(tls="implicit")
        c = client(port, ImplicitFTP_TLS)
        assert "AUTH" not in c.sendcmd("FEAT") and retr(c, "RETR /old.html") == b"x" * 18342
        c.quit()
        assert all(e["tls"] for e in api(ctl, "GET", "log") if "cmd" in e)

    def max_connections():
        port, ctl = serve(maxConnections=2)
        first, second = client(port), client(port)
        refused(421, lambda: client(port, login=False))
        assert api(ctl, "GET", "state") == {"connections": 2, "maxSeen": 2}
        assert [e["event"] for e in api(ctl, "GET", "log") if "event" in e].count("refused") == 1
        first.quit()
        for _ in range(100):
            if api(ctl, "GET", "state")["connections"] == 1:
                break
            time.sleep(0.02)
        client(port).quit()
        second.quit()

    def upload_only():
        c = client(serve(uploadOnly=["/incoming"])[0])
        c.storbinary("STOR /incoming/drop.bin", io.BytesIO(b"drop"))
        with open(os.path.join(root, "incoming/drop.bin"), "rb") as f:
            assert f.read() == b"drop"
        refused(550, lambda: lines(c, "LIST /incoming"))
        refused(550, lambda: retr(c, "RETR /incoming/drop.bin"))
        refused(550, lambda: c.sendcmd("RNFR /incoming/drop.bin"))
        refused(550, lambda: c.delete("/incoming/drop.bin"))
        c.quit()

    def faults():
        port, ctl = serve()
        api(ctl, "POST", "faults", [{"cmd": "SIZE", "after": 1, "action": "reply", "code": 451, "text": "Busy."},
                                    {"cmd": "MDTM", "action": "slow", "delay": 0.4},
                                    {"cmd": "RETR", "path": "blob", "action": "drop-data", "bytes": 1000},
                                    {"cmd": "STOR", "path": "cut.bin", "action": "drop-data", "bytes": 5000},
                                    {"cmd": "NOOP", "action": "drop"}])
        c = client(port)
        c.size("blob.bin")
        refused(451, lambda: c.size("blob.bin"))
        c.size("blob.bin")  # times defaults to 1
        began = time.time()
        c.sendcmd("MDTM blob.bin")
        assert time.time() - began >= 0.4
        # The reset data sockets are read and written on another thread: a reset
        # leaves OpenSSL's per-thread error queue dirty, and Python then reports
        # the next control read as reset too.
        def on_thread(fn):
            result = []
            t = threading.Thread(target=lambda: result.append(fn()))
            t.start()
            t.join()
            return result[0]

        def read_until_reset(conn):
            got = b""
            try:
                while data := conn.recv(8192):
                    got += data
            except ConnectionResetError:
                return got, True
            finally:
                conn.close()
            return got, False

        def write_until_reset(conn):
            try:
                conn.sendall(os.urandom(200_000))
                conn.unwrap()
            except OSError:
                pass
            conn.close()

        got, reset = on_thread(lambda conn=c.transfercmd("RETR blob.bin"): read_until_reset(conn))
        refused(426, c.voidresp)
        assert got == blob[:1000] and reset, (len(got), reset)
        on_thread(lambda conn=c.transfercmd("STOR cut.bin"): write_until_reset(conn))
        refused(426, c.voidresp)
        assert len(disk("cut.bin")) == 5000, len(disk("cut.bin"))
        try:
            c.voidcmd("NOOP")
            raise AssertionError("NOOP was answered")
        except (EOFError, OSError):
            pass
        log = api(ctl, "GET", "log")
        assert any(e.get("cmd") == "NOOP" and e["reply"] is None for e in log)

    def no_tls():
        port, ctl = serve(tls="none")
        c = client(port, login=False)
        refused(502, c.login)
        log = api(ctl, "GET", "log")
        assert not any(e.get("cmd") in ("USER", "PASS") for e in log), log
        assert any(e.get("cmd") == "AUTH" and e["reply"] == 502 for e in log), log
        plain = client(port, ftplib.FTP)
        assert "AUTH" not in plain.sendcmd("FEAT") and plain.pwd() == "/home/ana"
        plain.quit()

    def require_tls():
        port, ctl = serve(requireTls=True)
        c = client(port, ftplib.FTP, login=False)
        refused(530, lambda: c.sendcmd("USER ana"))
        refused(530, lambda: c.sendcmd("PASS s3cret"))
        c.quit()
        log = [e for e in api(ctl, "GET", "log") if e.get("cmd") in ("USER", "PASS")]
        assert [(e["cmd"], e["arg"], e["tls"], e["reply"]) for e in log] == \
            [("USER", "ana", False, 530), ("PASS", "***", False, 530)], log
        client(port).quit()

    def no_epsv():
        c = client(serve(features={"EPSV": False, "MFMT": False})[0])
        refused(500, lambda: c.sendcmd("EPSV"))
        refused(500, lambda: c.sendcmd("MFMT 20200102030405 blob.bin"))
        feat = c.sendcmd("FEAT")
        assert "EPSV" not in feat and "MFMT" not in feat and "SIZE" in feat
        assert "old.html" in " ".join(lines(c, "NLST /"))
        c.quit()

    def no_rest_stor():
        c = client(serve(restStor=False)[0])
        refused(550, lambda: c.storbinary("STOR r.txt", io.BytesIO(b"XYZ"), rest=4))
        c.quit()

    def concurrent():
        port, ctl = serve()
        clients = [client(port) for _ in range(3)]
        assert api(ctl, "GET", "state")["maxSeen"] == 3
        for c in clients:
            c.quit()

    try:
        for name, fn in [("explicit TLS login, PROT P, log", explicit_login), ("MLSD and MLST", mlsd),
                         ("LIST, Unix style (mlsd listing)", lambda: unix_listing(ftp)),
                         ("LIST, vsftpd style, no MLSD", unix_style), ("LIST, IIS style", windows_style),
                         ("STOR, RETR, REST+RETR, APPE, REST+STOR", stor_retr_rest),
                         ("RNFR/RNTO with renameOverwrite", rename(True)),
                         ("RNFR/RNTO without renameOverwrite", rename(False)),
                         ("MKD, RMD, DELE, SIZE, MDTM, MFMT, SITE CHMOD, paths", folders_and_files),
                         ("implicit TLS", implicit), ("maxConnections gives 421", max_connections),
                         ("uploadOnly", upload_only), ("faults: reply, slow, drop-data, drop", faults),
                         ("tls none: AUTH fails, no PASS", no_tls), ("requireTls", require_tls),
                         ("EPSV and MFMT off", no_epsv), ("restStor false", no_rest_stor),
                         ("concurrent connections", concurrent)]:
            check(name, fn)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        sys.exit(f"self-test failed: {len(failures)} check(s)")
    print("self-test passed")


def main():
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    if len(sys.argv) != 2:
        sys.exit("usage: fakeftp.py CONFIG.json | --self-test")
    with open(sys.argv[1]) as f:
        fake = FakeFtp(json.load(f))
    ftp, control = fake.start()
    print(json.dumps({"ftp": ftp, "control": control}), flush=True)
    watch_stdin()


if __name__ == "__main__":
    main()
