"""A small S3 client for the object store audio import uses: MinIO or any S3-compatible service the operator runs.

Only the calls the audio import needs: put a file, read it back into a file, delete it and list what is stored under
a prefix (ListObjectsV2), which the worker's tidy-up uses to find recordings whose song is gone. Requests are signed
with AWS Signature Version 4 using the standard library and sent with httpx, which the server already depends on, so
no new package enters the image. Addresses are path style (`endpoint/bucket/key`), which MinIO uses by default.

Keys are built by the server from ids it made itself, never from anything a caller sent. They are checked against a
narrow pattern before use. Redirects are never followed, so a misconfigured endpoint cannot send a signed request on to
another host. A listing is read with a cap on its size and on the number of pages. A listing that declares a document
type is refused, so a store cannot make the worker parse without bound.
"""

import hashlib
import hmac
import re
from collections.abc import Mapping
from dataclasses import dataclass
from datetime import UTC, datetime
from typing import IO, Protocol
from urllib.parse import quote, urlsplit
from xml.etree import ElementTree

import httpx

KEY_PATTERN = re.compile(r"^[a-z0-9][a-z0-9/._-]{0,250}$")
EMPTY_SHA256 = hashlib.sha256(b"").hexdigest()
CHUNK = 1024 * 1024
LIST_PAGE = 1000  # the most keys S3 returns in one listing page
MAX_LIST_BYTES = 4 * 1024 * 1024  # one page of 1000 keys is well under 1 MiB


class StorageError(RuntimeError):
    """The object store refused or could not be reached. The message holds no credentials."""


class StorageUnreachable(StorageError):
    """The store could not be reached or failed on its side (a 5xx), so the same call may work a little later."""


def refused(action: str, status: int) -> StorageError:
    """A 5xx is the store's own trouble and worth another try. Anything else is a definite answer."""
    kind = StorageUnreachable if status >= 500 else StorageError
    return kind(f"object storage refused the {action} ({status})")


@dataclass(frozen=True)
class StoredObject:
    key: str
    modified: datetime


class ObjectStore(Protocol):
    def put(self, key: str, body: IO[bytes], size: int, sha256: str, content_type: str) -> None: ...

    def get_into(self, key: str, out: IO[bytes], max_bytes: int) -> int: ...

    def delete(self, key: str) -> None: ...

    def list_objects(self, prefix: str, limit: int) -> list[StoredObject]: ...


def check_key(key: str) -> str:
    # fullmatch, since match with $ would also take a key that ends in a newline
    if not KEY_PATTERN.fullmatch(key) or ".." in key:
        raise ValueError("object key is not in the expected form")
    return key


def canonical_query(params: Mapping[str, str]) -> str:
    """The query string as Signature Version 4 signs it: every name and value encoded, sorted by name. The same
    string is sent, so what is signed is exactly what the store receives."""
    encoded = sorted((quote(k, safe="-_.~"), quote(v, safe="-_.~")) for k, v in params.items())
    return "&".join(f"{k}={v}" for k, v in encoded)


def _hmac(key: bytes, text: str) -> bytes:
    return hmac.new(key, text.encode(), hashlib.sha256).digest()


def sign_v4(
    method: str,
    host: str,
    path: str,
    query: str,
    headers: Mapping[str, str],
    payload_sha256: str,
    access_key: str,
    secret_key: str,
    region: str,
    when: datetime,
    service: str = "s3",
) -> str:
    """The Authorization header for one request. `path` is already URI-encoded and `headers` are the ones signed,
    which must include host, x-amz-date and x-amz-content-sha256."""
    stamp = when.strftime("%Y%m%dT%H%M%SZ")
    day = stamp[:8]
    signed = {k.lower(): " ".join(v.strip().split()) for k, v in headers.items()}
    signed.setdefault("host", host)
    names = sorted(signed)
    canonical = "\n".join(
        [
            method,
            path,
            query,
            "".join(f"{n}:{signed[n]}\n" for n in names),
            ";".join(names),
            payload_sha256,
        ]
    )
    scope = f"{day}/{region}/{service}/aws4_request"
    to_sign = "\n".join(["AWS4-HMAC-SHA256", stamp, scope, hashlib.sha256(canonical.encode()).hexdigest()])
    key = _hmac(_hmac(_hmac(_hmac(("AWS4" + secret_key).encode(), day), region), service), "aws4_request")
    signature = hmac.new(key, to_sign.encode(), hashlib.sha256).hexdigest()
    return (
        f"AWS4-HMAC-SHA256 Credential={access_key}/{scope}, SignedHeaders={';'.join(names)},"
        f" Signature={signature}"
    )


