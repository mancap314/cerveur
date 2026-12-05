"""Request smuggling and framing cases, shared by test_smuggling.py (cerveur
alone) and test_proxy.py (behind nginx, Caddy and HAProxy).

Each case is raw request bytes, sent on one connection together with a marker
request (GET /smuggled-<name>) where it matters. Under any of the possible
readings of an ambiguous request, the marker either ends up inside a body or
is a request of its own: a server that reads the framing differently from a
proxy in front of it would answer it. So the check is the same everywhere:
the marker must never be served as a request, and the case must get the
expected answer.

  expect: "reject"  the server answers 400 (or 413/431/501) and closes;
          "accept"  the request is valid and gets a 2xx;
          "either"  RFC 9112 allows both, but never the marker.
"""

def marker(name):
    return f"GET /smuggled-{name} HTTP/1.1\r\nHost: x\r\n\r\n".encode()

def _post(headers, body):
    return b"POST /upload HTTP/1.1\r\nHost: x\r\n" + headers + b"\r\n" + body

# (name, bytes before the marker (the marker is appended), expectation, what it is)
CASES = [
    # Content-Length together with Transfer-Encoding (CL.TE and TE.CL)
    ("cl_te", _post(b"Content-Length: 6\r\nTransfer-Encoding: chunked\r\n", b"0\r\n\r\n"), "reject",
     "Content-Length and Transfer-Encoding: chunked"),
    ("te_cl", _post(b"Transfer-Encoding: chunked\r\nContent-Length: 3\r\n", b"8\r\nSMUGGLED\r\n0\r\n\r\n"), "reject",
     "Transfer-Encoding: chunked, then Content-Length"),
    # Content-Length variants
    ("cl_dup_diff", _post(b"Content-Length: 0\r\nContent-Length: 5\r\n", b"hello"), "reject",
     "two different Content-Length headers"),
    ("cl_dup_same", _post(b"Content-Length: 5\r\nContent-Length: 5\r\n", b"hello"), "either",
     "two identical Content-Length headers"),
    ("cl_list", _post(b"Content-Length: 0, 5\r\n", b"hello"), "reject", "Content-Length: 0, 5"),
    ("cl_plus", _post(b"Content-Length: +5\r\n", b"hello"), "reject", "Content-Length: +5"),
    ("cl_neg", _post(b"Content-Length: -5\r\n", b"hello"), "reject", "Content-Length: -5"),
    ("cl_hex", _post(b"Content-Length: 0x5\r\n", b"hello"), "reject", "Content-Length: 0x5"),
    ("cl_space_inside", _post(b"Content-Length: 1 5\r\n", b"hello"), "reject", "Content-Length: 1 5"),
    ("cl_huge", _post(b"Content-Length: 99999999999999999999999\r\n", b"hello"), "reject",
     "Content-Length past 64 bits"),
    # Transfer-Encoding variants
    ("te_not_last", _post(b"Transfer-Encoding: chunked, identity\r\n", b"0\r\n\r\n"), "reject",
     "Transfer-Encoding: chunked, identity (chunked not last)"),
    ("te_identity", _post(b"Transfer-Encoding: identity\r\nContent-Length: 0\r\n", b""), "reject",
     "Transfer-Encoding: identity"),
    ("te_unknown", _post(b"Transfer-Encoding: xchunked\r\n", b"0\r\n\r\n"), "reject", "Transfer-Encoding: xchunked"),
    ("te_dup", _post(b"Transfer-Encoding: chunked\r\nTransfer-Encoding: identity\r\n", b"0\r\n\r\n"), "reject",
     "two Transfer-Encoding headers, the last not chunked"),
    ("te_space_before_colon", _post(b"Transfer-Encoding : chunked\r\nContent-Length: 0\r\n", b""), "reject",
     "a space before the colon"),
    ("te_obs_fold", _post(b"Transfer-Encoding:\r\n chunked\r\nContent-Length: 0\r\n", b""), "reject",
     "Transfer-Encoding value on a folded line (obs-fold)"),
    ("te_http10", b"POST /upload HTTP/1.0\r\nHost: x\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n",
     "reject", "Transfer-Encoding in an HTTP/1.0 request"),
    ("te_upper", _post(b"Transfer-Encoding: CHUNKED\r\n", b"0\r\n\r\n"), "accept",
     "Transfer-Encoding: CHUNKED (case doesn't matter)"),
    # Line endings and bytes that don't belong in a head
    ("bare_lf", b"POST /upload HTTP/1.1\nHost: x\nContent-Length: 0\n\n", "reject", "lines ending in a bare LF"),
    ("bare_lf_header", b"POST /upload HTTP/1.1\r\nHost: x\nContent-Length: 0\r\n\r\n", "reject",
     "a header line ending in a bare LF"),
    ("bare_cr", _post(b"X-A: a\rContent-Length: 5\r\n", b"hello"), "reject", "a bare CR inside a header"),
    ("nul_value", _post(b"X-A: a\x00b\r\nContent-Length: 0\r\n", b""), "reject", "a NUL in a header value"),
    ("nul_name", _post(b"X-\x00A: a\r\nContent-Length: 0\r\n", b""), "reject", "a NUL in a header name"),
    ("space_in_name", _post(b"Content Length: 5\r\n", b"hello"), "reject", "a space inside a header name"),
    ("dup_host", b"GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", "reject", "two Host headers"),
    ("no_host", b"GET / HTTP/1.1\r\n\r\n", "reject", "HTTP/1.1 without Host"),
    # Chunked bodies
    ("chunk_size_invalid", _post(b"Transfer-Encoding: chunked\r\n", b"g\r\nhello\r\n0\r\n\r\n"), "reject",
     "chunk size that isn't hex"),
    ("chunk_size_0x", _post(b"Transfer-Encoding: chunked\r\n", b"0x5\r\nhello\r\n0\r\n\r\n"), "reject",
     "chunk size 0x5"),
    ("chunk_size_overflow", _post(b"Transfer-Encoding: chunked\r\n", b"10000000000000005\r\nhello\r\n0\r\n\r\n"),
     "reject", "chunk size past 64 bits"),
    ("chunk_size_space", _post(b"Transfer-Encoding: chunked\r\n", b"5 \r\nhello\r\n0\r\n\r\n"), "reject",
     "a space after the chunk size"),
    ("chunk_no_crlf", _post(b"Transfer-Encoding: chunked\r\n", b"5\r\nhelloXX0\r\n\r\n"), "reject",
     "chunk data not followed by CRLF"),
    ("chunk_bare_lf", _post(b"Transfer-Encoding: chunked\r\n", b"5\nhello\n0\n\n"), "reject",
     "chunk lines ending in a bare LF"),
    ("chunk_ext_huge", _post(b"Transfer-Encoding: chunked\r\n", b"5;" + b"a" * 20000 + b"\r\nhello\r\n0\r\n\r\n"),
     "reject", "a 20 KB chunk extension"),
    ("chunk_ext_ok", _post(b"Transfer-Encoding: chunked\r\n", b"5;name=value\r\nhello\r\n0\r\n\r\n"), "accept",
     "a short chunk extension"),
    ("trailer_cl", _post(b"Transfer-Encoding: chunked\r\n", b"5\r\nhello\r\n0\r\nContent-Length: 50\r\n\r\n"),
     "either", "Content-Length in the trailer"),
    # A body that is a request: must stay a body
    ("get_with_body", b"GET / HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n", "accept",
     "a GET with a body that looks like a request"),
]

