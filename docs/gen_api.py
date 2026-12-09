#!/usr/bin/env python3
"""The API reference (docs/api/*.md), generated from server.h.

    python3 docs/gen_api.py            # write the pages
    python3 docs/gen_api.py --check    # exit 1 if they differ from server.h (CI)

server.h is the reference: each declaration is shown as written there, with
its comment, under the names it declares, one page per area. Areas start at
the markers below (the start of a line in server.h); a new section of the
header needs a marker here, or it joins the area before it.
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
HEADER = os.path.join(HERE, "..", "server.h")
OUT = os.path.join(HERE, "api")

# (file, title, what it covers)
PAGES = [
    ("server.md", "Server and settings",
     "Starting the server, its settings (`http_server_config`), command-line options, reloading."),
    ("routes.md", "Routes, handlers and hooks",
     "Route tables, groups, handlers, hooks (middleware), application and per-request state, the built-in hooks (request ID, trace context, CORS, security headers)."),
    ("requests.md", "Requests",
     "The method, path, headers, parameters, query strings, forms, cookies, bodies (buffered, streamed, JSON, multipart uploads), content negotiation."),
    ("responses.md", "Responses",
     "Responding, headers, streamed bodies, sending large bodies, the JSON writer."),
    ("streaming.md", "Streaming, WebSocket and pub/sub",
     "Streaming handlers (coroutines), timers, WebSocket, publish/subscribe between connections."),
    ("jobs.md", "Blocking work",
     "Running blocking code (files, databases) on the worker pool and awaiting it."),
    ("client.md", "HTTP client",
     "Outgoing HTTP requests from handlers and hooks."),
    ("static.md", "Static files",
     "Serving a directory: `HTTP_STATIC`, its options, content types."),
    ("logging.md", "Logging and metrics",
     "The error log from handlers, metrics in Prometheus format."),
    ("testing.md", "Testing",
     "Running requests through the real connection loop without sockets, with a fake clock."),
]

MARKERS = [
    ("typedef struct { const char* ptr", "routes.md"),
    ("/* Hooks (middleware)", "routes.md"),
    ("/* An error response", "server.md"),
    ("/* Server settings", "server.md"),
    ("/* Every streaming task", "streaming.md"),
    ("/* Request accessors", "requests.md"),
    ("/* Responses", "responses.md"),
    ("/* ---- Helpers", "requests.md"),
    ("/* Cookies", "requests.md"),
    ("/* JSON writer", "responses.md"),
    ("/* JSON reader", "requests.md"),
    ("/* Static files", "static.md"),
    ("/* The content type for a file", "static.md"),
    ("/* Logging, metrics", "logging.md"),
    ("/* Application state", "routes.md"),
    ("/* Built-in hooks", "routes.md"),
    ("/* Timers", "streaming.md"),
    ("/* Blocking work", "jobs.md"),
    ("/* ---- HTTP client", "client.md"),
    ("/* ---- Testing", "testing.md"),
]
END = "#ifdef __cplusplus"          # the closing extern "C" (after the first marker)

NAME_RES = [
    re.compile(r"^#define\s+(HTTP_\w+|WS_\w+|PS_\w+|OUT_CAP)\b"),
    re.compile(r"\b((?:http|ws|ps)_\w+)\s*\("),                 # functions
    re.compile(r"\(\s*\*\s*((?:http|ws|ps)_\w+)\s*\)\s*\("),    # function pointer types
    re.compile(r"^typedef\s+(?:struct|enum|union)\s+\w*\s*\w+\s+(\w+)\s*;"),
    re.compile(r"}\s*(\w+)\s*;"),                               # end of a typedef'd struct
    re.compile(r"^typedef\s+[\w\s\*]+?\b(\w+)\s*;"),
]


def code_lines(block):
    """The block's lines outside comments (for finding the names it declares)."""
    out, inc = [], False
    for line in block:
        s, res = line, ""
        while s:
            if inc:
                end = s.find("*/")
                if end < 0:
                    s = ""
                else:
                    s, inc = s[end + 2:], False
            else:
                a, b = s.find("/*"), s.find("//")
                if b >= 0 and (a < 0 or b < a):
                    res += s[:b]
                    s = ""
                elif a >= 0:
                    res, s, inc = res + s[:a], s[a + 2:], True
                else:
                    res, s = res + s, ""
        out.append(res)
    return out