def check_store_settings(endpoint: str, bucket: str, region: str) -> list[str]:
    """What is wrong with the storage settings, each naming its setting. Empty when they can be used."""
    problems = []
    try:
        parts = urlsplit(endpoint)
        port_ok = parts.port is None or 0 < parts.port < 65536
    except ValueError:
        parts, port_ok = None, False
    if (
        parts is None
        or not port_ok
        or parts.scheme not in {"http", "https"}
        or not parts.hostname
        or parts.query
        or parts.fragment
    ):
        problems.append("S3_ENDPOINT must be an http or https address with no query or fragment")
    elif parts.username is not None or parts.password is not None:
        # the client would send them as Basic auth in place of the signature, so they never belong here
        problems.append(
            "S3_ENDPOINT must not hold a user name or password, use S3_ACCESS_KEY and S3_SECRET_KEY"
        )
    if not re.fullmatch(r"[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]", bucket):
        problems.append("S3_BUCKET is not a valid bucket name")
    if not region:
        problems.append("S3_REGION must not be empty, MinIO uses us-east-1 unless it is set to another")
    return problems


@dataclass(frozen=True)
class S3Config:
    endpoint: str
    bucket: str
    access_key: str
    secret_key: str
    region: str = "us-east-1"
    timeout: float = 30.0


