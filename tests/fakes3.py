#!/usr/bin/env python3
"""A fake Amazon S3 / Cloudflare R2 server for Airlift's tests.

Its main job is to check every request's AWS Signature Version 4 on its own.
The checker is written from AWS's documentation (sig-v4-header-based-auth and
sigv4-query-string-auth), never from the app's signer, so that a mistake in
one cannot be mirrored in the other.

    python3 -I tests/fakes3.py CONFIG.json   # prints the port, serves until stdin closes
    python3 tests/fakes3.py --self-test      # AWS's five published signature examples

The control API (no auth) lives under /__fake/; see Handler.control.
"""

import base64
import email.message
import email.utils
import hashlib
import hmac
import json
import os
import re
import secrets
import socket
import sys
import threading
import time
import xml.etree.ElementTree as ET
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from itertools import islice
from types import SimpleNamespace
from urllib.parse import quote, unquote, unquote_to_bytes
from xml.sax.saxutils import escape

NS = "http://s3.amazonaws.com/doc/2006-03-01/"
EMPTY_SHA256 = hashlib.sha256(b"").hexdigest()
MAX_SKEW = 15 * 60
OPS = {"ListBuckets", "HeadBucket", "ListObjectsV2", "ListMultipartUploads", "HeadObject",
       "GetObject", "PutObject", "CopyObject", "CreateMultipartUpload", "UploadPart",
       "UploadPartCopy", "ListParts", "CompleteMultipartUpload", "AbortMultipartUpload",
       "DeleteObject", "DeleteObjects", "*"}
ACTIONS = {"status", "error-in-200", "slow", "drop", "drop-mid-body", "corrupt"}
MALFORMED = ("The XML you provided was not well-formed or did not validate "
             "against our published schema.")


class S3Error(Exception):
    def __init__(self, status, code, message, extra=None, headers=()):
        super().__init__(message)
        self.status, self.code, self.message = status, code, message
        self.extra, self.headers = extra or {}, list(headers)


# --- Signature Version 4, from AWS's specification -------------------------