def names_of(block):
    names = []
    for line in code_lines(block):
        st = line.strip()
        if not st:
            continue
        for rx in NAME_RES:
            for m in rx.finditer(st):
                n = m.group(1)
                if n not in names and not n.startswith("_") and n != "cco_base":
                    names.append(n)
            if rx.pattern.startswith("^#define") and rx.match(st):
                break
    return names


def blocks():
    """(page, lines) for each paragraph of the public part of server.h."""
    lines = open(HEADER, encoding="utf-8").read().split("\n")
    page, cur, inc, started = None, [], False, False
    out = []

    def flush():
        nonlocal cur
        while cur and not cur[-1].strip():
            cur.pop()
        if cur and page:
            out.append((page, cur))
        cur = []

    for line in lines:
        st = line.strip()
        if not inc:
            hit = next((p for m, p in MARKERS if line.startswith(m)), None)
            if hit:
                flush()
                page, started = hit, True
            elif started and line.startswith(END):
                break
        if not started:
            continue
        if not st and not inc:
            flush()
            continue
        cur.append(line)
        # comment state at the end of this line
        s = line
        while s:
            if inc:
                e = s.find("*/")
                if e < 0: break
                s, inc = s[e + 2:], False
            else:
                a, b = s.find("/*"), s.find("//")
                if a < 0 or (0 <= b < a): break
                s, inc = s[a + 2:], True
    flush()
    return out


def render():
    """{file: text} for every page and the index."""
    by_page = {p[0]: [] for p in PAGES}
    for page, blk in blocks():
        by_page[page].append(blk)
    pages, where = {}, {}
    for fname, title, about in PAGES:
        o = [f"# {title}", "", about, "",
             "Generated from [`server.h`](../../server.h) by `docs/gen_api.py`: edit the header, then run",
             "`python3 docs/gen_api.py`. [All pages](README.md).", ""]
        for blk in by_page[fname]:
            names = names_of(blk)
            if names:
                o.append("### " + ", ".join(f"`{n}`" for n in names))
                o.append("")
                for n in names:
                    where.setdefault(n, fname)
            o.append("```c")
            o.extend(blk)
            o.append("```")
            o.append("")
        pages[fname] = "\n".join(o).rstrip("\n") + "\n"
    idx = ["# API reference", "",
           "Everything an application calls, from [`server.h`](../../server.h), one page per area.",
           "Generated by `docs/gen_api.py` (CI checks that it matches the header).", "",
           "| Page | What it covers |", "|---|---|"]
    for fname, title, about in PAGES:
        idx.append(f"| [{title}]({fname}) | {about} |")
    idx += ["", "## Index", ""]
    for n in sorted(where, key=lambda s: s.lower()):
        title = next(t for f, t, _ in PAGES if f == where[n])
        idx.append(f"- `{n}`: [{title}]({where[n]})")
    pages["README.md"] = "\n".join(idx) + "\n"
    return pages


def main():
    check = "--check" in sys.argv[1:]
    pages = render()
    stale = []
    for fname, text in pages.items():
        path = os.path.join(OUT, fname)
        try:
            old = open(path, encoding="utf-8").read()
        except FileNotFoundError:
            old = None
        if old == text:
            continue
        stale.append(fname)
        if not check:
            os.makedirs(OUT, exist_ok=True)
            with open(path, "w", encoding="utf-8", newline="\n") as f:
                f.write(text)
    extra = [f for f in (os.listdir(OUT) if os.path.isdir(OUT) else []) if f.endswith(".md") and f not in pages]
    if check:
        if stale or extra:
            print("docs/api is out of date with server.h (run python3 docs/gen_api.py):",
                  ", ".join(stale + extra), file=sys.stderr)
            return 1
        print(f"docs/api: {len(pages)} pages match server.h")
        return 0
    for f in extra:
        os.remove(os.path.join(OUT, f))
    print(f"docs/api: {len(pages)} pages, {len(stale)} written" + (f", {len(extra)} removed" if extra else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