class S3Store:
    def __init__(self, config: S3Config, transport: httpx.BaseTransport | None = None) -> None:
        problems = check_store_settings(config.endpoint, config.bucket, config.region)
        if problems:
            raise ValueError("; ".join(problems))
        parts = urlsplit(config.endpoint)
        self._config = config
        self._origin = f"{parts.scheme}://{parts.netloc}"
        self._host = parts.netloc
        self._prefix = parts.path.rstrip("/")
        self._client = httpx.Client(
            timeout=httpx.Timeout(config.timeout), follow_redirects=False, transport=transport
        )

    def _request(
        self,
        method: str,
        key: str,
        payload_sha256: str,
        extra: Mapping[str, str] | None = None,
        content: IO[bytes] | None = None,
    ) -> httpx.Response:
        path = f"{self._prefix}/{self._config.bucket}/{quote(check_key(key), safe='/~')}"
        return self._send(method, path, "", payload_sha256, extra, content)

    def _send(
        self,
        method: str,
        path: str,
        query: str,
        payload_sha256: str,
        extra: Mapping[str, str] | None = None,
        content: IO[bytes] | None = None,
    ) -> httpx.Response:
        when = datetime.now(UTC)
        headers = {
            "host": self._host,
            "x-amz-date": when.strftime("%Y%m%dT%H%M%SZ"),
            "x-amz-content-sha256": payload_sha256,
            **(extra or {}),
        }
        headers["authorization"] = sign_v4(
            method,
            self._host,
            path,
            query,
            headers,
            payload_sha256,
            self._config.access_key,
            self._config.secret_key,
            self._config.region,
            when,
        )
        url = self._origin + path + (f"?{query}" if query else "")
        try:
            request = self._client.build_request(method, url, headers=headers, content=content)
            return self._client.send(request, stream=method == "GET")
        except httpx.HTTPError as error:
            raise StorageUnreachable(
                f"object storage could not be reached ({type(error).__name__})"
            ) from error

    def put(self, key: str, body: IO[bytes], size: int, sha256: str, content_type: str) -> None:
        body.seek(0)
        response = self._request(
            "PUT",
            key,
            sha256,
            {"content-length": str(size), "content-type": content_type},
            content=body,
        )
        if response.status_code != 200:
            raise refused("upload", response.status_code)

    def get_into(self, key: str, out: IO[bytes], max_bytes: int) -> int:
        response = self._request("GET", key, EMPTY_SHA256)
        try:
            if response.status_code != 200:
                raise refused("download", response.status_code)
            total = 0
            try:
                for chunk in response.iter_bytes(CHUNK):
                    total += len(chunk)
                    if total > max_bytes:
                        raise StorageError("the stored object is larger than the upload limit")
                    out.write(chunk)
            except httpx.HTTPError as error:
                # a reset or a stall part way through the body is the store's trouble, not the recording's
                raise StorageUnreachable(
                    f"object storage stopped sending the recording ({type(error).__name__})"
                ) from error
            return total
        finally:
            response.close()

    def delete(self, key: str) -> None:
        response = self._request("DELETE", key, EMPTY_SHA256)
        # 404 means it is already gone, which is what was wanted
        if response.status_code not in {200, 204, 404}:
            raise refused("delete", response.status_code)

    def list_objects(self, prefix: str, limit: int) -> list[StoredObject]:
        """Up to `limit` objects whose key starts with `prefix`, in key order, read a page at a time."""
        found: list[StoredObject] = []
        token: str | None = None
        # a store that keeps saying there is more without giving any keys still stops
        for _ in range(limit // LIST_PAGE + 2):
            if len(found) >= limit:
                break
            params = {
                "list-type": "2",
                "prefix": check_key(prefix),
                "max-keys": str(min(LIST_PAGE, limit - len(found))),
            }
            if token:
                params["continuation-token"] = token
            page, token = self._list_page(params)
            found += page
            if token is None:
                break
        return found[:limit]

    def _list_page(self, params: Mapping[str, str]) -> tuple[list[StoredObject], str | None]:
        path = f"{self._prefix}/{self._config.bucket}"
        response = self._send("GET", path, canonical_query(params), EMPTY_SHA256)
        try:
            if response.status_code != 200:
                raise refused("listing", response.status_code)
            body = bytearray()
            try:
                for chunk in response.iter_bytes(CHUNK):
                    body += chunk
                    if len(body) > MAX_LIST_BYTES:
                        raise StorageError("the listing from object storage is too large")
            except httpx.HTTPError as error:
                raise StorageUnreachable(
                    f"object storage stopped sending the listing ({type(error).__name__})"
                ) from error
        finally:
            response.close()
        return parse_listing(bytes(body))

    def close(self) -> None:
        self._client.close()


def _local(tag: str) -> str:
    return tag.rsplit("}", 1)[-1]


def _when(text: str | None) -> datetime:
    """A listing's LastModified. One that cannot be read counts as now, so the object is treated as new and kept."""
    try:
        value = datetime.fromisoformat((text or "").strip())
    except ValueError:
        return datetime.now(UTC)
    return value if value.tzinfo else value.replace(tzinfo=UTC)


def parse_listing(body: bytes) -> tuple[list[StoredObject], str | None]:
    """The objects on one ListObjectsV2 page and the token for the next page. The token is None on the last page."""
    if b"<!DOCTYPE" in body.upper() or b"<!ENTITY" in body.upper():
        raise StorageError("the listing from object storage declares a document type")
    try:
        root = ElementTree.fromstring(body)
    except ElementTree.ParseError as error:
        raise StorageError("the listing from object storage could not be read") from error
    if _local(root.tag) != "ListBucketResult":
        raise StorageError("the listing from object storage is not a bucket listing")
    objects, truncated, token = [], False, None
    for child in root:
        name = _local(child.tag)
        if name == "Contents":
            fields = {_local(f.tag): (f.text or "") for f in child}
            if fields.get("Key"):
                objects.append(StoredObject(fields["Key"], _when(fields.get("LastModified"))))
        elif name == "IsTruncated":
            truncated = (child.text or "").strip().lower() == "true"
        elif name == "NextContinuationToken":
            token = (child.text or "").strip() or None
    if truncated and token is None:
        raise StorageError("the listing from object storage says there is more but gives no way to read it")
    return objects, token if truncated else None


def audio_key(owner_id: object, song_id: object) -> str:
    """Grouped by owner, so everything an account stored can be found by prefix."""
    return check_key(f"audio/{owner_id}/{song_id}")
