"""Regression tests for decompression OOM / bomb protection on loopback HTTP/1.1."""

import gzip
import socket
import threading
import time
import zlib

import pytest

import httpmorph


def _serve_once(payload: bytes):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    port = srv.getsockname()[1]
    srv.listen(1)

    def _run():
        try:
            conn, _ = srv.accept()
            try:
                _ = conn.recv(4096)
                conn.sendall(payload)
            finally:
                conn.close()
        finally:
            srv.close()

    thread = threading.Thread(target=_run, daemon=True)
    thread.start()
    return f"http://127.0.0.1:{port}/test", thread


def _http_response(body: bytes, *, encoding: str = None, content_length: int = None) -> bytes:
    headers = ["HTTP/1.1 200 OK"]
    if encoding:
        headers.append(f"Content-Encoding: {encoding}")
    length = len(body) if content_length is None else content_length
    headers.append(f"Content-Length: {length}")
    headers.append("Connection: close")
    return ("\r\n".join(headers) + "\r\n\r\n").encode("latin1") + body


def test_valid_gzip_decompresses():
    plaintext = b"hello gzip world " * 400
    url, t = _serve_once(_http_response(gzip.compress(plaintext), encoding="gzip"))
    try:
        resp = httpmorph.Client(http2=False).get(url, timeout=5)
        assert resp.status_code == 200
        assert resp.content == plaintext
    finally:
        t.join(timeout=2)


def test_valid_raw_and_zlib_deflate_decompress():
    plaintext = b"hello deflate world " * 200

    raw_deflate = zlib.compress(plaintext)[2:-4]
    url1, t1 = _serve_once(_http_response(raw_deflate, encoding="deflate"))
    try:
        resp1 = httpmorph.Client(http2=False).get(url1, timeout=5)
        assert resp1.status_code == 200
        assert resp1.content == plaintext
    finally:
        t1.join(timeout=2)

    zlib_deflate = zlib.compress(plaintext)
    url2, t2 = _serve_once(_http_response(zlib_deflate, encoding="deflate"))
    try:
        resp2 = httpmorph.Client(http2=False).get(url2, timeout=5)
        assert resp2.status_code == 200
        assert resp2.content == plaintext
    finally:
        t2.join(timeout=2)


def test_empty_gzip_body_succeeds():
    url, t = _serve_once(_http_response(b"", encoding="gzip"))
    try:
        resp = httpmorph.Client(http2=False).get(url, timeout=5)
        assert resp.status_code == 200
        assert resp.content == b""
    finally:
        t.join(timeout=2)


def test_truncated_gzip_fails_without_oom():
    trunc_gz = gzip.compress(b"hello world " * 500)[:30]
    url, t = _serve_once(_http_response(trunc_gz, encoding="gzip"))
    try:
        t0 = time.monotonic()
        with pytest.raises(httpmorph.RequestException):
            httpmorph.Client(http2=False).get(url, timeout=5)
        assert time.monotonic() - t0 < 2.0
    finally:
        t.join(timeout=2)


def test_mid_body_eof_gzip_fails_without_oom():
    full_gz = gzip.compress(b"hello world " * 5000)
    url, t = _serve_once(
        _http_response(full_gz[:30], encoding="gzip", content_length=len(full_gz))
    )
    try:
        t0 = time.monotonic()
        with pytest.raises(httpmorph.RequestException):
            httpmorph.Client(http2=False).get(url, timeout=5)
        assert time.monotonic() - t0 < 2.0
    finally:
        t.join(timeout=2)


def test_chunked_eof_gzip_fails_without_oom():
    partial_gz = gzip.compress(b"hello world " * 5000)[:30]
    payload = (
        b"HTTP/1.1 200 OK\r\n"
        b"Content-Encoding: gzip\r\n"
        b"Transfer-Encoding: chunked\r\n"
        b"Connection: close\r\n\r\n"
        + f"{len(partial_gz):x}\r\n".encode("ascii")
        + partial_gz
        + b"\r\n"
    )
    url, t = _serve_once(payload)
    try:
        t0 = time.monotonic()
        with pytest.raises(httpmorph.RequestException):
            httpmorph.Client(http2=False).get(url, timeout=5)
        assert time.monotonic() - t0 < 2.0
    finally:
        t.join(timeout=2)


def test_truncated_deflate_fails_without_oom():
    trunc_deflate = zlib.compress(b"hello world " * 500)[2:-4][:20]
    url, t = _serve_once(_http_response(trunc_deflate, encoding="deflate"))
    try:
        t0 = time.monotonic()
        with pytest.raises(httpmorph.RequestException):
            httpmorph.Client(http2=False).get(url, timeout=5)
        assert time.monotonic() - t0 < 2.0
    finally:
        t.join(timeout=2)


def test_gzip_bomb_over_100mb_rejected():
    # 105 MiB of zeros compresses to ~105 KiB with gzip.
    bomb = gzip.compress(b"\x00" * (105 * 1024 * 1024), compresslevel=1)
    url, t = _serve_once(_http_response(bomb, encoding="gzip"))
    try:
        t0 = time.monotonic()
        with pytest.raises(httpmorph.RequestException):
            httpmorph.Client(http2=False).get(url, timeout=5)
        assert time.monotonic() - t0 < 5.0
    finally:
        t.join(timeout=2)