UNRESERVED = frozenset(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~")


def uri_encode(data, keep_slash):
    """AWS's UriEncode over bytes. Python's quote() differs on edge cases, so
    the spec recommends writing it by hand."""
    return "".join(chr(b) if b in UNRESERVED or (keep_slash and b == 0x2F) else "%%%02X" % b
                   for b in data)


def parse_query(raw_query):
    """Decoded (name, value) byte pairs. Only %XX is decoded: a '+' on the wire
    stays a plus, as AWS's signers never send '+' for a space."""
    pairs = []
    for piece in raw_query.split("&"):
        if piece:
            name, _, value = piece.partition("=")
            pairs.append((unquote_to_bytes(name), unquote_to_bytes(value)))
    return pairs


def canonical_query(pairs, drop=None):
    encoded = sorted((uri_encode(n, False), uri_encode(v, False)) for n, v in pairs if n != drop)
    return "&".join(f"{n}={v}" for n, v in encoded)


def canonical_header_value(headers, name):
    # Repeated headers join with commas; runs of spaces collapse to one.
    return ",".join(re.sub(" +", " ", v.strip()) for v in headers.get_all(name) or [])


def signing_key(secret, date, region):
    key = ("AWS4" + secret).encode()
    for part in (date, region, "s3", "aws4_request"):
        key = hmac.new(key, part.encode(), hashlib.sha256).digest()
    return key


def parse_amz_date(value):
    try:
        return datetime.strptime(value, "%Y%m%dT%H%M%SZ").replace(tzinfo=timezone.utc).timestamp()
    except (TypeError, ValueError):
        return None


def iso(ts):
    dt = datetime.fromtimestamp(ts, timezone.utc)
    return dt.strftime("%Y-%m-%dT%H:%M:%S.") + "%03dZ" % (dt.microsecond // 1000)


def authenticate(fake, method, raw_path, raw_query, headers, body, bucket, now, info):
    """Verifies a request's SigV4 (header or presigned) and returns its
    credential, or raises S3Error with the code real S3 would send. Fills info with the
    region and signed headers as soon as they are known, for the request log."""
    pairs = parse_query(raw_query)
    query = {n.decode("utf-8", "replace"): v.decode("utf-8", "replace") for n, v in pairs}
    authz = headers.get("Authorization")
    presigned = "X-Amz-Algorithm" in query or "X-Amz-Signature" in query
    if authz and presigned:
        raise S3Error(400, "InvalidArgument", "Only one auth mechanism allowed; only the "
                      "X-Amz-Algorithm query parameter or the Authorization header should be specified")
    if presigned:
        malformed_code, malformed_status = "AuthorizationQueryParametersError", 400
        need = ("X-Amz-Algorithm", "X-Amz-Credential", "X-Amz-Date", "X-Amz-Expires",
                "X-Amz-SignedHeaders", "X-Amz-Signature")
        if any(n not in query for n in need):
            raise S3Error(400, malformed_code, "Query-string authentication version 4 requires the "
                          "X-Amz-Algorithm, X-Amz-Credential, X-Amz-Signature, X-Amz-Date, "
                          "X-Amz-SignedHeaders, and X-Amz-Expires parameters.")
        algo, cred, amz_date, signed, sig = (query[n] for n in
                                             ("X-Amz-Algorithm", "X-Amz-Credential", "X-Amz-Date",
                                              "X-Amz-SignedHeaders", "X-Amz-Signature"))
        payload_hash = "UNSIGNED-PAYLOAD"
        token = query.get("X-Amz-Security-Token")
    else:
        malformed_code, malformed_status = "AuthorizationHeaderMalformed", 400
        algo, _, rest = authz.strip().partition(" ")
        fields = {}
        for part in rest.split(","):
            k, _, v = part.strip().partition("=")
            fields[k] = v
        cred, signed, sig = fields.get("Credential"), fields.get("SignedHeaders"), fields.get("Signature")
        if algo == "AWS4-HMAC-SHA256" and None in (cred, signed, sig):
            raise S3Error(400, malformed_code, "The authorization header is malformed; it must name "
                          "Credential, SignedHeaders and Signature.")
        amz_date = headers.get("x-amz-date")
        payload_hash = headers.get("x-amz-content-sha256")
        token = headers.get("x-amz-security-token")
    if algo != "AWS4-HMAC-SHA256":
        raise S3Error(400, "InvalidArgument" if not presigned else malformed_code,
                      "Unsupported Authorization Type; only AWS4-HMAC-SHA256 is accepted.")

    scope = cred.split("/")
    if len(scope) != 5 or scope[3] != "s3" or scope[4] != "aws4_request":
        raise S3Error(malformed_status, malformed_code, "The credential is malformed; expecting "
                      "\"<YOUR-AKID>/YYYYMMDD/REGION/s3/aws4_request\".")
    access_key, cred_date, region = scope[:3]
    info["region"] = region
    names = signed.split(";") if signed else []
    info["signedHeaders"] = names
    credential = fake.creds.get(access_key)
    if credential is None:
        raise S3Error(403, "InvalidAccessKeyId", "The AWS Access Key Id you provided does not exist "
                      "in our records.", {"AWSAccessKeyId": access_key})
    if amz_date is None and not presigned:
        raise S3Error(403, "AccessDenied", "AWS authentication requires a valid Date or x-amz-date header")
    if payload_hash is None:
        raise S3Error(400, "InvalidRequest", "Missing required header for this request: x-amz-content-sha256")
    t = parse_amz_date(amz_date)
    if t is None:
        if presigned:
            raise S3Error(400, malformed_code, "X-Amz-Date must be in the ISO8601 Long Format \"yyyyMMdd'T'HHmmss'Z'\"")
        raise S3Error(403, "AccessDenied", "AWS authentication requires a valid Date or x-amz-date header")
    if cred_date != amz_date[:8]:
        raise S3Error(malformed_status, malformed_code, f"Invalid credential date \"{cred_date}\". "
                      "This date is not the same as X-Amz-Date: \"%s\"." % amz_date[:8])

    if presigned:
        try:
            expires = int(query["X-Amz-Expires"])
        except ValueError:
            expires = -1
        if not 1 <= expires <= 604800:
            raise S3Error(400, malformed_code, "X-Amz-Expires must be between 1 and 604800 seconds.")
        if now > t + expires:
            raise S3Error(403, "AccessDenied", "Request has expired",
                          {"X-Amz-Expires": expires, "Expires": iso(t + expires), "ServerTime": iso(now)})
        if t - now > MAX_SKEW:
            raise S3Error(403, "AccessDenied", "Request is not valid yet")
    elif abs(now - t) > MAX_SKEW:
        raise S3Error(403, "RequestTimeTooSkewed", "The difference between the request time and the "
                      "current time is too large.", {"RequestTime": amz_date, "ServerTime": iso(now),
                                                     "MaxAllowedSkewMilliseconds": MAX_SKEW * 1000})

    # The scope's region must be where the bucket lives (aws), or R2's 'auto'.
    # Real S3 words this per auth kind, and so does the fake.
    where = ("Error parsing the X-Amz-Credential parameter" if presigned
             else "The authorization header is malformed")
    if fake.flavor == "r2":
        if region not in ("auto", "us-east-1"):
            raise S3Error(400, malformed_code, f"{where}; the region '{region}' is wrong; "
                          "expecting 'auto'", {"Region": "auto"})
    elif bucket is not None and bucket in fake.regions and region != fake.regions[bucket]:
        real = fake.regions[bucket]
        raise S3Error(400, malformed_code, f"{where}; the region '{region}' is wrong; expecting "
                      f"'{real}'", {"Region": real}, [("x-amz-bucket-region", real)])

    wanted_token = credential.get("sessionToken")
    if wanted_token is not None or token is not None:
        if token != wanted_token:
            raise S3Error(403, "InvalidToken", "The provided token is malformed or otherwise invalid.")

    present = {k.lower() for k in headers.keys()}
    must_sign = {"host"} | {h for h in present if h.startswith("x-amz-") or h == "content-md5"}
    for name in sorted(must_sign - set(names)):
        raise S3Error(403, "AccessDenied", f"There were headers present in the request which were "
                      f"not signed: '{name}'", {"HeadersNotSigned": name})

    if payload_hash.startswith("STREAMING-"):
        raise S3Error(501, "NotImplemented", "Streaming (aws-chunked) uploads are not implemented "
                      "by the fake server.")
    is_hex = re.fullmatch(r"[0-9a-f]{64}", payload_hash) is not None
    if not is_hex and payload_hash != "UNSIGNED-PAYLOAD":
        raise S3Error(400, "InvalidArgument", "x-amz-content-sha256 must be UNSIGNED-PAYLOAD, or a "
                      "valid sha256 value.")

    # The canonical request is rebuilt from what arrived on the wire: the path
    # is decoded and re-encoded (never normalised), and the signed header
    # names are lowercased and sorted, so any canonicalisation slip shows up.
    sorted_names = sorted({n.lower() for n in names})
    canonical = "\n".join([
        method,
        uri_encode(unquote_to_bytes(raw_path), True),
        canonical_query(pairs, b"X-Amz-Signature" if presigned else None),
        "".join(f"{n}:{canonical_header_value(headers, n)}\n" for n in sorted_names),
        ";".join(sorted_names),
        payload_hash,
    ])
    # http.client decodes headers as Latin-1, so encoding back gives the wire bytes.
    canonical_bytes = canonical.encode("latin-1")
    string_to_sign = "\n".join(["AWS4-HMAC-SHA256", amz_date, f"{cred_date}/{region}/s3/aws4_request",
                                hashlib.sha256(canonical_bytes).hexdigest()])
    expected = hmac.new(signing_key(credential["secretKey"], cred_date, region),
                        string_to_sign.encode(), hashlib.sha256).hexdigest()
    if not hmac.compare_digest(expected, sig):
        raise S3Error(403, "SignatureDoesNotMatch", "The request signature we calculated does not "
                      "match the signature you provided. Check your key and signing method.",
                      {"AWSAccessKeyId": access_key, "StringToSign": string_to_sign,
                       "SignatureProvided": sig,
                       "CanonicalRequest": canonical_bytes.decode("utf-8", "replace")})
    if is_hex and hashlib.sha256(body).hexdigest() != payload_hash:
        raise S3Error(400, "XAmzContentSHA256Mismatch", "The provided 'x-amz-content-sha256' header "
                      "does not match what was computed.",
                      {"ClientComputedContentSHA256": payload_hash,
                       "S3ComputedContentSHA256": hashlib.sha256(body).hexdigest()})
    return SimpleNamespace(cred=credential, string_to_sign=string_to_sign, signature=expected)


# --- Storage -----------------------------------------------------------------

class Obj:
    __slots__ = ("data", "etag", "ctype", "meta", "mtime", "sha", "sse")

    def __init__(self, data, etag, ctype, meta, mtime):
        self.data, self.etag, self.ctype, self.meta, self.mtime = data, etag, ctype, meta, mtime
        self.sha = None
        # Server-side encryption as x-amz-server-side-encryption says it.
        self.sse = None


def md5_etag(data):
    return '"%s"' % hashlib.md5(data).hexdigest()


def wire_to_text(value):
    # Header values are kept as Latin-1 views of the wire bytes so they round-trip.
    return value.encode("latin-1").decode("utf-8", "replace")


def text_to_wire(value):
    return value.encode("utf-8").decode("latin-1")


def allowed(cred, bucket):
    buckets = cred.get("buckets", ["*"])
    return "*" in buckets or bucket in buckets


class FakeS3:
    def __init__(self, cfg):
        self.flavor = cfg.get("flavor", "aws")
        self.domain = (cfg.get("domain") or "").lower()
        self.min_part = int(cfg.get("minPartSize", 5 * 1024 * 1024))
        self.write_interval = float(cfg.get("sameKeyWriteInterval", 0) or 0)
        # MinIO started with --no-compat: a PUT without Content-MD5 gets a
        # random ETag, not its MD5.
        self.no_compat = bool(cfg.get("noCompat", False))
        # Real S3 pages listings at 1,000 keys; tests page sooner.
        self.page_size = int(cfg.get("pageSize", 1000))
        self.creds = {c["accessKey"]: c for c in cfg.get("credentials", [])}
        default_region = "auto" if self.flavor == "r2" else "us-east-1"
        self.regions = {b: (v or {}).get("region", default_region) for b, v in cfg.get("buckets", {}).items()}
        self.objects = {b: {} for b in self.regions}
        self.uploads = {}
        self.last_write = {}
        self.faults = []
        self.log = []
        self.offset = 0.0
        self.lock = threading.Lock()

    def now(self):
        return time.time() + self.offset

    def route(self, host, raw_path):
        """(bucket, key, virtual_hosted). The key is everything after
        '/bucket/', exactly, so '/media//a' is the key '/a'."""
        name = host.lower()
        name = name.partition("]")[0] + "]" if name.startswith("[") else name.rpartition(":")[0] or name
        path = unquote_to_bytes(raw_path).decode("utf-8", "replace")
        if self.domain and name.endswith("." + self.domain):
            return name[:-len(self.domain) - 1], path[1:], True
        if path in ("", "/"):
            return None, "", False
        bucket, _, key = path[1:].partition("/")
        return bucket, key, False

    def take_fault(self, op, key):
        with self.lock:
            for f in self.faults:
                if f["op"] not in ("*", op) or (f["key"] is not None and f["key"] not in key):
                    continue
                if f["seen"] < f["after"]:
                    f["seen"] += 1
                    continue
                if f["times"] < 0 or f["fired"] < f["times"]:
                    f["fired"] += 1
                    return f
        return None

    def check_write(self, bucket, key, headers, now):
        """Rate limit (R2) and If-None-Match: *. Call with the lock held."""
        last = self.last_write.get((bucket, key))
        if self.write_interval > 0 and last is not None and now - last < self.write_interval:
            raise S3Error(429, "TooManyRequests", "Reduce your rate of requests to the same object.")
        if headers.get("If-None-Match", "").strip() == "*" and key in self.objects[bucket]:
            raise S3Error(412, "PreconditionFailed", "At least one of the pre-conditions you "
                          "specified did not hold", {"Condition": "If-None-Match"})

    def store(self, bucket, key, obj):
        self.objects[bucket][key] = obj
        self.last_write[(bucket, key)] = obj.mtime


def classify(method, bucket, key, q, headers):
    copy = "x-amz-copy-source" in headers
    if bucket is None:
        return "ListBuckets" if method == "GET" else None
    if not key:
        if method == "HEAD":
            return "HeadBucket"
        if method == "GET" and "uploads" in q:
            return "ListMultipartUploads"
        if method == "GET" and q.get("list-type") == "2":
            return "ListObjectsV2"
        if method == "POST" and "delete" in q:
            return "DeleteObjects"
        return None
    if method == "HEAD":
        return "HeadObject"
    if method == "GET":
        return "ListParts" if "uploadId" in q else "GetObject"
    if method == "PUT":
        if "uploadId" in q or "partNumber" in q:
            return "UploadPartCopy" if copy else "UploadPart"
        return "CopyObject" if copy else "PutObject"
    if method == "POST":
        return "CreateMultipartUpload" if "uploads" in q else "CompleteMultipartUpload" if "uploadId" in q else None
    if method == "DELETE":
        return "AbortMultipartUpload" if "uploadId" in q else "DeleteObject"
    return None


def E(tag, value):
    return f"<{tag}>{escape(str(value), {chr(34): '&quot;'})}</{tag}>"


def error_xml(code, message, resource, extra=None):
    inner = E("Code", code) + E("Message", message)
    inner += "".join(E(k, v) for k, v in (extra or {}).items())
    inner += E("Resource", resource) + E("RequestId", "fake")
    return ('<?xml version="1.0" encoding="UTF-8"?>\n<Error>' + inner + "</Error>").encode()


def local(tag):
    return tag.rpartition("}")[2]


def child_text(elem, name):
    for c in elem:
        if local(c.tag) == name:
            return c.text or ""
    return None


def parse_xml(body):
    try:
        return ET.fromstring(body)
    except ET.ParseError:
        raise S3Error(400, "MalformedXML", MALFORMED)


# --- HTTP ----------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    # HTTP/1.1 gives keep-alive, and makes BaseHTTPRequestHandler answer
    # 'Expect: 100-continue' itself before the body is read.
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_GET(self):
        self.dispatch()

    do_HEAD = do_PUT = do_POST = do_DELETE = do_GET

    def read_body(self):
        if "chunked" in self.headers.get("Transfer-Encoding", "").lower():
            parts = []
            while True:
                size = int(self.rfile.readline(65537).split(b";")[0].strip(), 16)
                if size == 0:
                    while self.rfile.readline(65537) not in (b"\r\n", b"\n", b""):
                        pass
                    return b"".join(parts)
                parts.append(self.rfile.read(size))
                self.rfile.readline(3)
        length = int(self.headers.get("Content-Length") or 0)
        data = self.rfile.read(length) if length else b""
        if len(data) != length:
            raise ValueError("short body")
        return data

    def reply(self, status, body=b"", headers=(), ctype=None, cut=False):
        self.status = status
        self.send_response(status)
        self.send_header("x-amz-request-id", "fake")
        if ctype:
            self.send_header("Content-Type", ctype)
        for k, v in headers:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command == "HEAD" or not body:
            return
        if cut:
            self.wfile.write(memoryview(body)[:len(body) // 2])
            self.drop()
        else:
            self.wfile.write(body)

    def xml(self, root, inner, status=200, headers=()):
        doc = f'<?xml version="1.0" encoding="UTF-8"?>\n<{root} xmlns="{NS}">{inner}</{root}>'
        self.reply(status, doc.encode("utf-8"), headers, "application/xml")

    def json_reply(self, status, value):
        self.reply(status, json.dumps(value).encode(), ctype="application/json")

    def drop(self):
        self.close_connection = True
        try:
            self.connection.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def dispatch(self):
        self.fake = fake = self.server.fake
        self.status = None
        raw_path, _, raw_query = self.path.partition("?")
        try:
            self.body = self.read_body()
        except (ValueError, OSError):
            self.close_connection = True
            return
        bucket, key, vhost = fake.route(self.headers.get("Host", ""), raw_path)
        if not vhost and raw_path.startswith("/__fake/"):
            return self.control(raw_path[len("/__fake/"):])
        self.q = {n.decode("utf-8", "replace"): v.decode("utf-8", "replace") for n, v in parse_query(raw_query)}
        self.bucket, self.key = bucket, key
        op = classify(self.command, bucket, key, self.q, self.headers)
        try:
            part = int(self.q["partNumber"]) if "partNumber" in self.q else None
        except ValueError:
            part = None
        entry = {"op": op, "method": self.command, "path": raw_path, "query": raw_query,
                 "bucket": bucket, "key": key, "status": None, "auth": "none",
                 "signedHeaders": None, "region": None, "partNumber": part,
                 "time": time.time()}
        try:
            self.serve_s3(op, raw_path, raw_query, entry)
        except S3Error as e:
            self.reply(e.status, error_xml(e.code, e.message, raw_path, e.extra), e.headers, "application/xml")
        finally:
            entry["status"] = self.status
            with fake.lock:
                fake.log.append(entry)

    def serve_s3(self, op, raw_path, raw_query, entry):
        fake, q = self.fake, self.q
        if "X-Amz-Algorithm" in q or "X-Amz-Signature" in q:
            entry["auth"] = "presigned"
        elif "Authorization" in self.headers:
            entry["auth"] = "header"
        else:
            raise S3Error(403, "AccessDenied", "Access Denied")
        auth = authenticate(fake, self.command, raw_path, raw_query, self.headers, self.body,
                            self.bucket, fake.now(), entry)
        self.cred = auth.cred
        if op is None:
            raise S3Error(501, "NotImplemented", "A header or query you provided implies "
                          "functionality that the fake server does not implement.")
        if self.bucket is not None:
            if not allowed(self.cred, self.bucket):
                raise S3Error(403, "AccessDenied", "Access Denied")
            if self.bucket not in fake.regions:
                raise S3Error(404, "NoSuchBucket", "The specified bucket does not exist",
                              {"BucketName": self.bucket})
        self.check_digests(op)
        self.cut = self.corrupt = False
        fault = fake.take_fault(op, self.key)
        if fault:
            time.sleep(fault["delay"])
            action = fault["action"]
            if action == "status":
                status = fault["status"]
                code = fault["code"] or {429: "SlowDown", 503: "SlowDown"}.get(status, "InternalError")
                raise S3Error(status, code, "Please reduce your request rate." if code == "SlowDown"
                              else "We encountered an internal error. Please try again.")
            if action == "error-in-200":
                code = fault["code"] or "InternalError"
                return self.reply(200, error_xml(code, "We encountered an internal error. Please "
                                                 "try again.", raw_path), ctype="application/xml")
            if action == "drop" or (action == "drop-mid-body" and op != "GetObject"):
                return self.drop()
            self.cut = action == "drop-mid-body"
            self.corrupt = action == "corrupt"
        getattr(self, "op_" + op)()

    def check_digests(self, op):
        present = False
        for header, algo, code, message in (
                ("Content-MD5", hashlib.md5, "InvalidDigest", "The Content-MD5 you specified was invalid."),
                ("x-amz-checksum-sha256", hashlib.sha256, "BadDigest",
                 "The SHA256 you specified did not match the calculated checksum.")):
            value = self.headers.get(header)
            if value is None:
                continue
            present = True
            try:
                ok = base64.b64decode(value, validate=True) == algo(self.body).digest()
            except ValueError:
                ok = False
            if not ok:
                raise S3Error(400, code, message)
        if op == "DeleteObjects" and not present:
            raise S3Error(400, "MissingContentMD5", "Missing required header for this request: Content-Md5.")

    def request_meta(self):
        meta = {k.lower()[len("x-amz-meta-"):]: v for k, v in self.headers.items()
                if k.lower().startswith("x-amz-meta-")}
        return self.headers.get("Content-Type", "binary/octet-stream"), meta

    # --- Buckets ---

    def op_ListBuckets(self):
        if not self.cred.get("listBuckets", True):
            raise S3Error(403, "AccessDenied", "Access Denied")
        names = [b for b in sorted(self.fake.regions) if allowed(self.cred, b)]
        buckets = "".join("<Bucket>" + E("Name", b) + E("CreationDate", "2024-01-01T00:00:00.000Z")
                          + "</Bucket>" for b in names)
        self.xml("ListAllMyBucketsResult", "<Owner><ID>fake</ID><DisplayName>fake</DisplayName>"
                 f"</Owner><Buckets>{buckets}</Buckets>")

    def op_HeadBucket(self):
        self.reply(200, headers=[("x-amz-bucket-region", self.fake.regions[self.bucket])])

    def op_ListObjectsV2(self):
        q = self.q
        prefix, delim = q.get("prefix", ""), q.get("delimiter", "")
        try:
            max_keys = max(0, min(self.fake.page_size, int(q.get("max-keys", "1000"))))
        except ValueError:
            raise S3Error(400, "InvalidArgument", "Provided max-keys not an integer or within integer range")
        token = q.get("continuation-token")
        marker, marker_is_prefix = q.get("start-after", ""), False
        if token is not None:
            try:
                kind, _, marker = base64.urlsafe_b64decode(token.encode()).decode().partition(":")
                assert kind in ("K", "P")
            except Exception:
                raise S3Error(400, "InvalidArgument", "The continuation token provided is incorrect")
            marker_is_prefix = kind == "P"
        with self.fake.lock:
            objs = dict(self.fake.objects[self.bucket])

        # Python orders str by code point, which is the same as UTF-8 byte order.
        def entries():
            last_prefix = marker if marker_is_prefix else None
            for k in sorted(objs):
                if not k.startswith(prefix) or k <= marker or (marker_is_prefix and k.startswith(marker)):
                    continue
                cut = k.find(delim, len(prefix)) if delim else -1
                if cut >= 0:
                    cp = k[:cut + len(delim)]
                    if cp != last_prefix:
                        last_prefix = cp
                        yield "P", cp
                    continue
                yield "K", k

        found = list(islice(entries(), max_keys + 1)) if max_keys else []
        page, truncated = found[:max_keys], len(found) > max_keys
        enc = (lambda s: quote(s, safe="/")) if q.get("encoding-type") == "url" else (lambda s: s)
        out = [E("Name", self.bucket), E("Prefix", enc(prefix))]
        if delim:
            out.append(E("Delimiter", enc(delim)))
        out += [E("MaxKeys", max_keys), E("KeyCount", len(page)), E("IsTruncated", str(truncated).lower())]
        if token is not None:
            out.append(E("ContinuationToken", token))
        if truncated:
            kind, last = page[-1]
            out.append(E("NextContinuationToken", base64.urlsafe_b64encode(f"{kind}:{last}".encode()).decode()))
        if "start-after" in q:
            out.append(E("StartAfter", enc(q["start-after"])))
        if q.get("encoding-type") == "url":
            out.append(E("EncodingType", "url"))
        for kind, name in page:
            if kind == "K":
                o = objs[name]
                out.append("<Contents>" + E("Key", enc(name)) + E("LastModified", iso(o.mtime))
                           + E("ETag", o.etag) + E("Size", len(o.data)) + E("StorageClass", "STANDARD")
                           + "</Contents>")
        for kind, name in page:
            if kind == "P":
                out.append("<CommonPrefixes>" + E("Prefix", enc(name)) + "</CommonPrefixes>")
        self.xml("ListBucketResult", "".join(out))

    def op_ListMultipartUploads(self):
        prefix = self.q.get("prefix", "")
        with self.fake.lock:
            ups = sorted(((u["key"], u["initiated"], uid) for uid, u in self.fake.uploads.items()
                          if u["bucket"] == self.bucket and u["key"].startswith(prefix)))
        out = [E("Bucket", self.bucket), E("KeyMarker", ""), E("UploadIdMarker", ""), E("Prefix", prefix),
               E("MaxUploads", 1000), E("IsTruncated", "false")]
        for key, initiated, uid in ups:
            out.append("<Upload>" + E("Key", key) + E("UploadId", uid) + E("StorageClass", "STANDARD")
                       + E("Initiated", iso(initiated)) + "</Upload>")
        self.xml("ListMultipartUploadsResult", "".join(out))

    def op_DeleteObjects(self):
        root = parse_xml(self.body)
        quiet = (child_text(root, "Quiet") or "").strip().lower() == "true"
        objects = [(child_text(o, "Key"), child_text(o, "ETag")) for o in root if local(o.tag) == "Object"]
        if not objects or len(objects) > 1000:
            raise S3Error(400, "MalformedXML", MALFORMED)
        out = []
        with self.fake.lock:
            for key, etag in objects:
                if not key:
                    out.append("<Error>" + E("Key", key or "") + E("Code", "InvalidArgument")
                               + E("Message", "Invalid key") + "</Error>")
                    continue
                obj = self.fake.objects[self.bucket].get(key)
                if etag and (obj is None or obj.etag.strip('"') != etag.strip().strip('"')):
                    out.append("<Error>" + E("Key", key) + E("Code", "PreconditionFailed")
                               + E("Message", "At least one of the pre-conditions you specified did not hold") + "</Error>")
                    continue
                self.fake.objects[self.bucket].pop(key, None)
                if not quiet:
                    out.append("<Deleted>" + E("Key", key) + "</Deleted>")
        self.xml("DeleteResult", "".join(out))

    # --- Objects ---

    def find(self, bucket, key):
        with self.fake.lock:
            obj = self.fake.objects[bucket].get(key)
        if obj is None:
            raise S3Error(404, "NoSuchKey", "The specified key does not exist.", {"Key": key})
        return obj

    def op_GetObject(self):
        obj = self.find(self.bucket, self.key)
        size = len(obj.data)
        match = self.headers.get("If-Match")
        if match is not None and match.strip() != "*" and \
                obj.etag.strip('"') not in [m.strip().strip('"') for m in match.split(",")]:
            raise S3Error(412, "PreconditionFailed", "At least one of the pre-conditions you "
                          "specified did not hold", {"Condition": "If-Match"})
        headers = [("ETag", obj.etag), ("Last-Modified", email.utils.formatdate(obj.mtime, usegmt=True)),
                   ("Accept-Ranges", "bytes")]
        headers += [("x-amz-meta-" + k, v) for k, v in obj.meta.items()]
        if obj.sse:
            headers.append(("x-amz-server-side-encryption", obj.sse))
        start, end, status = 0, size - 1, 200
        m = re.fullmatch(r"\s*bytes=(\d*)-(\d*)\s*", self.headers.get("Range", ""))
        if m and (m.group(1) or m.group(2)):
            a, b = m.group(1), m.group(2)
            if a:
                start, end = int(a), min(int(b), size - 1) if b else size - 1
            else:
                start, end = max(0, size - int(b)), size - 1
            if start >= size or (a and b and int(b) < int(a)) or (not a and int(b) == 0):
                raise S3Error(416, "InvalidRange", "The requested range is not satisfiable",
                              {"RangeRequested": m.group(0).strip(), "ActualObjectSize": size},
                              [("Content-Range", f"bytes */{size}")])
            status = 206
            headers.append(("Content-Range", f"bytes {start}-{end}/{size}"))
        body = memoryview(obj.data)[start:end + 1]
        if self.corrupt and len(body):
            # One flipped bit, as a faulty disk or proxy might leave it.
            body = bytes([body[0] ^ 1]) + bytes(body[1:])
        self.reply(status, body, headers, obj.ctype, cut=self.cut)

    op_HeadObject = op_GetObject

    def op_PutObject(self):
        ctype, meta = self.request_meta()
        etag = md5_etag(self.body)
        if self.fake.no_compat and "Content-MD5" not in self.headers:
            etag = '"%s"' % secrets.token_hex(16)
        fake = self.fake
        with fake.lock:
            now = fake.now()
            fake.check_write(self.bucket, self.key, self.headers, now)
            fake.store(self.bucket, self.key, Obj(self.body, etag, ctype, meta, now))
        self.reply(200, headers=[("ETag", etag)])

    def copy_source(self):
        raw = self.headers["x-amz-copy-source"].partition("?versionId=")[0]
        bucket, _, key = unquote(raw).lstrip("/").partition("/")
        if not bucket or not key:
            raise S3Error(400, "InvalidArgument", "Copy Source must mention the source bucket and "
                          "key: sourcebucket/sourcekey")
        if not allowed(self.cred, bucket):
            raise S3Error(403, "AccessDenied", "Access Denied")
        if bucket not in self.fake.regions:
            raise S3Error(404, "NoSuchBucket", "The specified bucket does not exist", {"BucketName": bucket})
        return bucket, key, self.find(bucket, key)

    def op_CopyObject(self):
        src_bucket, src_key, src = self.copy_source()
        replace = self.headers.get("x-amz-metadata-directive", "COPY").upper() == "REPLACE"
        if not replace and (src_bucket, src_key) == (self.bucket, self.key):
            raise S3Error(400, "InvalidRequest", "This copy request is illegal because it is trying "
                          "to copy an object to itself without changing the object's metadata, "
                          "storage class, website redirect location or encryption attributes.")
        ctype, meta = self.request_meta() if replace else (src.ctype, dict(src.meta))
        etag = md5_etag(src.data)
        fake = self.fake
        with fake.lock:
            now = fake.now()
            fake.check_write(self.bucket, self.key, self.headers, now)
            fake.store(self.bucket, self.key, Obj(src.data, etag, ctype, meta, now))
        self.xml("CopyObjectResult", E("LastModified", iso(now)) + E("ETag", etag))

    def op_DeleteObject(self):
        match = self.headers.get("If-Match")
        with self.fake.lock:
            obj = self.fake.objects[self.bucket].get(self.key)
            if match is not None and match.strip() != "*" and (obj is None or obj.etag.strip('"') != match.strip().strip('"')):
                raise S3Error(412, "PreconditionFailed", "At least one of the pre-conditions you "
                              "specified did not hold", {"Condition": "If-Match"})
            self.fake.objects[self.bucket].pop(self.key, None)
        self.reply(204)

    # --- Multipart ---

    def op_CreateMultipartUpload(self):
        ctype, meta = self.request_meta()
        uid = secrets.token_urlsafe(24)
        with self.fake.lock:
            self.fake.uploads[uid] = {"bucket": self.bucket, "key": self.key, "ctype": ctype,
                                      "meta": meta, "initiated": self.fake.now(), "parts": {}}
        self.xml("InitiateMultipartUploadResult", E("Bucket", self.bucket) + E("Key", self.key)
                 + E("UploadId", uid))

    def upload(self):
        """The upload named by ?uploadId=, which must belong to this bucket and key.
        Call with the lock held."""
        up = self.fake.uploads.get(self.q.get("uploadId", ""))
        if up is None or (up["bucket"], up["key"]) != (self.bucket, self.key):
            raise S3Error(404, "NoSuchUpload", "The specified upload does not exist. The upload ID "
                          "may be invalid, or the upload may have been aborted or completed.",
                          {"UploadId": self.q.get("uploadId", "")})
        return up

    def part_number(self):
        try:
            n = int(self.q.get("partNumber", ""))
        except ValueError:
            n = 0
        if not 1 <= n <= 10000:
            raise S3Error(400, "InvalidArgument", "Part number must be an integer between 1 and "
                          "10000, inclusive")
        return n

    def op_UploadPart(self):
        n = self.part_number()
        with self.fake.lock:
            self.upload()
        etag = md5_etag(self.body)
        with self.fake.lock:
            self.upload()["parts"][n] = Obj(self.body, etag, None, None, self.fake.now())
        self.reply(200, headers=[("ETag", etag)])

    def op_UploadPartCopy(self):
        n = self.part_number()
        with self.fake.lock:
            self.upload()
        _, _, src = self.copy_source()
        data = src.data
        rng = self.headers.get("x-amz-copy-source-range")
        if rng is not None:
            m = re.fullmatch(r"\s*bytes=(\d+)-(\d+)\s*", rng)
            if not m or int(m.group(1)) > int(m.group(2)) or int(m.group(2)) >= len(data):
                raise S3Error(400, "InvalidArgument", "The x-amz-copy-source-range value must be of "
                              "the form bytes=first-last where first and last are the zero-based "
                              "offsets of the first and last bytes to copy")
            data = data[int(m.group(1)):int(m.group(2)) + 1]
        etag = md5_etag(data)
        with self.fake.lock:
            now = self.fake.now()
            self.upload()["parts"][n] = Obj(data, etag, None, None, now)
        self.xml("CopyPartResult", E("LastModified", iso(now)) + E("ETag", etag))

    def op_ListParts(self):
        try:
            max_parts = max(0, min(1000, int(self.q.get("max-parts", "1000"))))
            marker = int(self.q.get("part-number-marker", "0") or 0)
        except ValueError:
            raise S3Error(400, "InvalidArgument", "max-parts and part-number-marker must be integers")
        with self.fake.lock:
            parts = sorted(self.upload()["parts"].items())
        later = [(n, p) for n, p in parts if n > marker]
        page, truncated = later[:max_parts], len(later) > max_parts
        out = [E("Bucket", self.bucket), E("Key", self.key), E("UploadId", self.q["uploadId"]),
               E("PartNumberMarker", marker), E("NextPartNumberMarker", page[-1][0] if page else 0),
               E("MaxParts", max_parts), E("IsTruncated", str(truncated).lower()),
               E("StorageClass", "STANDARD")]
        for n, p in page:
            out.append("<Part>" + E("PartNumber", n) + E("LastModified", iso(p.mtime))
                       + E("ETag", p.etag) + E("Size", len(p.data)) + "</Part>")
        self.xml("ListPartsResult", "".join(out))

    def op_CompleteMultipartUpload(self):
        fake = self.fake
        with fake.lock:
            self.upload()
        root = parse_xml(self.body)
        wanted = []
        try:
            for p in root:
                if local(p.tag) == "Part":
                    wanted.append((int(child_text(p, "PartNumber")), child_text(p, "ETag").strip().strip('"')))
        except (TypeError, ValueError, AttributeError):
            raise S3Error(400, "MalformedXML", MALFORMED)
        if not wanted:
            raise S3Error(400, "MalformedXML", MALFORMED)
        for (a, _), (b, _) in zip(wanted, wanted[1:]):
            if b <= a:
                raise S3Error(400, "InvalidPartOrder", "The list of parts was not in ascending order. "
                              "The parts list must be specified in order by part number.")
        with fake.lock:
            up = self.upload()
            parts = []
            for n, etag in wanted:
                p = up["parts"].get(n)
                if p is None or p.etag.strip('"') != etag:
                    raise S3Error(400, "InvalidPart", "One or more of the specified parts could not be "
                                  "found. The part may not have been uploaded, or the specified entity "
                                  "tag may not match the part's entity tag.",
                                  {"UploadId": self.q["uploadId"], "PartNumber": n, "ETag": etag})
                parts.append(p)
            sizes = [len(p.data) for p in parts]
            for n_size in sizes[:-1]:
                if n_size < fake.min_part:
                    raise S3Error(400, "EntityTooSmall", "Your proposed upload is smaller than the "
                                  "minimum allowed object size.",
                                  {"ProposedSize": n_size, "MinSizeAllowed": fake.min_part})
            if fake.flavor == "r2" and len(set(sizes[:-1])) > 1:
                raise S3Error(400, "InvalidPart", "All non-trailing parts must have the same length.")
            now = fake.now()
            fake.check_write(self.bucket, self.key, self.headers, now)
            digest = hashlib.md5(b"".join(bytes.fromhex(p.etag.strip('"')) for p in parts)).hexdigest()
            etag = f'"{digest}-{len(parts)}"'
            fake.store(self.bucket, self.key,
                       Obj(b"".join(p.data for p in parts), etag, up["ctype"], up["meta"], now))
            del fake.uploads[self.q["uploadId"]]
        self.xml("CompleteMultipartUploadResult", E("Location", f"/{self.bucket}/{quote(self.key)}")
                 + E("Bucket", self.bucket) + E("Key", self.key) + E("ETag", etag))

    def op_AbortMultipartUpload(self):
        with self.fake.lock:
            self.upload()
            del self.fake.uploads[self.q["uploadId"]]
        self.reply(204)

    # --- Control API ---

    def control(self, name):
        """POST faults (JSON list, appended), POST objects (seed one), GET state,
        GET log, POST reset-log, POST clock {"offset": seconds}."""
        fake, method = self.fake, self.command
        try:
            data = json.loads(self.body) if self.body else None
            if method == "POST" and name == "faults":
                added = []
                for f in data if isinstance(data, list) else [data]:
                    fault = {"op": f.get("op") or "*", "key": f.get("key"), "after": int(f.get("after", 0)),
                             "times": int(f.get("times", 1)), "action": f.get("action", "status"),
                             "status": int(f.get("status", 500)), "code": f.get("code"),
                             "delay": float(f.get("delay", 0)), "seen": 0, "fired": 0}
                    if fault["op"] not in OPS or fault["action"] not in ACTIONS:
                        raise ValueError(f"unknown op or action in {f}")
                    added.append(fault)
                with fake.lock:
                    fake.faults.extend(added)
                return self.json_reply(200, {"queued": len(added)})
            if method == "POST" and name == "objects":
                bucket, key = data["bucket"], data["key"]
                if bucket not in fake.regions:
                    raise ValueError(f"no bucket {bucket}")
                if "data" in data:
                    body = base64.b64decode(data["data"])
                else:
                    # SHAKE-256 of the decimal seed: deterministic, fast, and
                    # reproducible elsewhere (OpenSSL's EVP_shake256).
                    size = int(data["size"])
                    body = hashlib.shake_256(str(data.get("seed", 0)).encode()).digest(size) if size else b""
                mtime = (datetime.fromisoformat(data["lastModified"].replace("Z", "+00:00")).timestamp()
                         if data.get("lastModified") else fake.now())
                meta = {k.lower(): text_to_wire(str(v)) for k, v in (data.get("metadata") or {}).items()}
                obj = Obj(body, md5_etag(body), text_to_wire(data.get("contentType") or "binary/octet-stream"),
                          meta, mtime)
                # SSE-KMS gives a single PUT an ETag that isn't its MD5.
                if data.get("encryption"):
                    obj.sse = data["encryption"]
                    if obj.sse.startswith("aws:kms"):
                        obj.etag = '"%s"' % hashlib.md5(b"kms" + body).hexdigest()
                with fake.lock:
                    fake.objects[bucket][key] = obj
                return self.json_reply(200, {"etag": obj.etag, "size": len(body)})
            if method == "GET" and name == "state":
                return self.json_reply(200, self.state())
            if method == "GET" and name == "log":
                with fake.lock:
                    return self.json_reply(200, list(fake.log))
            if method == "POST" and name == "reset-log":
                with fake.lock:
                    fake.log.clear()
                return self.json_reply(200, {})
            if method == "POST" and name == "clock":
                fake.offset = float(data["offset"])
                return self.json_reply(200, {"offset": fake.offset})
        except (KeyError, ValueError, TypeError, AttributeError) as e:
            return self.json_reply(400, {"error": f"{type(e).__name__}: {e}"})
        self.json_reply(404, {"error": f"no control endpoint {method} /__fake/{name}"})

    def state(self):
        fake = self.fake
        with fake.lock:
            objects = {b: sorted(objs.items()) for b, objs in fake.objects.items()}
            uploads = [(uid, dict(u), sorted(u["parts"].items())) for uid, u in fake.uploads.items()]
        result = {"objects": {}, "uploads": []}
        for b, items in objects.items():
            result["objects"][b] = rows = []
            for key, o in items:
                if o.sha is None:
                    o.sha = hashlib.sha256(o.data).hexdigest()
                rows.append({"key": key, "size": len(o.data), "etag": o.etag, "sha256": o.sha,
                             "contentType": wire_to_text(o.ctype),
                             "metadata": {k: wire_to_text(v) for k, v in o.meta.items()},
                             "lastModified": iso(o.mtime)})
        for uid, u, parts in uploads:
            result["uploads"].append({
                "bucket": u["bucket"], "key": u["key"], "uploadId": uid,
                "contentType": wire_to_text(u["ctype"]),
                "metadata": {k: wire_to_text(v) for k, v in u["meta"].items()},
                "parts": [{"partNumber": n, "size": len(p.data), "etag": p.etag} for n, p in parts]})
        return result


class Server(ThreadingHTTPServer):
    request_queue_size = 128  # the app opens several connections at once

    def handle_error(self, request, client_address):
        # A client hanging up mid-response is routine in these tests.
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


# --- Self-test against AWS's published examples ----------------------------

def self_test():
    ak, sk = "AKIAIOSFODNN7EXAMPLE", "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"
    fake = FakeS3({"flavor": "aws", "domain": "s3.amazonaws.com",
                   "credentials": [{"accessKey": ak, "secretKey": sk}],
                   "buckets": {"examplebucket": {"region": "us-east-1"}}})
    now = datetime(2013, 5, 24, tzinfo=timezone.utc).timestamp()
    host = ("Host", "examplebucket.s3.amazonaws.com")
    amz = [("x-amz-content-sha256", EMPTY_SHA256), ("x-amz-date", "20130524T000000Z")]
    scope = f"{ak}/20130524/us-east-1/s3/aws4_request"

    def authz(signed, sig):
        return ("Authorization", f"AWS4-HMAC-SHA256 Credential={scope},SignedHeaders={signed},Signature={sig}")

    put_sha = "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072"
    presign = ("X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=" + ak +
               "%2F20130524%2Fus-east-1%2Fs3%2Faws4_request&X-Amz-Date=20130524T000000Z"
               "&X-Amz-Expires=86400&X-Amz-SignedHeaders=host&X-Amz-Signature=")
    # (name, method, raw path, raw query, headers, body, signature, canonical request hash)
    cases = [
        ("GET Object", "GET", "/test.txt", "", [host, ("Range", "bytes=0-9")] + amz, b"",
         "host;range;x-amz-content-sha256;x-amz-date",
         "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41",
         "7344ae5b7ee6c3e7e6b0fe0640412a37625d1fbfff95c48bbb2dc43964946972"),
        ("PUT Object", "PUT", "/test$file.text", "",
         [host, ("Date", "Fri, 24 May 2013 00:00:00 GMT"), ("x-amz-date", "20130524T000000Z"),
          ("x-amz-storage-class", "REDUCED_REDUNDANCY"), ("x-amz-content-sha256", put_sha)],
         b"Welcome to Amazon S3.", "date;host;x-amz-content-sha256;x-amz-date;x-amz-storage-class",
         "98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd",
         "9e0e90d9c76de8fa5b200d8c849cd5b8dc7a3be3951ddb7f6a76b4158342019d"),
        ("GET Bucket Lifecycle", "GET", "/", "lifecycle", [host] + amz, b"",
         "host;x-amz-content-sha256;x-amz-date",
         "fea454ca298b7da1c68078a5d1bdbfbbe0d65c699e0f91ac7a200a0136783543",
         "9766c798316ff2757b517bc739a67f6213b4ab36dd5da2f94eaebf79c77395ca"),
        ("Get Bucket (List Objects)", "GET", "/", "max-keys=2&prefix=J", [host] + amz, b"",
         "host;x-amz-content-sha256;x-amz-date",
         "34b48302e7b5fa45bde8084f4b7868a86f0a534bc59db6670ed5711ef69dc6f7",
         "df57d21db20da04d7fa30298dd4488ba3a2b47ca3a489c74750e0f1e7df1b9b7"),
        ("Presigned GET", "GET", "/test.txt", presign, [host], b"", None,
         "aeeed9bbccd4d02ee5c0109b86d86835f995330da4c265957d157751f604d404",
         "3bfa292879f6447bbcda7001decf97f4a54dc650c8942174ae0a9121cf58ad04"),
    ]
    for name, method, path, query, headers, body, signed, sig, creq_hash in cases:
        for tampered in (False, True):
            used = sig[:-1] + ("0" if sig[-1] != "0" else "1") if tampered else sig
            msg = email.message.Message()
            for k, v in headers + ([authz(signed, used)] if signed else []):
                msg[k] = v
            q = query + used if not signed else query
            try:
                auth = authenticate(fake, method, path, q, msg, body, "examplebucket", now, {})
                assert not tampered, f"{name}: a tampered signature was accepted"
                assert auth.signature == sig, f"{name}: computed {auth.signature}"
                assert auth.string_to_sign.endswith(creq_hash), f"{name}: canonical request hash differs"
            except S3Error as e:
                assert tampered and e.code == "SignatureDoesNotMatch", f"{name}: {e.code}: {e.message} {e.extra}"
        print(f"ok  {name}: {sig}")
    print("self-test passed: all five AWS examples verify, and tampered signatures are refused")


def main():
    if len(sys.argv) == 2 and sys.argv[1] == "--self-test":
        return self_test()
    if len(sys.argv) != 2:
        sys.exit("usage: fakes3.py CONFIG.json | --self-test")
    with open(sys.argv[1]) as f:
        cfg = json.load(f)
    server = Server(("127.0.0.1", 0), Handler)
    server.fake = FakeS3(cfg)
    print(server.server_address[1], flush=True)
    threading.Thread(target=watch_stdin, daemon=True).start()
    server.serve_forever()


if __name__ == "__main__":
    main()
