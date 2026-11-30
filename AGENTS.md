# AGENTS.md — tinyweb

A static file server in one C file (`tinyweb.c`, ~1,600 lines, no dependencies),
shipped as a ~34 KB `scratch` image. **Image size is the product**, not a
side quest — treat a few hundred bytes as a decision, and 10 KB as a regression.

## Commands

```sh
make            # native dynamic build, for local testing ONLY (not shippable)
make run        # ./tinyweb conf/dev.conf  ->  http://localhost:8080
make static     # the shippable static binary; needs a musl toolchain
make macos      # universal arm64 + x86_64 macOS binary; Apple clang only
make clean
docker build -t tinyweb .   # the only way to get a shippable binary on macOS
```

`make static` **cannot work on macOS** (no static libc). That is why the
Dockerfile builds the binary in an Alpine stage and copies only the artifact
into `scratch`. `make macos` is the macOS counterpart and produces a universal
binary linked against the system `libSystem`.

The version string is compiled in from `VERSION` (default `1.0`), e.g.
`make static VERSION=1.2.3`. CI sets it from the release tag; never hardcode a
version in the source or in a workflow file.

## The two things that will bite you

**1. `tinyweb.c` defines its own `snprintf`.** This is deliberate: musl's printf
stack costs ~11 KB (`printf_core`, `fmt_fp`, `vfprintf`, plus the `strerror`
table `vfprintf` drags in). Supported conversions are exactly
`%s %d %u %zu %lx %c %%` — nothing else. Adding `%f`, a width, or a precision
does not fail to build; it prints wrong output. Extend `vfmt()` first if you
need more.

Never introduce `printf`, `fprintf`, `dprintf`, `fputs`, `perror`, `setvbuf`,
`strerror`, `strtol`, or `malloc` — each one re-links a slab of libc.
Diagnostics go through `die()`, `warnf()`, `cfgerr()`, `say()`, `log_access()`.

The `#undef snprintf` after the includes is required on macOS, where `stdio.h`
defines it as a fortify macro; removing it produces a confusing
`conflicting types for '__builtin___snprintf_chk'`.

**2. `STATIC_CFLAGS` in the Makefile are load-bearing.** `-Os -no-pie
--gc-sections`, no unwind tables, no build id account for ~17 KB against a
plain `-static -O2` build (75 KB → 58 KB). Don't "simplify" them.

## Size checks

```sh
docker build -t tinyweb . && docker images tinyweb   # expect ~34.3 kB
```

To find what dragged libc back in:

```sh
docker run --rm -v "$PWD:/src" -w /src alpine:3.20 sh -c \
  'apk add --no-cache gcc musl-dev binutils >/dev/null &&
   cc -Os -static -no-pie -ffunction-sections -fdata-sections \
      -Wl,--gc-sections -o /tmp/dbg tinyweb.c &&
   nm --size-sort -S /tmp/dbg | tail -12'
```

Known accepted cost: `malloc` (~5 KB) stays linked only because musl's
`realpath()` references it. `realpath` is the symlink-escape defense, so it
bought its keep. UPX was measured and rejected — it makes the *gzipped* image
larger and adds decompression to every start.

## Architecture notes

- One translation unit, no headers. Config parser, HTTP, MIME table and
  fork supervision all live in `tinyweb.c`.
- Parent forks `worker_processes` workers; every worker accepts on the same
  listener fds; the parent reaps and respawns. No threads, no event loop —
  don't add one without replacing the model wholesale. Shutdown signals each
  recorded worker pid; never `kill(0, ...)`, which signals this process's whole
  *process group* and takes the calling shell or supervisor with it.
- `resolve_path()` order is the security boundary: percent-decode → reject
  NUL/control/`..` segments → `stat` → `realpath()` → prefix check against the
  *location's* resolved root. Reordering or dropping a step reintroduces
  traversal.
- `location` matching is longest-prefix on the decoded path. All roots are
  `realpath()`ed at startup, so a bad root is a startup failure, and a relative
  root resolves against the cwd (`conf/dev.conf` relies on that).
- Config parsing is strict: unknown directives abort with a line number. A new
  directive means touching `parse_server()` **and** the directive table in
  `README.md`.
- Two configs by design: `conf/tinyweb.conf` (container, root `/var/www`) and
  `conf/dev.conf` (local, root `./www`).
- Plain HTTP only, port 8080, UID 65534. TLS, gzip, ranges, autoindex and CGI
  are documented non-goals in `README.md` — don't add them to "improve" it.

## Verification

There is no test framework. CI (`.github/workflows/build.yml`) cross-builds
every release target, smoke-tests the Linux x86-64 and macOS binaries, and
publishes artifacts. Locally, "testing" means a running server plus curl:

```sh
make run &      # or: docker run --rm -p 8080:8080 tinyweb
curl -si localhost:8080/                                   # 200 + headers
curl -s -o /dev/null -w '%{http_code}\n' localhost:8080/nope     # 404 (error_page)
curl -s -o /dev/null -w '%{http_code}\n' localhost:8080/assets   # 301
curl -si -X PUT localhost:8080/                            # 405 + Allow
curl -s -o /dev/null -w '%{http_code}\n' --path-as-is \
     'localhost:8080/%2e%2e%2fetc/passwd'                  # 403
```

For `304`: pull the `ETag` from `curl -sI` and resend it as `If-None-Match`.
Check `Content-Length` against `wc -c` on the file after touching the response
builders, and compare `Date`/`Last-Modified` to `date -u` after touching
`http_date()`/`log_stamp()` — they are hand-rolled and have no locale fallback.

Container health comes from the binary's own `--healthcheck`, because the image
has no shell or `curl`; `docker exec` will fail there by design.

```sh
docker inspect -f '{{.State.Health.Status}}' <container>   # "healthy"
```

## CI and releases

`.github/workflows/build.yml` is the only automation:

- **linux/amd64, linux/arm64** — built with the project's own Alpine toolchain
  via `docker run --platform`, so artifacts come from the same commands as the
  Dockerfile. arm64 needs `setup-qemu-action`; expect it to be slower.
- **macos/universal** — `make macos` on `macos-latest`, producing one binary
  with both architectures (`lipo -info` verifies).
- **release** — tags only. The workflow filter is `v[0-9]*.[0-9]*.[0-9]*` and
  the job re-checks `^v[0-9]+\.[0-9]+\.[0-9]+$`, so `v1.0`, `v1.0.0-rc1` and
  `v1.0.0.1` never publish. It uploads the three binaries plus `SHA256SUMS`
  and refuses to publish if the binary's `--version` disagrees with the tag.

Reproduce a release build locally:

```sh
docker run --rm --platform linux/arm64 -e VERSION=1.2.3 \
  -v "$PWD:/src" -w /src alpine:3.20 \
  sh -c 'apk add --no-cache gcc musl-dev make >/dev/null && make static VERSION="$VERSION"'
make macos VERSION=1.2.3
```

Build outputs land in the repo root and are gitignored; never commit them.

The Alpine build runs as root, so artifacts come back owned by root through the
bind mount. The workflow `sudo chown`s them to the runner before use; without
that, `chmod` fails with `EPERM` on Linux and only the `amd64` smoke test
notices, because the other jobs never touch the file as an unprivileged user.
